#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "script_reload.hpp"
#include "cloth_editor.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/contacts.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/version.hpp"
#include "jage/debug/channel.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/tour.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/replication.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/geo/geo.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/audio/audio.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/network.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/stylesheet.hpp"
#include "device_loss.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

struct Position { float x = 0, y = 0, z = 0; };
JAGE_COMPONENT(Position, 1) { JAGE_FIELD(x).range(-1000, 1000); JAGE_FIELD(y); JAGE_FIELD(z); }

namespace {
jage::test::TempDir temp_project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    std::string error;
    if (!jage::scene::Project::create(root_dir.path(), "demo", error)) std::printf("    %s\n", error.c_str());
    return root_dir;
}
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& f) { std::string t; (void)p::read_text(f, t); return t; }
}  // namespace

// the chrome's Latin face is a file of the font library, which an installed engine has, not a fixture of a test folder
// An author's rule replaces the default sheet's whatever its specificity, so a state the editor left to the default sheet would lose its feedback
JAGE_TEST(commands, the_editor_sheet_restates_every_state_rule_of_the_default_sheet) {
    std::string theme;
    JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "engine/editor/theme/editor.uss"), theme));
    jage::ui::Stylesheet editor;
    std::vector<jage::ui::StyleIssue> issues;
    JAGE_CHECK(editor.parse(theme, issues, "editor.uss") && issues.empty());
    std::set<std::string> restated;
    for (const jage::ui::Rule& r : editor.rules()) for (const jage::ui::Selector& s : r.selectors) restated.insert(s.text());
    jage::ui::Document doc;
    JAGE_CHECK(!doc.stylesheets().empty());
    int states = 0;
    for (const jage::ui::Rule& r : doc.stylesheets().front().rules())
        for (const jage::ui::Selector& s : r.selectors) {
            const std::string text = s.text();
            if (text.find(':') == std::string::npos || text.find(":root") != std::string::npos) continue;
            ++states;
            if (restated.count(text) == 0) { std::printf("    editor.uss does not restate %s\n", text.c_str()); JAGE_CHECK(false); }
        }
    JAGE_CHECK(states >= 10);
}

// A menu of the menu bar opens the palette on its category: all of it first; the Tools menu lists the project's [Tool] methods.
JAGE_TEST(commands, a_menu_lists_its_whole_category_and_the_tools_menu_the_project_tools) {
    std::size_t files = 0;
    for (const ed::EditorCommand& c : ed::editor_commands()) if (c.category == "File" && (c.name != "launcher.open" || !ed::launcher_program().empty())) ++files;
    const std::vector<ed::PaletteHit> menu = ed::palette_search("File", static_cast<std::size_t>(-1));
    JAGE_CHECK(files > 12 && menu.size() >= files);
    for (std::size_t i = 0; i < files && i < menu.size(); ++i) JAGE_CHECK(menu[i].command->category == "File" && menu[i].score == ed::kPaletteCategory);
    ed::Session s;
    s.project_tools = {{"Kit/Export lines", "Kit.KitTools.ExportLines", "Kit", "", true}, {"Game/Report", "Game.GameTools.Report", "Game", "", false}};
    std::unique_ptr<ed::Panel> panel = ed::make_panel("palette");
    panel->state = j::Value(j::Object{});
    panel->state.set("query", j::Value("Tools"));
    auto doc = std::make_unique<jage::ui::Document>();
    panel->build(s, doc->root());
    JAGE_CHECK(doc->root().find("palette-search") != nullptr && doc->root().find("palette-search")->text() == "Tools");
    JAGE_CHECK(doc->root().find("palette-tool-Kit/Export lines") != nullptr && doc->root().find("palette-tool-Game/Report") != nullptr);
    // a typed query finds one tool by its name, before the commands
    panel->state.set("query", j::Value("export lines"));
    doc = std::make_unique<jage::ui::Document>();
    panel->build(s, doc->root());
    std::vector<std::string> rows;
    if (const jage::ui::Element* list = doc->root().find("palette-list")) list->visit([&](const jage::ui::Element& e) { if (e.has_class("jage-row")) rows.push_back(e.name()); });
    JAGE_CHECK(!rows.empty() && rows.front() == "palette-tool-Kit/Export lines" && doc->root().find("palette-tool-Game/Report") == nullptr);
}

// Bug: a typed name stood behind other rows of its score, two words found no name written as one, and a letter after the arrow keys lit the first row
JAGE_TEST(commands, a_typed_name_is_the_first_row_of_the_palette_and_of_a_list_that_asks_for_a_parameter) {
    ed::Session s;
    const auto type = [](jage::ui::Document& doc, const char* field, const char* text) {
        jage::ui::Element* const f = doc.root().find(field);
        if (f == nullptr || !f->on_text_changed) return false;
        f->set_text(text);
        f->on_text_changed(*f);
        return true;
    };
    const auto lit = [](jage::ui::Document& doc) {
        std::string out;
        for (const jage::ui::Element* row : doc.query(".jage-row--selected")) out += row->name();
        return out;
    };
    const std::unique_ptr<ed::Panel> palette = ed::make_panel("palette");
    palette->state = j::Value(j::Object{});
    jage::ui::Document commands;
    palette->build(s, commands.root());
    JAGE_CHECK(type(commands, "palette-search", "play") && lit(commands) == "palette-command-play.start");  // Play in the menu Play

    const std::unique_ptr<ed::Panel> asks = ed::make_panel("picker");
    const j::Value opened = obj({{"command", j::Value("component.add")}, {"params", j::Value(j::Object{})}});
    asks->state = opened;
    jage::ui::Document list;
    asks->build(s, list.root());
    for (const auto& [typed, row] : {std::pair<const char*, const char*>{"look at", "picker-item-LookAt"}, {"volume", "picker-item-Volume"}, {"camera", "picker-item-Camera"}, {"cam", "picker-item-Camera"}})
        JAGE_CHECK(type(list, "picker-field", typed) && lit(list) == row);
    JAGE_CHECK(asks->key(s, p::Key::Down));
    const std::string chosen = lit(list);
    JAGE_CHECK(chosen.starts_with("picker-item-Camera") && chosen != "picker-item-Camera");
    JAGE_CHECK(type(list, "picker-field", "camera") && lit(list) == chosen);
    // it lies in view of the whole list too, whose rows have no boxes when the text goes
    jage::ui::Element* const view = list.root().find("picker-list");
    JAGE_CHECK(view != nullptr);
    if (view == nullptr) return;
    list.set_size(400, 600);
    view->set_inline_property("height", "120px");
    (void)list.update();
    JAGE_CHECK(type(list, "picker-field", "") && lit(list) == chosen);
    (void)list.update();
    const jage::ui::Element* const stays = list.root().find(chosen);
    JAGE_CHECK(stays != nullptr && view->box().scroll_y > 0.0f);
    if (stays != nullptr) JAGE_CHECK(stays->box().world.y >= view->box().world.y - 1.0f && stays->box().world.y + stays->box().world.height <= view->box().world.y + view->box().world.height + 1.0f);
    JAGE_CHECK(type(list, "picker-field", "volume") && lit(list) == "picker-item-Volume");
    // the next opening starts with nothing chosen
    JAGE_CHECK(asks->key(s, p::Key::Down));
    asks->state = opened;
    jage::ui::Document next;
    asks->build(s, next.root());
    JAGE_CHECK(!next.query(".jage-row").empty() && next.query(".jage-row").front()->has_class("jage-row--selected"));
    JAGE_CHECK(type(next, "picker-field", "camera") && lit(next) == "picker-item-Camera");
}

// Bug: the palette listed Run Tool, which runs tools.run without its name and always failed from there.
JAGE_TEST(commands, the_palette_lists_no_command_that_needs_a_parameter) {
    ed::Session s;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("palette");
    panel->state = j::Value(j::Object{});
    panel->state.set("query", j::Value("Tools"));
    auto doc = std::make_unique<jage::ui::Document>();
    panel->build(s, doc->root());
    std::vector<std::string> titles;
    if (const jage::ui::Element* list = doc->root().find("palette-list"))
        list->visit([&](const jage::ui::Element& e) { if (e.has_class("jage-grow") && e.type() == "Label") titles.push_back(e.text()); });
    JAGE_CHECK(std::find(titles.begin(), titles.end(), "List Tools") != titles.end());
    JAGE_CHECK(std::find(titles.begin(), titles.end(), "Run Tool") == titles.end());
}

// Bug: a Tools menu whose build failed showed its error only in the console.
JAGE_TEST(commands, reload_scripts_has_a_palette_row_and_requires_a_running_unit) {
    ed::Session s;
    auto palette = ed::make_panel("palette");
    palette->state = obj({{"query", j::Value("Reload Scripts")}});
    jage::ui::Document doc;
    palette->build(s, doc.root());
    const auto* row = doc.root().find("palette-command-script.reload");
    JAGE_CHECK(row != nullptr && !row->enabled());
    jage::scripting::UnitInfo unit;
    unit.path = "module";
    JAGE_CHECK(!ed::can_reload_script(unit));
    unit.path = "bin/module";
    JAGE_CHECK(ed::can_reload_script(unit));
    unit.kind = jage::scripting::UnitKind::Static;
    JAGE_CHECK(!ed::can_reload_script(unit));
    unit.kind = jage::scripting::UnitKind::Assembly;
    JAGE_CHECK(ed::can_reload_script(unit));
    const auto root = temp_project("script-reload-button");
    std::string error;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    auto panel = ed::make_panel("script");
    doc.root().clear_children();
    panel->build(s, doc.root());
    const auto* button = doc.root().find("script-reload");
    JAGE_CHECK(button != nullptr && !button->enabled());
    JAGE_CHECK(!s.run("script.reload").ok);
    (void)p::remove_directory(root.path());
}

JAGE_TEST(commands, a_tools_menu_that_finds_no_tools_holds_the_error) {
    const jage::test::TempDir root = temp_project("editor-tools-error");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error));
    s.project_tools = {{"Old/Tool", "Old.Tools.Run", "Old", "", false}};
    const ed::CommandResult r = s.run("tools.menu", obj({{"assembly", j::Value("missing/Game.dll")}}));
    JAGE_CHECK(!r.ok && s.window_request == "menu:Tools" && s.project_tools.empty());
    const std::vector<jage::ui::MenuItem> rows = ed::menu_items(s, ed::DockLayout{}, "Tools", [](std::string_view, const j::Value&) {});
    JAGE_CHECK(!rows.empty() && rows.back().name == "tools-error" && !rows.back().enabled && rows.back().tooltip.find("no game assembly at missing/Game.dll") != std::string::npos);
}

// The answer replaces the result that carries the pending function, while that function runs.
JAGE_TEST(commands, a_pending_answer_lives_until_its_own_run_has_ended) {
    ed::Session s;
    s.autosave_enabled = false;
    bool alive = true, lived = false;
    ed::CommandResult r = ed::CommandResult::success();
    r.later = [held = std::shared_ptr<bool>(&alive, [](bool* b) { *b = false; }), &lived](ed::Session&, ed::CommandResult& out) {
        const bool& still = *held;
        bool& said = lived;
        out = ed::CommandResult::fail("the answer");
        said = still;
        return true;
    };
    JAGE_CHECK(r.later(s, r) && r.error == "the answer" && r.later == nullptr);
    JAGE_CHECK(lived && !alive);
}

JAGE_TEST(commands, the_chrome_font_is_a_file_of_the_font_library) {
    const std::string file = jage::ui::chrome_font_path();
    JAGE_CHECK(file == p::join(jage::ui::engine_font_directory(), jage::ui::kChromeLatinFont));
    JAGE_CHECK(file.find("fixtures") == std::string::npos && p::exists(file));
}

JAGE_TEST(commands, the_inventory_counts_the_sorted_editor_commands) {
    const auto commands = ed::editor_commands();
    const auto list = jage::core::registries();
    JAGE_CHECK(std::any_of(list.begin(), list.end(), [&](const jage::core::RegistryInfo& r) {
        return r.name == "editor commands" && r.subsystem == "editor" && r.entries == commands.size();
    }));
    for (std::size_t i = 0; i < commands.size(); ++i) {
        JAGE_CHECK(i == 0 || commands[i - 1].name < commands[i].name);
        JAGE_CHECK(ed::find_editor_command(commands[i].name) == &commands[i]);
    }
}

JAGE_TEST(commands, registry_shortcuts_and_palette) {
    JAGE_CHECK(ed::editor_commands().size() >= 40);
    const ed::EditorCommand* save = ed::find_editor_command("scene.save");
    JAGE_CHECK(save != nullptr && save->shortcut == "Cmd+S" && save->category == "File" && save->needs_scene);
    ed::Shortcut s;
    JAGE_CHECK(ed::parse_shortcut("Cmd+Shift+Z", s) && s.ctrl && s.shift && !s.alt && s.key == "z");
    JAGE_CHECK(ed::parse_shortcut("F2", s) && !s.ctrl && s.key == "f2");
    JAGE_CHECK(ed::parse_shortcut("Ctrl++", s) && s.ctrl && s.key == "+");
    JAGE_CHECK(!ed::parse_shortcut("", s));
    JAGE_CHECK(ed::shortcut_text(ed::Shortcut{true, true, false, "z"}, true) == "Cmd+Shift+Z" && ed::shortcut_text(ed::Shortcut{true, false, false, "s"}, false) == "Ctrl+S");
    const std::vector<ed::PaletteHit> hits = ed::palette_search("save sc");
    JAGE_CHECK(!hits.empty() && hits[0].command->name == "scene.save");
    const std::vector<ed::PaletteHit> undo = ed::palette_search("undo");
    JAGE_CHECK(!undo.empty() && undo[0].command->name == "edit.undo");
    JAGE_CHECK(ed::palette_search("zzzzqqq").empty() && ed::palette_search("").size() == 20);
    // every command has a title, a category, a doc and typed params
    for (const ed::EditorCommand& c : ed::editor_commands()) { JAGE_CHECK(!c.title.empty() && !c.category.empty() && !c.doc.empty()); for (const ed::CommandParam& prm : c.params) if (!prm.name.empty()) JAGE_CHECK(prm.type == "string" || prm.type == "number" || prm.type == "bool" || prm.type == "object" || prm.type == "array" || prm.type == "any"); }
}

// Bug: no test held where the shader project root is set; a closed project's folder left a root for the next one (manual 07, "Shader roots").
// Bug: tools.run in play mode ran a tool in a second, unregistered copy of the game next to the play world.
JAGE_TEST(session, tools_run_refuses_in_play_mode) {
    const jage::test::TempDir root = temp_project("editor-tools-play");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const j::Value run = obj({{"name", j::Value("Game/Report")}, {"assembly", j::Value("missing/Game.dll")}});
    JAGE_CHECK(s.run("play.start").ok && s.playing());
    const ed::CommandResult playing = s.run("tools.run", run);
    JAGE_CHECK(!playing.ok && playing.error.find("refuses while the editor is in play mode") != std::string::npos && s.playing());
    JAGE_CHECK(s.run("play.stop").ok && !s.playing());
    const ed::CommandResult stopped = s.run("tools.run", run);
    JAGE_CHECK(!stopped.ok && stopped.error.find("no game assembly at missing/Game.dll") != std::string::npos);
}

// Bug: the Tools menu built the project's C# on the UI thread, so the editor presented no frame until the build ended.
JAGE_TEST(session, the_tools_menu_builds_off_the_ui_thread_while_the_editor_presents_frames) {
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir root_dir = temp_project("tools-menu-build");
    const std::string& root = root_dir.path();
    const std::string code = p::join(root, "source/MenuTools.cs");
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(code, "namespace MenuTools { public static class T { [Jage.Tool(\"Menu/Say\")] public static void Say() { } } }\n"));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.open_project(root, error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    const auto find = [&](const char* name) { return app.main_window().doc->root().find(name); };
    // a click on the Tools menu, then frames until its listing or its error arrives; each frame counts while the build runs
    const auto click_and_wait = [&](std::uint64_t& frames, bool& progress) {
        jage::ui::Element* menu = find("menu-Tools");
        JAGE_CHECK(menu != nullptr && menu->on_click);
        if (menu == nullptr || !menu->on_click) return;
        const std::int64_t clicked = p::monotonic_ns();
        menu->on_click(*menu);
        const double click_ms = static_cast<double>(p::monotonic_ns() - clicked) / 1e6;
        const std::int64_t deadline = p::monotonic_ns() + std::int64_t{600} * 1'000'000'000;
        while (s.project_tools.empty() && s.project_tools_error.empty() && p::monotonic_ns() < deadline) {
            JAGE_CHECK(app.frame(0.016f));
            if (!s.project_tools.empty() || !s.project_tools_error.empty()) break;
            ++frames;
            progress = progress || find("menu-item-tools-building") != nullptr;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const double build_s = static_cast<double>(p::monotonic_ns() - clicked) / 1e9;
        JAGE_CHECK(app.frame(0.016f));
        std::printf("    the click returned after %.1f ms; %llu frames while the build ran %.1f s\n", click_ms, static_cast<unsigned long long>(frames), build_s);
    };
    std::uint64_t frames = 0;
    bool progress = false;
    click_and_wait(frames, progress);
    JAGE_CHECK(frames >= 2 && progress);
    JAGE_CHECK(find("menu-item-tools-building") == nullptr && find("menu-item-tools.run:Menu/Say") != nullptr && find("menu-item-tools-error") == nullptr);
    // a build that fails: the menu's last row is the compiler's error
    JAGE_CHECK(p::write_text(code, "namespace MenuTools { public static class T { [Jage.Tool(\"Menu/Say\")] public static void Say() { int x = \"text\"; } } }\n"));
    s.project_tools.clear();
    frames = 0;
    progress = false;
    click_and_wait(frames, progress);
    const jage::ui::Element* shown = find("menu-item-tools-error");
    JAGE_CHECK(frames >= 2 && progress && s.project_tools.empty() && shown != nullptr && shown->attribute("tooltip").find("error CS") != std::string::npos);
    JAGE_CHECK(find("menu-item-tools-building") == nullptr && app.main_window().doc->menu().bar_element() == "menu-Tools");
}

JAGE_TEST(session, play_uses_the_project_clock_until_an_explicit_override) {
    const auto game = temp_project("editor-clock"), other = temp_project("editor-default-clock");
    std::string error;
    {
        jage::scene::Project project;
        JAGE_CHECK(project.open(game.path(), error));
        project.settings().set("time", obj({{"base_rate_hz", j::Value(60.0)}}));
        JAGE_CHECK(project.save(error));
    }
    ed::Session s;
    s.autosave_enabled = false;
    const auto check_play = [&](std::uint32_t expected) {
        const auto started = s.run("play.start");
        JAGE_CHECK(started.ok);
        if (!started.ok || !s.simulation()) return;
        std::printf("    play at %u Hz, expected %u Hz\n", s.simulation()->clock().base_hz, expected);
        JAGE_CHECK(s.simulation()->clock().base_hz == expected);
        JAGE_CHECK(s.run("play.stop").ok);
    };
    JAGE_CHECK(s.open_project(game.path(), error) && s.open_scene("main", error));
    check_play(60);
    JAGE_CHECK(s.run("sim.configure", obj({{"hz", j::Value(100.0)}})).ok);
    check_play(100);
    JAGE_CHECK(s.open_project(other.path(), error) && s.open_scene("main", error));
    check_play(jage::sim::kDefaultBaseHz);
    JAGE_CHECK(s.open_project(game.path(), error) && s.sim_base_hz == 60);
}

JAGE_TEST(session, build_and_project_open_name_missing_material_shaders_by_use) {
    const auto project = temp_project("missing-material-shader");
    const auto& root = project.path();
    std::string first, second;
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        for (const std::string name : {"Road", "Pier", "Unused"}) {
            const std::string text = R"({"format":"jage-material","version":2,"shader":"Missing/)" + name + R"("})";
            JAGE_CHECK(p::write_text(p::join(root, "assets/" + name + ".material.json"), text));
        }
        db.scan();
        const auto road = db.find_path("Road.material.json"), pier = db.find_path("Pier.material.json");
        JAGE_CHECK(road && pier && db.save());
        if (!road || !pier) return;
        first = road->id.str();
        second = pier->id.str();
    }
    const auto describes = [](std::string_view text, const std::string& name) {
        return text.find(name + ".material.json") != std::string_view::npos && text.find("Missing/" + name) != std::string_view::npos;
    };
    std::vector<jage::build::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(jage::build::collect_items(root, items, warnings, error));
    JAGE_CHECK(std::ranges::any_of(warnings, [&](const auto& text) { return describes(text, "Road"); }));
    jage::scene::Document scene;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(scene.load(p::join(root, "scenes/main"), issues));
    for (const auto& id : {first, second})
        scene.create(id, {}).components["MeshRenderer"] = obj({{"material", j::Value(id)}});
    JAGE_CHECK(scene.save(p::join(root, "scenes/main"), issues));
    warnings.clear();
    error.clear();
    JAGE_CHECK(!jage::build::collect_items(root, items, warnings, error));
    JAGE_CHECK(describes(error, "Road") && describes(error, "Pier"));
    JAGE_CHECK(std::ranges::any_of(warnings, [&](const auto& text) { return describes(text, "Unused"); }));
    ed::Session session;
    error.clear();
    JAGE_CHECK(session.open_project(root, error));
    for (const std::string name : {"Road", "Pier", "Unused"}) {
        const auto severity = name == "Unused" ? jage::core::Severity::Warning : jage::core::Severity::Error;
        JAGE_CHECK(std::ranges::any_of(session.console(), [&](const auto& line) { return line.severity == severity && describes(line.message, name); }));
    }
}

JAGE_TEST(session, the_open_project_is_the_shader_root_and_closing_clears_only_its_own) {
    const jage::test::TempDir a = temp_project("editor-root-a"), b = temp_project("editor-root-b");
    const std::string before = jage::shaders::project_root();
    std::string error;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(a.path(), error) && jage::shaders::project_root() == s.project_folder());
        const std::string first = s.project_folder();
        JAGE_CHECK(s.open_project(b.path(), error) && jage::shaders::project_root() == s.project_folder() && s.project_folder() != first);
        s.close_project();
        JAGE_CHECK(jage::shaders::project_root().empty());
        // a root another session set stays when this one closes or ends
        JAGE_CHECK(s.open_project(a.path(), error));
        jage::shaders::set_project_root(b.path());
        s.close_project();
        JAGE_CHECK(jage::shaders::project_root() == b.path());
        JAGE_CHECK(s.open_project(a.path(), error));
    }
    JAGE_CHECK(jage::shaders::project_root().empty());
    jage::shaders::set_project_root(before);
}

JAGE_TEST(commands, shape_sliders_write_named_overrides_and_undo) {
    const auto root = temp_project("shape-override");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    const auto created = s.run("entity.create", obj({{"name", j::Value("Head")}}));
    const auto id = *created.value.find("created");
    auto set = [&](double value) { return s.run("anim.shape.set", obj({{"id", id}, {"name", j::Value("Smile")}, {"weight", j::Value(value)}})); };
    const auto added = set(0.75);
    JAGE_CHECK(added.ok);
    if (!added.ok) { std::printf("    %s\n", added.error.c_str()); return; }
    JAGE_CHECK(set(0.25).ok);
    JAGE_CHECK(s.run("edit.undo").ok);
    const auto& c = s.active()->doc->find(jage::scene::LocalId::parse(id.as_string()))->components.at("BlendShapes");
    const auto& weights = c.find("weights")->as_array();
    JAGE_CHECK(weights.size() == 1 && weights[0].find("name")->as_string() == "Smile" && weights[0].find("weight")->as_double() == 0.75);
    JAGE_CHECK(s.run("anim.shape.set", obj({{"id", id}, {"name", j::Value("Smile")}})).ok);
    const auto file = p::join(root.path(), "assets/voice.wav");
    const auto wav = jage::assets::encode_wav({48000, 1, std::vector<float>(1600, 0.25f)});
    JAGE_CHECK(p::write_file(file, wav));
    const auto result = s.run("anim.lipsync.bake", obj({{"voice", j::Value("voice.wav")}, {"path", j::Value("voice.clip.json")}}));
    JAGE_CHECK(result.ok && read(p::join(root.path(), "assets/voice.clip.json")).find(":BlendShapes.OH") != std::string::npos);
}

// Activate Constraint: the offsets keep the entity where the scene has it, one undo step; Zero clears them.
JAGE_TEST(commands, activate_constraint_keeps_the_entity_in_place_and_undo_and_zero_clear_its_offsets) {
    const jage::test::TempDir root_dir = temp_project("constraint-activate");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene("main", error) != nullptr);
    auto make = [&](const char* name, j::Value transform) {
        const ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value(name)}}));
        const std::string id = r.ok && r.value.find("created") != nullptr ? r.value.find("created")->as_string() : std::string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", std::move(transform)}})).ok);
        return id;
    };
    auto arr = [](std::initializer_list<double> v) { j::Array a; for (const double x : v) a.emplace_back(x); return j::Value(std::move(a)); };
    const double h = std::sqrt(0.5);
    const std::string hand = make("Hand", obj({{"position", arr({4, 0, 0})}, {"rotation", arr({0, h, 0, h})}}));
    const std::string cup = make("Cup", obj({{"position", arr({1, 2, 3})}}));
    j::Array sources;
    sources.emplace_back(obj({{"entity", j::Value(hand)}, {"weight", j::Value(1.0)}}));
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(cup)}, {"type", j::Value("TransformConstraint")}, {"value", obj({{"kind", j::Value("Parent")}, {"sources", j::Value(std::move(sources))}})}})).ok);
    auto offset = [&] {
        const j::Value& c = s.active()->doc->find(jage::scene::LocalId::parse(cup))->components.at("TransformConstraint");
        const j::Value* p = c.find("sources")->as_array()[0].find("position_offset");
        return std::array<double, 3>{p->as_array()[0].as_double(), p->as_array()[1].as_double(), p->as_array()[2].as_double()};
    };
    JAGE_CHECK(!s.run("anim.constraint.activate", obj({{"id", j::Value(hand)}})).ok);  // no constraint there
    const ed::CommandResult on = s.run("anim.constraint.activate", obj({{"id", j::Value(cup)}}));
    if (!on.ok) std::printf("    %s: %s\n", on.error.c_str(), j::write(s.active()->doc->find(jage::scene::LocalId::parse(cup))->components.at("TransformConstraint")).c_str());
    JAGE_CHECK(on.ok);
    if (!on.ok) return;
    // the cup in the hand's frame: a quarter turn about y takes (-3, 2, 3) to (-3, 2, -3)
    const std::array<double, 3> got = offset();
    std::printf("    offset %.5f %.5f %.5f\n", got[0], got[1], got[2]);
    JAGE_CHECK(std::abs(got[0] + 3) < 1e-4 && std::abs(got[1] - 2) < 1e-4 && std::abs(got[2] + 3) < 1e-4);
    JAGE_CHECK(s.run("edit.undo").ok && std::abs(offset()[0]) < 1e-9);
    JAGE_CHECK(s.run("edit.redo").ok && std::abs(offset()[0] + 3) < 1e-4);
    JAGE_CHECK(s.run("anim.constraint.zero", obj({{"id", j::Value(cup)}})).ok && std::abs(offset()[0]) < 1e-9 && std::abs(offset()[2]) < 1e-9);
}

JAGE_TEST(session, project_scenes_edits_undo_selection_console_prefs_and_play) {
    const jage::test::TempDir root_dir = temp_project("session");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    JAGE_CHECK(!s.run("scene.open", obj({{"name", j::Value("main")}})).ok);  // no project
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.has_project());
    const ed::CommandResult bad_wait = s.run("build.run", obj({{"platform", j::Value("macos")}, {"lock_wait", j::Value(-1.0)}}));  // refused before any build starts
    JAGE_CHECK(!bad_wait.ok && bad_wait.error == "lock_wait: a whole number from 0 to 86400");
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok && s.active() != nullptr && s.active()->name == "main");
    ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value("Hero")}}));
    JAGE_CHECK(r.ok && r.value.find("created") != nullptr && s.selection().size() == 1);
    const std::string hero = r.value.find("created")->as_string();
    const j::Value systems = s.run("system.list").value;  // the registry: engine systems with their access; fixtures stay out
    const std::string systems_text = j::write(systems);
    JAGE_CHECK(systems_text.find("\"name\": \"geo-origin\"") != std::string::npos && systems_text.find("\"group\": \"late-simulation\"") != std::string::npos && systems_text.find("print-hash") == std::string::npos);
    r = s.run("entity.create", obj({{"name", j::Value("Sword")}, {"parent", j::Value(hero)}}));
    JAGE_CHECK(r.ok);
    const std::string sword = r.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("Position")}, {"value", obj({{"x", j::Value(1.5)}})}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Position")}, {"field", j::Value("y")}, {"value", j::Value(2.0)}})).ok);
    JAGE_CHECK(!s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Position")}, {"field", j::Value("y")}, {"value", j::Value("text")}})).ok);
    JAGE_CHECK(!s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("Nope")}})).ok);
    r = s.run("entity.show", obj({{"id", j::Value(hero)}}));
    JAGE_CHECK(r.ok && r.value.find("entity")->find("children")->as_array().size() == 1);
    JAGE_CHECK(s.run("entity.rename", obj({{"id", j::Value(sword)}, {"name", j::Value("Blade")}})).ok);
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(sword)}, {"parent", j::Value("")}})).ok && s.active()->doc->roots().size() == 2);
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->roots().size() == 1 && s.run("edit.redo").ok && s.active()->doc->roots().size() == 2);
    r = s.run("entity.duplicate", obj({{"id", j::Value(hero)}}));
    if (!r.ok) std::printf("    duplicate: %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.active()->doc->entity_count() == 3 && s.active()->doc->find_name("Hero Copy") != nullptr);
    JAGE_CHECK(s.run("selection.all").ok && s.selection().size() == 3 && s.run("selection.clear").ok && s.selection().empty());
    JAGE_CHECK(s.run("selection.set", obj({{"ids", [&] { j::Array a; a.emplace_back(hero); a.emplace_back(sword); return j::Value(std::move(a)); }()}, {"primary", j::Value(sword)}})).ok && s.primary().str() == sword);
    JAGE_CHECK(s.run("entity.delete").ok && s.active()->doc->entity_count() == 1 && s.selection().empty());
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->entity_count() == 3);
    // dirty, save, hash stable, diff against the saved file
    JAGE_CHECK(s.active()->dirty);
    r = s.run("scene.diff");
    JAGE_CHECK(r.ok && r.value.find("count")->as_int() >= 3);
    JAGE_CHECK(s.run("scene.save").ok && !s.active()->dirty);
    r = s.run("scene.diff");
    JAGE_CHECK(r.ok && r.value.find("count")->as_int() == 0);
    JAGE_CHECK(s.run("scene.validate").ok && s.run("scene.tree").ok && s.run("scene.list").ok);
    // a second scene, activation, close
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("second")}})).ok && s.active()->name == "second" && s.documents().size() == 2);
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("main")}})).ok && s.active()->name == "main");
    // console sink collects diagnostics and collapses repeats
    const std::size_t before = s.console().size();
    jage::core::emit(jage::core::Severity::Warning, "test", "something odd");
    jage::core::emit(jage::core::Severity::Warning, "test", "something odd");
    JAGE_CHECK(s.console().size() == before + 1 && s.console().back().count == 2 && s.console().back().subsystem == "test");
    JAGE_CHECK(s.run("console.clear").ok && s.console().empty());
    // a GPU that other work held: the backend's three lines become one in plain words at the next tick, another failed buffer stays an error
    const char* gpu_timeout = "failed: code 2, Caused GPU Timeout Error (00000002:kIOGPUCommandBufferCallbackErrorTimeout)";
    jage::core::emit(jage::core::Severity::Error, "rhi", std::string("command buffer  ") + gpu_timeout);
    jage::core::emit(jage::core::Severity::Error, "rhi", std::string("command buffer copy-depth ") + gpu_timeout);
    jage::core::emit(jage::core::Severity::Error, "rhi", "wait on queue 0 for value 1513 abandoned: the queue stopped at 1507 after 2 command buffers failed");
    const std::uint64_t holds_before = s.gpu_hold_revision();
    JAGE_CHECK(s.console().empty());
    s.tick(0.016f);
    JAGE_CHECK(s.console().size() == 1 && s.console().back().severity == jage::core::Severity::Warning && s.console().back().message.starts_with("the graphics card was held by other work") &&
               s.console().back().message.ends_with(", the view continues") && s.gpu_hold_revision() == holds_before + 1);
    jage::core::emit(jage::core::Severity::Error, "rhi", "command buffer lit failed: code 1, an internal error");
    jage::core::emit(jage::core::Severity::Error, "rhi", "wait on queue 0 for value 9 abandoned: the queue stopped at 8 after 1 command buffers failed");
    s.tick(0.016f);
    JAGE_CHECK(s.console().size() == 3 && s.console().back().subsystem == "rhi" && s.gpu_hold_revision() == holds_before + 1);
    JAGE_CHECK(s.run("console.clear").ok && s.console().empty());
    // play mode: a world from the scene, edits during play are discarded on stop
    r = s.run("play.start");
    JAGE_CHECK(r.ok && s.playing() && r.value.find("entities")->as_int() == 3);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Position")}, {"field", j::Value("x")}, {"value", j::Value(99.0)}})).ok);
    JAGE_CHECK(s.play_document()->find(jage::scene::LocalId::parse(hero))->components.at("Position").find("x")->as_double() == 99.0);
    JAGE_CHECK(s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at("Position").find("x")->as_double() == 1.5);
    JAGE_CHECK(s.run("play.step").ok && s.play_frames() == 1 && s.paused());
    // play.step ran one base step; the sim.* commands drive the same clock
    r = s.run("sim.status");
    JAGE_CHECK(r.ok && r.value.find("step")->as_int() == 1 && r.value.find("base_hz")->as_int() == 30 && r.value.find("paused")->as_bool());
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(4.0)}})).ok && s.simulation()->step() == 5 && s.paused());
    r = s.run("sim.run", obj({{"until", j::Value("1970-01-01T00:00:01Z")}}));
    JAGE_CHECK(r.ok && s.simulation()->step() == 30 && r.value.find("utc")->as_string() == "1970-01-01T00:00:01Z");
    JAGE_CHECK(s.run("sim.speed", obj({{"scale", j::Value(2.5)}})).ok && s.simulation()->scale_num() == 5 && s.simulation()->scale_den() == 2);
    JAGE_CHECK(!s.run("sim.speed", obj({{"scale", j::Value("2.5/1")}})).ok);  // refused as `jage sim scale` refuses it
    JAGE_CHECK(s.run("sim.speed", obj({{"scale", j::Value("10")}})).ok && s.simulation()->scale_num() == 10);
    JAGE_CHECK(s.run("sim.pause", obj({{"paused", j::Value(false)}})).ok && !s.paused());
    s.simulation()->pacing.step_budget_ns = 3'600'000'000'000;  // steps are counted here, not timed: a loaded host must not cut a frame short
    s.tick(0.1f);  // a tenth of a second at 10x: one simulated second, 30 steps on the 30 Hz base
    JAGE_CHECK(s.simulation()->step() == 60);
    r = s.run("sim.run", obj({{"steps", j::Value(15.0)}, {"wait", j::Value(false)}}));
    JAGE_CHECK(r.ok && s.simulation()->stop_step() == 75 && !s.paused());
    s.tick(1.0f);  // clamped to 250 ms, 2.5 simulated seconds: the stop point at 75 holds
    JAGE_CHECK(s.simulation()->step() == 75 && s.paused());
    JAGE_CHECK(!s.run("sim.configure", obj({{"hz", j::Value(100.0)}})).ok);  // only before play mode
    JAGE_CHECK(!s.run("sim.run", obj({{"until", j::Value("2016-12-31T23:59:60Z")}})).ok);
    // run-until a point the clock passed (the epoch) without waiting: pauses now instead of running without a stop
    JAGE_CHECK(s.run("sim.pause", obj({{"paused", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("sim.run", obj({{"until", j::Value("1970-01-01T00:00:00Z")}, {"wait", j::Value(false)}})).ok && s.paused() && s.simulation()->stop_step() == 0);
    // world.hash (the MCP twin of `jage world hash`): the play-mode world's hash and its parts
    r = s.run("world.hash");
    JAGE_CHECK(r.ok && r.value.find("hash")->as_string() == jage::ecs::hash_text(jage::ecs::world_hash(*s.world())) && r.value.find("entities")->as_int() == 3);
    JAGE_CHECK(r.value.find("parts")->as_array().size() >= 4 && r.value.find("parts")->as_array()[0].find("name")->as_string() == "tick");
    // world.snapshot, world.restore, world.fork on the play world: file, back, copy-on-write forks
    const jage::test::TempDir snap_dir_tmp_2("editor-snapshot", false);
    const std::string& snap_dir = snap_dir_tmp_2.path();
    JAGE_CHECK(p::create_directories(snap_dir));
    const std::string play_snap = p::join(snap_dir, "play.sfsnap");
    const std::string at_75 = jage::ecs::hash_text(jage::ecs::world_hash(*s.world()));
    r = s.run("world.snapshot", obj({{"file", j::Value(play_snap)}}));
    JAGE_CHECK(r.ok && r.value.find("hash")->as_string() == at_75 && r.value.find("step")->as_int() == 75 && r.value.find("bytes")->as_int() > 0 && p::exists(play_snap));
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(5.0)}})).ok && s.simulation()->step() == 80);
    r = s.run("world.restore", obj({{"file", j::Value(play_snap)}}));
    JAGE_CHECK(r.ok && r.value.find("hash")->as_string() == at_75 && s.simulation()->step() == 75 && r.value.find("into")->as_string() == "play");
    r = s.run("world.fork", obj({{"forks", j::Value(3.0)}, {"steps", j::Value(2.0)}}));
    JAGE_CHECK(r.ok && r.value.find("forks")->as_int() == 3 && r.value.find("distinct_hashes")->as_int() == 1 && r.value.find("step")->as_int() == 77);
    JAGE_CHECK(jage::ecs::hash_text(jage::ecs::world_hash(*s.world())) == at_75);  // forks leave the play world alone
    JAGE_CHECK(!s.run("world.restore", obj({{"file", j::Value(p::join(snap_dir, "missing.sfsnap"))}})).ok && !s.run("world.snapshot").ok);
    const std::string run_dir = p::join(snap_dir, "run");
    r = s.run("run.record", obj({{"keyframe_every", j::Value(10.0)}}));
    JAGE_CHECK(r.ok && r.value.find("first_step")->as_int() == 75 && s.recorder() != nullptr && !s.run("run.record").ok);
    r = s.run("run.input", obj({{"op", j::Value("create")}, {"components", obj({{"Position", obj({{"x", j::Value(2.0)}})}})}}));
    JAGE_CHECK(r.ok && r.value.find("applies_at_step")->as_int() == 76);
    JAGE_CHECK(!s.run("run.input", obj({{"op", j::Value("set")}, {"entity", j::Value("0:1")}, {"component", j::Value("NoSuchComponent")}})).ok);
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(12.0)}})).ok);
    JAGE_CHECK(s.run("run.input", obj({{"op", j::Value("destroy")}, {"entity", j::Value("0:1")}})).ok);
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(13.0)}})).ok && s.simulation()->step() == 100);
    r = s.run("run.status");
    JAGE_CHECK(r.ok && r.value.find("mode")->as_string() == "recording" && r.value.find("steps")->as_int() == 25 && r.value.find("input_steps")->as_int() == 2);
    JAGE_CHECK(s.run("run.input", obj({{"op", j::Value("create")}, {"components", obj({{"Position", obj({{"x", j::Value(9.0)}})}})}})).ok);
    const std::string at_100 = jage::ecs::hash_text(jage::ecs::world_hash(*s.world()));
    r = s.run("run.finish", obj({{"out", j::Value(run_dir)}}));
    JAGE_CHECK(r.ok && r.value.find("last_step")->as_int() == 100 && r.value.find("input_steps")->as_int() == 3 && s.recorder() == nullptr && p::exists(p::join(run_dir, "manifest.json")));
    JAGE_CHECK(r.value.find("final_hash")->as_string() == at_100 && !s.run("run.finish", obj({{"out", j::Value(run_dir)}})).ok);
    r = s.run("play.stop");
    JAGE_CHECK(r.ok && !s.playing() && r.value.find("discarded")->as_int() == 1);
    r = s.run("run.replay", obj({{"dir", j::Value(run_dir)}, {"play", j::Value(true)}}));
    JAGE_CHECK(r.ok && s.playing() && s.replay() != nullptr && s.paused() && s.simulation()->step() == 75 && r.value.find("into")->as_string() == "play");
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(10.0)}})).ok && s.simulation()->step() == 85 && !s.replay()->diverged());
    r = s.run("run.seek", obj({{"step", j::Value(99.0)}}));
    JAGE_CHECK(r.ok && s.simulation()->step() == 99 && !r.value.find("diverged")->as_bool());
    // counts out of range are refused before they become integers (UndefinedBehaviorSanitizer checks the conversions)
    for (const double bad : {-1.0, 1e300, 2.5}) {
        JAGE_CHECK(!s.run("run.seek", obj({{"step", j::Value(bad)}})).ok && !s.run("sim.step", obj({{"count", j::Value(bad)}})).ok);
        JAGE_CHECK(!s.run("sim.run", obj({{"steps", j::Value(bad)}})).ok && !s.run("sim.run", obj({{"until", j::Value(bad)}})).ok);
    }
    JAGE_CHECK(!s.run("sim.step", obj({{"count", j::Value("nan")}})).ok && s.simulation()->step() == 99);
    JAGE_CHECK(s.run("sim.pause", obj({{"paused", j::Value(false)}})).ok);
    s.tick(1.0f);  // unbounded frames: the playback stops and pauses at its last step
    JAGE_CHECK(s.simulation()->step() == 100 && s.paused() && jage::ecs::hash_text(jage::ecs::world_hash(*s.world())) == at_100);
    JAGE_CHECK(!s.run("run.input", obj({{"op", j::Value("destroy")}, {"entity", j::Value("1:1")}})).ok);  // recorded inputs only
    r = s.run("run.status");
    JAGE_CHECK(r.ok && r.value.find("mode")->as_string() == "playback" && r.value.find("checked_steps")->as_int() == 15 && r.value.find("differences")->as_array().empty());
    JAGE_CHECK(s.run("play.stop").ok && !s.playing() && s.replay() == nullptr && !s.run("run.seek", obj({{"step", j::Value(80.0)}})).ok);
    r = s.run("run.verify", obj({{"dir", j::Value(run_dir)}}));
    JAGE_CHECK(r.ok && r.value.find("verified")->as_bool() && r.value.find("hash")->as_string() == at_100);
    r = s.run("run.replay", obj({{"dir", j::Value(run_dir)}, {"seek", j::Value(90.0)}}));
    JAGE_CHECK(r.ok && r.value.find("step")->as_int() == 90 && !r.value.find("diverged")->as_bool());
    {
        // a recording without a step: an input, then run.finish at once (the records are its trailing entry)
        const std::string empty_dir = p::join(snap_dir, "run-empty");
        JAGE_CHECK(s.run("play.start").ok && s.run("run.record").ok);
        JAGE_CHECK(s.run("run.input", obj({{"op", j::Value("create")}, {"components", obj({{"Position", obj({{"x", j::Value(4.0)}})}})}})).ok);
        const std::string held = jage::ecs::hash_text(jage::ecs::world_hash(*s.world()));
        r = s.run("run.finish", obj({{"out", j::Value(empty_dir)}}));
        JAGE_CHECK(r.ok && r.value.find("first_step")->as_int() == r.value.find("last_step")->as_int() && r.value.find("input_steps")->as_int() == 1 && r.value.find("final_hash")->as_string() == held);
        JAGE_CHECK(s.run("play.stop").ok);
        r = s.run("run.verify", obj({{"dir", j::Value(empty_dir)}}));
        JAGE_CHECK(r.ok && r.value.find("verified")->as_bool() && r.value.find("hash")->as_string() == held);
        r = s.run("run.replay", obj({{"dir", j::Value(empty_dir)}, {"play", j::Value(true)}}));
        JAGE_CHECK(r.ok && jage::ecs::hash_text(jage::ecs::world_hash(*s.world())) == held);
        JAGE_CHECK(s.run("play.stop").ok);
    }
    // the clock play mode starts with
    r = s.run("sim.configure", obj({{"hz", j::Value(100.0)}, {"epoch", j::Value("2026-10-19T00:00:00Z")}}));
    JAGE_CHECK(r.ok && r.value.find("base_hz")->as_int() == 100 && r.value.find("utc")->as_string() == "2026-10-19T00:00:00Z" && s.sim_base_hz == 100);
    JAGE_CHECK(!s.run("sim.configure", obj({{"hz", j::Value(0.5)}})).ok && !s.run("sim.step").ok);
    JAGE_CHECK(s.run("sim.configure", obj({{"hz", j::Value(30.0)}, {"epoch", j::Value("1970-01-01T00:00:00Z")}})).ok);
    // scripts from templates
    r = s.run("script.new", obj({{"kind", j::Value("cpp")}, {"name", j::Value("Mover")}}));
    JAGE_CHECK(r.ok && p::exists(p::join(root, "source/Mover.cpp")) && read(p::join(root, "source/Mover.cpp")).find("JAGE_GAMEPLAY_COMPONENT(Mover") != std::string::npos);
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Spin")}})).ok && p::exists(p::join(root, "source/Spin.cs")));
    JAGE_CHECK(!s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Spin")}})).ok);
    // preferences persist per project: open scenes, active, selection by stable id, camera
    JAGE_CHECK(s.run("selection.set", obj({{"ids", [&] { j::Array a; a.emplace_back(hero); return j::Value(std::move(a)); }()}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(7.0)}})).ok && s.camera.x == 7);
    std::string error;
    JAGE_CHECK(s.save_preferences(error));
    ed::Session t;
    t.autosave_enabled = false;
    JAGE_CHECK(t.open_project(root, error) && t.documents().size() == 2 && t.active() != nullptr && t.active()->name == "main" && t.selection().size() == 1 && t.active()->doc->find(t.selection()[0])->name == "Hero" && t.camera.x == 7);
    // autosave after the quiet period
    s.autosave_enabled = true;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Late")}})).ok && s.active()->dirty);
    s.tick(0.5f);
    JAGE_CHECK(s.active()->dirty);
    s.tick(0.6f);
    JAGE_CHECK(s.active()->dirty && p::exists(p::join(root, "cache/recovery/documents")));  // a copy beside the scene, never the scene
    (void)p::remove_directory(root);
}

// Each play of an editor process sends the game code it loads: a build between two plays changes the handshake's code part.
namespace {
// A project one level down in its temp folder, so what a test puts beside it goes with the folder.
jage::test::TempDir nested_project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    std::string error;
    if (!jage::scene::Project::create(p::join(root_dir.path(), "game"), "demo", error)) std::printf("    %s\n", error.c_str());
    return root_dir;
}
// A folder beside the project, the place a path that climbs out of it reaches.
std::string beside(const std::string& root, const char* suffix) { return p::join(p::parent_path(root), std::string(p::file_name(root)) + suffix); }
bool console_has(const ed::Session& s, std::string_view text) {
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.find(text) != std::string::npos) return true;
    return false;
}
}  // namespace

// scene.new with a name that climbs out of the project is refused and writes nothing beside it.
// Bug: a group of steps made while the limit took the oldest fell apart, because the mark counted the steps left and not the place.
JAGE_TEST(session, a_group_of_steps_stays_one_when_the_undo_limit_takes_the_oldest_meanwhile) {
    const jage::test::TempDir root_dir = temp_project("undo-limit-group");
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root_dir.path())}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok && s.selection().size() == 1);
    const jage::scene::LocalId hero = s.primary();
    const jage::scene::UndoStack& undo = *s.active()->undo;
    for (int i = 0; i < 120; ++i) JAGE_CHECK(s.apply(jage::scene::cmd_rename(hero, "n" + std::to_string(i))).ok);
    s.undo_megabytes = 0;  // every step past the newest 100 goes after the next command
    const std::size_t mark = s.undo_mark();
    for (const char* name : {"a", "b", "c"}) JAGE_CHECK(s.apply(jage::scene::cmd_rename(hero, name)).ok);
    JAGE_CHECK(s.run("edit.undo_limit").ok && undo.undo_count() == 100 && undo.dropped() >= 23 && s.undo_mark() == mark + 3);
    s.join_undo(mark);
    JAGE_CHECK(s.undo_mark() == mark + 1 && undo.undo_count() == 98);
    JAGE_CHECK(s.undo().ok && s.active()->doc->find(hero)->name == "n119");
    // a group whose first steps went meanwhile: what is left of it is one step
    const std::size_t early = s.undo_mark();
    for (int i = 0; i < 110; ++i) JAGE_CHECK(s.apply(jage::scene::cmd_rename(hero, "g" + std::to_string(i))).ok);
    JAGE_CHECK(s.run("edit.undo_limit").ok && undo.undo_count() == 100);
    s.join_undo(early);
    JAGE_CHECK(undo.undo_count() == 1 && s.undo().ok && s.active()->doc->find(hero)->name == "g9");
}

JAGE_TEST(session, scene_new_with_a_name_that_climbs_out_is_refused_and_writes_nothing_outside) {
    const jage::test::TempDir root_dir = nested_project("climb-new");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-outside");
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok);
    const ed::CommandResult r = s.run("scene.new", obj({{"name", j::Value("../../" + std::string(p::file_name(outside)) + "/evil")}}));
    JAGE_CHECK(!r.ok && r.error.find("climbs out") != std::string::npos);
    JAGE_CHECK(!p::exists(outside) && s.project()->documents().size() == 1);
    (void)p::remove_directory(outside);
}

// jage scene create with a name that climbs out of the project is refused and writes nothing beside it.
JAGE_TEST(session, jage_scene_create_with_a_name_that_climbs_out_is_refused_and_writes_nothing_outside) {
    const jage::test::TempDir root_dir = nested_project("climb-create");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-outside");
    p::ProcessResult res;
    const std::string name = "../../" + std::string(p::file_name(outside)) + "/evil";
    const std::string_view create[] = {"scene", "create", root, name};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, create, res, 1) && res.stdout_text.find("climbs out") != std::string::npos);
    JAGE_CHECK(!p::exists(outside));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error) && project.documents().size() == 1);
}

// Bug: jage scene apply and replay printed applied or replayed without naming object files the save left behind.
JAGE_TEST(session, jage_scene_apply_and_replay_name_the_files_a_save_left) {
    const jage::test::TempDir root_dir = nested_project("scene-cli-kept");
    const std::string root = p::join(root_dir.path(), "game");
    jage::scene::Project proj;
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    std::string error;
    JAGE_CHECK(proj.open(root, error) && proj.load_document("main", doc, issues, error));
    const jage::scene::LocalId whole = doc.create("Whole", {}).id;
    JAGE_CHECK(proj.save_document("main", doc, issues, error));
    const std::string broken = p::join(root, "scenes/main/objects/0000000000000099.json");
    JAGE_CHECK(p::write_text(broken, "{ \"id\": "));

    const std::string cmd_file = p::join(root_dir.path(), "cmd.json");
    JAGE_CHECK(p::write_text(cmd_file, j::write(jage::scene::cmd_rename(whole, "Applied").to_json()) + "\n"));
    p::ProcessResult apply_res;
    const std::string_view apply_args[] = {"scene", "apply", root, "main", cmd_file};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, apply_args, apply_res, 0));
    JAGE_CHECK(apply_res.stdout_text.find("objects/0000000000000099.json: ") != std::string::npos && apply_res.stdout_text.find("applied rename") != std::string::npos && p::exists(broken));

    const std::string journal_file = p::join(root_dir.path(), "journal.txt");
    JAGE_CHECK(p::write_text(journal_file, j::write(jage::scene::cmd_rename(whole, "Replayed").to_json()) + "\n"));
    p::ProcessResult replay_res;
    const std::string_view replay_args[] = {"scene", "replay", root, "main", journal_file};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, replay_args, replay_res, 0));
    JAGE_CHECK(replay_res.stdout_text.find("objects/0000000000000099.json: ") != std::string::npos && replay_res.stdout_text.find("replayed 1 commands") != std::string::npos && p::exists(broken));

    JAGE_CHECK(p::remove_file(broken));
    p::ProcessResult clean_res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, apply_args, clean_res, 0));
    JAGE_CHECK(clean_res.stdout_text.find("0000000000000099.json") == std::string::npos && clean_res.stdout_text.find("applied rename") != std::string::npos);
}

// Bug: a command that set one value of the camera wrote the defaults of newer fields into every other object of the scene
JAGE_TEST(session, commands_on_one_object_write_its_value_and_leave_every_other_object_as_it_is) {
    const jage::test::TempDir root_dir = nested_project("scene-cli-text");
    const std::string root = p::join(root_dir.path(), "game"), folder = p::join(root, "scenes/main");
    const auto version = [](const char* type) { const jage::schema::Type* t = jage::schema::find_type(type); return std::to_string(t != nullptr ? t->version : 0); };
    const auto spelled = [](const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return j::write(v) + "\n"; };
    // the fields a camera, a light and a place had from the start
    std::map<std::string, std::string> want;
    want["scene.json"] = spelled("{\"format\":\"jage-scene\",\"version\":" + std::to_string(jage::scene::kSceneFormatVersion) + R"(,"name":"main","kind":"scene","singletons":{"NavSettings":{"profiles":[{"name":"walker","height":2.25},{"name":"cart"}],"max_nodes":512}},"objects":["aaaaab","aaaaad"],"next_id":4})");
    want["objects/aaaaab.json"] = spelled(R"({"id":"aaaaab","stable":"a0d10000000000c1","name":"View","components":{"Camera":{"$v":)" + version("Camera") + R"(,"fov":50.0},"Transform":{"position":[0.0,1.0,5.0]}},"children":[
        {"id":"aaaaac","stable":"a0d10000000000c2","name":"Torch","components":{"Light":{"$v":)" + version("Light") + R"(,"kind":"Spot","intensity":500.0},"Transform":{"position":[0.0,0.0,0.0]}},"children":[]}]})");
    want["objects/aaaaad.json"] = spelled(R"({"id":"aaaaad","stable":"a0d10000000000c3","name":"Lamp","components":{"Light":{"$v":)" + version("Light") + R"(,"intensity":900.0},"Transform":{"position":[2.0,3.0,0.0]}},"children":[]})");
    std::vector<p::FileInfo> made;
    JAGE_CHECK(p::list_directory(p::join(folder, "objects"), made));
    for (const p::FileInfo& f : made) JAGE_CHECK(p::remove_file(p::join(folder, "objects/" + f.name)));
    for (const auto& [name, text] : want) JAGE_CHECK(p::write_text(p::join(folder, name), text));
    // only the object `name` differs, and there one value alone
    const auto wrote = [&](const std::string& name, std::string_view was, std::string_view now) {
        std::string& text = want[name];
        const std::size_t at = text.find(was);
        JAGE_CHECK(at != std::string::npos && text.find(was, at + 1) == std::string::npos);
        if (at != std::string::npos) text.replace(at, was.size(), now);
        bool same = true;
        for (const auto& [file, wanted] : want) {
            const std::string is = read(p::join(folder, file));
            if (is != wanted) std::printf("    %s is\n%s", file.c_str(), is.c_str());
            same = same && is == wanted;
        }
        std::vector<p::FileInfo> objects;
        return p::list_directory(p::join(folder, "objects"), objects) && objects.size() + 1 == want.size() && same;
    };
    const auto id = [](const char* text) { return jage::scene::LocalId::parse(text); };
    const std::string command = p::join(root_dir.path(), "command.json");
    p::ProcessResult res;
    JAGE_CHECK(p::write_text(command, j::write(jage::scene::cmd_set_property(id("aaaaab"), "Camera", "fov", j::Value(40.0)).to_json()) + "\n"));
    const std::string_view apply[] = {"scene", "apply", root, "main", command};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, apply, res, 0) && wrote("objects/aaaaab.json", "\"fov\": 50.0", "\"fov\": 40.0"));
    JAGE_CHECK(p::write_text(command, j::write(jage::scene::cmd_set_property(id("aaaaad"), "Light", "intensity", j::Value(700.0)).to_json()) + "\n"));
    const std::string_view replay[] = {"scene", "replay", root, "main", command};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, replay, res, 0) && wrote("objects/aaaaad.json", "\"intensity\": 900.0", "\"intensity\": 700.0"));
    const std::string_view edit[] = {"edit", "property.set", "--project", root, "--scene", "main", "id=aaaaac", "type=Light", "field=intensity", "value=600.0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, edit, res, 0) && wrote("objects/aaaaab.json", "\"intensity\": 500.0", "\"intensity\": 600.0"));
    const std::string_view profile[] = {"edit", "nav.profile.set", "--project", root, "--scene", "main", "profile=0", "height=1.75"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, profile, res, 0) && wrote("scene.json", "\"height\": 2.25", "\"height\": 1.75"));
}

// scene.new and jage scene create through a link out fail without leaving the entry in the project.
JAGE_TEST(session, scene_new_through_a_link_out_fails_without_registering_the_entry) {
    const jage::test::TempDir root_dir = nested_project("link-new");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-levels");
    JAGE_CHECK(p::create_directories(outside));
    JAGE_CHECK(p::create_directory_link(outside, p::join(root, "scenes/levels")));
    std::string before_json;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), before_json));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok);
    const ed::CommandResult r = s.run("scene.new", obj({{"name", j::Value("levels/one")}}));
    JAGE_CHECK(!r.ok && r.error.find("outside") != std::string::npos);
    JAGE_CHECK(s.project()->document("levels/one") == nullptr && s.project()->documents().size() == 1);
    std::string err;
    JAGE_CHECK(s.save_project(err));
    std::string after_json;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), after_json) && after_json == before_json);
    jage::scene::Project reopened;
    JAGE_CHECK(reopened.open(root, err) && reopened.document("levels/one") == nullptr && reopened.documents().size() == 1);

    p::ProcessResult res;
    const std::string_view create[] = {"scene", "create", root, "levels/one"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, create, res, 1) && res.stdout_text.find("outside") != std::string::npos);
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), after_json) && after_json == before_json);
    jage::scene::Project reopened_cli;
    JAGE_CHECK(reopened_cli.open(root, err) && reopened_cli.document("levels/one") == nullptr && reopened_cli.documents().size() == 1);
    std::vector<p::FileInfo> listed;
    JAGE_CHECK(p::list_directory(outside, listed) && listed.empty());
    (void)p::remove_directory(outside);
}

// jage streaming validate on a project whose cache/streaming links out: refused, and no state file appears in the working folder.
JAGE_TEST(session, jage_streaming_validate_through_a_streaming_cache_link_out_is_refused_and_writes_no_state) {
    const jage::test::TempDir root_dir("climb-streaming", false);
    const std::string root = p::join(root_dir.path(), "game"), away = p::join(root_dir.path(), "away"), work = p::join(root_dir.path(), "work");
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{1, 1, 1, 1, 4};
    spec.colliders = spec.entities;
    jage::scene::WorldReport report;
    std::string error;
    JAGE_CHECK(jage::scene::generate_synthetic_world(root, spec, report, error));
    JAGE_CHECK(p::create_directories(away) && p::create_directories(work) && p::create_directories(p::join(root, "cache")) && p::create_directory_link(away, p::join(root, "cache/streaming")));
    p::ProcessResult res;
    const std::string_view validate[] = {"streaming", "validate", root, "world"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, validate, res, 1, work) && res.stdout_text.find("outside its root") != std::string::npos);
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(work, left) && left.empty());
}

// scene.save of a scene whose objects folder is a link out of the project is refused, and the folder it points at stays as it was.
JAGE_TEST(session, scene_save_through_an_objects_link_out_is_refused_and_the_outside_folder_is_untouched) {
    const jage::test::TempDir root_dir = nested_project("climb-objects");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-objects");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(p::join(outside, "keep.json"), "{}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok);
    (void)p::remove_directory(p::join(root, "scenes/main/objects"));
    JAGE_CHECK(p::create_directory_link(outside, p::join(root, "scenes/main/objects")));
    const ed::CommandResult r = s.run("scene.save");
    JAGE_CHECK(!r.ok && r.error.find("outside") != std::string::npos);
    std::vector<p::FileInfo> listed;
    JAGE_CHECK(p::list_directory(outside, listed) && listed.size() == 1 && listed[0].name == "keep.json");
    (void)p::remove_directory(outside);
}

// hlod.bake with a scene name that climbs out of the project: refused before its report name is removed or written beside it.
JAGE_TEST(session, a_bake_report_named_by_a_climbing_scene_is_refused_and_the_file_beside_it_stays) {
    const jage::test::TempDir root_dir = nested_project("climb-report");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-report");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(p::join(outside, "s.bake.json"), "keep\n"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok);
    // cache/hlod/../../../ is the project's parent
    const ed::CommandResult r = s.run("hlod.bake", obj({{"scene", j::Value("../../../" + std::string(p::file_name(outside)) + "/s")}}));
    JAGE_CHECK(!r.ok);
    JAGE_CHECK(read(p::join(outside, "s.bake.json")) == "keep\n");
    (void)p::remove_directory(outside);
}

// A climbing prefab path: play keeps the placeholder and names the refusal, the inspector shows it.
JAGE_TEST(session, a_prefab_path_that_climbs_out_is_refused_in_play_and_in_the_inspector) {
    const jage::test::TempDir root_dir = nested_project("climb-prefab");
    const std::string root = p::join(root_dir.path(), "game");
    const std::string outside = beside(root, "-prefab");
    jage::scene::Document crate;
    crate.set_name("crate");
    crate.set_prefab(true);
    jage::scene::Entity& top = crate.create("Crate", {});
    top.components["Position"] = obj({{"x", j::Value(1.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    const jage::scene::LocalId top_id = top.id;
    crate.create("Lid", top_id);
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(crate.save(p::join(outside, "crate"), issues));
    jage::scene::Document main;
    JAGE_CHECK(main.load(p::join(root, "scenes/main"), issues));
    jage::scene::Entity& inst = main.create("Box", {});
    inst.components["Position"] = obj({{"x", j::Value(5.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    inst.prefab = std::make_unique<jage::scene::PrefabInstance>();
    inst.prefab->path = "../" + std::string(p::file_name(outside)) + "/crate";
    const jage::scene::LocalId inst_id = inst.id;
    JAGE_CHECK(main.save(p::join(root, "scenes/main"), issues));
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    s.select({inst_id}, inst_id);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    const jage::ui::Element* hint = doc.root().find("inspector-prefab-issue");
    JAGE_CHECK(hint != nullptr && hint->text().find("climbs out") != std::string::npos);
    std::string error;
    JAGE_CHECK(s.play(error));
    JAGE_CHECK(s.play_document() != nullptr && s.play_document()->find_name("Lid") == nullptr && console_has(s, "climbs out"));
    s.stop();
    (void)p::remove_directory(outside);
}

JAGE_TEST(session, a_second_play_after_a_build_sends_the_new_game_code) {
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir root_dir = temp_project("play-code");
    const std::string& root = root_dir.path();
    const std::string game = p::join(root, "source/Game.cs");
    const auto source = [](int value) {
        return "[assembly: Jage.Game(typeof(PlayCode.Game))]\nnamespace PlayCode { public sealed class Game : Jage.IGame { public const int Value = " + std::to_string(value) +
               "; public void Setup(Jage.GameSetup game) { } } }\n";
    };
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(game, source(1)));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    std::uint64_t sent[2] = {0, 0}, built[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        if (i == 1) JAGE_CHECK(p::write_text(game, source(2)));
        // what script.build runs: the open project's C# with the engine's SDK
        jage::scripting::CodeBuild build;
        build.project = root;
        jage::scripting::CodeResult r;
        const bool compiled = jage::scripting::build_project_code(build, r, error);
        if (!compiled) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(compiled && r.sources.size() == 64);
        if (!compiled) break;
        built[i] = jage::scripting::code_of_sources(r.sources);
        // an identity left in the process before the play: the play clears it
        jage::core::set_game_identity({"stale-build", "stale-content", "stale-code"});
        JAGE_CHECK(s.play(error));
        // what script.load runs in play mode
        const bool loaded = s.scripts() != nullptr && s.scripts()->load_assembly(r.assembly, error);
        if (!loaded) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(loaded);
        sent[i] = jage::replication::protocol_version(0).code;
        // the editor runs no built game: Application.BuildId, ContentId and CodeId read empty (manual 28, "The game's identity")
        const jage::core::GameIdentity played = jage::core::game_identity();
        JAGE_CHECK(played.build.empty() && played.content.empty() && played.code.empty());
        jage::core::set_game_identity({"stale-build", "stale-content", "stale-code"});
        s.stop();
        // a stopped play leaves no game code behind
        JAGE_CHECK(jage::scripting::running_code().kind == jage::scripting::CodeKind::None && jage::replication::protocol_version(0).code == 0);
        JAGE_CHECK(jage::core::game_identity().build.empty() && jage::core::game_identity().code.empty());
    }
    std::printf("    built %016llx then %016llx, sent %016llx then %016llx\n", static_cast<unsigned long long>(built[0]), static_cast<unsigned long long>(built[1]),
                static_cast<unsigned long long>(sent[0]), static_cast<unsigned long long>(sent[1]));
    JAGE_CHECK(built[0] != 0 && built[1] != 0 && built[0] != built[1] && sent[0] == built[0] && sent[1] == built[1]);
    (void)p::remove_directory(root);
}

JAGE_TEST(session, new_script_registers_once_at_setup_and_reload_without_editing_the_game) {
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const auto root = temp_project("script-registration");
    const auto file = p::join(root.path(), "source/Game.cs");
    const std::string source = R"(using Jage;
[assembly: Game(typeof(Registration.Game))]
namespace Registration {
    public sealed class Game : IGame {
        public void Setup(GameSetup g) => g.Add(new ManualSystem());
    }
}
)";
    JAGE_CHECK(p::create_directories(p::join(root.path(), "source")) && p::write_text(file, source));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    for (const auto* name : {"Zephyr", "Manual", "Amber"})
        JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value(name)}})).ok);
    JAGE_CHECK(read(file) == source);
    jage::scripting::CodeBuild build;
    build.project = root.path();
    jage::scripting::CodeResult code;
    const bool built = jage::scripting::build_project_code(build, code, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    if (!built) return;
    JAGE_CHECK(s.play(error));
    auto* h = s.scripts();
    const bool loaded = h != nullptr && h->load_assembly(code.assembly, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto check = [&] {
        std::vector<std::pair<std::uint32_t, std::string>> order;
        for (const auto& system : jage::scripting::system_reports(h->sim()))
            if (system.name == "Amber" || system.name == "Manual" || system.name == "Zephyr") order.emplace_back(system.id, std::string(system.name));
        std::sort(order.begin(), order.end());
        for (const auto& entry : order) std::printf("    system %s\n", entry.second.c_str());
        JAGE_CHECK(order.size() == 3 && order[0].second == "Manual" && order[1].second == "Amber" && order[2].second == "Zephyr");
    };
    check();
    JAGE_CHECK(!h->units().empty() && h->reload(h->units().back().id, error));
    check();
    s.stop();
    (void)p::remove_directory(root.path());
}

// A reload inside a play moves the game code to the reloaded assembly's: the next connection of the process sends the new value.
JAGE_TEST(session, a_reload_in_play_sends_the_reloaded_game_code) {
    jage::scripting::Toolchain tc;
    std::string error;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir root_dir = temp_project("reload-code");
    const std::string& root = root_dir.path();
    const std::string game = p::join(root, "source/Game.cs");
    const auto source = [](int value) {
        return "[assembly: Jage.Game(typeof(ReloadCode.Game))]\nnamespace ReloadCode { public sealed class Game : Jage.IGame { public const int Value = " + std::to_string(value) +
               "; public void Setup(Jage.GameSetup game) { } } }\n";
    };
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(game, source(1)));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    jage::scripting::CodeBuild build;
    build.project = root;
    jage::scripting::CodeResult first, second;
    JAGE_CHECK(jage::scripting::build_project_code(build, first, error) && first.sources.size() == 64);
    JAGE_CHECK(s.play(error) && s.scripts() != nullptr);
    JAGE_CHECK(!s.run("script.reload").ok && !s.run("script.unload").ok);
    JAGE_CHECK(s.scripts() != nullptr && s.scripts()->load_assembly(first.assembly, error));
    const std::uint64_t before = jage::replication::protocol_version(0).code;
    JAGE_CHECK(p::write_text(game, source(2)) && jage::scripting::build_project_code(build, second, error) && second.sources.size() == 64 && second.assembly == first.assembly);
    auto panel = ed::make_panel("script");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    auto* reload = doc.root().find("script-reload");
    JAGE_CHECK(reload != nullptr && reload->enabled() && reload->on_click);
    if (reload != nullptr && reload->on_click) reload->on_click(*reload);
    const bool reloaded = s.playing() && s.scripts() != nullptr && !s.scripts()->units().empty() && s.scripts()->units().back().loads == 2;
    if (reloaded) {
        const auto id = s.scripts()->units().back().id;
        const auto one = s.run("script.reload", obj({{"unit", j::Value(static_cast<std::int64_t>(id))}}));
        JAGE_CHECK(one.ok && one.value.find("loads") != nullptr && one.value.find("loads")->as_int() == 3);
        const auto all = s.run("script.reload");
        JAGE_CHECK(all.ok && all.value.find("units") != nullptr && all.value.find("units")->as_array().size() == 1);
    }
    const std::uint64_t after = jage::replication::protocol_version(0).code;
    s.stop();
    std::printf("    before the reload %016llx, after %016llx\n", static_cast<unsigned long long>(before), static_cast<unsigned long long>(after));
    JAGE_CHECK(reloaded && before == jage::scripting::code_of_sources(first.sources) && after == jage::scripting::code_of_sources(second.sources) && after != before);
    (void)p::remove_directory(root);
}

// The headless editor whose device Windows removes (D3D12, injected at its first submit): it ends through the fatal stop with the reason, never a crash.
JAGE_TEST(session, a_lost_graphics_device_ends_the_headless_editor_with_its_reason) {
#if defined(_WIN32)
    const jage::test::TempDir root_dir = temp_project("device-lost");
    const std::string& root = root_dir.path();
    (void)p::set_env("JAGE_D3D12_REMOVE_AT_SUBMIT", "1");
    p::ProcessResult res;
    const std::string_view args[] = {"editor", root, "--headless", "--frames", "3"};
    const bool ran = jage::test::run_process(JAGE_CLI_BINARY, args, res, 3);
    (void)p::unset_env("JAGE_D3D12_REMOVE_AT_SUBMIT");
    const std::string out = res.stdout_text + res.stderr_text;
    JAGE_CHECK(ran && res.exit_code == 3);
    JAGE_CHECK(out.find("stopped: the graphics device was lost") != std::string::npos && out.find("DXGI_ERROR_DEVICE_REMOVED") != std::string::npos);
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

std::string console_of(const ed::Session& s) {
    std::string out;
    for (const ed::ConsoleEntry& c : s.console()) out += c.subsystem + ": " + c.message + "\n";
    return out;
}

JAGE_TEST(session, a_lost_device_is_made_anew_and_a_second_loss_leaves_a_recovery_copy) {
    if (!jage::test::require_native_backend("the editor over a lost graphics device")) return;
    const jage::test::TempDir root_dir = temp_project("device-lost-frame");
    const std::string& root = root_dir.path();
    jage::scene::LocalId unsaved;
    {
        ed::Session s;
        s.autosave_enabled = true;
        ed::EditorApp app(s, true);
        std::string error;
        const bool started = app.init(error) && app.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok;
        JAGE_CHECK(started);
        if (!started) { std::printf("    %s\n", error.c_str()); return; }
        JAGE_CHECK(app.frame(0.016f) && app.device_lost().empty());
        const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Unsaved At The Loss")}}));
        JAGE_CHECK(made.ok && s.selection().size() == 1);
        if (s.selection().empty()) return;
        unsaved = s.selection().front();
        const std::vector<jage::scene::LocalId> selected(s.selection().begin(), s.selection().end());
        const std::size_t entities = s.active()->doc->entity_count();
        std::vector<std::uint8_t> before, after;
        JAGE_CHECK(app.screenshot(before, error) && !before.empty());
        // a client's picture is on the GPU and a click arrives before the frame that finds the loss: both pick a corner that shows nothing
        const auto corner = obj({{"x", j::Value(1.0)}, {"y", j::Value(1.0)}, {"mode", j::Value("replace")}});
        const auto kept = [&] { return std::equal(selected.begin(), selected.end(), s.selection().begin(), s.selection().end()); };
        ed::CommandResult client, click, answer;
        s.frame_loop = true;
        {
            const ed::Session::Unattended unattended(s);
            client = s.run("viewport.pick", corner);
        }
        JAGE_CHECK(client.ok && client.later != nullptr && app.frame(0.016f));
        s.frame_loop = false;
        if (!lose_device(app)) return;
        JAGE_CHECK(!app.device_lost().empty());
        click = s.run("viewport.pick", corner);
        std::printf("    a click on the lost device: %s\n", click.ok ? "ok" : click.error.c_str());
        JAGE_CHECK(!click.ok && kept());
        const bool went_on = app.frame(0.016f);
        std::printf("%s", console_of(s).c_str());
        JAGE_CHECK(went_on && app.device() != nullptr && app.device_lost().empty());
        if (!went_on) return;
        JAGE_CHECK(console_of(s).find("the editor made a new one and goes on") != std::string::npos);
        for (int k = 0; client.later != nullptr && k < 60 && !client.later(s, answer); ++k) JAGE_CHECK(app.frame(0.016f));
        std::printf("    a client's pick over the loss: %s\n", answer.ok ? "ok" : answer.error.c_str());
        JAGE_CHECK(!answer.ok && answer.error.find("lost") != std::string::npos && kept());
        JAGE_CHECK(s.active()->dirty && s.active()->doc->entity_count() == entities && std::equal(selected.begin(), selected.end(), s.selection().begin(), s.selection().end()));
        JAGE_CHECK(app.frame(0.016f) && app.screenshot(after, error) && after.size() == before.size() && app.device()->gpu_errors() == 0);
        JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->entity_count() == entities - 1 && s.run("edit.redo").ok && s.active()->doc->entity_count() == entities);
        JAGE_CHECK(lose_device(app) && !app.frame(0.016f) && !app.device_lost().empty());
        std::printf("    note: %s\n", s.recovery_note().c_str());
        JAGE_CHECK(!s.recovery_folder().empty() && s.recovery_note().find(s.recovery_folder()) != std::string::npos);
        JAGE_CHECK(console_of(s).find("editor: the session ended with unsaved edits: a recovery copy was written") != std::string::npos);
    }
    ed::Session next;
    std::string open_error;
    // no Play and no save wrote the edit: only the copy has it
    JAGE_CHECK(next.open_project(root, open_error) && next.recoverable().size() == 1 && next.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const auto holds_edit = [&] { return next.active() != nullptr && next.active()->doc->find(unsaved) != nullptr; };
    JAGE_CHECK(!holds_edit() && next.recover(true, "", false, open_error) && holds_edit() && next.active()->dirty);
}

JAGE_TEST(session, a_device_lost_in_play_stops_play_and_the_next_play_runs) {
    const jage::test::TempDir root_dir = temp_project("device-lost-play");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool started = app.init(error) && app.open_project(root_dir.path(), error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok;
    JAGE_CHECK(started);
    if (!started) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Edited Before Play")}})).ok);
    const std::size_t entities = s.active()->doc->entity_count();
    const auto play = [&] { return s.run("play.start", obj({{"compile", j::Value(false)}})).ok && s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f) && app.frame(0.016f) && s.playing(); };
    JAGE_CHECK(play());
    if (!lose_device(app)) return;
    const bool went_on = app.frame(0.016f);
    std::printf("%s", console_of(s).c_str());
    JAGE_CHECK(went_on && !s.playing() && s.active()->dirty && s.active()->doc->entity_count() == entities);
    if (!went_on) return;
    JAGE_CHECK(console_of(s).find("play: play mode stopped: the graphics device was lost") != std::string::npos);
    JAGE_CHECK(play() && ed::game_view(s).host() != nullptr && app.device()->gpu_errors() == 0);
    s.stop();
}

JAGE_TEST(session, play_modes_pause_holds_the_games_sound_and_a_step_plays_one_step) {
    // the audio clock ran on through play mode's pause, and a single step advanced it by the wall frame
    jage::audio::Engine& audio = jage::audio::engine();
    std::string error;
    if (!audio.running()) {
        jage::audio::EngineDesc d;
        d.device = "offline";
        JAGE_CHECK(audio.start(d, error));
    }
    const jage::test::TempDir root_dir = temp_project("pause-audio");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("play.start").ok && s.playing());
    s.tick(0.1f);
    JAGE_CHECK(s.run("play.pause", obj({{"paused", j::Value(true)}})).ok && s.paused());
    const double before = audio.time();
    for (int i = 0; i < 5; ++i) s.tick(0.1f);
    const double held = audio.time() - before;
    s.step();
    s.tick(0.1f);
    const double stepped = audio.time() - before - held;
    s.tick(0.1f);
    std::printf("paused play mode: audio clock moved %.4f s over 0.5 s, a single step %.4f s, game sound %s\n", held, stepped, audio.paused() ? "paused" : "playing");
    JAGE_CHECK(held == 0.0 && std::fabs(stepped - 1.0 / 30.0) < 1e-9 && audio.paused() && audio.time() - before - held - stepped == 0.0);
    // the game's own pause outlives play mode's: resuming and stepping give back the state they found
    JAGE_CHECK(s.run("play.pause", obj({{"paused", j::Value(false)}})).ok);
    s.tick(0.1f);
    JAGE_CHECK(!audio.paused());
    audio.set_paused(true);
    JAGE_CHECK(s.run("play.pause", obj({{"paused", j::Value(true)}})).ok);
    s.tick(0.1f);
    s.step();
    s.tick(0.1f);
    JAGE_CHECK(s.run("play.pause", obj({{"paused", j::Value(false)}})).ok);
    s.tick(0.1f);
    std::printf("the game's pause after play mode's pause, a step and resume: %s\n", audio.paused() ? "kept" : "released");
    JAGE_CHECK(audio.paused());
    JAGE_CHECK(s.run("play.stop").ok);
    audio.set_paused(false);
    (void)p::remove_directory(root);
}

JAGE_TEST(session, play_mode_applies_queued_registrations_on_the_main_thread_after_background_jobs) {
    struct EditorPlayQueuedProbe { float speed = 3.0f; };
    struct EditorPlayDirectProbe { std::int32_t tier = 1; };
    jage::jobs::start();
    std::thread bg([] {
        const jage::schema::FrameScope scope;
        JAGE_CHECK(jage::schema::in_frame());
    });
    bg.join();
    const jage::test::TempDir root_dir = temp_project("play-schema-owner");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("play.start").ok && s.playing());
    struct ErrorCapture { std::atomic<int> errors{0}; } cap;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "schema")
            static_cast<ErrorCapture*>(u)->errors.fetch_add(1, std::memory_order_relaxed);
    }, &cap);
    jage::schema::register_declared<EditorPlayQueuedProbe>("EditorPlayQueuedProbe", 1, true, [](jage::schema::Builder<EditorPlayQueuedProbe>& b) {
        b.internal();
        JAGE_FIELD(speed).range(0, 10);
    });
    const jage::schema::Type* queued = jage::schema::find_type("EditorPlayQueuedProbe");
    JAGE_CHECK(queued != nullptr && jage::schema::pending_registration_count() == 0);
    {
        // a changed definition inside a frame waits for the main thread's safe point
        const jage::schema::FrameScope in_play;
        jage::schema::register_declared<EditorPlayQueuedProbe>("EditorPlayQueuedProbe", 1, true, [](jage::schema::Builder<EditorPlayQueuedProbe>& b) {
            b.internal();
            JAGE_FIELD(speed).range(0, 20);
        });
        JAGE_CHECK(queued != nullptr && queued->fields[0].max == 10.0 && jage::schema::pending_registration_count() == 1);
    }
    s.tick(0.05f);
    JAGE_CHECK(queued != nullptr && queued->fields[0].max == 20.0 && jage::schema::pending_registration_count() == 0);
    jage::schema::register_declared<EditorPlayDirectProbe>("EditorPlayDirectProbe", 1, true, [](jage::schema::Builder<EditorPlayDirectProbe>& b) {
        b.internal();
        JAGE_FIELD(tier);
    });
    JAGE_CHECK(jage::schema::find_type("EditorPlayDirectProbe") != nullptr && jage::schema::pending_registration_count() == 0);
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(cap.errors.load(std::memory_order_relaxed) == 0);
    JAGE_CHECK(s.run("play.stop").ok);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(replay, a_recorded_session_replays_to_the_same_files_from_the_editor_and_the_cli) {
    const jage::test::TempDir root_dir = temp_project("replay");
    const std::string& root = root_dir.path();
    const std::string log = p::join(root, "cache/session.log");
    std::string error;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        s.set_command_log(log);
        JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        const ed::CommandResult a = s.run("entity.create", obj({{"name", j::Value("A")}}));
        const std::string aid = a.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(aid)}, {"type", j::Value("Transform")}, {"value", obj({{"position", [] { j::Array v; v.emplace_back(3.0); v.emplace_back(0.0); v.emplace_back(0.0); return j::Value(std::move(v)); }()}})}})).ok);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("B")}, {"parent", j::Value(aid)}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(aid)}, {"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", [] { j::Array v; v.emplace_back(2.0); v.emplace_back(2.0); v.emplace_back(2.0); return j::Value(std::move(v)); }()}})).ok);
        const ed::CommandResult dup = s.run("entity.duplicate", obj({{"id", j::Value(aid)}}));
        JAGE_CHECK(dup.ok && s.active()->doc->entity_count() == 4);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Gone")}})).ok && s.run("edit.undo").ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.set_command_log("");
    }
    const std::string saved_scene = read(p::join(root, "scenes/main/scene.json"));
    std::vector<p::FileInfo> objects;
    JAGE_CHECK(p::list_directory(p::join(root, "scenes/main/objects"), objects) && objects.size() == 2);
    const std::string saved_object = read(p::join(root, "scenes/main/objects/" + objects[0].name));
    // the log holds the resolved commands (ids assigned)
    const std::string log_text = read(log);
    JAGE_CHECK(log_text.find("\"entity.create\"") != std::string::npos && log_text.find("edit.undo") != std::string::npos);
    // a fresh project replays the log through the editor session
    const jage::test::TempDir root2_dir = temp_project("replay2");
    const std::string& root2 = root2_dir.path();
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root2, error));
        std::size_t applied = 0;
        JAGE_CHECK(s.replay(log, applied, error) && applied == 9);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(read(p::join(root2, "scenes/main/scene.json")) == saved_scene && read(p::join(root2, "scenes/main/objects/" + objects[0].name)) == saved_object);
    }
    // and through the CLI twin
    const jage::test::TempDir root3_dir = temp_project("replay3");
    const std::string& root3 = root3_dir.path();
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "replay", log, "--project", root3};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    JAGE_CHECK(read(p::join(root3, "scenes/main/scene.json")) == saved_scene && read(p::join(root3, "scenes/main/objects/" + objects[0].name)) == saved_object);
    // a single CLI command edits headless and persists
    const std::string_view create[] = {"edit", "entity.create", "--project", root3, "--scene", "main", "name=FromCli"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, create, res) && res.stdout_text.find("created") != std::string::npos);
    ed::Session check;
    check.autosave_enabled = false;
    JAGE_CHECK(check.open_project(root3, error) && check.open_scene("main", error) != nullptr && check.active()->doc->find_name("FromCli") != nullptr);
    (void)p::remove_directory(root);
    (void)p::remove_directory(root2);
    (void)p::remove_directory(root3);
}

constexpr std::string_view kConsoleHeader = R"({"format":"jage-console-log","version":1})";

JAGE_TEST(console, the_console_log_refuses_an_existing_file_it_did_not_write_and_leaves_it_unchanged) {
    const jage::test::TempDir root_dir = temp_project("console-foreign");
    const std::string& root = root_dir.path();
    const std::string notes = p::join(root, "notes.txt");
    JAGE_CHECK(p::write_text(notes, "keep me\n"));
    {
        ed::Session s;
        std::string error;
        JAGE_CHECK(!s.open_console_log(notes, error) && error.find(notes) != std::string::npos && error.find("left unchanged") != std::string::npos);
        s.log(jage::core::Severity::Info, "test", "a line");
        JAGE_CHECK(s.console_log_file().empty());
    }
    JAGE_CHECK(read(notes) == "keep me\n");
    const std::string_view args[] = {"editor", root, "--headless", "--frames", "1", "--log", notes};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 1));
    JAGE_CHECK(res.stderr_text.find("left unchanged") != std::string::npos && res.stderr_text.find(notes) != std::string::npos);
    JAGE_CHECK(read(notes) == "keep me\n");
}

JAGE_TEST(console, the_console_log_continues_its_own_log_and_starts_an_empty_file) {
    const jage::test::TempDir dir("console-own");
    const std::string own = p::join(dir.path(), "logs/editor.log"), empty = p::join(dir.path(), "empty.log");
    const std::string header = std::string(kConsoleHeader) + "\n";
    std::string error;
    {
        ed::Session s;
        JAGE_CHECK(s.open_console_log(own, error) && s.console_log_file() == own);
        s.log(jage::core::Severity::Info, "test", "first run");
    }
    JAGE_CHECK(read(own).starts_with(header) && read(own).find(" info test: first run\n") != std::string::npos);
    {
        ed::Session s;
        JAGE_CHECK(s.open_console_log(own, error));
        s.log(jage::core::Severity::Warning, "test", "second run");
    }
    const std::string both = read(own);
    const std::string opened = " info editor: console log opened by jage ";
    const std::size_t run1 = both.find(opened), run2 = both.find(opened, run1 + 1);
    JAGE_CHECK(run1 != std::string::npos && run2 != std::string::npos && both.find(opened, run2 + 1) == std::string::npos);  // one start line per run
    JAGE_CHECK(run1 < both.find(" first run\n") && both.find(" first run\n") < run2 && run2 < both.find(" second run\n"));
    JAGE_CHECK(both.starts_with(header) && both.find(header, 1) == std::string::npos);
    JAGE_CHECK(both.find(" info test: first run\n") < both.find(" warning test: second run\n") && both.find(" warning test: second run\n") != std::string::npos);
    // a log cut inside a line, and a header with CRLF, continue on a line of their own
    JAGE_CHECK(p::write_text(own, std::string(kConsoleHeader) + "\r\ncut"));
    {
        ed::Session s;
        JAGE_CHECK(s.open_console_log(own, error));
        s.log(jage::core::Severity::Info, "test", "after the cut");
    }
    const std::string cut = read(own);
    JAGE_CHECK(cut.find("\r\ncut\n") != std::string::npos && cut.find(" info test: after the cut\n") != std::string::npos);
    JAGE_CHECK(p::write_text(empty, ""));
    {
        ed::Session s;
        JAGE_CHECK(s.open_console_log(empty, error));
        s.log(jage::core::Severity::Info, "test", "into the empty file");
    }
    JAGE_CHECK(read(empty).starts_with(header) && read(empty).find(" info test: into the empty file\n") != std::string::npos);
    // the header alone as the whole file is continued on a line of its own
    const std::string bare = p::join(dir.path(), "bare.log");
    JAGE_CHECK(p::write_text(bare, std::string(kConsoleHeader)));
    {
        ed::Session s;
        JAGE_CHECK(s.open_console_log(bare, error));
        s.log(jage::core::Severity::Info, "test", "after the bare header");
    }
    JAGE_CHECK(read(bare).starts_with(header) && read(bare).find(" info test: after the bare header\n") != std::string::npos);
    // a first line that only begins with the header, and a part of the header, are someone else's
    const std::string longer = p::join(dir.path(), "longer.log"), part = p::join(dir.path(), "part.log");
    JAGE_CHECK(p::write_text(longer, std::string(kConsoleHeader) + "x\n"));
    JAGE_CHECK(p::write_text(part, std::string(kConsoleHeader.substr(0, 10))));
    ed::Session s;
    JAGE_CHECK(!s.open_console_log(longer, error) && read(longer) == std::string(kConsoleHeader) + "x\n");
    error.clear();
    JAGE_CHECK(!s.open_console_log(part, error) && error.find("left unchanged") != std::string::npos && read(part) == std::string(kConsoleHeader.substr(0, 10)));
}

#if !defined(_WIN32)
JAGE_TEST(console, the_console_log_refuses_a_link_and_a_fifo_at_once) {
    const jage::test::TempDir dir("console-link");
    const std::string own = p::join(dir.path(), "own.log"), link = p::join(dir.path(), "link.log");
    const std::string dangling = p::join(dir.path(), "dangling.log"), absent = p::join(dir.path(), "absent.txt");
    const std::string fifo = p::join(dir.path(), "fifo.log");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_console_log(own, error));
    s.log(jage::core::Severity::Info, "test", "kept");
    const std::string before = read(own);
    JAGE_CHECK(::symlink(own.c_str(), link.c_str()) == 0 && ::symlink(absent.c_str(), dangling.c_str()) == 0 && ::mkfifo(fifo.c_str(), 0644) == 0);
    error.clear();
    JAGE_CHECK(!s.open_console_log(link, error) && error.find(link) != std::string::npos && error.find("is a link") != std::string::npos);
    error.clear();
    JAGE_CHECK(!s.open_console_log(dangling, error) && error.find(dangling) != std::string::npos && !p::exists(absent));
    if (!s.console_log_file().empty()) return;  // A writer that followed the link can block opening the pipe.
    error.clear();
    JAGE_CHECK(!s.open_console_log(fifo, error) && error.find(fifo) != std::string::npos && s.console_log_file().empty());
    s.log(jage::core::Severity::Info, "test", "after the refusals");
    JAGE_CHECK(read(own) == before);
    const std::string probe = p::join(dir.path(), "read-only-probe");
    std::string probe_head;
    p::AppendFile probe_file;
    JAGE_CHECK(p::write_text(probe, "x") && ::chmod(probe.c_str(), 0444) == 0);
    if (probe_file.open_existing(probe, probe_head, 1)) {
        jage::core::emit(jage::core::Severity::Info, "test", "this user can write a read-only file");
    } else {
        JAGE_CHECK(::chmod(own.c_str(), 0444) == 0);
        error.clear();
        JAGE_CHECK(!s.open_console_log(own, error) && error.find(own) != std::string::npos && error.find("make it writable") != std::string::npos && read(own) == before);
        JAGE_CHECK(::chmod(own.c_str(), 0644) == 0);
    }
    probe_file.close();
}
#endif

// session.log opened its file for writing at once, so it replaced any file with an empty one.
JAGE_TEST(replay, session_log_refuses_an_existing_file_it_did_not_write_and_leaves_it_unchanged) {
    const jage::test::TempDir root_dir = temp_project("log-refuse");
    const std::string& root = root_dir.path();
    const std::string notes = p::join(root, "notes.txt"), log = p::join(root, "cache-free.log");
    JAGE_CHECK(p::write_text(notes, "keep me\n"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.set_command_log(log, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult r = s.run("session.log", obj({{"file", j::Value(notes)}}));
    JAGE_CHECK(!r.ok && r.error.find("no command log of session.log") != std::string::npos);
    JAGE_CHECK(read(notes) == "keep me\n");
    // the refusal keeps the recording that ran: the next command still lands in its log
    JAGE_CHECK(s.command_log() == log && s.run("entity.create", obj({{"name", j::Value("After")}})).ok && read(log).find("After") != std::string::npos);
    JAGE_CHECK(!s.set_command_log(notes, error) && read(notes) == "keep me\n");
    // a relative file is below the project, through the checked resolver: one that climbs out is refused and nothing is made
    const ed::CommandResult up = s.run("session.log", obj({{"file", j::Value("../" + std::string(p::file_name(root)) + "-up.log")}}));
    JAGE_CHECK(!up.ok && up.error.find("climbs out") != std::string::npos && !p::exists(root + "-up.log"));
    JAGE_CHECK(s.run("session.log", obj({{"file", j::Value("")}})).ok && s.command_log().empty());
}

// A second recording to the same log emptied the first; a log of its own is appended to and replays whole.
JAGE_TEST(replay, a_second_session_log_to_its_own_log_appends_and_replays_both_recordings) {
    const jage::test::TempDir root_dir = temp_project("log-append");
    const std::string& root = root_dir.path();
    std::string error;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        JAGE_CHECK(s.run("session.log", obj({{"file", j::Value("own.log")}})).ok);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("First")}})).ok && s.run("session.log", obj({{"file", j::Value("")}})).ok);
        JAGE_CHECK(s.run("session.log", obj({{"file", j::Value("own.log")}})).ok);
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Second")}})).ok && s.run("session.log", obj({{"file", j::Value("")}})).ok);
    }
    const std::string text = read(p::join(root, "own.log"));
    JAGE_CHECK(text.find("First") != std::string::npos && text.find("Second") != std::string::npos);
    const jage::test::TempDir again_dir = temp_project("log-append-again");
    ed::Session t;
    t.autosave_enabled = false;
    std::size_t applied = 0;
    JAGE_CHECK(t.open_project(again_dir.path(), error) && t.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(t.replay(p::join(root, "own.log"), applied, error) && applied == 2);
    JAGE_CHECK(t.active() != nullptr && t.active()->doc->find_name("First") != nullptr && t.active()->doc->find_name("Second") != nullptr);
}

// A link at the log's name was written through; it is refused and the file it names stays as it was.
JAGE_TEST(replay, session_log_refuses_a_link_at_the_file) {
    const jage::test::TempDir root_dir = temp_project("log-link");
    const std::string& root = root_dir.path();
    const std::string target = p::join(root, "target.log"), link = p::join(root, "link.log");
    JAGE_CHECK(p::write_text(target, "{\"command\":\"entity.create\",\"params\":{}}\n"));
    if (!p::create_symlink(target, link)) { std::printf("    skipped: this system makes no file link without a privilege\n"); return; }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult r = s.run("session.log", obj({{"file", j::Value(link)}}));
    JAGE_CHECK(!r.ok && r.error.find("is a link") != std::string::npos && s.command_log().empty());
    JAGE_CHECK(read(target) == "{\"command\":\"entity.create\",\"params\":{}}\n");
}

namespace {
struct LogFolderSwap {
    std::string folder, moved, outside;
    bool done = false;
};
void swap_log_folder(void* user) {
    LogFolderSwap& w = *static_cast<LogFolderSwap*>(user);
    if (!w.done) w.done = p::rename(w.folder, w.moved) && p::create_directory_link(w.outside, w.folder);
}
}  // namespace

// A project folder swapped for a link out between session.log's check and its open takes no file: the open goes through folder handles.
JAGE_TEST(replay, session_log_refuses_a_folder_swapped_for_a_link_out_after_the_check) {
    const jage::test::TempDir root_dir = temp_project("log-swap");
    const jage::test::TempDir outside_dir("log-swap-outside");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "logs")));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    LogFolderSwap swap{p::join(root, "logs"), p::join(root, "logs-moved"), outside_dir.path()};
    p::detail::set_write_below_pause(swap_log_folder, &swap);
    const ed::CommandResult r = s.run("session.log", obj({{"file", j::Value("logs/session.log")}}));
    p::detail::set_write_below_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done && !r.ok && r.error.find("outside") != std::string::npos && s.command_log().empty());
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(outside_dir.path(), left) && left.empty());
}

// The Record toggle turns off again and shows why when session.log refuses the file at cache/session.log.
JAGE_TEST(replay, the_record_toggle_stays_off_and_shows_why_when_session_log_refuses_the_file) {
    const jage::test::TempDir root_dir = temp_project("log-toggle");
    const std::string& root = root_dir.path();
    const std::string log = p::join(root, "cache/session.log");
    JAGE_CHECK(p::create_directories(p::join(root, "cache")) && p::write_text(log, "not a log\n"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("session");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    panel->dirty = false;
    jage::ui::Element* record = doc.root().find("session-record");
    JAGE_CHECK(record != nullptr && record->on_change);
    if (record == nullptr || !record->on_change) return;
    record->set_checked(true);
    record->on_change(*record);
    JAGE_CHECK(!record->checked() && panel->dirty && s.command_log().empty() && read(log) == "not a log\n");
    jage::ui::Document again;
    panel->build(s, again.root());
    const jage::ui::Element* shown = again.root().find("session-record-error");
    JAGE_CHECK(shown != nullptr && shown->text().find("session.log") != std::string::npos && shown->text().find("no command log") != std::string::npos);
}

// impostor.bake and .inspect run their CLI twin; an Impostor without a MeshRenderer is refused with its entity.
JAGE_TEST(commands, impostor_commands_run_their_cli_twin) {
    const jage::test::TempDir root_dir = temp_project("impostor");
    const std::string& root = root_dir.path();
    p::ProcessResult res;
    const std::string_view bake[] = {"edit", "impostor.bake", "--project", root, "scene=main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && res.stdout_text.find("\"impostors\": []") != std::string::npos);
    const std::string_view inspect[] = {"edit", "impostor.inspect", "--project", root, "scene=main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, inspect, res) && res.stdout_text.find("cache/impostors/main") != std::string::npos);
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    j::Value imp;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({ "layout": "Sphere", "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })", imp, perr));
    doc.create("Lonely", {}).components["Impostor"] = imp;
    JAGE_CHECK(doc.save());
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res, 1) && res.stdout_text.find("Lonely: an Impostor needs the entity's MeshRenderer") != std::string::npos);
    // the MCP tools: the editor commands here, cli.impostor in the jage binary's server
    ed::Session s;
    s.autosave_enabled = false;
    ed::McpServer server(s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(tools.find("\"name\":\"impostor.bake\"") != std::string::npos && tools.find("\"name\":\"impostor.inspect\"") != std::string::npos);
    // the twin runs in the editor (it links the renderer for the Game View) and exits 1: Lonely has no MeshRenderer
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult r = s.run("impostor.bake", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(!r.ok && r.error.find("jage impostor bake exited with 1") != std::string::npos);
    (void)p::remove_directory(root);
}

// cache.clear takes what the project makes again and nothing else, and leaves all of it while a build or a game holds the derived data.
JAGE_TEST(commands, clearing_the_cache_takes_what_is_made_again_and_keeps_the_rest) {
    const jage::test::TempDir root_dir = temp_project("cache-clear");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const std::vector<std::uint8_t> blob(300, 7);
    const jage::core::Sha256 key = jage::core::sha256("cache-clear");
    jage::assets::DerivationCache cache(p::join(root, "cache/derived"), std::string_view{}, 0);
    const char* const again[] = {"cache/thumbnails/a-128.png", "cache/build/shaders-test/one.bin", "cache/build/state-test/deep/two.bin"};
    const char* const kept[] = {"cache/index.json", "cache/intermediate/mesh/one.bin", "cache/pictures/shot.png", "assets/note.txt"};
    const auto fill = [&] {
        JAGE_CHECK(cache.write(key, blob));
        for (const auto& list : {std::span<const char* const>(again), std::span<const char* const>(kept)})
            for (const char* f : list) JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(root, f)))) && p::write_text(p::join(root, f), "0123456789"));
    };
    const auto there = [&](std::span<const char* const> list) { return std::ranges::count_if(list, [&](const char* f) { return p::exists(p::join(root, f)); }); };
    fill();
    {
        const jage::assets::DerivationCache::PinScope build(cache, true);
        const ed::CommandResult held = s.run("cache.clear");
        JAGE_CHECK(!held.ok && held.error.find("a build or a running game") != std::string::npos && cache.has(key) && there(again) == 3);
    }
    // a cache folder that is itself a link out of the project stays as it is
    const jage::test::TempDir away("cache-clear-away");
    const std::string own = p::join(root, "cache"), aside = p::join(root, "cache-of-its-own");
    s.close_project();  // Windows renames no folder in which a file is open
    JAGE_CHECK(p::rename(own, aside) && p::write_text(p::join(away.path(), "note.txt"), "stays") && p::create_directory_link(away.path(), own));
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult linked = s.run("cache.clear");
    JAGE_CHECK(!linked.ok && linked.error.find("outside the project") != std::string::npos && p::exists(p::join(away.path(), "note.txt")));
    s.close_project();
    JAGE_CHECK(p::remove_directory(own) && p::rename(aside, own) && s.open_project(root, error));
    const ed::CommandResult cleared = s.run("cache.clear");
    JAGE_CHECK(cleared.ok && !cache.has(key) && there(again) == 0 && there(kept) == 4);
    JAGE_CHECK(cleared.value.find("files") != nullptr && cleared.value.find("files")->as_int() >= 4 && cleared.value.find("bytes")->as_int() >= 330 && cleared.value.find("left")->as_int() == 0);
    // jage edit and an MCP client reach the same command
    s.close_project();
    fill();
    p::ProcessResult cli;
    const std::string_view args[] = {"edit", "cache.clear", "--project", root};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, cli) && cli.exit_code == 0 && there(again) == 0 && there(kept) == 4);
    JAGE_CHECK(s.open_project(root, error));
    fill();
    ed::McpServer server(s);
    const std::string answer = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"cache.clear","arguments":{}}})");
    JAGE_CHECK(answer.find("\"isError\":true") == std::string::npos && there(again) == 0 && there(kept) == 4);
    // the debug channel's own surface does not delete, and a call without a person is not asked
    fill();
    std::size_t questions = 0;
    s.ask_clear_cache = [&](const std::string&) { ++questions; return false; };
    ed::McpServer channel(s, ed::ToolSurface::Channel);
    const std::string call = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"cache.clear","arguments":{}}})";
    JAGE_CHECK(channel.handle(call).find("is refused on this channel") != std::string::npos && there(again) == 3);
    JAGE_CHECK(server.handle(call).find("\"isError\":true") == std::string::npos && there(again) == 0 && questions == 0);
    s.ask_clear_cache = nullptr;
}

// play.scene plays the scene it names, open or not, and refuses before it switches when no Play may start.
JAGE_TEST(commands, play_scene_opens_the_named_scene_and_plays_it) {
    const jage::test::TempDir root_dir = temp_project("play-scene");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("cellar")}})).ok && s.save_all(error) && s.run("scene.close", obj({{"name", j::Value("cellar")}})).ok);
    JAGE_CHECK(s.active() != nullptr && s.active()->name == "main" && s.document("cellar") == nullptr);
    const ed::CommandResult unknown = s.run("play.scene", obj({{"name", j::Value("attic")}}));
    JAGE_CHECK(!unknown.ok && unknown.error.find("attic") != std::string::npos && !s.playing());
    const ed::CommandResult started = s.run("play.scene", obj({{"name", j::Value("cellar")}}));
    if (!started.ok) std::printf("    play.scene: %s\n", started.error.c_str());
    JAGE_CHECK(started.ok && s.playing() && s.active()->name == "cellar" && s.document("main") != nullptr);
    const ed::CommandResult twice = s.run("play.scene", obj({{"name", j::Value("main")}}));
    JAGE_CHECK(!twice.ok && twice.error.find("already playing") != std::string::npos && s.active()->name == "cellar");
    JAGE_CHECK(s.run("play.stop").ok && s.active()->name == "cellar");
}

// impostor.capture writes assets/impostors/<key>.impcap via editor command, CLI twin and MCP (Checked), and refuses unsaved edits.
JAGE_TEST(commands, impostor_capture_reaches_the_file_by_command_cli_and_mcp) {
    JAGE_CHECK(ed::channel_class("impostor.capture") == ed::ChannelClass::Checked);
    const jage::test::TempDir root_dir = temp_project("impostor-capture");
    const std::string& root = root_dir.path();
    const std::string art = p::join(root, "assets/art");
    JAGE_CHECK(p::create_directories(art));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/" + f, bytes) && p::write_file(p::join(art, f), bytes));
    }
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("bush-sg", jage::shadergraph::TargetMaterial::Lit);
    std::string gerr;
    jage::shadergraph::Property col;
    col.name = "Col"; col.reference = "_Col"; col.type = jage::shadergraph::PropertyType::Color;
    col.value = {0.22f, 0.52f, 0.16f, 1.0f}; col.id = "p0"; g.properties.push_back(col);
    std::string pn;
    j::Object po; po.emplace_back("property", j::Value("p0"));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, j::Value(std::move(po)), pn, gerr));
    std::string b_base;
    for (const std::string& id : g.fragment_blocks)
        if (const auto* n = g.find_node(id); n != nullptr && n->setting("descriptor") == "SurfaceDescription.BaseColor") b_base = id;
    JAGE_CHECK(!b_base.empty() && jage::shadergraph::connect(g, pn, 0, b_base, 0, gerr));
    JAGE_CHECK(p::write_text(p::join(art, "bush.shadergraph.json"), g.write()));
    JAGE_CHECK(p::write_text(p::join(art, "bush.material.json"),
                             R"({"format": "jage-material", "version": 2, "name": "Bush", "shader": "ShaderGraph", "graph": "art/bush.shadergraph.json"})"));
    std::string mesh_id, mat_id;
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (const jage::assets::AssetRecord& r : db.records()) {
            if (r.path == "art/bush.material.json") mat_id = r.id.str();
            for (const jage::assets::SubAsset& sa : r.subassets)
                if (sa.name == "mesh:Cube") mesh_id = sa.id.str();
        }
    }
    JAGE_CHECK(!mesh_id.empty() && !mat_id.empty());
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    j::Value mr, imp;
    j::ParseError perr;
    JAGE_CHECK(j::parse("{\"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\"}", mr, perr));
    JAGE_CHECK(j::parse(R"({"layout": "Hemisphere", "screen_fraction": 0.2, "frames": 4, "frame_size": 32})", imp, perr));
    auto& ent = doc.create("Bush", {});
    ent.components["MeshRenderer"] = mr;
    ent.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());

    // Unsaved-edit refusal and MCP tools/list run on every host.
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    ed::McpServer server(s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(tools.find("\"name\":\"impostor.capture\"") != std::string::npos);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("DirtyMarker")}})).ok && s.active()->dirty);
    const ed::CommandResult refused = s.run("impostor.capture", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(!refused.ok && refused.error.find("unsaved changes") != std::string::npos);
    JAGE_CHECK(s.run("scene.save", obj({})).ok && !s.active()->dirty);

    jage::rhi::DeviceDesc dd;
    dd.validation = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == jage::rhi::Backend::Null || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) {
        (void)p::remove_directory(root);
        return;
    }
    dev.reset();

    // 1. Editor command writes assets/impostors/<key>.impcap and lists it in assets.manifest.json.
    const ed::CommandResult cmd_res = s.run("impostor.capture", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(cmd_res.ok);
    const j::Value* imps = cmd_res.value.find("impostors");
    JAGE_CHECK(imps != nullptr && imps->type() == j::Type::Array && imps->as_array().size() == 1);
    if (!cmd_res.ok || imps == nullptr || imps->type() != j::Type::Array || imps->as_array().empty()) { (void)p::remove_directory(root); return; }
    const j::Value& entry = imps->as_array().front();
    const std::string cap_rel = entry.find("capture_path") != nullptr ? entry.find("capture_path")->as_string() : std::string();
    JAGE_CHECK(cap_rel.rfind("assets/impostors/", 0) == 0 && cap_rel.size() > 24 && cap_rel.substr(cap_rel.size() - 7) == ".impcap");
    const std::string cap_abs = p::join(root, cap_rel);
    JAGE_CHECK(p::exists(cap_abs));
    const std::string cap_manifest_path = cap_rel.substr(7);
    std::string manifest_text;
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), manifest_text) && manifest_text.find(cap_manifest_path) != std::string::npos);

    // 2. CLI twin (`jage impostor capture --write --report`) writes the file and header fields.
    JAGE_CHECK(p::remove_file(cap_abs));
    const std::string report_path = p::join(root, "cache/cap-report.json");
    p::ProcessResult proc;
    const std::string_view cli_args[] = {"impostor", "capture", root, "main", "--write", "--report", report_path};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, proc) && p::exists(cap_abs));
    std::string rep_text;
    j::Value rep_json;
    JAGE_CHECK(p::read_text(report_path, rep_text) && j::parse(rep_text, rep_json, perr) && rep_json.type() == j::Type::Array && rep_json.as_array().size() == 1);
    if (rep_json.type() != j::Type::Array || rep_json.as_array().empty()) { (void)p::remove_directory(root); return; }
    const j::Value& r0 = rep_json.as_array().front();
    JAGE_CHECK(r0.find("layout") != nullptr && r0.find("crop_share") != nullptr && r0.find("gpu_bytes") != nullptr &&
               r0.find("translucency") != nullptr && r0.find("terrain_blend") != nullptr && r0.find("capture_path") != nullptr);

    // 3. MCP tools/call on impostor.capture reaches the same file below assets/impostors.
    JAGE_CHECK(p::remove_file(cap_abs));
    const j::Value mcp_call = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(2)}, {"method", j::Value("tools/call")},
                                   {"params", obj({{"name", j::Value("impostor.capture")}, {"arguments", obj({{"scene", j::Value("main")}})}})}});
    const std::string mcp_resp = server.handle(j::write(mcp_call));
    JAGE_CHECK(mcp_resp.find("\"isError\":false") != std::string::npos && p::exists(cap_abs));

    // 4. Bug: under a frame loop the capture ran on the window's thread. A child makes it, and the session lists what it wrote.
    JAGE_CHECK(p::remove_file(cap_abs));
    s.assets()->scan();
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = true;
    const ed::CommandResult beside = s.run("impostor.capture", obj({{"scene", j::Value("main")}}));
    if (!beside.ok) std::printf("    %s\n", beside.error.c_str());
    JAGE_CHECK(beside.ok && beside.value.find("operation") != nullptr && beside.value.find("impostors") == nullptr);
    const jage::test::HangDeadline deadline(300);
    while (deadline.open() && !s.running_work().empty()) { s.tick(0.016f); p::sleep_ns(4'000'000); }
    s.tick(0.016f);
    for (const ed::ConsoleEntry& e : s.console()) if (e.subsystem == "bake") std::printf("    %s\n", e.message.c_str());
    JAGE_CHECK(p::exists(cap_abs) && std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("Capture impostors of main: done in ") == 0; }));
    JAGE_CHECK(s.assets()->find_path(cap_manifest_path) != nullptr);
    const ed::CommandResult inspected = s.run("impostor.inspect", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(inspected.ok && inspected.value.find("operation") != nullptr && inspected.value.find("out") != nullptr);
    while (deadline.open() && !s.running_work().empty()) { s.tick(0.016f); p::sleep_ns(4'000'000); }
    s.frame_loop = false;
    s.shutdown();
    (void)p::remove_directory(root);
}

// build.run, build.layout and the bakes write the manifest the session holds and refuse a source it does not list; asset.scan lists it
JAGE_TEST(commands, build_and_bake_commands_save_the_session_and_refuse_unlisted_sources) {
    const jage::test::TempDir root_dir = temp_project("unlisted");
    const std::string& root = root_dir.path();
    const jage::test::TempDir runtime_dir("unlisted-runtime", false);
    const std::string runtime = runtime_dir.path();
    JAGE_CHECK(p::create_directories(runtime) && p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") && p::write_text(p::join(runtime, "jage-player"), "stand-in"));
    const std::string manifest = p::join(root, "assets.manifest.json"), index = p::join(root, "cache/index.json");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")) && p::write_text(p::join(root, "assets/docs/listed.json"), "{\"a\": 1}"));
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(p::remove_directory(p::join(root, "cache")) && p::write_text(p::join(root, "assets/docs/unlisted.json"), "{\"u\": 2}"));
    const std::string before = read(manifest);
    // the command line's bakes refuse with the same line and write nothing
    for (const char* bake : {"hlod", "impostor"}) {
        p::ProcessResult res;
        const std::string_view args[] = {bake, "bake", root, "main"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 1) && jage::assets::is_unlisted_refusal(res.stdout_text) && res.stdout_text.find("docs/unlisted.json") != std::string::npos);
    }
    JAGE_CHECK(read(manifest) == before && !p::exists(index));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult missing = s.run("build.run", obj({{"storefront", j::Value("steam")}, {"runtime", j::Value(runtime)}}));
    JAGE_CHECK(!missing.ok && missing.error.find("no steam layout") != std::string::npos);
    const ed::CommandResult built = s.run("build.run", obj({{"platform", j::Value(jage::build::host_platform())}, {"runtime", j::Value(runtime)}}));
    if (built.ok || built.error.find("docs/unlisted.json") == std::string::npos) std::printf("    build.run: %s\n", built.ok ? "succeeded" : built.error.c_str());
    JAGE_CHECK(!built.ok && jage::assets::is_unlisted_refusal(built.error) && built.error.find("docs/unlisted.json") != std::string::npos && built.error.find(jage::assets::listing_command(s.project_folder())) != std::string::npos);
    JAGE_CHECK(read(manifest) == before && !p::exists(index));
    for (const char* command : {"build.layout", "hlod.bake", "impostor.bake", "impostor.capture"}) {
        const ed::CommandResult r = std::string_view(command) == "build.layout" ? s.run(command) : s.run(command, obj({{"scene", j::Value("main")}}));
        if (r.ok || r.error != built.error) std::printf("    %s: %s\n", command, r.ok ? "succeeded" : r.error.c_str());
        JAGE_CHECK(!r.ok && r.error == built.error);
    }
    // the closed session writes no index of zero records: play makes its records from the manifest
    s.close_project();
    JAGE_CHECK(read(manifest) == before && !p::exists(index));
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.ensure_indexed();
        JAGE_CHECK(db.records().size() == 1 && db.records()[0].path == "docs/listed.json");
    }
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult listed = s.run("asset.scan");
    JAGE_CHECK(listed.ok && listed.value.find("listed") != nullptr && listed.value.find("listed")->as_int() == 1 && listed.value.find("manifest_entries")->as_int() == 2);
    JAGE_CHECK(read(manifest).find("docs/unlisted.json") != std::string::npos);
    // a source the session listed in memory reaches the file through the command's save, not through a listing of its own
    JAGE_CHECK(p::write_text(p::join(root, "assets/docs/third.json"), "{\"t\": 3}"));
    {
        const auto hold = s.asset_lock();
        (void)s.assets()->poll();
        s.assets()->scan();
    }
    JAGE_CHECK(read(manifest).find("docs/third.json") == std::string::npos);
    const ed::CommandResult layout = s.run("build.layout");
    if (!layout.ok) std::printf("    build.layout: %s\n", layout.error.c_str());
    JAGE_CHECK(layout.ok && read(manifest).find("docs/third.json") != std::string::npos);
    s.shutdown();
}

JAGE_TEST(commands, hlod_bake_runs_its_cli_twin) {
    const jage::test::TempDir root_dir = temp_project("hlod");
    const std::string& root = root_dir.path();
    p::ProcessResult res;
    const std::string_view bake[] = {"edit", "hlod.bake", "--project", root, "scene=main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && res.stdout_text.find("\"cells\": []") != std::string::npos && p::exists(p::join(root, "scenes/main/hlod/index.json")));
    ed::Session s;
    s.autosave_enabled = false;
    ed::McpServer server(s);
    JAGE_CHECK(server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})").find("\"name\":\"hlod.bake\"") != std::string::npos);
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult r = s.run("hlod.bake", obj({{"scene", j::Value("main")}}));
    JAGE_CHECK(r.ok && r.value.find("static_parts") != nullptr && r.value.find("static_parts")->as_double() == 0);
    const ed::CommandResult missing = s.run("hlod.bake", obj({{"scene", j::Value("nowhere")}}));
    JAGE_CHECK(!missing.ok);
    (void)p::remove_directory(root);
}

// The Decal Projector's tools: Scale, Crop and Pivot / UV as one undoable edit each
JAGE_TEST(commands, decal_projector_tools_scale_crop_and_move_the_pivot) {
    jage::renderer::link_renderer_components();  // DecalProjector, Transform: the schema types the tools edit
    const jage::test::TempDir root_dir = temp_project("decal");
    const std::string& root = root_dir.path();
    std::string error;
    auto vec = [](std::initializer_list<double> v) { j::Array a; for (const double x : v) a.emplace_back(x); return j::Value(std::move(a)); };
    auto at = [](const j::Value& v, std::size_t i) { return v.as_array()[i].as_double(); };
    std::string id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Decal")}}));
        id = c.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", obj({{"position", vec({1, 2, 3})}, {"rotation", vec({0, 0, 0, 1})}, {"scale", vec({1, 1, 1})}})}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("DecalProjector")}, {"value", obj({{"size", vec({1, 1, 1})}, {"pivot", vec({0, 0, -0.5})}, {"uv_scale", vec({1, 1})}, {"uv_bias", vec({0, 0})}, {"scale_mode", j::Value("ScaleInvariant")}})}})).ok);
        auto projector = [&]() { return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.find("DecalProjector")->second; };
        auto transform = [&]() { return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.find("Transform")->second; };
        // Scale: the box and the decal grow about the pivot point; the uv keeps its mapping onto the box
        JAGE_CHECK(s.run("decal.scale", obj({{"id", j::Value(id)}, {"factor", j::Value(2.0)}})).ok);
        j::Value pr = projector();
        JAGE_CHECK(at(*pr.find("size"), 0) == 2 && at(*pr.find("size"), 2) == 2 && at(*pr.find("pivot"), 2) == -1 && at(*pr.find("uv_scale"), 0) == 1 && at(*pr.find("uv_bias"), 0) == 0);
        // Crop: the box grows on x, the texture keeps its place: uv((q - pivot) / size + 0.5) * scale + bias of a point is unchanged
        auto uv_of = [&](const j::Value& p, double q) { return ((q - at(*p.find("pivot"), 0)) / at(*p.find("size"), 0) + 0.5) * at(*p.find("uv_scale"), 0) + at(*p.find("uv_bias"), 0); };
        const double before = uv_of(pr, 0.5), before2 = uv_of(pr, -0.3);
        JAGE_CHECK(s.run("decal.crop", obj({{"id", j::Value(id)}, {"factor", vec({2, 1, 1})}})).ok);
        pr = projector();
        JAGE_CHECK(at(*pr.find("size"), 0) == 4 && at(*pr.find("size"), 1) == 2 && at(*pr.find("uv_scale"), 0) == 2 && std::fabs(uv_of(pr, 0.5) - before) < 1e-12 && std::fabs(uv_of(pr, -0.3) - before2) < 1e-12);
        // Pivot / UV: the entity moves, the box stays, the texture moves with the pivot
        JAGE_CHECK(s.run("decal.pivot", obj({{"id", j::Value(id)}, {"delta", vec({0.5, 0, 0})}})).ok);
        pr = projector();
        JAGE_CHECK(at(*transform().find("position"), 0) == 1.5 && at(*pr.find("pivot"), 0) == -0.5 && std::fabs(at(*pr.find("uv_bias"), 0) - (-0.5 - 0.25)) < 1e-12);
        // one undo takes the whole pivot move back
        JAGE_CHECK(s.run("edit.undo").ok && at(*transform().find("position"), 0) == 1 && at(*projector().find("pivot"), 0) == 0);
        // refusals: no projector, a bad factor
        const ed::CommandResult other = s.run("entity.create", obj({{"name", j::Value("Plain")}}));
        JAGE_CHECK(!s.run("decal.scale", obj({{"id", j::Value(other.value.find("created")->as_string())}, {"factor", j::Value(2.0)}})).ok);
        JAGE_CHECK(!s.run("decal.crop", obj({{"id", j::Value(id)}, {"factor", j::Value(-1.0)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
    }
    // the CLI twin edits headless and persists
    p::ProcessResult res;
    const std::string id_arg = "id=" + id;
    const std::string_view scale[] = {"edit", "decal.scale", "--project", root, "--scene", "main", id_arg, "factor=0.5"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scale, res));
    ed::Session check;
    check.autosave_enabled = false;
    JAGE_CHECK(check.open_project(root, error) && check.open_scene("main", error) != nullptr);
    const j::Value& saved = check.active()->doc->find(jage::scene::LocalId::parse(id))->components.find("DecalProjector")->second;
    JAGE_CHECK(at(*saved.find("size"), 0) == 2 && at(*saved.find("size"), 1) == 1);
    (void)p::remove_directory(root);
}

// Bug: vfx.add effect=splash set the root node's components alone, failed on their reference to the second node and
// left the new entity behind. An effect is one edit that makes every emitter, or nothing.
JAGE_TEST(commands, vfx_add_makes_every_emitter_of_an_effect_in_one_edit_or_nothing) {
    const jage::test::TempDir root_dir = temp_project("vfx-add");
    const std::string& root = root_dir.path();
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    auto doc = [&]() -> const jage::scene::Document& { return *s.active()->doc; };
    auto emitters = [&](const std::string& id) {
        std::size_t n = 0;
        for (const jage::scene::LocalId e : doc().subtree(jage::scene::LocalId::parse(id))) if (doc().find(e)->components.contains("ParticleEmitter") && doc().find(e)->components.contains("ParticleRenderer")) ++n;  // lint: outlives-loop
        return n;
    };
    const std::size_t empty = doc().entity_count();
    const std::uint64_t edits = s.edit_count();
    const ed::CommandResult made = s.run("vfx.add", obj({{"effect", j::Value("splash")}}));
    JAGE_CHECK(made.ok && s.edit_count() == edits + 1 && doc().entity_count() == empty + 3);
    if (!made.ok) return;
    const std::string id = made.value.find("id")->as_string();
    JAGE_CHECK(doc().find(jage::scene::LocalId::parse(id))->children.size() == 2 && emitters(id) == 3 && made.value.find("emitters")->as_array().size() == 3);
    // one undo takes the whole effect
    JAGE_CHECK(s.undo().ok && doc().entity_count() == empty);
    // onto an entity: its own components and the other emitters as its children
    const std::string fx = s.run("entity.create", obj({{"name", j::Value("Fx")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("vfx.add", obj({{"id", j::Value(fx)}, {"effect", j::Value("splash")}})).ok && emitters(fx) == 3 && doc().entity_count() == empty + 3);
    // what the log keeps makes the same objects again, a new effect also while something else is selected
    for (const std::string& onto : {std::string(), fx}) {
        // the second pass takes back the selection of the first, a step of its own, and then the effect on Fx
        if (onto.empty()) s.select({}, {}); else JAGE_CHECK(s.undo().ok && s.undo().ok && doc().entity_count() == empty + 1);
        const std::uint64_t before = doc().content_hash();
        const ed::CommandResult first = onto.empty() ? s.run("vfx.add", obj({{"effect", j::Value("splash")}})) : s.run("vfx.add", obj({{"id", j::Value(onto)}, {"effect", j::Value("splash")}}));
        const std::uint64_t after = doc().content_hash();
        JAGE_CHECK(first.ok && after != before && s.undo().ok && s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(fx)})}})).ok);
        const ed::CommandResult replayed = s.run("vfx.add", first.resolved);
        std::printf("    logged %s%s%s\n", j::write_line(first.resolved).c_str(), replayed.ok ? "" : ", refused: ", replayed.error.c_str());
        JAGE_CHECK(replayed.ok && doc().content_hash() == after);
        if (onto.empty()) JAGE_CHECK(!s.run("vfx.add", first.resolved).ok && s.undo().ok && doc().content_hash() == before);
    }
    JAGE_CHECK(!s.run("vfx.add", obj({{"effect", j::Value("splash")}, {"new_ids", j::Value(j::Array{j::Value("a1")})}})).ok && doc().entity_count() == empty + 3);
    // an effect of one emitter, and an entity that is not there: nothing is made
    const std::string one = s.run("entity.create", obj({{"name", j::Value("Spark")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("vfx.add", obj({{"id", j::Value(one)}, {"effect", j::Value("sparks")}})).ok && emitters(one) == 1 && doc().entity_count() == empty + 4);
    JAGE_CHECK(!s.run("vfx.add", obj({{"id", j::Value("zzzzzz")}, {"effect", j::Value("splash")}})).ok && doc().entity_count() == empty + 4);
    (void)p::remove_directory(root);
}

JAGE_TEST(commands, audio_play_waits_for_clip_derivation_across_fifty_runs) {
    const jage::test::TempDir dir("audio-play-50", true);
    auto write_wav = [](const std::string& path, std::uint16_t seed) {
        const std::uint32_t samples = 4800;
        const std::uint32_t data_bytes = samples * 2u;
        const std::uint32_t riff_bytes = 36u + data_bytes;
        std::vector<std::uint8_t> bytes(44u + data_bytes, 0);
        auto put32 = [&](std::size_t at, std::uint32_t v) {
            bytes[at] = static_cast<std::uint8_t>(v & 0xFFu);
            bytes[at + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
            bytes[at + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            bytes[at + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
        };
        auto put16 = [&](std::size_t at, std::uint16_t v) {
            bytes[at] = static_cast<std::uint8_t>(v & 0xFFu);
            bytes[at + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        };
        std::memcpy(bytes.data(), "RIFF", 4); put32(4, riff_bytes); std::memcpy(bytes.data() + 8, "WAVE", 4);
        std::memcpy(bytes.data() + 12, "fmt ", 4); put32(16, 16); put16(20, 1); put16(22, 1);
        put32(24, 48000); put32(28, 96000); put16(32, 2); put16(34, 16);
        std::memcpy(bytes.data() + 36, "data", 4); put32(40, data_bytes);
        for (std::uint32_t i = 0; i < samples; ++i) {
            const std::int16_t s = static_cast<std::int16_t>(((i * (seed + 1u)) & 0x3FFu) - 512);
            put16(44u + i * 2u, static_cast<std::uint16_t>(s));
        }
        return p::write_file(path, bytes);
    };
    ed::Session s;
    s.autosave_enabled = false;
    int failures = 0;
    std::string first_error;
    for (int i = 0; i < 50; ++i) {
        const std::string wav = p::join(dir.path(), "tone_" + std::to_string(i) + ".wav");
        JAGE_CHECK(write_wav(wav, static_cast<std::uint16_t>(i)));
        const ed::CommandResult played = s.run("audio.play", obj({{"clip", j::Value(wav)}}));
        if (!played.ok || played.value.find("voice") == nullptr) {
            ++failures;
            if (first_error.empty()) first_error = played.error;
        }
        (void)s.run("audio.stop");
    }
    std::printf("    audio.play cold wav x50: failures=%d first_error=%s\n", failures, first_error.c_str());
    JAGE_CHECK(failures == 0);
}

JAGE_TEST(commands, vfx_add_replays_from_a_command_log_with_identical_ids_and_content) {
    const jage::test::TempDir root_dir = temp_project("vfx-replay");
    const std::string& root = root_dir.path();
    const std::string log = p::join(root, "commands.jsonl");
    std::string error;
    std::uint64_t expected_hash = 0;
    std::size_t expected_count = 0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        s.set_command_log(log);
        const ed::CommandResult fresh = s.run("vfx.add", obj({{"effect", j::Value("splash")}}));
        JAGE_CHECK(fresh.ok);
        if (!fresh.ok) return;
        const std::string fresh_id = fresh.value.find("id")->as_string();
        JAGE_CHECK(s.run("vfx.module", obj({{"id", j::Value(fresh_id)}, {"module", j::Value("ParticleNoise")}, {"enabled", j::Value(true)}})).ok);
        const ed::CommandResult host = s.run("entity.create", obj({{"name", j::Value("Host")}}));
        JAGE_CHECK(host.ok);
        if (!host.ok) return;
        const std::string host_id = host.value.find("created")->as_string();
        JAGE_CHECK(s.run("vfx.add", obj({{"id", j::Value(host_id)}, {"effect", j::Value("splash")}})).ok);
        expected_hash = s.active()->doc->content_hash();
        expected_count = s.active()->doc->entity_count();
        s.set_command_log("");
    }
    ed::Session replay;
    replay.autosave_enabled = false;
    JAGE_CHECK(replay.open_project(root, error) && replay.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult r = replay.run("session.replay", obj({{"log", j::Value(log)}}));
    JAGE_CHECK(r.ok);
    JAGE_CHECK(replay.active()->doc->entity_count() == expected_count);
    JAGE_CHECK(replay.active()->doc->content_hash() == expected_hash);
}

// Bug: MeshRenderer.material and materials[0] were two values: setting one left the other, and the inspector edited an entry nothing drew.
JAGE_TEST(commands, a_mesh_renderer_material_and_its_list_entry_0_stay_one_value) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root_dir = temp_project("materials");
    const std::string& root = root_dir.path();
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const std::string id = s.run("entity.create", obj({{"name", j::Value("Boat")}})).value.find("created")->as_string();
    auto list = [](std::initializer_list<const char*> v) { j::Array a; for (const char* x : v) a.emplace_back(std::string(x)); return j::Value(std::move(a)); };
    const char *wood = "00000000000000a1", *glass = "00000000000000a2", *steel = "00000000000000a3", *brass = "00000000000000a4";
    auto set = [&](const char* field, const j::Value& v) { return s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("MeshRenderer")}, {"field", j::Value(field)}, {"value", v}})).ok; };
    auto mr = [&] { return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.find("MeshRenderer")->second; };
    auto is = [&](const char* material, const j::Value& entries) { const j::Value m = mr(); return m.find("material")->as_string() == material && j::write(*m.find("materials")) == j::write(entries); };
    // a list whose entry 0 drifted reads with material there
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(wood)}, {"materials", list({glass, glass})}})}})).ok && is(wood, list({wood, glass})));
    // material set (a script, the inspector's material row): entry 0 follows
    JAGE_CHECK(set("material", j::Value(steel)) && is(steel, list({steel, glass})));
    // entry 0 or a whole list set (an agent, the CLI): material follows, and one undo restores both
    JAGE_CHECK(set("materials.0", j::Value(brass)) && is(brass, list({brass, glass})));
    JAGE_CHECK(set("materials", list({wood, glass, steel})) && is(wood, list({wood, glass, steel})));
    JAGE_CHECK(s.run("edit.undo", obj({})).ok && is(brass, list({brass, glass})));
    // Bug: an inspector edit of a list entry (materials.1, a CSG face's material) was refused: property.set walked objects only
    JAGE_CHECK(set("materials.1", j::Value(steel)) && is(brass, list({brass, steel})));
    // the inspector shows entry 0 read-only (edited as material), the later entries editable
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *jage::schema::find_type("MeshRenderer"), "MeshRenderer", mr(), nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    doc.set_size(600, 2000);
    JAGE_CHECK(doc.update());
    const jage::ui::Element* first = doc.root().find("field-MeshRenderer-materials.0");
    const jage::ui::Element* second = doc.root().find("field-MeshRenderer-materials.1");
    JAGE_CHECK(first != nullptr && second != nullptr);
    if (first == nullptr || second == nullptr) return;
    JAGE_CHECK(first->child_count() > 2 && !first->child(2)->enabled() && first->child(1)->attribute("data-asset-id") == brass);
    JAGE_CHECK(second->child_count() > 2 && second->child(2)->enabled() && second->child(1)->attribute("data-asset-id") == steel);
    (void)p::remove_directory(root);
}

JAGE_TEST(commands, a_list_entry_field_of_the_inspector_goes_with_its_row) {
    jage::renderer::link_renderer_components();
    const jage::schema::Type* t = jage::schema::find_type("MeshRenderer");
    JAGE_CHECK(t != nullptr && t->defaults != nullptr);
    if (t == nullptr || t->defaults == nullptr) return;
    j::Value value = jage::schema::to_json(*t, t->defaults);
    j::Array ids;
    for (const char* id : {"00000000000000a1", "00000000000000a2", "00000000000000a3", "00000000000000a4"}) ids.emplace_back(std::string(id));
    value.set("materials", j::Value(std::move(ids)));
    const std::size_t before = ed::inspector_row_fields();
    std::size_t first = 0, most = 0;
    {
        jage::ui::Document doc;
        for (int round = 0; round < 200; ++round) {
            doc.root().clear_children();
            ed::build_component_widgets(doc.root(), *t, "MeshRenderer", value, nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
            const std::size_t live = ed::inspector_row_fields() - before;
            if (round == 0) first = live;
            most = std::max(most, live);
        }
        std::printf("    list-entry fields: %zu after one build, %zu at most over 200 builds\n", first, most);
        // Bug: every build of the rows added one field per entry to a list nothing emptied
        JAGE_CHECK(first == 4 && most == first);
    }
    JAGE_CHECK(ed::inspector_row_fields() == before);
}

JAGE_TEST(commands, environment_inspector_edits_the_scene_and_its_live_mirror) {
    using Env = jage::renderer::Environment;
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root = temp_project("environment-inspector");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    const auto open = [&] { return s.run("scene.open", obj({{"name", j::Value("main")}})).ok; };
    JAGE_CHECK(s.open_project(root.path(), error) && open());
    s.clear_selection();
    auto& mirror = ed::edit_mirror(s);
    const auto view = [&] {
        std::vector<Env> result;
        if (!mirror.sync(error)) return result;
        jage::ecs::Query q(*mirror.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<Env>()}, {}, {}, {}, false});
        q.each_chunk([&](jage::ecs::ChunkView& v) { for (const Env& e : v.get_read<Env>()) result.push_back(e); });
        return result;
    };
    const auto set = [&](const char* field, j::Value v, bool merge = false) {
        return s.run("environment.set", obj({{"field", j::Value(field)}, {"value", v}, {"merge", j::Value(merge)}})).ok;
    };
    auto panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    const auto get = s.run("environment.get");
    JAGE_CHECK(get.ok && get.value.find("ambient_intensity") != nullptr);
    if (!get.ok) return;
    JAGE_CHECK(!s.active()->dirty && view().empty() && !s.active()->doc->singletons().contains("Environment"));
    JAGE_CHECK(doc.root().find("field-Environment-reflection_intensity") != nullptr);
    JAGE_CHECK(doc.root().find("field-Environment-fog_density") == nullptr);
    auto* row = doc.root().find("field-Environment-fog");
    jage::ui::Element* toggle = nullptr;
    if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (e.type() == "Toggle") toggle = &e; });
    JAGE_CHECK(toggle != nullptr);
    if (toggle == nullptr) return;
    toggle->set_checked(true);
    toggle->on_change(*toggle);
    auto lit = view();
    JAGE_CHECK(lit.size() == 1 && lit.front().fog);
    JAGE_CHECK(s.run("edit.undo").ok && view().empty());
    JAGE_CHECK(s.run("edit.redo").ok && view().size() == 1);
    doc.root().clear_children();
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("field-Environment-fog_density") != nullptr);
    const auto structure = mirror.structure();
    JAGE_CHECK(set("ambient_intensity", j::Value(2.5)) && set("reflection_intensity", j::Value(0.5)));
    JAGE_CHECK(set("ambient_intensity", j::Value(3.0), true) && set("ambient_intensity", j::Value(4.0), true));
    JAGE_CHECK(s.run("edit.undo").ok);
    lit = view();
    JAGE_CHECK(lit.size() == 1 && lit.front().ambient_intensity == 2.5f && lit.front().reflection_intensity == 0.5f);
    JAGE_CHECK(set("fog_mode", j::Value("Linear")));
    doc.root().clear_children();
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("field-Environment-fog_start") != nullptr && doc.root().find("field-Environment-fog_density") == nullptr);
    JAGE_CHECK(!set("imaginary", j::Value(false)) && !set("fog_mode", j::Value("Blue")));
    JAGE_CHECK(!set("reflection_intensity", j::Value(2.0)) && !set("skybox", j::Value("oops")));
    lit = view();
    JAGE_CHECK(lit.size() == 1 && lit.front().ambient_intensity == 2.5f && lit.front().reflection_intensity == 0.5f);
    JAGE_CHECK(mirror.structure() == structure);
    JAGE_CHECK(s.run("edit.undo").ok);
    lit = view();
    JAGE_CHECK(lit.size() == 1 && lit.front().fog_mode == Env{}.fog_mode);
    JAGE_CHECK(s.run("edit.redo").ok && s.run("scene.save").ok && s.run("scene.close").ok && open());
    const auto saved = s.run("environment.get");
    JAGE_CHECK(saved.ok && saved.value.find("fog_mode") != nullptr && saved.value.find("fog_mode")->as_string() == "Linear");
    JAGE_CHECK(set("ambient_mode", j::Value("Trilight")) && set("reflection_mode", j::Value("Custom")));
    doc.root().clear_children();
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("field-Environment-ambient_ground_color") != nullptr && doc.root().find("field-Environment-custom_reflection") != nullptr);
    JAGE_CHECK(s.play(error));
    JAGE_CHECK(set("fog", j::Value(false)) && set("fog_density", j::Value(0.05)));
    const auto live = s.run("environment.get");
    JAGE_CHECK(live.ok && live.value.find("fog") && !live.value.find("fog")->as_bool());
    doc.root().clear_children();
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("environment-play-hint") != nullptr);
    s.stop();
    const auto restored = s.run("environment.get");
    JAGE_CHECK(restored.ok && restored.value.find("fog") && restored.value.find("fog")->as_bool());
    JAGE_CHECK(set("skybox", j::Value("4b8c2f91e6a307d5")) && set("dynamic_gi", j::Value(true)));
    const auto fields = s.run("environment.get");
    JAGE_CHECK(fields.ok && fields.value.find("skybox") != nullptr && fields.value.find("skybox")->as_string() == "4b8c2f91e6a307d5");
    (void)p::remove_directory(root.path());
}

JAGE_TEST(commands, project_open_reports_invalid_splash_colours) {
    const jage::test::TempDir root = temp_project("splash-bad-colours");
    const std::string pj_path = p::join(root.path(), "project.json");
    std::string text;
    JAGE_CHECK(p::read_text(pj_path, text));
    j::Value pj;
    j::ParseError pe;
    JAGE_CHECK(j::parse(text, pj, pe));
    j::Value splash_obj;
    JAGE_CHECK(j::parse(R"({"background_color":[26,36,60],"progress_color":[242,179,61,255]})", splash_obj, pe));
    j::Value* settings = pj.find("settings");
    JAGE_CHECK(settings != nullptr && settings->type() == j::Type::Object);
    settings->set("splash", std::move(splash_obj));
    JAGE_CHECK(p::write_text(pj_path, j::write(pj) + "\n"));

    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    bool logged_bg = false, logged_prog = false;
    for (const ed::ConsoleEntry& entry : s.console()) {
        if (entry.message.find("background_color") != std::string::npos && entry.message.find("0..1") != std::string::npos) logged_bg = true;
        if (entry.message.find("progress_color") != std::string::npos && entry.message.find("0..1") != std::string::npos) logged_prog = true;
    }
    JAGE_CHECK(logged_bg && logged_prog);
    const auto got = s.run("splash.get");
    JAGE_CHECK(got.ok && got.value.find("valid") != nullptr && !got.value.find("valid")->as_bool());
    JAGE_CHECK(!s.run("splash.set", obj({{"field", j::Value("progress_color")}, {"value", j::Value(j::Array{j::Value(242), j::Value(179), j::Value(61), j::Value(255)})}})).ok);
}

JAGE_TEST(commands, environment_inspector_and_command_show_effective_environment) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root = temp_project("env-effective");
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("night")}})).ok);

    auto panel = ed::make_panel("inspector");
    auto inspector_text = [&](const char* name) {
        jage::ui::Document doc;
        panel->build(s, doc.root());
        jage::ui::Element* el = doc.root().find(name);
        return el != nullptr ? el->text() : std::string();
    };
    auto set_env = [&](const char* field, j::Value v) {
        return s.run("environment.set", obj({{"field", j::Value(field)}, {"value", v}})).ok;
    };

    // Author an Environment singleton in both open scenes
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(set_env("ambient_mode", j::Value("Flat")));
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("night")}})).ok);
    JAGE_CHECK(set_env("ambient_mode", j::Value("Flat")));

    // Active scene (night) wins at equal priority
    {
        const auto g = s.run("environment.get");
        const j::Value* eff = g.ok ? g.value.find("effective") : nullptr;
        JAGE_CHECK(eff != nullptr && eff->find("scene") != nullptr && eff->find("scene")->as_string() == "night");
        JAGE_CHECK(eff != nullptr && eff->find("reason") != nullptr && eff->find("reason")->as_string() == "active scene");
        JAGE_CHECK(eff != nullptr && eff->find("candidates") != nullptr && eff->find("candidates")->as_int() == 2);
        const std::string label = inspector_text("inspector-environment-effective");
        JAGE_CHECK(label.find("In effect: night") != std::string::npos);
    }

    // Switching active scene switches the reported effective environment
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("main")}})).ok);
    {
        const auto g = s.run("environment.get");
        const j::Value* eff = g.ok ? g.value.find("effective") : nullptr;
        JAGE_CHECK(eff != nullptr && eff->find("scene") != nullptr && eff->find("scene")->as_string() == "main");
        const std::string label = inspector_text("inspector-environment-effective");
        JAGE_CHECK(label.find("In effect: main") != std::string::npos);
    }

    // Raising main's priority overrides active night
    JAGE_CHECK(set_env("priority", j::Value(5)));
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("night")}})).ok);
    {
        const auto g = s.run("environment.get");
        const j::Value* eff = g.ok ? g.value.find("effective") : nullptr;
        JAGE_CHECK(eff != nullptr && eff->find("scene") != nullptr && eff->find("scene")->as_string() == "main");
        JAGE_CHECK(eff != nullptr && eff->find("reason") != nullptr && eff->find("reason")->as_string() == "higher priority");
        JAGE_CHECK(eff != nullptr && eff->find("priority") != nullptr && eff->find("priority")->as_int() == 5);
        const std::string label = inspector_text("inspector-environment-effective");
        JAGE_CHECK(label.find("In effect: main") != std::string::npos && label.find("higher priority") != std::string::npos);
    }

    // Entity Environment with higher priority wins and shows In effect on the entity component
    const std::string id = s.run("entity.create", obj({{"name", j::Value("StormEnv")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Environment")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Environment")}, {"field", j::Value("priority")}, {"value", j::Value(10)}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}})).ok);
    {
        const std::string comp_label = inspector_text("inspector-environment-component-effective");
        JAGE_CHECK(comp_label.find("In effect: StormEnv in night") != std::string::npos);
        const auto g = s.run("environment.get");
        const j::Value* eff = g.ok ? g.value.find("effective") : nullptr;
        JAGE_CHECK(eff != nullptr && eff->find("entity") != nullptr && eff->find("entity")->as_string() == "StormEnv");
    }
    // Two at the highest priority: the active scene decided, not the lower one below them
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Environment")}, {"field", j::Value("priority")}, {"value", j::Value(5)}})).ok);
    {
        const auto g = s.run("environment.get");
        const j::Value* eff = g.ok ? g.value.find("effective") : nullptr;
        JAGE_CHECK(eff != nullptr && eff->find("entity") != nullptr && eff->find("entity")->as_string() == "StormEnv");
        JAGE_CHECK(eff != nullptr && eff->find("reason") != nullptr && eff->find("reason")->as_string() == "active scene");
    }
    (void)p::remove_directory(root.path());
}

JAGE_TEST(commands, light_use_main_light_shadow_roundtrips_through_property_set_and_inspector) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root_dir = temp_project("light-main-shadow");
    const std::string& root = root_dir.path();
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const std::string id = s.run("entity.create", obj({{"name", j::Value("Fill")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Light")}})).ok);
    auto light_json = [&] { return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.find("Light")->second; };
    JAGE_CHECK(!light_json().find("use_main_light_shadow")->as_bool());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Light")}, {"field", j::Value("use_main_light_shadow")}, {"value", j::Value(true)}})).ok);
    JAGE_CHECK(light_json().find("use_main_light_shadow")->as_bool());
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *jage::schema::find_type("Light"), "Light", light_json(), nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    doc.set_size(600, 2000);
    JAGE_CHECK(doc.update());
    // a Point light hides the directional field; a Directional one shows it
    JAGE_CHECK(doc.root().find("field-Light-use_main_light_shadow") == nullptr);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Directional")}})).ok);
    doc.root().clear_children();
    ed::build_component_widgets(doc.root(), *jage::schema::find_type("Light"), "Light", light_json(), nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.root().find("field-Light-use_main_light_shadow") != nullptr);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Light")}, {"field", j::Value("use_main_light_shadow")}, {"value", j::Value(false)}})).ok);
    JAGE_CHECK(!light_json().find("use_main_light_shadow")->as_bool());
    JAGE_CHECK(s.run("edit.undo", obj({})).ok && light_json().find("use_main_light_shadow")->as_bool());
    (void)p::remove_directory(root);
}

// a model's import settings: shown with their defaults, set one key at a time through the importer's parser, refused when it is not one
JAGE_TEST(commands, a_models_import_settings_are_read_and_set_through_its_importer) {
    const jage::test::TempDir root_dir = temp_project("import-settings");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")));
    const std::string fbx = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n\tGeometry: 100, \"Geometry::Fold\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,1,0,1\n\t\t}\n"
                            "\t\tPolygonVertexIndex: *6 {\n\t\t\ta: 0,1,-3,1,3,-3\n\t\t}\n\t}\n\tModel: 200, \"Model::Fold\", \"Mesh\" {\n\t}\n}\nConnections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",200,0\n}\n";
    JAGE_CHECK(p::write_text(p::join(root, "assets/models/fold.fbx"), fbx));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    const std::string_view get[] = {"edit", "asset.settings", "--project", root, "path=models/fold.fbx"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, get, res) && res.stdout_text.find("\"normals\": \"import\"") != std::string::npos && res.stdout_text.find("\"smoothing_angle\": 60") != std::string::npos);
    JAGE_CHECK(res.stdout_text.find("\"generate_lods\": true") != std::string::npos);
    const std::string_view levels[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=generate_lods", "value=false"};
    const std::string_view level_report[] = {"edit", "asset.report", "--project", root, "path=models/fold.fbx"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, levels, res) && jage::test::run_process(JAGE_CLI_BINARY, level_report, res) &&
               res.stdout_text.find("\"generate_lods\": false") != std::string::npos);
    const std::string_view set[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=normals", "value=calculate"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, set, res));
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), manifest) && manifest.find("\"normals\": \"calculate\"") != std::string::npos);
    const std::string_view angle[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=smoothing_angle", "value=30"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, angle, res) && jage::test::run_process(JAGE_CLI_BINARY, get, res) && res.stdout_text.find("\"smoothing_angle\": 30") != std::string::npos);
    // lengths and axes: the effective defaults show, a set value lands in the manifest, a bad one is refused with its range
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, get, res) && res.stdout_text.find("\"unit\": \"file\"") != std::string::npos && res.stdout_text.find("\"axes\": \"file\"") != std::string::npos && res.stdout_text.find("\"scale_factor\": 1") != std::string::npos);
    const std::string_view axes[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=axes", "value=z_up"};
    const std::string_view unit[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=unit", "value=m"};
    const std::string_view factor[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=scale_factor", "value=2.5"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, axes, res) && jage::test::run_process(JAGE_CLI_BINARY, unit, res) && jage::test::run_process(JAGE_CLI_BINARY, factor, res));
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), manifest) && manifest.find("\"axes\": \"z_up\"") != std::string::npos && manifest.find("\"unit\": \"m\"") != std::string::npos && manifest.find("\"scale_factor\": 2.5") != std::string::npos);
    const std::string_view zero[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=scale_factor", "value=0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, zero, res, 1) && res.stdout_text.find("above 0") != std::string::npos);
    const std::string_view bad[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=normals", "value=smooth"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad, res, 1) && res.stdout_text.find("is not one of import, calculate, none") != std::string::npos);
    const std::string_view tex_skip[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=textures", "value=skip"};
    const std::string_view tex_remap[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=texture_remap", "value={\"Texture_01.psd\":\"textures/atlas.png\"}"};
    const std::string_view bad_tex[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=textures", "value=drop"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, tex_skip, res) && jage::test::run_process(JAGE_CLI_BINARY, tex_remap, res));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, get, res) && res.stdout_text.find("\"textures\": \"skip\"") != std::string::npos && res.stdout_text.find("\"Texture_01.psd\": \"textures/atlas.png\"") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_tex, res, 1) && res.stdout_text.find("is not one of import, skip") != std::string::npos);
    const std::string_view unknown[] = {"edit", "asset.settings.set", "--project", root, "path=models/fold.fbx", "field=welding", "value=true"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, unknown, res, 1) && res.stdout_text.find("no import setting welding") != std::string::npos);
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), manifest) && manifest.find("smooth\"") == std::string::npos && manifest.find("welding") == std::string::npos);
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/crate.json"), R"({"name":"Crate","components":{"MeshRenderer":{"mesh":"14450000000000aa"}}})"));
    const std::string_view why[] = {"edit", "asset.why", "--project", root, "id=14450000000000aa"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, why, res) && res.stdout_text.find("\"count\": 1") != std::string::npos && res.stdout_text.find("entity Crate components.MeshRenderer.mesh") != std::string::npos);
    (void)p::remove_directory(root);
}

JAGE_TEST(commands, material_assets_edit_through_their_schema_type) {
    const jage::test::TempDir root_dir = temp_project("material");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    const std::string file = p::join(root, "assets/materials/smoke.material.json");
    const std::string json = R"({"format":"jage-material","version":2,"name":"smoke","shader":"ParticlesUnlit","schema":"UrpParticleMaterial","properties":{"_Surface":"transparent","_SoftParticlesEnabled":true},"textures":{"_BaseMap":"textures/smoke.png"}})";
    JAGE_CHECK(p::write_file(file, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(json.data()), json.size())));
    p::ProcessResult res;
    const std::string_view get[] = {"edit", "material.get", "--project", root, "path=materials/smoke.material.json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, get, res) && res.stdout_text.find("UrpParticleMaterial") != std::string::npos && res.stdout_text.find("textures/smoke.png") != std::string::npos);
    const std::string_view set[] = {"edit", "material.set", "--project", root, "path=materials/smoke.material.json", "field=_SoftParticlesFarFadeDistance", "value=2.5"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, set, res));
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && std::erase(text, ' ') >= 0 && text.find("\"_SoftParticlesFarFadeDistance\":2.5") != std::string::npos && text.find("\"_SoftParticlesEnabled\":true") != std::string::npos);
    const std::string_view mode[] = {"edit", "material.set", "--project", root, "path=materials/smoke.material.json", "field=_ColorMode", "value=overlay"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, mode, res) && p::read_text(file, text) && text.find("\"overlay\"") != std::string::npos);
    // what the schema type refuses never reaches the file: an unknown enum name, a range, an unknown property
    const std::string_view bad_enum[] = {"edit", "material.set", "--project", root, "path=materials/smoke.material.json", "field=_ColorMode", "value=sparkle"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_enum, res, 1) && res.stdout_text.find("refused") != std::string::npos);
    const std::string_view bad_range[] = {"edit", "material.set", "--project", root, "path=materials/smoke.material.json", "field=_Cutoff", "value=4"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_range, res, 1));
    const std::string_view unknown[] = {"edit", "material.set", "--project", root, "path=materials/smoke.material.json", "field=_ClearCoat", "value=true"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, unknown, res, 1) && res.stdout_text.find("no property _ClearCoat") != std::string::npos);
    JAGE_CHECK(p::read_text(file, text) && text.find("sparkle") == std::string::npos && text.find("_ClearCoat") == std::string::npos);
    // a terrain's layer through its dotted path
    const std::string tfile = p::join(root, "assets/materials/ground.material.json");
    const std::string tjson = R"({"format":"jage-material","version":2,"name":"ground","shader":"TerrainLit","schema":"UrpTerrainMaterial","properties":{"layers":[{"m_TileSize":[4,4]},{"m_TileSize":[8,8]}]},"textures":{}})";
    JAGE_CHECK(p::write_file(tfile, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tjson.data()), tjson.size())));
    const std::string_view tile[] = {"edit", "material.set", "--project", root, "path=materials/ground.material.json", "field=layers.1.m_TileSize", "value=[12,6]"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, tile, res) && p::read_text(tfile, text) && text.find("12") != std::string::npos && text.find("8") == std::string::npos);
    // the water's block: its own schema type
    const std::string efile = p::join(root, "assets/materials/lake.material.json");
    const std::string ejson = R"({"format":"jage-material","version":2,"name":"lake","shader":"JAGE/Water","schema":"JageWaterMaterial","properties":{"_Clarity":3},"textures":{}})";
    JAGE_CHECK(p::write_file(efile, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ejson.data()), ejson.size())));
    const std::string_view eget[] = {"edit", "material.get", "--project", root, "path=materials/lake.material.json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, eget, res) && res.stdout_text.find("JageWaterMaterial") != std::string::npos);
    const std::string_view emode[] = {"edit", "material.set", "--project", root, "path=materials/lake.material.json", "field=_Kind", "value=River"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, emode, res) && p::read_text(efile, text) && text.find("River") != std::string::npos);
    const std::string_view ebad[] = {"edit", "material.set", "--project", root, "path=materials/lake.material.json", "field=_Smoothness", "value=0.5"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ebad, res, 1));
    (void)p::remove_directory(root);
}

JAGE_TEST(commands, multiplayer_play_runs_a_server_and_clients_behind_the_network_simulator) {
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    const jage::test::TempDir netplay_dir = temp_project("netplay");
    JAGE_CHECK(s.open_project(netplay_dir.path(), error));
    ed::CommandResult r = s.run("net.play", obj({{"clients", j::Value(2.0)}, {"profile", j::Value("d21")}, {"content", j::Value("sea")}}));
    JAGE_CHECK(r.ok && s.playing() && s.net_play() != nullptr && r.value.find("clients")->as_array().size() == 2);
    JAGE_CHECK(!s.run("net.play", obj({{"content", j::Value("sea")}})).ok && !s.run("net.play", obj({{"profile", j::Value("nope")}})).ok);
    for (int i = 0; i < 300; ++i) s.tick(1.0f / 30.0f);  // ten seconds behind 100 ms round trip and 2 percent loss
    r = s.run("net.status");
    JAGE_CHECK(r.ok && r.value.find("server")->find("in_game")->as_int() == 2 && r.value.find("server")->find("ghosts")->as_int() > 0);
    JAGE_CHECK(r.value.find("server")->find("types")->as_array().size() > 0);
    JAGE_CHECK(r.value.find("server")->find("inputs_missing")->is_number() && r.value.find("server")->find("inputs_neutral")->is_number());
    for (const j::Value& c : r.value.find("clients")->as_array()) {
        JAGE_CHECK(c.find("synchronised")->as_bool() && c.find("ghosts")->as_int() > 0 && c.find("rtt_ms")->as_double() > 80);
        for (const char* key : {"command_slack", "lead_ticks", "skipped_ticks", "reconcile_skipped", "ticks_unsent", "clock_error_ticks", "clock_placements", "clock_margin_ticks", "step_pairs", "clock_unlocked_frames", "clock_placement_ticks"})
            JAGE_CHECK(c.find(key) != nullptr && c.find(key)->is_number());
        JAGE_CHECK(c.find("clock_locked") != nullptr && c.find("clock_locked")->type() == j::Type::Bool);
        JAGE_CHECK(c.find("link")->find("profile")->as_string() == "d21" && c.find("link")->find("lost")->as_int() > 0);
    }
    // the correction table: the server's pushes correct both ships, net.status names the top fields, reset clears the table after printing it
    JAGE_CHECK(!r.value.find("clients")->as_array()[0].find("corrected_fields")->as_array().empty());
    r = s.run("net.corrections", obj({{"reset", j::Value(true)}}));
    JAGE_CHECK(r.ok && r.value.find("reset")->as_bool() && r.value.find("clients")->as_array().size() == 2);
    for (const j::Value& c : r.value.find("clients")->as_array()) {
        std::int64_t first = 0;
        for (const j::Value& row : c.find("rows")->as_array()) first += row.find("first")->as_int();
        JAGE_CHECK(first > 0 && first == c.find("corrected_ghosts")->as_int() && c.find("rows")->as_array()[0].find("type")->as_string() == "sea.ship");
        JAGE_CHECK(c.find("table")->as_string().find("sea.ship") != std::string::npos);
    }
    r = s.run("net.corrections", obj({{"client", j::Value(1.0)}}));
    JAGE_CHECK(r.ok && r.value.find("clients")->as_array().size() == 1 && r.value.find("clients")->as_array()[0].find("rows")->as_array().empty());
    JAGE_CHECK(!s.run("net.corrections", obj({{"client", j::Value(5.0)}})).ok);
    // the replication inspector: the server's ghosts, one ghost with each connection's view of it
    r = s.run("net.inspect");
    JAGE_CHECK(r.ok && r.value.find("world")->as_string() == "server" && !r.value.find("ghosts")->as_array().empty());
    JAGE_CHECK(r.value.find("world_space") != nullptr && r.value.find("scene_origin") != nullptr && r.value.find("origin_shifts") != nullptr);
    const std::string ghost = r.value.find("ghosts")->as_array()[0].find("entity")->as_string();
    r = s.run("net.inspect", obj({{"entity", j::Value(ghost)}}));
    JAGE_CHECK(r.ok && r.value.find("version")->as_int() > 0 && r.value.find("enabled")->as_bool() && r.value.find("connections")->as_array().size() == 2);
    JAGE_CHECK(r.value.find("connections")->as_array()[0].find("state")->as_string() == "live" && r.value.find("connections")->as_array()[0].find("acked_tick")->as_int() > 0);
    JAGE_CHECK(!s.run("net.inspect", obj({{"entity", j::Value("999999:1")}})).ok);
    // the viewport and the play commands see the picked world
    jage::ecs::World* server = s.world();
    r = s.run("net.view", obj({{"world", j::Value(0.0)}}));
    JAGE_CHECK(r.ok && r.value.find("view")->as_string() == "client 1" && s.world() != server);
    r = s.run("net.inspect");
    JAGE_CHECK(r.ok && r.value.find("world")->as_string() == "client" && !r.value.find("ghosts")->as_array().empty());
    JAGE_CHECK(r.value.find("ghosts")->as_array()[0].find("enabled")->as_bool());
    JAGE_CHECK(!s.run("net.view", obj({{"world", j::Value(5.0)}})).ok);
    JAGE_CHECK(s.run("net.view", obj({{"world", j::Value("server")}})).ok && s.world() == server);
    // the simulator changes while playing; players join and leave
    r = s.run("net.simulate", obj({{"client", j::Value(1.0)}, {"loss", j::Value(0.25)}, {"latency_ms", j::Value(80.0)}}));
    JAGE_CHECK(r.ok && r.value.find("clients")->as_array()[1].find("link")->find("profile")->as_string() == "d21 (custom)");
    r = s.run("net.client", obj({{"op", j::Value("add")}, {"profile", j::Value("lan")}}));
    JAGE_CHECK(r.ok && r.value.find("clients")->as_array().size() == 3);
    for (int i = 0; i < 90; ++i) s.tick(1.0f / 30.0f);
    r = s.run("net.status");
    JAGE_CHECK(r.value.find("server")->find("in_game")->as_int() == 3 && r.value.find("clients")->as_array()[2].find("synchronised")->as_bool());
    JAGE_CHECK(r.value.find("server")->find("world_space") != nullptr && r.value.find("clients")->as_array()[0].find("origin_shifts") != nullptr);
    JAGE_CHECK(s.run("net.client", obj({{"op", j::Value("remove")}, {"client", j::Value(0.0)}})).ok);
    // sim.step ticks the shared clock: the server runs exactly those ticks, paused afterwards
    const std::int64_t before = s.run("net.status").value.find("server")->find("tick")->as_int();
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(3.0)}})).ok && s.paused());
    JAGE_CHECK(s.run("net.status").value.find("server")->find("tick")->as_int() == before + 3);
    JAGE_CHECK(!s.run("sim.run", obj({{"steps", j::Value(5.0)}})).ok);
    JAGE_CHECK(s.run("play.stop").ok && !s.playing() && s.net_play() == nullptr);
}

JAGE_TEST(commands, geo_commands_and_the_play_mode_floating_origin) {
    namespace g = jage::core::geo;
    ed::Session s;
    s.autosave_enabled = false;
    ed::CommandResult r = s.run("geo.convert", obj({{"lat", j::Value(33.3)}, {"lon", j::Value(44.4)}, {"height", j::Value(6000.0)}}));
    const jage::core::Vec3d e = g::to_ecef({33.3, 44.4, 6000});
    JAGE_CHECK(r.ok && r.value.find("ecef")->as_array()[0].as_double() == e.x && r.value.find("tile")->find("rows")->as_int() == 18000);
    r = s.run("geo.convert", obj({{"x", j::Value(e.x)}, {"y", j::Value(e.y)}, {"z", j::Value(e.z)}}));
    JAGE_CHECK(r.ok && std::fabs(r.value.find("geodetic")->find("lat")->as_double() - 33.3) < 1e-12);
    JAGE_CHECK(!s.run("geo.convert", obj({{"lat", j::Value(95.0)}, {"lon", j::Value(0.0)}})).ok);
    r = s.run("geo.inverse", obj({{"lat1", j::Value(54.5)}, {"lon1", j::Value(10.5)}, {"lat2", j::Value(54.6)}, {"lon2", j::Value(10.7)}}));
    JAGE_CHECK(r.ok && r.value.find("geodesic")->find("distance")->as_double() == g::geodesic_inverse(54.5, 10.5, 54.6, 10.7).s12 && r.value.find("rhumb") != nullptr);
    r = s.run("geo.direct", obj({{"lat", j::Value(54.5)}, {"lon", j::Value(10.5)}, {"azimuth", j::Value(90.0)}, {"distance", j::Value(200000.0)}}));
    JAGE_CHECK(r.ok && r.value.find("lon")->as_double() == g::geodesic_direct(54.5, 10.5, 90, 200000).lon2);
    r = s.run("geo.direct", obj({{"lat", j::Value(54.5)}, {"lon", j::Value(10.5)}, {"azimuth", j::Value(45.0)}, {"distance", j::Value(1e5)}, {"rhumb", j::Value(true)}}));
    JAGE_CHECK(r.ok && r.value.find("lat")->as_double() == g::rhumb_direct(54.5, 10.5, 45, 1e5).lat2);
    r = s.run("geo.horizon", obj({{"height", j::Value(20.0)}, {"target_height", j::Value(10.0)}}));
    JAGE_CHECK(r.ok && r.value.find("radar_horizon")->as_double() == g::radar_horizon(20, 10) && r.value.find("k")->as_double() == 4.0 / 3.0);
    JAGE_CHECK(!s.run("geo.horizon", obj({{"height", j::Value(20.0)}, {"k", j::Value(-1.0)}})).ok);
    r = s.run("geo.los", obj({{"lat1", j::Value(54.5)}, {"lon1", j::Value(10.5)}, {"h1", j::Value(20.0)}, {"lat2", j::Value(54.5)}, {"lon2", j::Value(11.2)}, {"h2", j::Value(10.0)}}));
    JAGE_CHECK(r.ok && !r.value.find("visible")->as_bool() && r.value.find("clearance")->as_double() < 0);
    r = s.run("geo.tile", obj({{"lat", j::Value(54.55)}, {"lon", j::Value(10.5)}, {"rows", j::Value(1800.0)}}));
    JAGE_CHECK(r.ok && r.value.find("row")->as_int() == 1445);
    // geo.place: an undoable WorldPosition from latitude, longitude, height and heading
    const jage::test::TempDir root_dir = temp_project("geo");
    const std::string& root = root_dir.path();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const std::string ship = s.run("entity.create", obj({{"name", j::Value("Ship")}})).value.find("created")->as_string();
    const std::string far = s.run("entity.create", obj({{"name", j::Value("Far")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(ship)}, {"type", j::Value("Transform")}})).ok && s.run("component.add", obj({{"id", j::Value(far)}, {"type", j::Value("Transform")}})).ok);
    r = s.run("geo.place", obj({{"id", j::Value(ship)}, {"lat", j::Value(54.5)}, {"lon", j::Value(10.5)}, {"heading", j::Value(90.0)}}));
    JAGE_CHECK(r.ok);
    const jage::scene::Entity* placed = s.active()->doc->find(jage::scene::LocalId::parse(ship));
    JAGE_CHECK(placed != nullptr && placed->components.count("WorldPosition") == 1);
    JAGE_CHECK(placed->components.at("WorldPosition").find("ecef")->as_array()[2].as_double() == g::to_ecef({54.5, 10.5, 0}).z);
    const g::GeodesicDirect east = g::geodesic_direct(54.5, 10.5, 90, 200000);
    JAGE_CHECK(s.run("geo.place", obj({{"id", j::Value(far)}, {"lat", j::Value(east.lat2)}, {"lon", j::Value(east.lon2)}})).ok);
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->find(jage::scene::LocalId::parse(far))->components.count("WorldPosition") == 0);
    JAGE_CHECK(s.run("edit.redo").ok && s.active()->doc->find(jage::scene::LocalId::parse(far))->components.count("WorldPosition") == 1);
    JAGE_CHECK(!s.run("geo.origin").ok);  // not playing
    // play mode: the origin starts on the first placed entity, the far one sits 200 km east in float until the origin moves
    JAGE_CHECK(s.run("play.start").ok && s.origin() != nullptr);
    jage::ecs::World& w = *s.world();
    const jage::ecs::Entity far_e = s.play_entity(jage::scene::LocalId::parse(far));
    JAGE_CHECK(far_e.valid() && w.get_read<jage::scene::Transform>(far_e)->position.x > 199000);
    r = s.run("geo.origin", obj({{"focus", j::Value(far)}, {"shift_distance", j::Value(500.0)}}));
    JAGE_CHECK(r.ok && r.value.find("shifts")->as_int() == 0 && r.value.find("shift_distance")->as_double() == 500);
    JAGE_CHECK(s.run("sim.step").ok);
    r = s.run("geo.origin");
    JAGE_CHECK(r.ok && r.value.find("space")->as_string() == "geodetic" && r.value.find("shifts")->as_int() == 1 && r.value.find("shifted_at")->as_int() == 1);
    const jage::schema::Vec3 near_far = w.get_read<jage::scene::Transform>(far_e)->position;
    JAGE_CHECK(std::fabs(near_far.x) < 1e-3f && std::fabs(near_far.y) < 1e-3f && std::fabs(near_far.z) < 1e-3f);
    // a requested position moves it at the next step
    r = s.run("geo.origin", obj({{"lat", j::Value(54.5)}, {"lon", j::Value(10.5)}, {"focus", j::Value("")}}));
    JAGE_CHECK(r.ok && r.value.find("requested")->as_bool());
    JAGE_CHECK(s.run("sim.step").ok && s.run("geo.origin").value.find("shifts")->as_int() == 2);
    JAGE_CHECK(!s.run("geo.origin", obj({{"focus", j::Value("zzzzzz")}})).ok);
    const std::string geo_run = p::join(root, "cache/geo-run");
    JAGE_CHECK(s.run("run.record", obj({{"keyframe_every", j::Value(4.0)}})).ok);
    r = s.run("geo.origin", obj({{"lat", j::Value(east.lat2)}, {"lon", j::Value(east.lon2)}}));
    JAGE_CHECK(r.ok && r.value.find("shifts")->as_int() == 2);
    JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(10.0)}})).ok && s.run("geo.origin").value.find("shifts")->as_int() == 3);
    r = s.run("run.finish", obj({{"out", j::Value(geo_run)}}));
    JAGE_CHECK(r.ok && r.value.find("input_steps")->as_int() == 1);
    const std::string geo_final = r.value.find("final_hash")->as_string();
    s.stop();
    JAGE_CHECK(s.origin() == nullptr);
    r = s.run("run.verify", obj({{"dir", j::Value(geo_run)}}));
    JAGE_CHECK(r.ok && r.value.find("verified")->as_bool() && r.value.find("hash")->as_string() == geo_final);
    {
        jage::platform::ProcessResult out;
        const std::string_view verify[] = {"run", "verify", geo_run};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, verify, out) && out.stdout_text.find("verified: 10 steps") != std::string::npos);
    }
    // played back in play mode: attached to the scene's play world and its floating origin
    r = s.run("run.replay", obj({{"dir", j::Value(geo_run)}, {"play", j::Value(true)}}));
    JAGE_CHECK(r.ok && s.origin() != nullptr && s.run("sim.step", obj({{"count", j::Value(10.0)}})).ok && !s.replay()->diverged());
    JAGE_CHECK(jage::ecs::hash_text(jage::ecs::world_hash(*s.world())) == geo_final);
    s.stop();
    {
        // an origin edit and run.finish without a step: the edit is the trailing entry, verified without the scene
        const std::string geo_empty = p::join(root, "cache/geo-empty");
        JAGE_CHECK(s.run("play.start").ok && s.run("run.record").ok);
        JAGE_CHECK(s.run("geo.origin", obj({{"lat", j::Value(54.6)}, {"lon", j::Value(10.4)}})).ok);
        const std::string held = jage::ecs::hash_text(jage::ecs::world_hash(*s.world()));
        r = s.run("run.finish", obj({{"out", j::Value(geo_empty)}}));
        JAGE_CHECK(r.ok && r.value.find("input_steps")->as_int() == 1 && r.value.find("final_hash")->as_string() == held);
        s.stop();
        r = s.run("run.verify", obj({{"dir", j::Value(geo_empty)}}));
        JAGE_CHECK(r.ok && r.value.find("verified")->as_bool() && r.value.find("hash")->as_string() == held);
        jage::platform::ProcessResult out;
        const std::string_view verify[] = {"run", "verify", geo_empty};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, verify, out) && out.stdout_text.find("verified: 0 steps") != std::string::npos);
    }
    // property.set of the WorldOrigin moves the origin through its request; listeners see one shift
    {
        const std::string origin = s.run("entity.create", obj({{"name", j::Value("Origin")}})).value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(origin)}, {"type", j::Value("WorldOrigin")}})).ok);
        JAGE_CHECK(s.active()->doc->find(jage::scene::LocalId::parse(origin))->components.at("WorldOrigin").find("frame_ecef") != nullptr);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(origin)}, {"type", j::Value("WorldOrigin")}, {"field", j::Value("ecef")}, {"value", [&] {
                                               const jage::core::Vec3d o = g::to_ecef({54.5, 10.5, 0});
                                               j::Array a; a.emplace_back(o.x); a.emplace_back(o.y); a.emplace_back(o.z); return j::Value(std::move(a)); }()}})).ok);
        // an edit of the ecef writes the frame the document is authored in, and the play world keeps it across the move below
        const jage::core::Vec3d authored = g::to_ecef({54.5, 10.5, 0});
        const j::Value& edited = s.active()->doc->find(jage::scene::LocalId::parse(origin))->components.at("WorldOrigin");
        JAGE_CHECK(edited.find("frame_ecef") != nullptr && j::write(*edited.find("frame_ecef")) == j::write(*edited.find("ecef")));
        // Bug: an edit of one axis wrote that axis alone, so a document without a frame got a frame of one axis
        {
            j::Value& stored = s.active()->doc->find(jage::scene::LocalId::parse(origin))->components.at("WorldOrigin");
            stored.set("frame_ecef", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0)}));
            const auto axis = [&](double x) { return s.run("property.set", obj({{"id", j::Value(origin)}, {"type", j::Value("WorldOrigin")}, {"field", j::Value("ecef.0")}, {"value", j::Value(x)}})).ok; };
            JAGE_CHECK(axis(authored.x + 1));
            const auto pair_holds = [&](double x) {
                const j::Value& o = s.active()->doc->find(jage::scene::LocalId::parse(origin))->components.at("WorldOrigin");
                return j::write(*o.find("frame_ecef")) == j::write(*o.find("ecef")) && o.find("ecef")->as_array()[0].as_double() == x;
            };
            JAGE_CHECK(pair_holds(authored.x + 1) && axis(authored.x) && pair_holds(authored.x));
        }
        JAGE_CHECK(s.run("play.start").ok && s.origin() != nullptr);
        jage::geo::FloatingOrigin& fo = *s.origin();
        JAGE_CHECK(fo.entity() == s.play_entity(jage::scene::LocalId::parse(origin)));
        struct Seen { int shifts = 0, restores = 0; static void on(const jage::geo::OriginShift& sh, void* u) { auto& c = *static_cast<Seen*>(u); (sh.restored ? c.restores : c.shifts)++; } } seen;
        (void)fo.add_listener(&Seen::on, &seen);
        const jage::core::Vec3d target = g::to_ecef({east.lat2, east.lon2, 0});
        j::Array a;
        a.emplace_back(target.x);
        a.emplace_back(target.y);
        a.emplace_back(target.z);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(origin)}, {"type", j::Value("WorldOrigin")}, {"field", j::Value("ecef")}, {"value", j::Value(std::move(a))}})).ok);
        JAGE_CHECK(fo.state().requested && fo.state().shifts == 0);  // a request, not a direct write
        JAGE_CHECK(s.run("sim.step").ok);
        JAGE_CHECK(seen.shifts == 1 && seen.restores == 0 && fo.state().shifts == 1 && fo.state().ecef.x == target.x);
        jage::ecs::World& pw = *s.world();
        const jage::scene::SceneOrigin* stamped = pw.get_read<jage::scene::SceneOrigin>(fo.entity());
        JAGE_CHECK(stamped != nullptr && stamped->frame_ecef.x == authored.x && stamped->frame_ecef.y == authored.y && stamped->frame_ecef.z == authored.z);
        const g::LocalFrame frame = fo.frame();
        int roots = 0;
        jage::ecs::Query roots_q(pw, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::geo::WorldPosition>(), jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
        for (jage::ecs::ChunkView& v : roots_q.chunks()) {
            const auto pos = v.get_read<jage::geo::WorldPosition>();
            const auto tr = v.get_read<jage::scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const jage::schema::Vec3 expect = jage::geo::to_render(frame, pos[i].ecef);
                JAGE_CHECK(tr[i].position.x == expect.x && tr[i].position.y == expect.y && tr[i].position.z == expect.z);
                ++roots;
            }
        }
        JAGE_CHECK(roots == 2);
        // the far ship sits on the new origin, the near one 200 km west of it
        JAGE_CHECK(std::fabs(pw.get_read<jage::scene::Transform>(s.play_entity(jage::scene::LocalId::parse(far)))->position.x) < 1e-3f);
        JAGE_CHECK(pw.get_read<jage::scene::Transform>(s.play_entity(jage::scene::LocalId::parse(ship)))->position.x < -199000.0f);
        s.stop();
    }
    // a scene without geodetic entities plays without a floating origin
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("local")}})).ok && s.run("play.start").ok && s.origin() == nullptr);
    JAGE_CHECK(!s.run("geo.origin").ok);
    s.stop();
    // a Flat scene plays under a flat floating origin at (0,0,0) and accepts x,y,z requests without a geodetic block
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("flat_world")}})).ok);
    const std::string cfg = s.run("entity.create", obj({{"name", j::Value("SpaceConfig")}})).value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(cfg)}, {"type", j::Value("WorldSpaceConfig")}, {"value", obj({{"space", j::Value("Flat")}})}})).ok);
    JAGE_CHECK(s.run("play.start").ok && s.origin() != nullptr);
    r = s.run("geo.origin");
    JAGE_CHECK(r.ok && r.value.find("space")->as_string() == "flat" && r.value.find("geodetic") == nullptr);
    JAGE_CHECK(r.value.find("ecef")->as_array()[0].as_double() == 0.0);
    r = s.run("geo.origin", obj({{"x", j::Value(700000.25)}, {"y", j::Value(1.5)}, {"z", j::Value(-250000.5)}}));
    JAGE_CHECK(r.ok && r.value.find("requested")->as_bool());
    JAGE_CHECK(s.run("sim.step").ok);
    r = s.run("geo.origin");
    JAGE_CHECK(r.ok && r.value.find("shifts")->as_int() == 1 && r.value.find("ecef")->as_array()[0].as_double() == 700000.25 && r.value.find("ecef")->as_array()[2].as_double() == -250000.5);
    s.stop();
    (void)p::remove_directory(root);
}

// Bug: Play dropped the space scene.json names, so an object with a WorldPosition put a flat and a local scene under a geodetic origin
JAGE_TEST(commands, play_places_objects_as_the_space_of_the_scene_says) {
    namespace g = jage::core::geo;
    namespace sc = jage::scene;
    const jage::core::Vec3d stands[] = {g::to_ecef({54.5, 10.5, 0}), g::to_ecef({54.51, 10.52, 0})};
    struct Case { const char* name; std::optional<sc::WorldSpace> says; };
    const Case cases[] = {{"unsaid", {}}, {"local", sc::WorldSpace::Local}, {"flat", sc::WorldSpace::Flat}, {"geodetic", sc::WorldSpace::Geodetic}};
    const jage::test::TempDir root_dir = temp_project("play-space");
    std::string error;
    std::vector<sc::Issue> issues;
    sc::LocalId placed[2];
    {
        sc::Project project;
        JAGE_CHECK(project.open(root_dir.path(), error) && project.add_document("Lamp", "prefab"));
        sc::Document lamp;
        lamp.set_name("Lamp");
        lamp.set_prefab(true);
        lamp.create("Lamp", {}).components["Transform"] = obj({});
        JAGE_CHECK(project.save_document("Lamp", lamp, issues, error));
        for (const Case& c : cases) {
            JAGE_CHECK(project.add_document(c.name, "scene"));
            sc::Document d;
            d.set_name(c.name);
            if (c.says) d.set_space(*c.says);
            for (int i = 0; i < 2; ++i) {
                sc::Entity& e = d.create(i == 0 ? "Quay" : "Ship", {});
                e.components["Transform"] = obj({{"position", j::Value(j::Array{j::Value(5.0 + i), j::Value(0.0), j::Value(0.0)})}});
                e.components["WorldPosition"] = obj({{"ecef", j::Value(j::Array{j::Value(stands[i].x), j::Value(stands[i].y), j::Value(stands[i].z)})}});
                placed[i] = e.id;
            }
            sc::Entity& lit = d.create("Lit", {});
            lit.prefab = std::make_unique<sc::PrefabInstance>();
            lit.prefab->path = project.document("Lamp")->path;
            JAGE_CHECK(project.save_document(c.name, d, issues, error));
        }
        JAGE_CHECK(project.save(error));
    }
    for (const Case& c : cases) {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene(c.name, error) != nullptr && s.run("play.start").ok && s.playing());
        if (!s.playing()) continue;
        const bool under_origin = s.origin() != nullptr;
        const sc::WorldSpace space = under_origin ? s.origin()->state().space : sc::WorldSpace::Local;
        std::printf("    the scene %s plays %s\n", c.name, under_origin ? std::string(sc::world_space_name(space)).c_str() : "without an origin");
        // a scene that names no space stands on the earth by its first WorldPosition
        JAGE_CHECK(under_origin == (c.says != sc::WorldSpace::Local) && space == c.says.value_or(sc::WorldSpace::Geodetic));
        for (int i = 0; i < 2; ++i) {
            const sc::Transform* const t = s.world()->get_read<sc::Transform>(s.play_entity(placed[i]));
            JAGE_CHECK(t != nullptr);
            if (t == nullptr) continue;
            jage::schema::Vec3 wanted{5.0f + static_cast<float>(i), 0, 0};
            if (c.says == sc::WorldSpace::Flat && under_origin) {
                const jage::core::Vec3d from = s.origin()->state().ecef;
                wanted = {static_cast<float>(stands[i].x - from.x), static_cast<float>(stands[i].y - from.y), static_cast<float>(stands[i].z - from.z)};
            } else if (c.says != sc::WorldSpace::Local && under_origin) wanted = jage::geo::to_render(g::enu_frame_at(s.origin()->state().ecef), stands[i]);
            JAGE_CHECK(std::fabs(t->position.x - wanted.x) < 0.01f && std::fabs(t->position.y - wanted.y) < 0.01f && std::fabs(t->position.z - wanted.z) < 0.01f);
        }
        s.stop();
    }
}

// Bug: a scene that only its WorldOrigin makes flat was opened as a geodetic one, and a save wrote that into scene.json
JAGE_TEST(commands, a_scene_that_its_world_origin_makes_flat_stays_flat_through_a_save_and_play) {
    namespace sc = jage::scene;
    const auto metres = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    const jage::test::TempDir root_dir = temp_project("origin-flat");
    std::string error, folder;
    std::vector<sc::Issue> issues;
    sc::LocalId ship;
    {
        sc::Project project;
        JAGE_CHECK(project.open(root_dir.path(), error) && project.add_document("harbour", "scene"));
        sc::Document d;
        d.set_name("harbour");
        d.create("Quay", {}).components["WorldOrigin"] = obj({{"$v", j::Value(std::int64_t{2})}, {"ecef", metres(1000, 0, -500)}, {"frame_ecef", metres(1000, 0, -500)}, {"space", j::Value("Flat")}});
        sc::Entity& e = d.create("Ship", {});
        e.components["Transform"] = obj({});
        e.components["WorldPosition"] = obj({{"ecef", metres(1200.5, 3, -450.25)}});
        ship = e.id;
        JAGE_CHECK(project.save_document("harbour", d, issues, error) && project.save(error) && project.scene_path("harbour", "", folder, error));
    }
    for (const bool again : {false, true}) {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene("harbour", error) != nullptr && s.active()->doc->space() == sc::WorldSpace::Flat);
        if (!again) JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(ship.str())}, {"type", j::Value("Camera")}})).ok && s.run("scene.save").ok);
        const std::string scene = read(p::join(folder, "scene.json"));
        JAGE_CHECK(scene.find("harbour") != std::string::npos && scene.find("geodetic") == std::string::npos);
        JAGE_CHECK(s.run("play.start").ok && s.playing() && s.origin() != nullptr);
        if (!s.playing() || s.origin() == nullptr) continue;
        const sc::Transform* const t = s.world()->get_read<sc::Transform>(s.play_entity(ship));
        JAGE_CHECK(s.origin()->state().space == sc::WorldSpace::Flat && t != nullptr && t->position.x == 200.5f && t->position.y == 3.0f && t->position.z == 49.75f);
        s.stop();
    }
}

// script.new writes a name into source code: anything but an identifier is refused and no file is written.
JAGE_TEST(commands, script_new_refuses_a_name_that_is_not_an_identifier) {
    const jage::test::TempDir root_dir = temp_project("script-name");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error));
    for (const char* name : {"X{} struct Y", "A\nB", "../Escape", "9Lives", ""}) {
        for (const char* kind : {"cs", "cpp", "graph"}) {
            const ed::CommandResult r = s.run("script.new", obj({{"kind", j::Value(kind)}, {"name", j::Value(name)}}));
            JAGE_CHECK(!r.ok && r.error.find("a script name is an identifier") != std::string::npos);
        }
    }
    std::vector<p::FileInfo> files;
    JAGE_CHECK(!p::list_directory(p::join(root_dir.path(), "source"), files) || files.empty());
    JAGE_CHECK(!p::exists(p::join(root_dir.path(), "Escape.cs")) && s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Good_1")}})).ok);
}

// build.layout and build.estimate take a platform name, never a path below or above <project>/builds.
JAGE_TEST(commands, build_commands_refuse_a_platform_that_is_a_path) {
    const jage::test::TempDir root_dir = temp_project("build-platform");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error));
    for (const char* command : {"build.layout", "build.estimate", "build.ship", "build.run"})
        for (const char* platform : {"../../../somewhere", "macos/../..", "a\\b", ""}) {
            const ed::CommandResult r = s.run(command, obj({{"platform", j::Value(platform)}}));
            JAGE_CHECK(!r.ok && r.error.find("platform: an exporter's name") != std::string::npos);
        }
}

JAGE_TEST(mcp, rendering_edits_through_the_cli_and_mcp_share_the_project_layer) {
    const auto root = temp_project("rendering-twins");
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "rendering.set", "--project", root.path(), "key=gi.bounce", "value=vertex"}, result, 0));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error));
    const auto field = [&] {
        const auto* renderer = s.project()->settings().find("renderer");
        return renderer != nullptr && renderer->find("gi_bounce") != nullptr ? renderer->find("gi_bounce")->as_string() : std::string();
    };
    JAGE_CHECK(field() == "vertex");
    ed::McpServer server(s);
    const auto answer = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"rendering.set","arguments":{"key":"gi.bounce","value":"pixel"}}})");
    JAGE_CHECK(answer.find("\"isError\":true") == std::string::npos && field() == "pixel");
    JAGE_CHECK(s.run("edit.undo").ok && field() == "vertex");
}

// Every editor tool has a class on the debug channel, and every class names a tool of the jage binary.
JAGE_TEST(mcp, every_editor_tool_has_a_channel_class) {
    for (const ed::EditorCommand& c : ed::editor_commands()) {
        if (c.name.starts_with("keytest.")) continue;  // of these tests alone
        const bool classified = ed::channel_class(c.name) != ed::ChannelClass::None;
        if (!classified) std::printf("    no channel class: %.*s\n", static_cast<int>(c.name.size()), c.name.data());
        JAGE_CHECK(classified);
    }
    p::Process proc;
    const std::string_view args[] = {"mcp"};
    JAGE_CHECK(proc.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
    std::string out;
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}\n") && proc.read_until(out, "\n", 30000));
    proc.close_stdin();
    JAGE_CHECK(proc.wait(10000) == 0);
    j::Value v;
    j::ParseError perr;
    JAGE_CHECK(j::parse(out.substr(0, out.find('\n')), v, perr) && v.find("result") != nullptr);
    std::set<std::string> listed;
    if (const j::Value* r = v.find("result"); r != nullptr && r->find("tools") != nullptr)
        for (const j::Value& t : r->find("tools")->as_array()) listed.insert(t.find("name")->as_string());
    JAGE_CHECK(listed.contains("game.pick") && ed::channel_class("game.pick") == ed::ChannelClass::Open);
    // a library this binary does not link classes its own commands beside them, and its tests check them (manual 14, "Extensions")
    std::set<std::string, std::less<>> linked;
    for (const ed::EditorCommand& c : ed::editor_commands()) linked.emplace(c.name);
    for (const std::string_view t : ed::classified_tools()) linked.emplace(t);
    for (const auto* name : {"camera.rig", "character.add", "character.volume"})
        JAGE_CHECK(listed.contains(name) && ed::channel_class(name) == ed::ChannelClass::Checked);
    std::size_t editor_tools = 0;
    for (const std::string& name : listed) {
        if (name.starts_with("cli.")) { JAGE_CHECK(ed::channel_class(name) == ed::ChannelClass::Full); continue; }
        if (!linked.contains(name)) continue;
        ++editor_tools;
        if (ed::channel_class(name) == ed::ChannelClass::None) std::printf("    no channel class: %s\n", name.c_str());
        JAGE_CHECK(ed::channel_class(name) != ed::ChannelClass::None);
    }
    for (const std::string_view t : ed::classified_tools()) {
        if (!listed.contains(std::string(t))) std::printf("    classified but not a tool: %.*s\n", static_cast<int>(t.size()), t.data());
        JAGE_CHECK(listed.contains(std::string(t)));
    }
    JAGE_CHECK(editor_tools == ed::classified_tools().size());
    JAGE_CHECK(ed::channel_class("a.tool.nobody.classified") == ed::ChannelClass::None && !ed::full_surface_reason("a.tool.nobody.classified", obj({})).empty());
}

namespace {
struct EchoHandler final : jage::debug::Handler {
    [[nodiscard]] std::string handle(std::string_view line) override { return std::string(line); }
    [[nodiscard]] bool initialized() const override { return true; }
};
struct ChannelPump {
    explicit ChannelPump(jage::debug::Channel& c) : channel(c), thread([this] { while (!stop.load()) { channel.pump(); p::sleep_ns(1'000'000); } }) {}
    ~ChannelPump() { stop.store(true); thread.join(); }
    ChannelPump(const ChannelPump&) = delete;
    ChannelPump& operator=(const ChannelPump&) = delete;
    jage::debug::Channel& channel;
    std::atomic<bool> stop{false};
    std::thread thread;
};
}  // namespace

// The editor command debug.targets answers what jage debug targets --json prints for the same directory.
JAGE_TEST(mcp, debug_targets_is_the_twin_of_jage_debug_targets) {
    const jage::test::TempDir tmp("mcp-debug-targets");
    // the server's folder reached through a link, as /tmp is on macOS
    const std::string link = p::join(tmp.path(), "link"), dir = p::join(link, "debug");
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "real")) && p::create_directory_link("real", link));
    jage::debug::ChannelOptions o;
    o.project = "/projects/twin";
    o.directory = dir;
    o.make_handler = [] { return std::make_unique<EchoHandler>(); };
    jage::debug::Channel channel(std::move(o));
    std::string error;
    JAGE_CHECK(channel.start(error));
    const ChannelPump pump(channel);
    p::ProcessResult cli;
    // an MCP caller's folder is answered by its resolved name
    const std::string resolved = p::resolved_path(dir);
    const std::string_view args[] = {"debug", "targets", "--json", "--dir", resolved};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, cli) && cli.exit_code == 0);
    ed::Session s;
    ed::McpServer server(s, ed::ToolSurface::Full, {{link}, {}});  // its starter lets it read the test's folder (--allow)
    const j::Value call = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
                               {"params", obj({{"name", j::Value("debug.targets")}, {"arguments", obj({{"dir", j::Value(dir)}})}})}});
    const std::string r = server.handle(j::write(call));
    j::Value response, from_mcp, from_cli;
    j::ParseError perr;
    JAGE_CHECK(j::parse(r, response, perr) && response.find("result") != nullptr && r.find("\"isError\":false") != std::string::npos);
    const j::Value* content = response.find("result") != nullptr ? response.find("result")->find("content") : nullptr;
    JAGE_CHECK(content != nullptr && !content->as_array().empty() && j::parse(content->as_array().front().find("text")->as_string(), from_mcp, perr));
    JAGE_CHECK(j::parse(cli.stdout_text, from_cli, perr) && from_cli.find("targets") != nullptr && from_cli.find("targets")->as_array().size() == 1);
    const std::string cli_text = j::write(from_cli), mcp_text = j::write(from_mcp);
    const bool same = cli_text == mcp_text, named = cli_text.find("/projects/twin") != std::string::npos;
    const bool cli_live = cli_text.find("\"problem\"") == std::string::npos, mcp_live = mcp_text.find("\"problem\"") == std::string::npos;
    if (!same || !named || !cli_live || !mcp_live) std::printf("    cli: %s\n    mcp: %s\n", cli_text.c_str(), mcp_text.c_str());
    JAGE_CHECK(cli_live);
    JAGE_CHECK(mcp_live);
    JAGE_CHECK(named);
    JAGE_CHECK(same);
    JAGE_CHECK(p::exists(channel.discovery_file()));
    JAGE_CHECK(ed::channel_class("debug.targets") == ed::ChannelClass::Full);
}

// The windowed editor's channel is the restricted one unless its command line holds --attach.
JAGE_TEST(mcp, only_an_explicit_attach_gives_the_editor_channel_the_full_surface) {
    const std::string_view none[] = {"project"};
    const std::string_view file_only[] = {"project", "--attach-file", "/tmp/a.json"};
    const std::string_view headless_file[] = {"project", "--headless", "--attach-file", "a.json", "--log", "x.log"};
    const std::string_view attach[] = {"project", "--attach"};
    const std::string_view attach_and_file[] = {"project", "--headless", "--attach", "--attach-file", "a.json"};
    const std::string_view attach_as_file_name[] = {"project", "--attach-file", "--attach"};
    JAGE_CHECK(ed::attach_surface(attach_as_file_name) == ed::ToolSurface::Channel);
    JAGE_CHECK(ed::attach_surface({}) == ed::ToolSurface::Channel && ed::attach_surface(none) == ed::ToolSurface::Channel);
    JAGE_CHECK(ed::attach_surface(file_only) == ed::ToolSurface::Channel && ed::attach_surface(headless_file) == ed::ToolSurface::Channel);
    JAGE_CHECK(ed::attach_surface(attach) == ed::ToolSurface::Full && ed::attach_surface(attach_and_file) == ed::ToolSurface::Full);
}

// resources/read serves the .md files of docs/manual and docs/api that resources/list names, nothing else under the docs root.
JAGE_TEST(mcp, resources_read_serves_only_the_listed_documents) {
    ed::Session s;
    ed::McpServer server(s);
    server.docs_root = JAGE_REPO_ROOT;
    const auto read_uri = [&](const char* uri) { return server.handle(std::string(R"({"jsonrpc":"2.0","id":1,"method":"resources/read","params":{"uri":")") + uri + "\"}}"); };
    JAGE_CHECK(read_uri("jage://docs/manual/44-debug.md").find("Debug channel") != std::string::npos);
    for (const char* uri : {"jage://AGENTS.md", "jage://CMakeLists.txt", "jage://docs/manual/../../AGENTS.md", "jage://docs/manual/00-index.md/../../../AGENTS.md", "jage:///etc/hosts", "jage://docs/api/Jage.Api.g.cs"}) {
        const std::string r = read_uri(uri);
        if (r.find("unknown resource") == std::string::npos) std::printf("    served: %s\n", uri);
        JAGE_CHECK(r.find("unknown resource") != std::string::npos);
    }
}

JAGE_TEST(mcp, the_stdio_server_speaks_json_rpc_and_runs_editor_commands) {
    // in-process protocol, its starter letting the callers write the test's folder (--allow)
    const jage::test::TempDir allowed("mcp-stdio");
    ed::Session s;
    s.autosave_enabled = false;
    ed::McpServer server(s, ed::ToolSurface::Full, {{allowed.path()}, {}});
    std::string r = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})");
    JAGE_CHECK(r.find("\"protocolVersion\"") != std::string::npos && r.find("\"serverInfo\"") != std::string::npos && r.find('\n') == std::string::npos && server.initialized());
    JAGE_CHECK(server.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").empty());
    r = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    if (r.find("\"required\":[\"name\"]") == std::string::npos) std::printf("    %s\n", r.substr(0, 400).c_str());
    JAGE_CHECK(r.find("\"name\":\"entity.create\"") != std::string::npos && r.find("\"inputSchema\"") != std::string::npos && r.find("\"required\":[\"name\"]") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"entity.create","arguments":{"name":"X"}}})");
    JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("no project") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":4,"method":"nope"})");
    JAGE_CHECK(r.find("-32601") != std::string::npos);
    r = server.handle("{not json");
    JAGE_CHECK(r.find("-32700") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"play.status","arguments":{}}})");
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("playing") != std::string::npos);
    // the time domain's tools: the clock's status without play mode, stepping refused
    r = server.handle(R"({"jsonrpc":"2.0","id":51,"method":"tools/call","params":{"name":"sim.status","arguments":{}}})");
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("base_hz") != std::string::npos && r.find("1970-01-01T00:00:00Z") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":52,"method":"tools/call","params":{"name":"sim.configure","arguments":{"hz":100,"epoch":"2026-10-19T00:00:00Z"}}})");
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("2026-10-19T00:00:00Z") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":53,"method":"tools/list"})");
    JAGE_CHECK(r.find("\"name\":\"sim.run\"") != std::string::npos && r.find("\"name\":\"sim.speed\"") != std::string::npos);
    // the geodesy tools
    JAGE_CHECK(r.find("\"name\":\"geo.convert\"") != std::string::npos && r.find("\"name\":\"geo.origin\"") != std::string::npos && r.find("\"name\":\"geo.place\"") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":54,"method":"tools/call","params":{"name":"geo.inverse","arguments":{"lat1":40.639722,"lon1":-73.778889,"lat2":1.359167,"lon2":103.989444}}})");
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("1534762") != std::string::npos);
    // determinism tools: a scenario's hash after 20 steps equals the harness's at any worker count
    r = server.handle(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":20,"workers":2}}})");
    jage::ecs::ScenarioOptions so;
    so.steps = 20;
    so.workers = 3;
    const std::string expected = jage::ecs::hash_text(jage::ecs::run_scenario(*jage::ecs::find_scenario("ecs-churn"), so).back());
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(expected) != std::string::npos);
    // the phases inline or on the pool give the same hash; an unknown execution is refused
    for (const char* call : {R"({"jsonrpc":"2.0","id":61,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":20,"workers":2,"execution":"inline"}}})",
                             R"({"jsonrpc":"2.0","id":62,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":20,"workers":2,"execution":"parallel"}}})"}) {
        r = server.handle(call);
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(expected) != std::string::npos);
    }
    r = server.handle(R"({"jsonrpc":"2.0","id":63,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":2,"execution":"fast"}}})");
    JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("auto, inline or parallel") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"world.determinism","arguments":{"steps":50,"workers":[1,3]}}})");
    JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"identical\": true)") != std::string::npos && r.find("inline, ") != std::string::npos);
    r = server.handle(R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"world.hash","arguments":{}}})");
    JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("not playing") != std::string::npos);
    {
        // snapshot tools without play mode: a scenario run into a file, restored into a new run
        const std::string dir = allowed.child("snapshot");
        JAGE_CHECK(p::create_directories(dir));
        const std::string file = p::join(dir, "multirate.sfsnap");
        std::string esc;
        for (const char c : file) { if (c == '\\' || c == '"') esc += '\\'; esc += c; }
        r = server.handle(R"({"jsonrpc":"2.0","id":81,"method":"tools/call","params":{"name":"world.snapshot","arguments":{"file":")" + esc + R"(","scenario":"multirate","entities":60,"steps":30}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && p::exists(file));
        r = server.handle(R"({"jsonrpc":"2.0","id":82,"method":"tools/call","params":{"name":"world.restore","arguments":{"file":")" + esc + R"(","steps":20}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("multirate") != std::string::npos && r.find(R"(\"step\": 50)") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":83,"method":"tools/call","params":{"name":"world.fork","arguments":{"file":")" + esc + R"(","forks":4,"steps":20,"diverge":true}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"distinct_hashes\": 4)") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":84,"method":"tools/call","params":{"name":"world.fork","arguments":{}}})");
        JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("not playing") != std::string::npos);
        (void)p::remove_directory(dir);
    }
    {
        const std::string dir = allowed.child("run");
        std::string esc;
        for (const char c : dir) { if (c == '\\' || c == '"') esc += '\\'; esc += c; }
        r = server.handle(R"({"jsonrpc":"2.0","id":91,"method":"tools/call","params":{"name":"run.record","arguments":{"out":")" + esc +
                          R"(","scenario":"multirate","entities":50,"steps":120,"keyframe_every":50,"inputs":[{"step":30,"op":"create","components":{"MultirateBody":{"px":1}}}]}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"input_steps\": 1)") != std::string::npos && p::exists(p::join(dir, "manifest.json")));
        r = server.handle(R"({"jsonrpc":"2.0","id":105,"method":"tools/call","params":{"name":"run.record","arguments":{"out":")" + esc +
                          R"(/params","scenario":"multirate","entities":20,"steps":30,"params":{"drag":0.02}}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"drag\": 0.02)") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":92,"method":"tools/call","params":{"name":"run.verify","arguments":{"dir":")" + esc + R"("}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"verified\": true)") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":93,"method":"tools/call","params":{"name":"run.replay","arguments":{"dir":")" + esc + R"(","seek":77}}})");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"step\": 77)") != std::string::npos && r.find(R"(\"diverged\": false)") != std::string::npos);
        const std::string data = p::join(dir, "coast.bin");
        JAGE_CHECK(p::write_text(data, "coastline v1"));
        std::string desc;
        for (const char c : data) { if (c == '\\' || c == '"') desc += '\\'; desc += c; }
        const std::string dataset = R"([{"id":"coast","version":"2026.1","licence":"ODbL-1.0","file":")" + desc + R"("}])";
        const std::string run2 = p::join(dir, "with-data");
        std::string esc2;
        for (const char c : run2) { if (c == '\\' || c == '"') esc2 += '\\'; esc2 += c; }
        r = server.handle(R"({"jsonrpc":"2.0","id":96,"method":"tools/call","params":{"name":"run.record","arguments":{"out":")" + esc2 +
                          R"(","scenario":"multirate","entities":20,"steps":40,"datasets":)" + dataset + "}}}");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":97,"method":"tools/call","params":{"name":"run.verify","arguments":{"dir":")" + esc2 + R"(","datasets":)" + dataset + "}}}");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find(R"(\"verified\": true)") != std::string::npos && r.find("host dataset") == std::string::npos);
        JAGE_CHECK(p::write_text(data, "coastline v2"));
        r = server.handle(R"({"jsonrpc":"2.0","id":98,"method":"tools/call","params":{"name":"run.verify","arguments":{"dir":")" + esc2 + R"(","datasets":)" + dataset + "}}}");
        JAGE_CHECK(r.find("\"isError\":false") != std::string::npos && r.find("host dataset coast") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":99,"method":"tools/call","params":{"name":"run.replay","arguments":{"dir":")" + esc2 + R"(","strict":true,"datasets":)" + dataset + "}}}");
        JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("strict") != std::string::npos);
        // strict without datasets cannot compare the recorded host dataset: refused too
        r = server.handle(R"({"jsonrpc":"2.0","id":104,"method":"tools/call","params":{"name":"run.verify","arguments":{"dir":")" + esc2 + R"(","strict":true}}})");
        JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("host dataset coast") != std::string::npos && r.find("not named for comparison") != std::string::npos);
        // counts out of range through MCP: refused before any integer conversion
        for (const char* bad : {"-1", "1e300", "0.5"}) {
            r = server.handle(std::string(R"({"jsonrpc":"2.0","id":100,"method":"tools/call","params":{"name":"run.record","arguments":{"out":")") + esc2 + R"(","scenario":"multirate","steps":)" + bad + "}}}");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("steps: a whole number") != std::string::npos);
            r = server.handle(std::string(R"({"jsonrpc":"2.0","id":101,"method":"tools/call","params":{"name":"run.replay","arguments":{"dir":")") + esc + R"(","seek":)" + bad + "}}}");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("seek: a whole number") != std::string::npos);
            r = server.handle(std::string(R"({"jsonrpc":"2.0","id":102,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":)") + bad + "}}}");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("steps: a whole number") != std::string::npos);
            r = server.handle(std::string(R"({"jsonrpc":"2.0","id":103,"method":"tools/call","params":{"name":"run.record","arguments":{"out":")") + esc2 + R"(","scenario":"multirate","hash_every":)" + bad + "}}}");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos);
        }
        r = server.handle(R"({"jsonrpc":"2.0","id":94,"method":"tools/call","params":{"name":"run.seek","arguments":{"step":5}}})");
        JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("no playback") != std::string::npos);
        r = server.handle(R"({"jsonrpc":"2.0","id":95,"method":"tools/list"})");
        for (const char* tool : {"run.record", "run.finish", "run.replay", "run.seek", "run.verify", "run.input", "run.status"})
            JAGE_CHECK(r.find(std::string("\"name\":\"") + tool + "\"") != std::string::npos);
        (void)p::remove_directory(dir);
    }
    {
        // a scenario run restarts the job pool: refused while a job of the session is running on it
        const bool own_pool = !jage::jobs::started();
        if (own_pool) jage::jobs::start(2);
        JAGE_CHECK(jage::jobs::worker_count() >= 2);
        const unsigned pool_size = jage::jobs::worker_count();
        if (pool_size >= 2) {
            std::atomic<bool> running{false}, release{false};
            jage::jobs::Counter held;
            jage::jobs::run(jage::jobs::JobDesc{"held", "test", [&] { running.store(true); while (!release.load()) {} }, &held, nullptr});
            while (!running.load()) {}  // a second worker steals and runs it
            JAGE_CHECK(jage::jobs::outstanding() >= 1);
            r = server.handle(R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":5}}})");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("job pool is busy") != std::string::npos);
            r = server.handle(R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"world.determinism","arguments":{"steps":5,"workers":[1,2]}}})");
            JAGE_CHECK(r.find("\"isError\":true") != std::string::npos && r.find("job pool is busy") != std::string::npos);
            release.store(true);
            jage::jobs::wait(held);
            JAGE_CHECK(jage::jobs::outstanding() == 0);
            r = server.handle(R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"world.hash","arguments":{"scenario":"ecs-churn","steps":5}}})");
            JAGE_CHECK(r.find("\"isError\":false") != std::string::npos);
            JAGE_CHECK(jage::jobs::started() && jage::jobs::worker_count() == pool_size);  // the session's pool came back with its size
        }
        if (own_pool) jage::jobs::stop();
    }
    // the real process over stdio against a project
    const jage::test::TempDir root_dir = temp_project("mcp");
    const std::string& root = root_dir.path();
    p::Process proc;
    const std::string_view args[] = {"mcp", "--project", root};
    JAGE_CHECK(proc.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
    std::string out;
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && proc.read_until(out, "\n", 10000) && out.find("jage") != std::string::npos);
    out.clear();
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"scene.open\",\"arguments\":{\"name\":\"main\"}}}\n") && proc.read_until(out, "\n", 10000) && out.find("\"isError\":false") != std::string::npos);
    out.clear();
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"entity.create\",\"arguments\":{\"name\":\"Agent\"}}}\n") && proc.read_until(out, "\n", 10000) && out.find("created") != std::string::npos);
    out.clear();
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"scene.save\",\"arguments\":{}}}\n") && proc.read_until(out, "\n", 10000) && out.find("hash") != std::string::npos);
    out.clear();
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"resources/list\"}\n") && proc.read_until(out, "\n", 10000) && out.find("\"resources\"") != std::string::npos);
    out.clear();
    JAGE_CHECK(proc.write("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/list\"}\n") && proc.read_until(out, "\n", 10000) && out.find("\"name\":\"cli.docs\"") != std::string::npos && out.find("\"name\":\"cli.app-icon\"") != std::string::npos && out.find("\"name\":\"cli.shader-precompile\"") != std::string::npos);
    proc.close_stdin();
    JAGE_CHECK(proc.wait(10000) == 0);
    ed::Session check;
    check.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(check.open_project(root, error) && check.open_scene("main", error) != nullptr && check.active()->doc->find_name("Agent") != nullptr);
    (void)p::remove_directory(root);
}

// A client that never ends its first line is dropped once the line holds 16 MiB, before the token is looked at.
JAGE_TEST(attach, a_client_that_never_ends_its_first_line_is_dropped) {
    const jage::test::TempDir dir_tmp("attach-line-io");
    const std::string& dir = dir_tmp.path();
    ed::Session session;
    ed::AttachServer server(session, "", p::join(dir, "attach.json"));
    std::string error;
    JAGE_CHECK(server.start(error));
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
    client.set_timeout(3000);  // the connect waits the budget; a send that blocks this long counts as the server dropping us
    const std::string chunk(std::size_t{1} << 20, 'a');
    bool dropped = false;
    for (int sent = 0; sent < 48 && !dropped; ++sent) {
        if (!client.send_all(chunk)) { dropped = true; break; }
        server.pump();
        std::uint8_t byte[16];
        if (client.wait_readable(0) && client.recv_some(byte) <= 0) dropped = true;
    }
    JAGE_CHECK(dropped);
    (void)p::remove_directory(dir);
}

// An open editor mirrors its console to its log and stdout and serves MCP: an attached client plays, loads the game and stops.
JAGE_TEST(attach, an_attached_client_drives_the_open_editor_and_receives_its_console) {
    std::string assembly;
    if (!jage::test::require_csharp_file("TestGame.dll", assembly)) return;
    const jage::test::TempDir root_dir = temp_project("attach"), dir_tmp("attach-io");
    const std::string& root = root_dir.path();
    const std::string& dir = dir_tmp.path();
    const std::string file = p::join(dir, "attach.json"), log = p::join(dir, "editor.log");
    p::Process editor;
    const std::string_view eargs[] = {"editor", root, "--headless", "--attach", "--attach-file", file, "--log", log, "--log-stdout", "--mcp-allow-read", p::parent_path(assembly)};
    JAGE_CHECK(editor.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, eargs));
    std::string eout;
    JAGE_CHECK(editor.read_until(eout, "jage mcp --attach", 60000) && eout.find(" info editor: opened project demo") != std::string::npos && p::exists(file));
    p::Process client;
    const std::string_view cargs[] = {"mcp", "--attach", file};
    JAGE_CHECK(client.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, cargs));
    const auto esc = [](const std::string& s) { std::string e; for (const char c : s) { if (c == '\\' || c == '"') e += '\\'; e += c; } return e; };
    std::string out;
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") && client.read_until(out, "\"id\":1", 30000) && out.find("protocolVersion") != std::string::npos);
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"));
    out.clear();
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"play.start\",\"arguments\":{}}}\n") && client.read_until(out, "\"id\":2", 30000));
    JAGE_CHECK(out.find("\"isError\":false") != std::string::npos);
    // the game's load streams the script host's console entry to the client
    out.clear();
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"script.load\",\"arguments\":{\"path\":\"" + esc(assembly) + "\",\"kind\":\"cs\"}}}\n"));
    JAGE_CHECK(client.read_until(out, "loaded assembly TestGame", 60000) && out.find("\"method\":\"notifications/message\"") != std::string::npos);
    JAGE_CHECK(client.read_until(out, "\"id\":3", 30000) && out.find("\"isError\":true") == std::string::npos);
    out.clear();
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"play.stop\",\"arguments\":{}}}\n") && client.read_until(out, "play mode stopped", 30000));
    JAGE_CHECK(client.read_until(out, "\"id\":4", 30000) && out.find("\"isError\":false") != std::string::npos);
    // window.quit ends the editor, which ends the bridge
    JAGE_CHECK(client.write("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"window.quit\",\"arguments\":{}}}\n"));
    JAGE_CHECK(editor.wait(60000) == 0 && client.wait(30000) == 0);
    JAGE_CHECK(editor.read_until(eout, "play mode stopped", 5000) && eout.find(" info scripting: loaded assembly TestGame") != std::string::npos);
    const std::string text = read(log);
    JAGE_CHECK(text.find(" info scripting: loaded assembly TestGame") != std::string::npos && text.find(" info play: play mode stopped") != std::string::npos && text.starts_with(std::string(kConsoleHeader) + "\n"));
    JAGE_CHECK(!p::exists(file));  // the discovery file goes with the editor
    (void)p::remove_directory(root);
    (void)p::remove_directory(dir);
}

// Bug: an editor without a window walked the assets folder on its own frames, and a large folder let every attach run out of time.
JAGE_TEST(attach, a_client_attaches_to_an_editor_without_a_window_while_its_first_walk_runs) {
    const jage::test::TempDir root_dir = temp_project("attach-walk"), dir_tmp("attach-walk-io");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")) && p::write_text(p::join(root, "assets/docs/first.json"), "{\"n\": 1}"));
    const jage::test::HangDeadline wait(120);
    std::atomic<bool> go_on{false};
    jage::jobs::Counter held;
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        const bool started = app.init(error) && app.open_project(root, error);  // the server is there before the first frame, as in jage editor
        if (!started) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(started);
        if (!started) return;
        const std::string file = p::join(dir_tmp.path(), "attach.json");
        ed::AttachServer server(s, "", file, ed::ToolSurface::Full);
        JAGE_CHECK(!jage::jobs::started() && server.start(error) && jage::jobs::started());  // the server brings the pool, as in jage editor
        // every worker is taken, so a walk on a job begins and does not end
        for (unsigned i = 0; i < jage::jobs::worker_count(); ++i)
            jage::jobs::run({.name = "held", .fn = [&] { while (!go_on && wait.open()) p::sleep_ns(1'000'000); }, .signal = &held, .top_level = true, .background = true});
        const auto listed = [&] { return s.assets()->find_path("docs/first.json") != nullptr; };
        for (int i = 0; i < 100; ++i) JAGE_CHECK(app.frame(0.016f));  // the watcher looks at the first one, then once a second
        JAGE_CHECK(!listed());
        JAGE_CHECK(!s.asset_walk_ended());
        j::Value d;
        j::ParseError perr;
        p::TcpStream client;
        JAGE_CHECK(j::parse(read(file), d, perr) && d.find("token") != nullptr && client.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
        std::string answer;
        if (d.find("token") != nullptr && client.send_all(j::write_line(obj({{"attach", *d.find("token")}})) + "\n")) {
            while (answer.find('\n') == std::string::npos && wait.open()) {
                JAGE_CHECK(app.frame(0.016f));
                server.pump();
                std::uint8_t chunk[4096];
                if (!client.wait_readable(1)) continue;
                const std::ptrdiff_t n = client.recv_some(chunk);
                if (n <= 0) break;
                answer.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
            }
        }
        JAGE_CHECK(answer.find("true") != std::string::npos && !listed() && !go_on);
        go_on = true;
        while (!listed() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
        JAGE_CHECK(listed());
    }
    jage::jobs::wait(held);
}

// Bug: an index a watcher without a window could not write stayed unwritten until the next save or the close.
JAGE_TEST(attach, an_index_that_did_not_write_is_tried_again) {
    const jage::test::TempDir root_dir = temp_project("attach-index"), dir_tmp("attach-index-io");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")) && p::write_text(p::join(root, "assets/docs/first.json"), "{\"n\": 1}"));
    const std::string index = p::join(root, "cache/index.json");
    const jage::test::HangDeadline wait(120);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(root, error));
    ed::AttachServer server(s, "", p::join(dir_tmp.path(), "attach.json"), ed::ToolSurface::Full);
    JAGE_CHECK(server.start(error));
    const auto told = [&] { std::uint32_t n = 0; for (const ed::ConsoleEntry& e : s.console()) if (e.message.find("asset index was not written") != std::string::npos) n += e.count; return n; };
    const auto frames_until = [&](const auto& there) { while (!there() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); } return there(); };
    JAGE_CHECK(frames_until([&] { return s.assets()->find_path("docs/first.json") != nullptr; }));
    // a folder with a file in it stands where the index goes
    p::FileInfo info;
    JAGE_CHECK((!p::exists(index) || p::remove_file(index)) && p::create_directories(index) && p::write_text(p::join(index, "in-the-way"), "x"));
    s.assets()->index_unwritten();
    JAGE_CHECK(frames_until([&] { return told() != 0; }));
    JAGE_CHECK(p::remove_file(p::join(index, "in-the-way")) && p::remove_empty_directory(index));
    const std::int64_t freed = p::monotonic_ns();
    JAGE_CHECK(frames_until([&] { return p::stat(index, info) && info.size > 0; }));
    std::printf("    told %u times, written %.1f s after its place was free\n", told(), static_cast<double>(p::monotonic_ns() - freed) / 1e9);
    JAGE_CHECK(told() == 1);
    // the whole index of a large project is not written every few seconds onto a disk that is full
    std::vector<std::int64_t> pauses;
    for (std::int64_t pause = 0; pauses.size() < 6;) pauses.push_back((pause = ed::next_index_pause(pause)) / 1'000'000'000);
    JAGE_CHECK((pauses == std::vector<std::int64_t>{5, 10, 20, 40, 60, 60}));
}

// The windowed editor's default channel refuses cli.* and script.load and names --attach; the channel of an editor started with --attach serves them.
JAGE_TEST(attach, the_default_channel_refuses_what_runs_code_and_attach_serves_it) {
    const jage::test::TempDir root_dir = temp_project("attach-surface"), dir_tmp("attach-surface-io");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(root_dir.path(), error) && !jage::core::commands().empty() && session.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult fx = session.run("vfx.add", obj({{"effect", j::Value("splash")}}));
    const ed::CommandResult room = session.run("csg.combine.create", obj({{"name", j::Value("Room")}}));
    JAGE_CHECK(fx.ok && room.ok && fx.value.find("id") != nullptr && room.value.find("created") != nullptr);
    const std::string fx_id = fx.ok ? fx.value.find("id")->as_string() : std::string(), room_id = room.ok ? room.value.find("created")->as_string() : std::string();
    JAGE_CHECK(session.run("csg.brush.create", obj({{"parent", j::Value(room_id)}, {"shape", j::Value("Box")}, {"size", j::Value(j::Array{j::Value(4.0), j::Value(2.0), j::Value(4.0)})}})).ok);
    for (const ed::ToolSurface surface : {ed::ToolSurface::Channel, ed::ToolSurface::Full}) {
        const bool full = surface == ed::ToolSurface::Full;
        const std::string file = p::join(dir_tmp.path(), "attach.json");
        ed::AttachServer server(session, "", file, surface);
        JAGE_CHECK(server.start(error));
        j::Value d;
        j::ParseError perr;
        JAGE_CHECK(j::parse(read(file), d, perr) && d.find("token") != nullptr);
        p::TcpStream client;
        JAGE_CHECK(client.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
        const auto exchange = [&](const std::string& line) {
            std::string got;
            if (!client.send_all(line + "\n")) return got;
            for (int i = 0; i < 1000 && got.find('\n') == std::string::npos; ++i) {
                server.pump();
                if (!client.wait_readable(10)) continue;
                std::uint8_t chunk[65536];
                const std::ptrdiff_t n = client.recv_some(chunk);
                if (n <= 0) break;
                got.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
            }
            return got;
        };
        JAGE_CHECK(exchange(j::write_line(obj({{"attach", *d.find("token")}}))).find("true") != std::string::npos);
        const auto call = [&](const std::string& name, j::Value args) {
            return exchange(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1.0)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(name)}, {"arguments", std::move(args)}})}})));
        };
        const std::string cli_name = "cli." + std::string(jage::core::commands().front().name);
        const std::string cli = call(cli_name, obj({{"args", j::Value("--help")}}));
        const std::string load = call("script.load", obj({{"path", j::Value("Missing.dll")}, {"kind", j::Value("cs")}}));
        JAGE_CHECK((cli.find(cli_name + " is refused on this channel") != std::string::npos && cli.find("--attach") != std::string::npos) != full);
        JAGE_CHECK((cli.find("exit_code") != std::string::npos) == full);  // the command ran
        JAGE_CHECK((load.find("script.load is refused on this channel: it loads and runs") != std::string::npos) != full);
        JAGE_CHECK(load.find("\"isError\":true") != std::string::npos);  // a missing assembly fails when it runs
        // the default channel keeps a project-scoped query and refuses a path argument that leaves the project
        JAGE_CHECK(call("scene.list", obj({})).find("\"isError\":false") != std::string::npos);
        JAGE_CHECK((call("material.get", obj({{"path", j::Value("../outside.material.json")}})).find("its argument path names a path outside the project") != std::string::npos) != full);
        // script.new writes source code; a nested heightmap path and a shipped index outside the project are refused on the channel
        const std::string script = call("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("X{} struct Y")}}));
        JAGE_CHECK((script.find("script.new is refused on this channel: it writes source code") != std::string::npos) != full && script.find("\"isError\":true") != std::string::npos);
        const std::string corridor = call("spline.corridor.apply", obj({{"heightmaps", j::Value(j::Array{obj({{"path", j::Value("/elsewhere/h.png")}})})}}));
        JAGE_CHECK((corridor.find("its argument heightmaps names a path outside the project") != std::string::npos) != full);
        const std::string shipped = call("build.estimate", obj({{"shipped", j::Value("index.json")}}));
        JAGE_CHECK((shipped.find("build.estimate is refused on this channel: with shipped") != std::string::npos) != full);
        // a relative path with a colon that the channel accepts lands below the project, never beside the working directory
        if (!full) {
            JAGE_CHECK(p::create_directories(p::join(root_dir.path(), "sub")));
#if !defined(_WIN32)
            JAGE_CHECK(call("vfx.save", obj({{"id", j::Value(fx_id)}, {"path", j::Value("sub/a:b.particles.json")}})).find("\"isError\":false") != std::string::npos);
            JAGE_CHECK(call("csg.export", obj({{"id", j::Value(room_id)}, {"path", j::Value("1:/x.glb")}})).find("\"isError\":false") != std::string::npos);
            JAGE_CHECK(p::exists(p::join(root_dir.path(), "sub/a:b.particles.json")) && p::exists(p::join(root_dir.path(), "1:/x.glb")));
            JAGE_CHECK(!p::exists("sub/a:b.particles.json") && !p::exists("1:/x.glb"));
            (void)p::remove_file("sub/a:b.particles.json");
            (void)p::remove_file("1:/x.glb");
#else
            // Windows: `1:` is no folder name and `a:b` an alternate data stream; a plain relative path lands below the project
            JAGE_CHECK(call("vfx.save", obj({{"id", j::Value(fx_id)}, {"path", j::Value("sub/x.particles.json")}})).find("\"isError\":false") != std::string::npos);
            JAGE_CHECK(p::exists(p::join(root_dir.path(), "sub/x.particles.json")) && !p::exists("sub/x.particles.json"));
#endif
        }
        const std::string tools = exchange(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
        JAGE_CHECK(tools.find("\"name\":\"scene.list\"") != std::string::npos);
        JAGE_CHECK((tools.find("\"name\":\"" + cli_name + "\"") != std::string::npos) == full && (tools.find("\"name\":\"script.load\"") != std::string::npos) == full);
    }
    (void)p::remove_directory(root_dir.path());
}

// Two attached clients and the person at the window work in one editor: each has its own selection, document and camera, and takes back its own steps.
namespace {
constexpr std::size_t kHiddenBoxes = 1115;
// The boxes of the active scene, saved, as local ids in an array.
j::Array make_boxes(ed::Session& s) {
    j::Array ids;
    for (std::size_t i = 0; i < kHiddenBoxes; ++i) ids.emplace_back(s.active()->doc->create("Box " + std::to_string(i), {}).id.str());
    std::string error;
    JAGE_CHECK(s.save_all(error));
    return ids;
}
bool open_demo(ed::Session& s, const std::string& root) {
    s.autosave_enabled = false;
    std::string error;
    return s.open_project(root, error) && s.open_scene("main", error) != nullptr;
}
}  // namespace

// Bug: Show All forgot what was hidden and undo brought nothing back
JAGE_TEST(commands, undo_hides_again_exactly_what_show_all_showed_and_the_scene_stays_saved) {
    const jage::test::TempDir root = temp_project("marks-undo");
    ed::Session s;
    JAGE_CHECK(open_demo(s, root.path()));
    const j::Array ids = make_boxes(s);
    const std::string first = ids[0].as_string(), second = ids[1].as_string();
    // the selection, so that the case runs on an editor without `ids`
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(ids)}})).ok && s.run("view.hide", obj({{"on", j::Value(true)}})).ok);
    const std::set<std::uint64_t> hidden = s.edit_marks.hidden;
    JAGE_CHECK(hidden.size() == kHiddenBoxes);
    const std::uint64_t revision = s.active()->revision;
    JAGE_CHECK(s.run("view.show_all").ok && s.edit_marks.hidden.empty());
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == hidden);
    JAGE_CHECK(s.run("edit.redo").ok && s.edit_marks.hidden.empty());
    JAGE_CHECK(!s.active()->dirty && s.active()->revision == revision);
    // a scene edit in between: each undo takes one step, in the user's order
    JAGE_CHECK(s.run("entity.rename", obj({{"id", j::Value(first)}, {"name", j::Value("Renamed")}})).ok && s.run("view.lock", obj({{"id", j::Value(first)}, {"on", j::Value(true)}})).ok);
    const jage::scene::LocalId at = jage::scene::LocalId::parse(first);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.locked.empty() && s.active()->doc->find(at)->name == "Renamed");
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden.empty() && s.active()->doc->find(at)->name == "Box 0");
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == hidden);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden.empty());
    JAGE_CHECK(s.run("edit.redo").ok && s.edit_marks.hidden == hidden);
    // isolate and unlock all; what changes nothing is no step
    const std::string id = second;
    JAGE_CHECK(s.run("view.isolate", obj({{"id", j::Value(id)}})).ok && s.edit_marks.hidden.size() == kHiddenBoxes - 1);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == hidden);
    JAGE_CHECK(s.run("view.lock", obj({{"id", j::Value(id)}, {"on", j::Value(true)}})).ok && s.run("view.unlock_all").ok && s.edit_marks.locked.empty());
    const std::size_t steps = s.active()->undo->undo_count();
    JAGE_CHECK(s.run("view.unlock_all").ok && s.active()->undo->undo_count() == steps);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.locked.size() == 1);
}

// A list is one call and one step: together shown, unknown ids named and the rest done
JAGE_TEST(commands, marks_take_lists_name_unknown_ids_and_do_the_rest) {
    const jage::test::TempDir root = temp_project("marks-lists");
    ed::Session s;
    JAGE_CHECK(open_demo(s, root.path()));
    const j::Array ids = make_boxes(s);
    jage::scene::Document& doc = *s.active()->doc;
    const auto local = [&](std::size_t i) { return jage::scene::LocalId::parse(ids[i].as_string()); };
    const jage::scene::LocalId left = doc.create("Left", local(0)).id, right = doc.create("Right", local(0)).id, deep = doc.create("Deep", left).id;
    const auto hidden = [&](jage::scene::LocalId id) { return s.edit_marks.hidden.contains(doc.find(id)->stable); };
    const auto list = [](std::initializer_list<std::string> of) { j::Array out; for (const std::string& id : of) out.emplace_back(id); return j::Value(std::move(out)); };
    const std::size_t steps = s.active()->undo->undo_count();
    const j::Value on(true);
    // two objects at different depths stay, with their parents and children
    JAGE_CHECK(s.run("view.isolate", obj({{"ids", list({left.str(), ids[1].as_string(), deep.str()})}})).ok);
    JAGE_CHECK(hidden(right) && hidden(local(2)) && !hidden(left) && !hidden(deep) && !hidden(local(0)) && !hidden(local(1)));
    JAGE_CHECK(s.active()->undo->undo_count() == steps + 1 && s.run("edit.undo").ok && s.edit_marks.hidden.empty());
    // known and unknown ids in one list, for each command
    for (const char* command : {"view.hide", "view.lock", "view.isolate"}) {
        const ed::CommandResult r = s.run(command, obj({{"ids", list({left.str(), "999999", "nonsense"})}, {"on", on}}));
        const j::Value* unknown = r.value.find("unknown");
        JAGE_CHECK(r.ok && unknown != nullptr && j::write_line(*unknown) == "[\"999999\",\"nonsense\"]\n");
        JAGE_CHECK(std::string_view(command) == "view.lock" ? s.edit_marks.locked.size() == 1 : std::string_view(command) == "view.hide" ? hidden(left) && s.edit_marks.hidden.size() == 1 : hidden(right) && !hidden(left));
        JAGE_CHECK(s.active()->undo->undo_count() == steps + 1 && s.run("edit.undo").ok && s.edit_marks.hidden.empty() && s.edit_marks.locked.empty());
        JAGE_CHECK(!s.run(command, obj({{"ids", list({"999999"})}, {"on", on}})).ok && s.active()->undo->undo_count() == steps);
    }
    // everything directly under a parent
    JAGE_CHECK(s.run("view.hide", obj({{"parent", j::Value(local(0).str())}, {"on", on}})).ok && hidden(left) && hidden(right) && s.edit_marks.hidden.size() == 2);
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden.empty() && !s.run("view.hide", obj({{"parent", j::Value(deep.str())}, {"on", on}})).ok);
}

// 10,000 marks in one call: neither the call nor any frame after it holds the editor
JAGE_TEST(commands, ten_thousand_marks_in_one_call_hold_no_frame) {
    const jage::test::TempDir root = temp_project("marks-frames");
    ed::Session s;
    ed::EditorApp app(s, true);
    std::string error;
    const bool started = app.init(error) && app.open_project(root.path(), error) && s.open_scene("main", error) != nullptr;
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    s.autosave_enabled = false;
    app.set_size(1440, 900);
    j::Array ids;
    for (int i = 0; i < 10000; ++i) ids.emplace_back(s.active()->doc->create("Box " + std::to_string(i), {}).id.str());
    s.touch("scene");
    for (int i = 0; i < 30; ++i) JAGE_CHECK(app.frame(0.016f));
    for (const char* command : {"view.hide", "view.lock", "view.isolate"}) {
        const j::Value named(std::string_view(command) == "view.isolate" ? j::Array{ids.front()} : ids);  // isolating one hides the others
        bool on = false;
        const auto longest = [&] {
            double worst = 0;
            for (int turn = 0; turn < 2; ++turn) {
                on = !on;
                std::int64_t from = p::monotonic_ns();
                JAGE_CHECK(s.run(command, obj({{"ids", named}, {"on", j::Value(on)}})).ok);
                for (int i = 0; i < 4; ++i) {
                    JAGE_CHECK(app.frame(0.016f));
                    const std::int64_t now = p::monotonic_ns();
                    worst = std::max(worst, static_cast<double>(now - from) / 1e6);
                    from = now;
                }
            }
            return worst;
        };
        JAGE_CHECK(jage::test::timing_bound(std::string("editor.commands 10,000 ids: ") + command, jage::test::Bound::Below, 50.0, "ms", longest));
    }
}

// The window's undo looks past 300 steps of a client with 1000 marks each within a frame.
JAGE_TEST(commands, an_undo_past_many_large_steps_of_marks_stays_within_a_frame) {
    const jage::test::TempDir root = temp_project("marks-many");
    ed::Session s;
    JAGE_CHECK(open_demo(s, root.path()));
    j::Array ids = make_boxes(s);
    ids.resize(1000);
    ed::Seat client;
    client.name = "Claude (client 8)";
    JAGE_CHECK(s.run("view.lock", obj({{"ids", j::Value(ids)}, {"on", j::Value(true)}})).ok);
    const std::size_t steps = s.active()->undo->undo_count();
    {
        const ed::SeatScope scope(s, &client);
        for (int i = 0; i < 300; ++i) JAGE_CHECK(s.run("view.hide", obj({{"ids", j::Value(ids)}, {"on", j::Value(i % 2 == 0)}})).ok);
    }
    JAGE_CHECK(s.active()->undo->undo_count() == steps + 300);
    const std::int64_t from = p::monotonic_ns();
    JAGE_CHECK(s.run("edit.undo").ok);
    const double ms = static_cast<double>(p::monotonic_ns() - from) / 1e6;
    std::printf("    undo past 300 steps of 1000 marks: %.2f ms\n", ms);
    JAGE_CHECK(s.edit_marks.locked.empty() && s.active()->undo->undo_count() == steps + 299);
}

// Without an open scene Show All and Unlock All still clear the marks, with no step to undo.
JAGE_TEST(commands, show_all_without_a_scene_clears_the_marks) {
    const jage::test::TempDir root = temp_project("marks-closed");
    ed::Session s;
    JAGE_CHECK(open_demo(s, root.path()));
    const j::Array ids = make_boxes(s);
    JAGE_CHECK(s.run("view.hide", obj({{"id", ids[0]}, {"on", j::Value(true)}})).ok && s.run("view.lock", obj({{"id", ids[1]}, {"on", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("scene.save").ok);
    while (!s.documents().empty()) s.close_scene(std::string(s.documents().front()->name));
    JAGE_CHECK(s.active() == nullptr && s.edit_marks.hidden.size() == 1 && s.edit_marks.locked.size() == 1);
    JAGE_CHECK(s.run("view.show_all").ok && s.edit_marks.hidden.empty() && s.run("view.unlock_all").ok && s.edit_marks.locked.empty());
}

JAGE_TEST(commands, undo_of_show_all_works_the_same_through_the_cli_and_mcp) {
    const jage::test::TempDir root = temp_project("marks-twins");
    std::set<std::uint64_t> hidden;
    std::string every;
    {
        ed::Session s;
        JAGE_CHECK(open_demo(s, root.path()));
        const j::Array ids = make_boxes(s);
        every = j::write_line(j::Value(ids));
        every.pop_back();  // its line end
        JAGE_CHECK(s.run("scene.save").ok);
        ed::McpServer server(s);
        const auto call = [&](const char* name, const std::string& arguments) {
            const std::string answer = server.handle(std::string(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")") + name + R"(","arguments":)" + arguments + "}}");
            if (answer.find("\"isError\":false") == std::string::npos) std::printf("    %s\n", answer.substr(0, 300).c_str());
            return answer.find("\"isError\":false") != std::string::npos;
        };
        JAGE_CHECK(call("selection.set", "{\"ids\":" + every + "}") && call("view.hide", R"({"on":true})"));
        hidden = s.edit_marks.hidden;
        JAGE_CHECK(hidden.size() == kHiddenBoxes && call("view.show_all", "{}") && s.edit_marks.hidden.empty());
        JAGE_CHECK(call("edit.undo", "{}") && s.edit_marks.hidden == hidden);
        JAGE_CHECK(call("view.show_all", "{}"));
        std::string error;
        JAGE_CHECK(s.save_preferences(error));
    }
    const std::string log = p::join(root.path(), "marks.log");
    JAGE_CHECK(p::write_text(log, "{\"command\":\"view.hide\",\"params\":{\"ids\":" + every + ",\"on\":true}}\n{\"command\":\"view.show_all\",\"params\":{}}\n{\"command\":\"edit.undo\",\"params\":{}}\n"));
    const std::string named = "log=" + log;
    const std::string_view replay[] = {"edit", "session.replay", "--project", root.path(), "--scene", "main", named};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, replay, res, 0));
    const std::string_view list[] = {"edit", "view.hidden", "--project", root.path(), "--scene", "main", "limit=1"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, list, res, 0) && res.stdout_text.find("\"count\": " + std::to_string(kHiddenBoxes)) != std::string::npos);
    if (res.stdout_text.find(std::to_string(kHiddenBoxes)) == std::string::npos) std::printf("    %s%s\n", res.stdout_text.substr(0, 300).c_str(), res.stderr_text.c_str());
}

// Each side's marks carry who hid them, and a client's run of hides is one step of its own.
JAGE_TEST(commands, a_clients_hides_are_one_step_and_the_window_shows_its_group_alone) {
    const jage::test::TempDir root = temp_project("marks-sides");
    ed::Session s;
    JAGE_CHECK(open_demo(s, root.path()));
    const j::Array ids = make_boxes(s);
    ed::Seat client;
    client.name = "Claude (client 8)";
    JAGE_CHECK(s.run("view.hide", obj({{"id", ids[0]}, {"on", j::Value(true)}})).ok);
    const std::size_t steps = s.active()->undo->undo_count();
    {
        const ed::SeatScope scope(s, &client);
        for (std::size_t i = 1; i < ids.size(); ++i) JAGE_CHECK(s.run("view.hide", obj({{"id", ids[i]}, {"on", j::Value(true)}})).ok);
    }
    const std::set<std::uint64_t> hidden = s.edit_marks.hidden;
    JAGE_CHECK(hidden.size() == kHiddenBoxes && s.active()->undo->undo_count() == steps + 1);
    const auto groups = [&] {
        std::string out;
        const ed::CommandResult r = s.run("view.hidden");
        for (const j::Value& g : r.value.find("groups")->as_array()) out += g.find("by")->as_string() + ":" + std::to_string(g.find("count")->as_int()) + " ";
        return out;
    };
    JAGE_CHECK(groups() == "window:1 Claude (client 8):1114 ");
    // the window's undo takes its own hide alone, a client's undo its whole run
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden.size() == kHiddenBoxes - 1 && s.run("edit.redo").ok && s.edit_marks.hidden == hidden);
    { const ed::SeatScope scope(s, &client); JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden.size() == 1 && s.run("edit.redo").ok); }
    JAGE_CHECK(groups() == "window:1 Claude (client 8):1114 ");
    // a person shows a client's group and takes that back; the owner stays
    JAGE_CHECK(s.run("view.show_all", obj({{"by", j::Value(client.name)}})).ok && s.edit_marks.hidden.size() == 1);
    {
        const ed::SeatScope scope(s, &client);
        const ed::CommandResult r = s.run("edit.undo");
        JAGE_CHECK(!r.ok && r.error.find("the window touched what is hidden or locked") != std::string::npos);
        if (r.ok || r.error.find("hidden or locked") == std::string::npos) std::printf("    %s\n", r.error.c_str());
    }
    JAGE_CHECK(s.run("edit.undo").ok && s.edit_marks.hidden == hidden && groups() == "window:1 Claude (client 8):1114 ");
    JAGE_CHECK(s.run("edit.undo", obj({{"any", j::Value(true)}})).ok && s.edit_marks.hidden.size() == 1 && s.run("edit.redo", obj({{"any", j::Value(true)}})).ok);
    JAGE_CHECK(!s.run("view.show_all", obj({{"by", j::Value("nobody")}})).ok && !s.active()->dirty);
    // the preferences keep who hid what
    std::string error;
    JAGE_CHECK(s.save_preferences(error) && s.load_preferences() && s.edit_marks.hidden == hidden && groups() == "window:1 Claude (client 8):1114 ");
}

JAGE_TEST(attach, two_clients_and_the_window_each_keep_their_selection_camera_and_undo) {
    const jage::test::TempDir root_dir = temp_project("attach-seats"), dir_tmp("attach-seats-io");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(root_dir.path(), error) && session.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(session.run("scene.new", obj({{"name", j::Value("other")}})).ok && session.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(session.run("view.camera", obj({{"x", j::Value(1.0)}})).ok && session.run("entity.create", obj({{"name", j::Value("Window box")}})).ok);
    const jage::scene::LocalId window_box = session.primary();
    const std::string file = p::join(dir_tmp.path(), "attach.json");
    ed::AttachServer server(session, "", file, ed::ToolSurface::Channel);
    JAGE_CHECK(server.start(error));
    j::Value d;
    j::ParseError perr;
    JAGE_CHECK(j::parse(read(file), d, perr) && d.find("token") != nullptr);
    struct Client {
        ed::AttachServer& server;
        p::TcpStream stream;
        std::string exchange(const std::string& line, std::string_view until) {
            std::string got;
            if (!stream.send_all(line + "\n")) return got;
            for (int i = 0; i < 1000 && got.find(until) == std::string::npos; ++i) {
                server.pump();
                if (!stream.wait_readable(10)) continue;
                std::uint8_t chunk[65536];
                const std::ptrdiff_t n = stream.recv_some(chunk);
                if (n <= 0) break;
                got.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
            }
            return got;
        }
        std::string call(const std::string& name, j::Value args) {
            return exchange(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(7.0)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(name)}, {"arguments", std::move(args)}})}})), "\"id\":7");
        }
        bool ok(const std::string& name, j::Value args) { return call(name, std::move(args)).find("\"isError\":false") != std::string::npos; }
    };
    Client a{server, {}}, b{server, {}};
    for (Client* c : {&a, &b}) {
        JAGE_CHECK(c->stream.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
        JAGE_CHECK(c->exchange(j::write_line(obj({{"attach", *d.find("token")}})), "true").find("true") != std::string::npos);
        JAGE_CHECK(c->exchange(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(7.0)}, {"method", j::Value("initialize")}, {"params", obj({{"clientInfo", obj({{"name", j::Value(c == &a ? "Anna" : "Ben")}})}})}})), "\"id\":7").find("protocolVersion") != std::string::npos);
    }
    const auto box = [&](const std::string& name) -> const jage::scene::Entity* {
        const jage::scene::Document& doc = *session.document("main")->doc;
        for (const jage::scene::LocalId id : doc.all()) if (doc.find(id)->name == name) return doc.find(id);
        return nullptr;
    };
    // the component goes to the caller's own box, although the other client's was made and selected after it
    JAGE_CHECK(a.ok("entity.create", obj({{"name", j::Value("Anna box")}})) && b.ok("entity.create", obj({{"name", j::Value("Ben box")}})));
    JAGE_CHECK(a.ok("component.add", obj({{"type", j::Value("Transform")}})) && box("Anna box")->components.contains("Transform") && !box("Ben box")->components.contains("Transform"));
    JAGE_CHECK(session.primary() == window_box && session.selection().size() == 1 && session.seat() == nullptr);
    // the camera and the document of one side are no other side's; at_window runs a call with the window's
    JAGE_CHECK(a.ok("view.camera", obj({{"x", j::Value(100.0)}})) && session.camera.x == 1.0f);
    JAGE_CHECK(b.call("view.camera", obj({})).find("100") == std::string::npos && a.call("view.camera", obj({})).find("100") != std::string::npos);
    JAGE_CHECK(a.call("view.camera", obj({{"at_window", j::Value(true)}})).find("100") == std::string::npos);
    JAGE_CHECK(b.ok("scene.open", obj({{"name", j::Value("other")}})) && b.ok("entity.create", obj({{"name", j::Value("Elsewhere")}})));
    JAGE_CHECK(session.active()->name == "main" && box("Elsewhere") == nullptr && a.ok("entity.create", obj({{"name", j::Value("Anna second")}})) && box("Anna second") != nullptr);
    JAGE_CHECK(b.ok("scene.open", obj({{"name", j::Value("main")}})));
    // undo: each side's newest step, past the later ones of the others
    JAGE_CHECK(session.run("entity.rename", obj({{"name", j::Value("Window crate")}})).ok && box("Window crate") != nullptr);
    JAGE_CHECK(a.ok("edit.undo", obj({})) && box("Anna second") == nullptr && box("Window crate") != nullptr && box("Anna box")->components.contains("Transform"));
    JAGE_CHECK(a.ok("edit.undo", obj({})) && !box("Anna box")->components.contains("Transform") && box("Ben box") != nullptr);
    JAGE_CHECK(a.ok("edit.redo", obj({})) && box("Anna box")->components.contains("Transform") && box("Anna second") == nullptr);
    JAGE_CHECK(session.run("edit.undo").ok && box("Window box") != nullptr && box("Anna box")->components.contains("Transform"));
    // a later step of another side on the same entity stands in the way and is named
    JAGE_CHECK(b.ok("component.remove", obj({{"id", j::Value(box("Anna box")->id.str())}, {"type", j::Value("Transform")}})));
    const std::string refused = a.call("edit.undo", obj({}));
    std::printf("    %s\n", refused.substr(refused.find("undo:"), 190).c_str());
    JAGE_CHECK(refused.find("\"isError\":true") != std::string::npos && refused.find("Ben (client 2) touched Anna box") != std::string::npos && !box("Anna box")->components.contains("Transform"));
    JAGE_CHECK(a.ok("edit.undo", obj({{"any", j::Value(true)}})) && box("Anna box")->components.contains("Transform"));
    JAGE_CHECK(a.ok("edit.undo", obj({})) && !box("Anna box")->components.contains("Transform"));
    // a client's last step is gone: the window's undo does not take the others'
    while (session.run("edit.undo").ok) {}
    JAGE_CHECK(box("Window box") == nullptr && box("Ben box") != nullptr && box("Anna box") != nullptr);
}

// The default channel refuses Custom Function code, whose includes the compiler reads anywhere, and a container where a command reads a text.
JAGE_TEST(attach, the_default_channel_refuses_custom_shader_code_and_containers_as_paths) {
    const jage::test::TempDir root_dir = temp_project("attach-escape"), dir_tmp("attach-escape-io");
    const std::string& root = root_dir.path();
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(root, error) && session.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult fx = session.run("vfx.add", obj({{"effect", j::Value("splash")}}));
    JAGE_CHECK(fx.ok && fx.value.find("id") != nullptr);
    const std::string fx_id = fx.ok ? fx.value.find("id")->as_string() : std::string();
    const std::string file = p::join(dir_tmp.path(), "attach.json");
    ed::AttachServer server(session, "", file, ed::ToolSurface::Channel);
    JAGE_CHECK(server.start(error));
    j::Value d;
    j::ParseError perr;
    JAGE_CHECK(j::parse(read(file), d, perr) && d.find("token") != nullptr);
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
    const auto exchange = [&](const std::string& line) {
        std::string got;
        if (!client.send_all(line + "\n")) return got;
        for (int i = 0; i < 1000 && got.find('\n') == std::string::npos; ++i) {
            server.pump();
            if (!client.wait_readable(10)) continue;
            std::uint8_t chunk[65536];
            const std::ptrdiff_t n = client.recv_some(chunk);
            if (n <= 0) break;
            got.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
        }
        return got;
    };
    JAGE_CHECK(exchange(j::write_line(obj({{"attach", *d.find("token")}}))).find("true") != std::string::npos);
    const auto call = [&](const std::string& name, j::Value args) {
        return exchange(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1.0)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(name)}, {"arguments", std::move(args)}})}})));
    };
    const auto refused = [](const std::string& answer, const std::string& why) { return answer.find(" is refused on this channel: " + why) != std::string::npos && answer.find("\"isError\":true") != std::string::npos; };
    // a Custom Function's code, the file it includes and the compile that reads the includes stay off the channel
    const j::Value graph("x.shadergraph.json");
    JAGE_CHECK(call("shadergraph.new", obj({{"path", graph}})).find("\"isError\":false") != std::string::npos);
    const j::Value body("Out = 0;\n#include \"/etc/hosts\"");
    JAGE_CHECK(refused(call("shadergraph.add_node", obj({{"path", graph}, {"kind", j::Value("CustomFunction")}, {"settings", obj({{"source_type", j::Value("string")}, {"body", body}})}})),
                       "with kind CustomFunction it adds a Custom Function"));
    const j::Value code = obj({{"nodes", j::Value(j::Array{obj({{"id", j::Value("n1")}, {"kind", j::Value("CustomFunction")}, {"settings", obj({{"body", j::Value("Out = 0;")}})}})})}});
    JAGE_CHECK(refused(call("shadergraph.paste", obj({{"path", graph}, {"fragment", code}})), "with fragment CustomFunction it adds a Custom Function"));
    JAGE_CHECK(call("shadergraph.add_node", obj({{"path", graph}, {"kind", j::Value("InvertColors")}})).find("\"isError\":false") != std::string::npos);
    for (const char* key : {"body", "file", "source_type", "function"})
        JAGE_CHECK(refused(call("shadergraph.set_setting", obj({{"path", graph}, {"node", j::Value("n1")}, {"key", j::Value(key)}, {"value", body}})), "with key " + std::string(key) + " it sets a Custom Function's code"));
    JAGE_CHECK(refused(call("shadergraph.generate", obj({{"path", graph}, {"target", j::Value("metal")}})), "with target it writes the file"));
    JAGE_CHECK(call("shadergraph.generate", obj({{"path", graph}})).find("is refused") == std::string::npos);
    // an object where a command reads a path text is refused, and nothing appears above the project
    const std::string planted = "planted-" + std::to_string(p::current_process_id());
    const std::string above = p::join(std::string(p::parent_path(p::normalize(root))), planted);
    const auto keyed = [](const std::string& key) { j::Object o; o.emplace_back(key, j::Value(1.0)); return j::Value(std::move(o)); };
    const j::Value outside = keyed("/../../" + planted + "/x");
    JAGE_CHECK(refused(call("audio.mixer.save", obj({{"path", outside}})), "its argument path is not a text"));
    JAGE_CHECK(refused(call("vfx.save", obj({{"id", j::Value(fx_id)}, {"path", outside}})), "its argument path is not a text"));
    JAGE_CHECK(!p::exists(above));
    JAGE_CHECK(refused(call("component.add", obj({{"type", j::Value("Transform")}, {"value", obj({{"/outside", j::Value(1.0)}})}})), "its argument value names a path outside the project"));
    JAGE_CHECK(refused(call("scene.list", obj({{"../up", j::Value(1.0)}})), "an argument's name is a path outside the project"));
    JAGE_CHECK(refused(call("scene.list", j::Value("x")), "its arguments are not an object") && refused(call("scene.list", j::Value(j::Array{j::Value("/x")})), "its arguments are not an object"));
    // no handler reads a container's JSON text as a path, on any surface
    const ed::CommandArgs args{obj({{"path", outside}, {"n", j::Value(2.0)}, {"b", j::Value(true)}})};
    JAGE_CHECK(args.str("path", "fallback") == "fallback" && args.str("n") == j::write(j::Value(2.0)) && args.str("b") == j::write(j::Value(true)));
    const std::string direct = "direct-" + std::to_string(p::current_process_id());
    (void)session.run("audio.mixer.save", obj({{"path", keyed("/../../" + direct + "/x")}}));
    JAGE_CHECK(!p::exists(p::join(std::string(p::parent_path(p::normalize(root))), direct)));
    (void)p::remove_directory(above);
    (void)p::remove_directory(p::join(std::string(p::parent_path(p::normalize(root))), direct));
}

// A keyword or property reference is pasted into the generated Slang: its #include reads no file outside the shader roots, whoever compiles it.
JAGE_TEST(attach, a_graph_reference_with_an_include_reads_no_file_outside_the_shader_roots) {
    const jage::test::TempDir root_dir = temp_project("attach-include"), dir_tmp("attach-include-io"), secret_dir("attach-include-secret");
    const std::string& root = root_dir.path();
    const std::string secret = p::join(secret_dir.path(), "netrc");
    JAGE_CHECK(p::create_directories(secret_dir.path()) && p::write_text(secret, "machine example.org login SECRET_LINE_ATTACH password hunter2\n"));
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(root, error));
    const std::string file = p::join(dir_tmp.path(), "attach.json");
    ed::AttachServer server(session, "", file, ed::ToolSurface::Channel);
    JAGE_CHECK(server.start(error));
    j::Value d;
    j::ParseError perr;
    JAGE_CHECK(j::parse(read(file), d, perr) && d.find("token") != nullptr);
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", server.port(), jage::test::kNetworkBudgetMs));
    std::string received;  // every byte the client got, console notifications included
    const auto exchange = [&](const std::string& line) {
        std::string got;
        if (!client.send_all(line + "\n")) return got;
        for (int i = 0; i < 1000 && got.find("\"id\":") == std::string::npos; ++i) {
            server.pump();
            if (!client.wait_readable(10)) continue;
            std::uint8_t chunk[65536];
            const std::ptrdiff_t n = client.recv_some(chunk);
            if (n <= 0) break;
            got.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
        }
        received += got;
        return got;
    };
    JAGE_CHECK(exchange(j::write_line(obj({{"attach", *d.find("token")}}))).find("true") != std::string::npos);
    JAGE_CHECK(exchange(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})").find("protocolVersion") != std::string::npos);
    (void)client.send_all("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n");
    const auto call = [&](const std::string& name, j::Value args) {
        return exchange(j::write_line(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1.0)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(name)}, {"arguments", std::move(args)}})}})));
    };
    const std::string include = "#include \"" + secret + "\"";
    const j::Value graph("x.shadergraph.json");
    JAGE_CHECK(call("shadergraph.new", obj({{"path", graph}})).find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("shadergraph.add_keyword", obj({{"path", graph}, {"name", j::Value("K")}, {"reference", j::Value("K = 0;\n" + include + "\nstatic const int K2")}})).find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("shadergraph.add_property", obj({{"path", graph}, {"type", j::Value("float")}, {"name", j::Value("P")}, {"reference", j::Value("_P;\n" + include + "\nstatic float _Q")}})).find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("shadergraph.generate", obj({{"path", graph}})).find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("shadergraph.generate", obj({{"path", graph}, {"target", j::Value("metal")}})).find("is refused on this channel") != std::string::npos);
    // the compile the full surface and a graph material run: refused by name, the secret never quoted
    const ed::CommandResult compiled = session.run("shadergraph.generate", obj({{"path", graph}, {"target", j::Value("metal")}}));
    const std::string compile_text = compiled.ok ? j::write(compiled.value) : compiled.error;
    JAGE_CHECK(compile_text.find("outside the shader roots") != std::string::npos);
    JAGE_CHECK(compile_text.find("SECRET_LINE_ATTACH") == std::string::npos);
    server.pump();
    const std::string console = call("console.list", obj({}));
    JAGE_CHECK(console.find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(received.find("SECRET_LINE_ATTACH") == std::string::npos && received.find("hunter2") == std::string::npos);
}

namespace {
// the writes into a project's derivation cache: one of the test's own thread is counted, one of a job stays until `go_on`
struct HeldDerivation {
    std::thread::id frames = std::this_thread::get_id();
    std::atomic<int> on_frame{0}, on_job{0}, inside{0};
    std::atomic<bool> go_on{false};
    HeldDerivation() { p::detail::set_write_pause(&HeldDerivation::write, this); }
    ~HeldDerivation() {
        go_on = true;
        while (inside != 0) p::sleep_ns(1'000'000);
        p::detail::set_write_pause(nullptr, nullptr);
    }
    static void write(void* user, std::string_view path) {
        HeldDerivation& h = *static_cast<HeldDerivation*>(user);
        if (path.find("cache/derived") == std::string_view::npos) return;
        if (std::this_thread::get_id() == h.frames) { ++h.on_frame; return; }
        ++h.inside;
        ++h.on_job;
        const jage::test::HangDeadline wait(60);
        while (!h.go_on && wait.open()) p::sleep_ns(1'000'000);
        --h.inside;
    }
};
// a project whose scene `arena`, no streamed world, has a floor of 64 m and navigation settings; `floors` more over one place of it
void make_arena(const std::string& folder, int floors = 0) {
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(folder, "demo", error) && project.open(folder, error));
    jage::scene::Document arena;
    arena.set_name("arena");
    jage::scene::Entity& floor = arena.create("floor", jage::scene::LocalId{}, jage::scene::LocalId{}, 0x5300000000000001ull);
    floor.components["Transform"] = obj({{"position", j::Value(j::Array{j::Value(32.0), j::Value(-0.5), j::Value(32.0)})}});
    floor.components["Collider"] = obj({{"shape", j::Value("Box")}, {"size", j::Value(j::Array{j::Value(64.0), j::Value(1.0), j::Value(64.0)})}});
    for (int i = 1; i <= floors; ++i) {
        jage::scene::Entity& above = arena.create("above", jage::scene::LocalId{}, jage::scene::LocalId{});
        above.components["Transform"] = obj({{"position", j::Value(j::Array{j::Value(16.0), j::Value(2.5 * i), j::Value(16.0)})}});
        above.components["Collider"] = obj({{"shape", j::Value("Box")}, {"size", j::Value(j::Array{j::Value(6.0), j::Value(0.2), j::Value(6.0)})}});
    }
    arena.singletons()["NavSettings"] = obj({});
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(project.add_document("arena", "scene") && project.save_document("arena", arena, issues, error, false) && project.save(error));
}
}  // namespace

// Bug: the first Play of a scene made its navigation tiles on the frame's thread, and a window or a client's editor stood still for the bake.
JAGE_TEST(session, the_first_play_of_a_scene_makes_its_navigation_tiles_beside_the_frames) {
    for (const bool window : {true, false}) {
        std::printf("    %s\n", window ? "a window" : "an editor that serves clients");
        const jage::test::TempDir dir("first-play-tiles", false), io("first-play-tiles-io");
        make_arena(dir.path());
        std::string error;
        std::optional<jage::jobs::ScopedStart> pool;
        if (window) pool.emplace(4);
        const jage::test::HangDeadline wait(120);
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        s.open_world_in_background = window;
        JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("arena", error) != nullptr);
        ed::AttachServer server(s, "", p::join(io.path(), "attach.json"), ed::ToolSurface::Full);
        JAGE_CHECK(window || server.start(error));  // it brings the job system, as in jage editor
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        {
            HeldDerivation held;
            jage::core::reset_frame_load_waits();
            const auto press = [&] {
                if (window) return s.run("play.start", obj({{"compile", j::Value(false)}}));
                const ed::Session::Unattended client(s);
                return s.run("play.start", obj({{"compile", j::Value(false)}}));
            };
            ed::CommandResult pressed = press(), answer;
            JAGE_CHECK(pressed.ok && static_cast<bool>(pressed.later) == !window);
            while (held.on_job == 0 && held.on_frame == 0 && !s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
            for (int i = 0; i < 20; ++i) JAGE_CHECK(app.frame(0.016f));
            if (!window) {  // its loop has nothing to do until the job ends or a client calls
                double shortest = 1;
                for (int i = 0; i < 20; ++i) { JAGE_CHECK(app.frame(0.016f)); shortest = std::min(shortest, app.idle_wait()); }
                std::printf("    the loop waits %.1f ms between two looks\n", shortest * 1e3);
                JAGE_CHECK(shortest > 0.01);
            }
            std::printf("    %d writes held on jobs, %d on the frame's thread, playing %d\n", held.on_job.load(), held.on_frame.load(), s.playing());
            JAGE_CHECK(held.on_job > 0 && held.on_frame == 0 && !s.playing());
            if (window) JAGE_CHECK(s.play_start_step() == "making the scene's navigation tiles");
            // a stop ends the start at once, whatever its job does, and the next press begins again
            JAGE_CHECK(s.run("play.stop").ok && s.play_refusal() == "Play was cancelled: making the scene's navigation tiles");
            if (!window) JAGE_CHECK(pressed.later(s, answer) && !answer.ok && answer.error == s.play_refusal());
            for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
            JAGE_CHECK(!s.playing() && (pressed = press()).ok);
            held.go_on = true;
            while (!s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
            if (!window) JAGE_CHECK(pressed.later && pressed.later(s, answer) && answer.ok);  // the client hears of a Play that runs
        }
        JAGE_CHECK(s.playing() && s.world() != nullptr && jage::navigation::has_mesh(*s.world()));
        for (const std::string& cause : jage::core::frame_load_waits().causes) JAGE_CHECK(cause.find("navigation tiles") == std::string::npos);
        JAGE_CHECK(s.run("play.stop").ok);
        if (!window) {  // a replay's next step needs the play that runs
            const std::string log = p::join(io.path(), "steps.jsonl");
            JAGE_CHECK(p::write_text(log, "{\"command\":\"play.start\",\"params\":{\"compile\":false}}\n{\"command\":\"play.pause\",\"params\":{}}\n"));
            const ed::Session::Unattended client(s);
            std::size_t applied = 0;
            const bool replayed = s.replay(log, applied, error);
            std::printf("    a replay: %zu of 2 steps%s%s\n", applied, replayed ? "" : ", ", replayed ? "" : error.c_str());
            JAGE_CHECK(replayed && applied == 2 && s.playing() && s.paused() && jage::navigation::has_mesh(*s.world()) && s.run("play.stop").ok);
        }
        s.shutdown();
    }
}

namespace {
// The tile sets in a project's derivation cache: each bake of a scene leaves one more.
int tile_sets(const std::string& folder) {
    const std::string cache = p::join(folder, "cache/derived");
    std::vector<p::FileInfo> groups, entries;
    (void)p::list_directory(cache, groups);
    int found = 0;
    for (const p::FileInfo& g : groups) {
        entries.clear();
        if (!g.directory || !p::list_directory(p::join(cache, g.name), entries)) continue;
        for (const p::FileInfo& e : entries) {
            std::vector<std::uint8_t> bytes;
            jage::navigation::TileSet set;
            std::string why;
            if (!e.directory && p::read_file(p::join(p::join(cache, g.name), e.name), bytes) && jage::navigation::read_tile_set(bytes, set, why)) ++found;
        }
    }
    return found;
}
}  // namespace

// Bug: the Play after any edit baked all navigation tiles of the scene again, also after one that changes none
JAGE_TEST(session, a_play_after_an_edit_that_no_navigation_tile_comes_from_bakes_none) {
    const jage::test::TempDir dir("play-keeps-tiles", false);
    make_arena(dir.path());
    std::string error;
    const jage::jobs::ScopedStart pool(4);
    const jage::test::HangDeadline wait(120);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("arena", error) != nullptr);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
    const auto play = [&] {  // the tile sets in the cache after this start
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        while (!s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.playing() && s.world() != nullptr && jage::navigation::has_mesh(*s.world()) && s.run("play.stop").ok);
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        const int sets = tile_sets(dir.path());
        std::printf("    %d tile sets in the cache\n", sets);
        return sets;
    };
    JAGE_CHECK(play() == 1 && play() == 1);
    const auto set = [&s](const std::string& id, const char* type, const char* field, j::Value value) {
        return s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok;
    };
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Lamp")}})).ok);
    const std::string lamp = s.primary().str(), floor = s.active()->doc->find_name("floor")->id.str();
    for (const char* type : {"Transform", "Light"}) JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(lamp)}, {"type", j::Value(type)}})).ok);
    JAGE_CHECK(play() == 1);
    JAGE_CHECK(set(lamp, "Light", "intensity", j::Value(3.0)) && set(lamp, "Transform", "position", j::Value(j::Array{j::Value(4.0), j::Value(5.0), j::Value(6.0)})) && play() == 1);
    JAGE_CHECK(set(floor, "Transform", "position", j::Value(j::Array{j::Value(32.0), j::Value(-0.25), j::Value(32.0)})) && play() == 2);
    s.shutdown();
}

// Bug: multiplayer play filled its worlds past the scene's listeners, so in a scene outside a streamed world the server had no navigation tiles.
JAGE_TEST(session, multiplayer_play_opens_no_world_before_the_scenes_navigation_tiles_are_there) {
    for (const bool window : {true, false}) {
        const jage::test::TempDir dir("net-play-tiles", false), io("net-play-tiles-io");
        make_arena(dir.path());
        std::string error;
        std::optional<jage::jobs::ScopedStart> pool;
        if (window) pool.emplace(4);
        const jage::test::HangDeadline wait(120);
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        s.open_world_in_background = window;
        JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("arena", error) != nullptr);
        ed::AttachServer server(s, "", p::join(io.path(), "attach.json"), ed::ToolSurface::Full);
        JAGE_CHECK(window || server.start(error));  // it brings the job system, as in jage editor
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        ed::CommandResult pressed, answer;
        {
            HeldDerivation held;
            jage::core::reset_frame_load_waits();
            {
                std::optional<ed::Session::Unattended> client;
                if (!window) client.emplace(s);
                pressed = s.run("net.play", obj({{"clients", j::Value(2.0)}}));
                JAGE_CHECK(pressed.ok && static_cast<bool>(pressed.later) == !window);
            }
            while (held.on_job == 0 && held.on_frame == 0 && !s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
            for (int i = 0; i < 20; ++i) JAGE_CHECK(app.frame(0.016f));
            std::printf("    %d writes held on jobs, %d on the frame's thread, playing %d, step \"%s\"\n", held.on_job.load(), held.on_frame.load(), s.playing(), std::string(s.play_start_step()).c_str());
            JAGE_CHECK(held.on_job == 1 && held.on_frame == 0 && !s.playing() && s.play_start_step() == "making the scene's navigation tiles");
            if (!window) {
                JAGE_CHECK(app.idle_wait() > 0.01 && pressed.later && !pressed.later(s, answer) && !s.run("play.start").ok);
                // a stop ends the start at once, whatever its job does
                JAGE_CHECK(s.run("play.stop").ok && pressed.later && pressed.later(s, answer) && !answer.ok && answer.error == "Play was cancelled: making the scene's navigation tiles");
                const ed::Session::Unattended client(s);
                JAGE_CHECK((pressed = s.run("net.play", obj({{"clients", j::Value(2.0)}}))).ok && pressed.later);
            }
            held.go_on = true;
            while (!s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
        }
        JAGE_CHECK(s.net_play() != nullptr && (window || (pressed.later && pressed.later(s, answer) && answer.ok)));
        {
            const jage::core::FrameThread frame("a player who joins later");
            JAGE_CHECK(s.run("net.client", obj({{"op", j::Value("add")}})).ok);
        }
        for (const std::string& cause : jage::core::frame_load_waits().causes) {
            if (cause.find("navigation tiles") != std::string::npos || cause.find("derivation") != std::string::npos) std::printf("    the frame waited: %s\n", cause.c_str());
            JAGE_CHECK(cause.find("navigation tiles") == std::string::npos && cause.find("derivation") == std::string::npos);
        }
        for (const char* view : {"server", "0", "1", "2"}) {
            JAGE_CHECK(s.run("net.view", obj({{"world", j::Value(view)}})).ok);
            const bool there = jage::navigation::has_mesh(s.net_play()->world());
            std::printf("    %s, world %s: tiles %d\n", window ? "a window" : "no window", view, there);
            JAGE_CHECK(there);
        }
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}

// Bug: multiplayer play baked the scene once for each of its worlds, and a tile that cannot be baked was told as often.
JAGE_TEST(session, multiplayer_play_bakes_a_scene_with_a_gap_once_for_all_its_worlds) {
    for (const bool window : {true, false}) {
        const jage::test::TempDir dir("net-play-gap", false);
        make_arena(dir.path(), 70);
        std::string error;
        const jage::jobs::ScopedStart pool(4);
        const jage::test::HangDeadline wait(120);
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        s.open_world_in_background = window;
        s.install_console_sink();
        JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("arena", error) != nullptr);
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.run("net.play", obj({{"clients", j::Value(2.0)}})).ok);
        while (!s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.net_play() != nullptr && s.run("net.client", obj({{"op", j::Value("add")}})).ok);
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        std::uint32_t told = 0;
        for (const ed::ConsoleEntry& e : s.console()) if (e.message.find("without a navigation tile") != std::string::npos) told += e.count;
        int worlds = 0;
        for (const char* view : {"server", "0", "1", "2"}) worlds += s.run("net.view", obj({{"world", j::Value(view)}})).ok && jage::navigation::has_mesh(s.net_play()->world());
        std::printf("    %s: the gap told %u times, tiles in %d of 4 worlds\n", window ? "a window" : "no window", told, worlds);
        JAGE_CHECK(told == 1 && worlds == 4);
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}

JAGE_TEST(session, inspector_stays_safe_across_type_reregistration_and_rebuilds_on_change) {
    struct InspRereg { float gain = 1.0f; };
    const auto reg = [](double max_gain) {
        jage::schema::Type t = jage::schema::declare<InspRereg>("InspRereg", 1, true, false, [](jage::schema::Builder<InspRereg>& b) {
            b.internal();
            JAGE_FIELD(gain).range(0, 10);
        }, {});
        t.fields[0].max = max_gain;
        jage::schema::register_type(std::move(t));
    };
    reg(10.0);
    const jage::test::TempDir root_dir = temp_project("insp-rereg");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult ent = s.run("entity.create", obj({{"name", j::Value("Tone")}}));
    JAGE_CHECK(ent.ok);
    const std::string eid = ent.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(eid)}, {"type", j::Value("InspRereg")}, {"value", obj({{"gain", j::Value(2.0)}})}})).ok);

    std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    panel->dirty = false;

    // unchanged re-registration leaves the panel clean
    reg(10.0);
    panel->tick(s, doc.root(), 0.016f);
    JAGE_CHECK(!panel->dirty);

    const auto current_gain = [&]() -> double {
        const jage::scene::Entity* e = s.active() != nullptr ? s.active()->doc->find(s.primary()) : nullptr;
        if (e == nullptr) return -1.0;
        const auto it = e->components.find("InspRereg");
        if (it == e->components.end()) return -1.0;
        const j::Value* g = it->second.find("gain");
        return g != nullptr ? g->as_double() : -1.0;
    };

    // changed re-registration: stale widget callback ignores the commit once the type revision advanced, and tick marks the panel dirty
    reg(4.0);
    jage::ui::Element* row = doc.root().find("field-InspRereg-gain");
    JAGE_CHECK(row != nullptr && row->child_count() >= 2);
    if (row != nullptr && row->child_count() >= 2) {
        jage::ui::Element* field = row->child(1);
        field->set_text("8");
        if (field->on_change) field->on_change(*field);
    }
    JAGE_CHECK(current_gain() == 2.0);
    panel->tick(s, doc.root(), 0.016f);
    JAGE_CHECK(panel->dirty);

    // rebuilding the panel picks up the updated [0, 4] range and commits within it
    doc.root().clear_children();
    panel->build(s, doc.root());
    panel->dirty = false;
    jage::ui::Element* row2 = doc.root().find("field-InspRereg-gain");
    JAGE_CHECK(row2 != nullptr && row2->child_count() >= 3 && row2->child(2)->attribute("high") == "4");
    if (row2 != nullptr && row2->child_count() >= 2) {
        jage::ui::Element* field = row2->child(1);
        field->set_text("8");
        if (field->on_change) field->on_change(*field);
    }
    JAGE_CHECK(current_gain() == 4.0);

    // EditorApp::frame rebuilds the inspector in the same step when a schema registration changes
    ed::EditorApp app(s, true);
    std::string app_err;
    JAGE_CHECK(app.init(app_err));
    JAGE_CHECK(app.frame(0.016f));
    reg(3.0);
    JAGE_CHECK(app.frame(0.016f));
    jage::ui::Element* row3 = app.main_window().doc->root().find("field-InspRereg-gain");
    JAGE_CHECK(row3 != nullptr && row3->child_count() >= 3 && row3->child(2)->attribute("high") == "3");
    (void)p::remove_directory(root);
}

namespace {
// the world-space box of an entity's MeshRenderer: its mesh's primitive bounds through the document's Transform chain
bool placed_bounds(ed::Session& s, const std::string& model, jage::scene::LocalId id, float lo[3], float hi[3]) {
    jage::assets::Database* db = s.assets();
    const jage::scene::Entity* e = s.active()->doc->find(id);
    if (db == nullptr || e == nullptr || !e->components.contains("MeshRenderer")) return false;
    const std::string mesh = e->components.at("MeshRenderer").find("mesh")->as_string();
    const auto r = db->find_path(model);
    std::vector<std::uint8_t> bytes;
    jage::assets::Model m;
    if (r == nullptr || !p::read_file(p::join(r->intermediate_dir, r->intermediate_files[0]), bytes) || !jage::assets::deserialize_model(bytes, m)) return false;
    std::string name;
    for (const jage::assets::SubAsset& sub : r->subassets) if (sub.id.str() == mesh) name = sub.name.substr(5);
    const jage::scene::Mat4 w = jage::scene::document_world_matrix(*s.active()->doc, id);
    for (int k = 0; k < 3; ++k) { lo[k] = 1e30f; hi[k] = -1e30f; }
    for (const jage::assets::MeshData& md : m.meshes) if (md.name == name) for (const jage::assets::MeshPrimitive& prim : md.primitives) for (int c = 0; c < 8; ++c) {
        const jage::schema::Vec3 v = w.transform_point({(c & 1) != 0 ? prim.bounds_max.x : prim.bounds_min.x, (c & 2) != 0 ? prim.bounds_max.y : prim.bounds_min.y, (c & 4) != 0 ? prim.bounds_max.z : prim.bounds_min.z});
        lo[0] = std::min(lo[0], v.x); lo[1] = std::min(lo[1], v.y); lo[2] = std::min(lo[2], v.z);
        hi[0] = std::max(hi[0], v.x); hi[1] = std::max(hi[1], v.y); hi[2] = std::max(hi[2], v.z);
    }
    return lo[0] <= hi[0];
}
jage::scene::LocalId named(const jage::scene::Document& d, std::string_view name) {
    for (const jage::scene::LocalId id : d.all()) if (d.find(id)->name == name) return id;
    return {};
}
}  // namespace

// A client's import, placement and scan in an open window: answered later in its order, while the person edits and undoes
JAGE_TEST(commands, a_clients_import_runs_beside_the_frames_while_the_person_edits) {
    const jage::test::TempDir root_dir = temp_project("client-import");
    const std::string& root = root_dir.path();
    const std::string file = p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx");
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        s.frame_loop = true;
        const std::size_t before = s.active()->doc->entity_count(), steps = s.active()->undo->undo_count();
        ed::McpServer mcp(s);
        const auto call = [&](int id, const char* tool, j::Value args) {
            return mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}})));
        };
        const std::string log = p::join(root, "client.log");
        JAGE_CHECK(s.run("session.log", obj({{"file", j::Value(log)}})).ok);
        JAGE_CHECK(p::create_directories(p::join(root, "incoming")));
        std::vector<std::uint8_t> fbx;
        JAGE_CHECK(p::read_file(file, fbx) && p::write_file(p::join(root, "incoming/scene.fbx"), fbx));
        JAGE_CHECK(call(1, "model.import", obj({{"file", j::Value(p::join(root, "incoming/scene.fbx"))}, {"folder", j::Value("animals")}})).empty());
        // the next edit of the client waits for its import, a question does not
        JAGE_CHECK(!call(2, "session.status", obj({})).empty() && call(3, "entity.create", obj({{"name", j::Value("After")}})).empty());
        // the person edits and undoes meanwhile
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Mine")}})).ok && s.run("edit.undo").ok);
        std::vector<std::string> answers;
        const jage::test::HangDeadline wait(120);
        while (answers.size() < 2 && wait.open()) {
            s.tick(0.016f);
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
            p::sleep_ns(1'000'000);
        }
        for (const std::string& a : answers) std::printf("    %.200s\n", a.c_str());
        JAGE_CHECK(answers.size() == 2 && answers[0].find("\"id\":1") != std::string::npos && answers[0].find("\"isError\":false") != std::string::npos && answers[1].find("\"id\":3") != std::string::npos);
        const jage::scene::Document& d = *s.active()->doc;
        JAGE_CHECK(d.entity_count() == before + 8 && d.find_name("After") != nullptr && d.find_name("Mine") == nullptr);
        const auto graph = s.assets()->find_path("animals/scene/scene@Rig_Wave.animgraph.json");
        JAGE_CHECK(graph != nullptr && s.active()->undo->undo_count() == steps + 2);
        // copies and placement are one step; the log holds the placement once, with its ids
        const std::uint64_t all = d.content_hash();
        JAGE_CHECK(s.run("session.log", obj({{"file", j::Value("")}})).ok);
        const std::string lines = read(log);
        std::size_t placed = 0;
        for (std::size_t at = lines.find("model.place"); at != std::string::npos; at = lines.find("model.place", at + 1)) ++placed;
        JAGE_CHECK(placed == 1 && lines.find("\"children\"") != std::string::npos);
        // the import's files go and come back beside the frames
        const auto over = [&] { while (!s.files_running().empty() && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); } return s.files_running().empty(); };
        JAGE_CHECK(s.run("edit.undo").ok && over() && s.run("edit.undo").ok && over() && s.active()->doc->entity_count() == before && !p::exists(p::join(root, "assets/animals/scene/scene.fbx")));
        JAGE_CHECK(s.run("edit.redo").ok && over() && s.run("edit.redo").ok && over() && s.active()->doc->content_hash() == all);
        // several at once are one step, so they are placed when the call returns
        const std::size_t entities = s.active()->doc->entity_count(), at = s.active()->undo->undo_count();
        const std::string both = call(6, "asset.place", obj({{"paths", j::Value(j::Array{j::Value("animals/scene/scene.fbx"), j::Value("animals/scene/scene.fbx")})}}));
        std::printf("    %.200s\n", both.c_str());
        JAGE_CHECK(both.find("\"isError\":false") != std::string::npos && s.active()->doc->entity_count() == entities + 14 && s.active()->undo->undo_count() == at + 1);
        JAGE_CHECK(s.run("edit.undo", obj({{"any", j::Value(true)}})).ok && s.active()->doc->content_hash() == all);
        // asked for while its own import still runs, they are placed after it
        JAGE_CHECK(call(7, "model.import", obj({{"file", j::Value(p::join(root, "incoming/scene.fbx"))}, {"folder", j::Value("birds")}})).empty());
        const std::string early = call(8, "asset.place", obj({{"paths", j::Value(j::Array{j::Value("birds/scene/scene.fbx")})}}));
        if (!early.empty()) std::printf("    at once: %.200s\n", early.c_str());
        JAGE_CHECK(early.empty());
        answers.clear();
        while (answers.size() < 2 && wait.open()) { s.tick(0.016f); for (std::string& a : mcp.poll()) answers.push_back(std::move(a)); p::sleep_ns(1'000'000); }
        for (const std::string& a : answers) std::printf("    %.200s\n", a.c_str());
        JAGE_CHECK(answers.size() == 2 && answers[0].find("\"id\":7") != std::string::npos && answers[1].find("\"id\":8") != std::string::npos && answers[1].find("\"isError\":false") != std::string::npos);
        JAGE_CHECK(s.active()->doc->entity_count() == entities + 14);
        // a scan of an added file, and the project closed under a running one
        JAGE_CHECK(p::write_text(p::join(root, "assets/note.json"), "{\"a\":1}") && call(4, "asset.scan", obj({})).empty());
        answers.clear();
        while (answers.empty() && wait.open()) { s.tick(0.016f); for (std::string& a : mcp.poll()) answers.push_back(std::move(a)); p::sleep_ns(1'000'000); }
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos && s.assets()->find_path("note.json") != nullptr);
        JAGE_CHECK(call(5, "asset.scan", obj({})).empty());
        s.close_project();
        const std::vector<std::string> closed = mcp.poll();
        JAGE_CHECK(closed.size() == 1 && closed[0].find("the project was closed") != std::string::npos);
    }
    if (!started) jage::jobs::stop();
}

// Bug: closing a project while a second asset scan waited started that scan while assets_ was still set.
JAGE_TEST(commands, closing_a_project_while_a_second_asset_scan_waits_answers_both_and_starts_no_walk) {
    const jage::test::TempDir first_dir = temp_project("close-two-scans-a");
    const jage::test::TempDir second_dir = temp_project("close-two-scans-b");
    JAGE_CHECK(p::write_text(p::join(first_dir.path(), "assets/first.json"), "{\"a\":1}"));
    JAGE_CHECK(p::write_text(p::join(second_dir.path(), "assets/second.json"), "{\"b\":2}"));
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    {
        const jage::test::HangDeadline wait(60);
        ed::Session s;
        s.frame_loop = true;
        s.watch_in_background = true;
        std::string error;
        JAGE_CHECK(s.open_project(first_dir.path(), error));
        if (!s.has_project()) { std::printf("    %s\n", error.c_str()); return; }
        ed::McpRoots roots;
        roots.read.push_back(std::make_shared<const p::ResolvedRoot>(first_dir.path()));
        bool got1 = false, got2 = false, caller1_ok = false, caller2_ok = false;
        std::string err1, err2;
        s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) {
            got1 = true;
            caller1_ok = !jage::core::mcp_call() && ed::mcp_roots() == nullptr;
            err1 = r.error;
        });
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) {
                got2 = true;
                const ed::McpRoots* const got_roots = ed::mcp_roots();
                caller2_ok = jage::core::mcp_call() && got_roots != nullptr && got_roots->read.size() == 1 && got_roots->read.front()->resolved() == roots.read.front()->resolved();
                err2 = r.error;
            });
        }
        s.close_project();
        std::printf("    after close: got1=%d(%s) got2=%d(%s) c1=%d c2=%d\n", got1, err1.c_str(), got2, err2.c_str(), caller1_ok, caller2_ok);
        JAGE_CHECK(got1 && err1 == "the project was closed" && caller1_ok);
        JAGE_CHECK(got2 && err2 == "the project was closed" && caller2_ok);
        // pumping after close must not dereference a closed asset database
        while (jage::jobs::outstanding() != 0 && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
        for (int i = 0; i < 4; ++i) s.tick(0.016f);
        // also when another project opens right after close, no walk from the closed project reaches it
        JAGE_CHECK(s.open_project(first_dir.path(), error));
        bool got3 = false, got4 = false;
        std::string err3, err4;
        s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got3 = true; err3 = r.error; });
        s.scan_beside([&](ed::Session&, const ed::Session::AssetScan& r) { got4 = true; err4 = r.error; });
        s.close_project();
        JAGE_CHECK(got3 && err3 == "the project was closed" && got4 && err4 == "the project was closed");
        JAGE_CHECK(s.open_project(second_dir.path(), error));
        while (jage::jobs::outstanding() != 0 && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
        for (int i = 0; i < 4; ++i) s.tick(0.016f);
        s.shutdown();
    }
    if (!started) jage::jobs::stop();
}

// model.place: a Blender FBX (root nodes scaled 100) arrives as its node tree at true size, skinned, animated, in one undo step
JAGE_TEST(commands, model_import_on_a_frame_finishes_the_copy_and_placement_after_the_reader) {
    const jage::jobs::ScopedStart pool(4);
    const auto root = temp_project("bring-model");
    const auto file = root.child("incoming/scene.fbx");
    JAGE_CHECK(p::create_directories(root.child("incoming")));
    JAGE_CHECK(p::copy_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), file));
    ed::Session s;
    std::string error;
    if (!s.open_project(root.path(), error) || !s.open_scene("main", error)) { JAGE_CHECK(false); return; }
    s.frame_loop = true;
    const auto before = s.active()->doc->entity_count();
    jage::test::HeldImport held("animals/scene/scene.fbx");
    ed::CommandResult request;
    {
        const jage::core::FrameThread frame("bring model");
        request = s.run("model.import", obj({{"file", j::Value(file)}, {"folder", j::Value("animals")}}));
    }
    const jage::test::HangDeadline deadline(30);
    ed::CommandResult answer;
    bool done = false;
    while (request.later && !done && !held.waiting() && deadline.open()) {
        {
            const jage::core::FrameThread frame("import files");
            s.tick(0.016f);
            done = request.later(s, answer);
        }
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(request.ok && !done && held.waiting() && s.active()->doc->entity_count() == before);
    held.release();
    while (request.later && !done && deadline.open()) {
        const jage::core::FrameThread frame("finish import");
        s.tick(0.016f);
        done = request.later(s, answer);
        if (!done) p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(done && answer.ok && s.active()->doc->entity_count() == before + 7);
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(commands, model_place_resumes_after_the_import_as_one_undo_step) {
    const jage::test::TempDir root_dir = temp_project("place-import");
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> fbx;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), fbx));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/animals")) && p::write_file(p::join(root, "assets/animals/scene.fbx"), fbx));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr || s.assets() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const std::size_t before = s.active()->doc->entity_count(), steps = s.active()->undo->undo_count();
    const auto model = s.assets()->find_path("animals/scene.fbx");
    if (!model || !model->imported) { JAGE_CHECK(false); return; }
    JAGE_CHECK(p::remove_directory(model->intermediate_dir) && s.assets()->open());
    jage::test::HeldImport held(model->path);
    ed::CommandResult request;
    {
        const jage::core::FrameThread frame("place");
        request = s.run("model.place", obj({{"path", j::Value(model->path)}}));
    }
    JAGE_CHECK(request.ok && request.later && held.entered() && s.active()->doc->entity_count() == before);
    held.release();
    const jage::test::HangDeadline deadline(20);
    ed::CommandResult answer;
    bool done = false;
    while (request.later && deadline.open() && !done) {
        const jage::core::FrameThread frame("finish placement");
        s.tick(0.016f);
        done = request.later(s, answer);
        if (!done) p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(done && answer.ok && s.active()->doc->entity_count() > before && s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(commands, model_place_builds_the_node_tree_at_true_size_as_one_undo_step) {
    const jage::test::TempDir root_dir = temp_project("model-place");
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> fbx;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), fbx));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/animals")) && p::write_file(p::join(root, "assets/animals/scene.fbx"), fbx));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr || s.assets() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const std::size_t before = s.active()->doc->entity_count(), steps = s.active()->undo->undo_count();
    JAGE_CHECK(!s.run("model.place").ok);  // no path and nothing selected in the Project window
    JAGE_CHECK(s.run("model.place", obj({{"path", j::Value("animals/scene.fbx")}, {"clip", j::Value("Dance")}})).error.find("its clips: Rig|Wave") != std::string::npos);
    JAGE_CHECK(!s.run("model.place", obj({{"path", j::Value("animals/scene.fbx")}, {"parent", j::Value("zzzzzz")}})).ok && !p::exists(p::join(root, "assets/animals/scene@Rig_Wave.animgraph.json")));
    s.asset_selection = "animals/scene.fbx";  // what a click on the model's row in the Project window sets
    const std::string log = p::join(root, "place.log");
    JAGE_CHECK(s.run("session.log", obj({{"file", j::Value(log)}})).ok);
    const ed::CommandResult r = s.run("model.place", obj({{"position", j::Value(j::Array{j::Value(1.0), j::Value(0.0), j::Value(0.0)})}}));
    JAGE_CHECK(s.run("session.log", obj({{"file", j::Value("")}})).ok);
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return; }
    const jage::scene::Document& d = *s.active()->doc;
    JAGE_CHECK(d.entity_count() == before + 7 && s.active()->undo->undo_count() == steps + 1);
    const jage::scene::LocalId placed = jage::scene::LocalId::parse(r.value.find("created")->as_string());
    JAGE_CHECK(d.find(placed) != nullptr && d.find(placed)->name == "scene" && s.primary() == placed);
    // the crate 2 m wide and its child ball 3 m beside it, both at the placed position
    float clo[3], chi[3], blo[3], bhi[3];
    JAGE_CHECK(placed_bounds(s, "animals/scene.fbx", named(d, "Crate"), clo, chi) && placed_bounds(s, "animals/scene.fbx", named(d, "Ball"), blo, bhi));
    std::printf("    crate %.3f x %.3f x %.3f m, ball centre %.3f %.3f %.3f\n", static_cast<double>(chi[0] - clo[0]), static_cast<double>(chi[1] - clo[1]), static_cast<double>(chi[2] - clo[2]), static_cast<double>(blo[0] + bhi[0]) / 2, static_cast<double>(blo[1] + bhi[1]) / 2, static_cast<double>(blo[2] + bhi[2]) / 2);
    JAGE_CHECK(std::fabs(chi[0] - clo[0] - 2.0f) < 0.01f && std::fabs((clo[0] + chi[0]) / 2 - 1.0f) < 0.01f);
    const float dx = (blo[0] + bhi[0] - clo[0] - chi[0]) / 2, dy = (blo[1] + bhi[1] - clo[1] - chi[1]) / 2, dz = (blo[2] + bhi[2] - clo[2] - chi[2]) / 2;
    JAGE_CHECK(std::fabs(std::sqrt(dx * dx + dy * dy + dz * dz) - 3.0f) < 0.01f);
    // the flag's skin names the rig's node entities, the root plays the take through a graph beside the model
    const jage::scene::Entity* flag = d.find(named(d, "Flag"));
    JAGE_CHECK(flag != nullptr && flag->components.contains("SkinnedMesh") && flag->components.contains("MeshRenderer"));
    const auto rec = s.assets()->find_path("animals/scene.fbx");
    const auto sub = [&](const std::string& name) { for (const jage::assets::SubAsset& x : rec->subassets) if (x.name == name) return x.id.str(); return std::string(); };
    if (flag != nullptr && flag->components.contains("SkinnedMesh")) {
        jage::assets::MeshSkin skin;
        JAGE_CHECK(jage::assets::load_model_skin(*s.assets(), jage::assets::AssetId::parse(sub("mesh:Flag")), skin, error));
        const j::Array& bones = flag->components.at("SkinnedMesh").find("bones")->as_array();
        JAGE_CHECK(bones.size() == skin.joints.size() && !bones.empty());
        for (std::size_t b = 0; b < std::min(bones.size(), skin.joints.size()); ++b) { const jage::scene::Entity* bone = d.find(jage::scene::LocalId::parse(bones[b].as_string())); JAGE_CHECK(bone != nullptr && bone->name == skin.joints[b]); }
    }
    const jage::scene::Entity* crate = d.find(named(d, "Crate"));
    JAGE_CHECK(crate != nullptr && crate->components.at("MeshRenderer").find("material")->as_string() == sub("material:CrateMaterial") && !sub("material:CrateMaterial").empty());
    const auto graph = s.assets()->find_path("animals/scene@Rig_Wave.animgraph.json");
    JAGE_CHECK(graph != nullptr && r.value.find("graph")->as_string() == "animals/scene@Rig_Wave.animgraph.json" && d.find(placed)->components.contains("Animator"));
    if (graph != nullptr && d.find(placed)->components.contains("Animator")) {
        JAGE_CHECK(d.find(placed)->components.at("Animator").find("graph")->as_string() == graph->id.str());
        JAGE_CHECK(read(p::join(root, "assets/animals/scene@Rig_Wave.animgraph.json")).find(sub("clip:Rig|Wave")) != std::string::npos);
    }
    // undo removes the whole tree, redo brings back the same tree
    const std::uint64_t placed_hash = d.content_hash();
    JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->entity_count() == before && s.active()->undo->undo_count() == steps);
    JAGE_CHECK(s.run("edit.redo").ok && s.active()->doc->content_hash() == placed_hash);
    // the log's line places the same tree with the same ids and stable ids
    JAGE_CHECK(s.run("edit.undo").ok && s.run("session.replay", obj({{"log", j::Value(log)}})).ok && s.active()->doc->content_hash() == placed_hash);
    JAGE_CHECK(s.run("scene.save").ok);
    // the CLI twin
    p::ProcessResult res;
    const std::string_view place[] = {"edit", "model.place", "--project", root, "--scene", "main", "path=animals/scene.fbx", "name=Second", "animator=false"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, place, res) && res.stdout_text.find("\"entities\": 7") != std::string::npos);
    (void)p::remove_directory(root);
}

namespace {
// a placed copy's node Transforms as model importer version 15 wrote them: the loader's, in metres (the file's axes are Y up)
void version_15_transforms(j::Value& entity, const jage::assets::Model& raw) {
    const j::Value* name = entity.find("name");
    j::Value* comps = entity.find("components");
    for (const jage::assets::NodeData& n : raw.nodes) {
        if (name == nullptr || comps == nullptr || name->as_string() != n.name) continue;
        const auto f = [](float v) { return j::Value(static_cast<double>(v)); };
        j::Object t;
        t.emplace_back("position", j::Value(j::Array{f(n.translation.x), f(n.translation.y), f(n.translation.z)}));
        t.emplace_back("rotation", j::Value(j::Array{f(n.rotation.x), f(n.rotation.y), f(n.rotation.z), f(n.rotation.w)}));
        t.emplace_back("scale", j::Value(j::Array{f(n.scale.x), f(n.scale.y), f(n.scale.z)}));
        comps->set("Transform", j::Value(std::move(t)));
    }
    if (j::Value* kids = entity.find("children"); kids != nullptr && kids->type() == j::Type::Array)
        for (j::Value& c : kids->as_array()) version_15_transforms(c, raw);
}
}  // namespace

// Bug: the editor kept the id its index gave a source after git or a converter rewrote the manifest under another id; asset.scan names references to the old one.
JAGE_TEST(commands, the_open_editor_follows_a_manifest_another_program_rewrote_and_asset_scan_names_the_old_references) {
    const jage::test::TempDir root_dir = temp_project("editor-manifest-ids");
    const std::string& root = root_dir.path();
    const std::string manifest = p::join(root, "assets.manifest.json");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::write_text(p::join(root, "assets/ui/menu.json"), "{\"menu\":1}"));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    std::string error;
    ed::Session s;
    JAGE_CHECK(s.open_project(root, error));
    s.poll_assets();
    const auto before = s.assets()->find_path("ui/menu.json");
    JAGE_CHECK(before != nullptr);
    if (before == nullptr) return;
    const jage::assets::AssetId engine_id = before->id, renamed = jage::assets::AssetId::parse("0e58d611144c2e7e");
    std::string text;
    j::Value doc;
    j::ParseError err;
    JAGE_CHECK(p::read_text(manifest, text) && j::parse(text, doc, err));
    j::Array entries;
    for (const j::Value& e : doc.find("entries")->as_array()) { j::Value copy = e; if (e.find("path")->as_string() == "ui/menu.json") copy.set("id", j::Value(renamed.str())); entries.push_back(std::move(copy)); }
    doc.set("entries", j::Value(std::move(entries)));
    p::FileInfo stamp;
    JAGE_CHECK(p::stat(manifest, stamp) && p::write_text(manifest, j::write(doc)) && p::set_modified_time(manifest, stamp.modified_ns + 2'000'000'000));
    JAGE_CHECK(p::create_directories(p::join(root, "prefabs/hud/objects")) && p::write_text(p::join(root, "prefabs/hud/objects/old.json"), "{\"menu\":\"" + engine_id.str() + "\"}"));
    s.poll_assets();
    const auto after = s.assets()->find_path("ui/menu.json");
    JAGE_CHECK(after != nullptr && after->id == renamed && s.assets()->find(engine_id) == nullptr);
    const ed::CommandResult r = s.run("asset.scan");
    const j::Value* stale = r.ok ? r.value.find("stale_references") : nullptr;
    JAGE_CHECK(stale != nullptr && stale->as_array().size() == 1 && stale->as_array()[0].as_string().find("prefabs/hud/objects/old.json names " + engine_id.str()) == 0);
    jage::assets::Manifest m;
    JAGE_CHECK(m.load(manifest) && m.entries().size() == 1 && m.entries()[0].id == renamed);
}

// Bug: a Blender rig placed under model importer version 15 lay on its face after the import baked the file's turn and scale.
// The import moves the saved copy and the one open in the editor onto its own nodes: upright, 1.8 m tall, the pelvis at 0.9 m.
JAGE_TEST(commands, a_rig_placed_under_model_importer_version_15_stands_upright_after_the_import_rebases_it) {
    const jage::test::TempDir root_dir = temp_project("model-rebase");
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> fbx;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/blender_rig_yup.fbx"), fbx));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/chars")) && p::write_file(p::join(root, "assets/chars/rig.fbx"), fbx));
    std::string error, index_path;
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); index_path = p::join(db.cache_dir(), "index.json"); }
    {
        ed::Session s;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
        JAGE_CHECK(s.run("model.place", obj({{"path", j::Value("chars/rig.fbx")}, {"position", j::Value(j::Array{j::Value(2.0), j::Value(0.0), j::Value(0.0)})}, {"animator", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
    }
    // the saved copy and the cached record as version 15 left them
    jage::assets::Model raw;
    JAGE_CHECK(jage::assets::load_fbx(fbx, raw, error));
    std::vector<p::FileInfo> objects;
    JAGE_CHECK(p::list_directory(p::join(root, "scenes/main/objects"), objects));
    std::string placed_file;
    for (const p::FileInfo& info : objects) {
        const std::string file = p::join(p::join(root, "scenes/main/objects"), info.name);
        j::Value v;
        j::ParseError pe;
        if (!j::parse(read(file), v, pe) || v.find("name") == nullptr || v.find("name")->as_string() != "rig") continue;
        version_15_transforms(v, raw);
        JAGE_CHECK(p::write_text(file, j::write(v) + "\n"));
        placed_file = file;
    }
    JAGE_CHECK(!placed_file.empty());
    std::string index = read(index_path);
    const std::string current = "\"importer_version\": " + std::to_string(jage::assets::kModelImporterVersion);
    const std::size_t at = index.find(current);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) index.replace(at, current.size(), "\"importer_version\": 15");
    JAGE_CHECK(p::write_text(index_path, index));
    ed::Session s;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr || s.assets() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const std::string before = read(placed_file);
    // the import runs with the scene open: the file on disk and the open document both move onto the new nodes
    s.assets()->scan();
    s.poll_assets();
    JAGE_CHECK(read(placed_file) != before && s.active()->dirty);
    const jage::scene::Document& d = *s.active()->doc;
    float lo[3], hi[3];
    JAGE_CHECK(placed_bounds(s, "chars/rig.fbx", named(d, "Body"), lo, hi));
    std::printf("    body %.3f..%.3f  %.3f..%.3f  %.3f..%.3f\n", static_cast<double>(lo[0]), static_cast<double>(hi[0]), static_cast<double>(lo[1]), static_cast<double>(hi[1]), static_cast<double>(lo[2]), static_cast<double>(hi[2]));
    JAGE_CHECK(std::fabs(lo[0] - 1.8f) < 1e-3f && std::fabs(hi[0] - 2.2f) < 1e-3f && std::fabs(lo[1]) < 1e-3f && std::fabs(hi[1] - 1.8f) < 1e-3f && std::fabs(lo[2] + 0.1f) < 1e-3f && std::fabs(hi[2] - 0.25f) < 1e-3f);
    const jage::scene::Mat4 pelvis = jage::scene::document_world_matrix(d, named(d, "pelvis"));
    std::printf("    pelvis at %.3f %.3f %.3f\n", static_cast<double>(pelvis.at(0, 3)), static_cast<double>(pelvis.at(1, 3)), static_cast<double>(pelvis.at(2, 3)));
    JAGE_CHECK(std::fabs(pelvis.at(0, 3) - 2.0f) < 1e-3f && std::fabs(pelvis.at(1, 3) - 0.9f) < 1e-3f && std::fabs(pelvis.at(2, 3)) < 1e-3f);
    // the import wrote the scene's file itself, so the save is not refused as another program's change
    const ed::CommandResult saved = s.run("scene.save");
    if (!saved.ok) std::printf("    %s\n", saved.error.c_str());
    JAGE_CHECK(saved.ok);
    // the open document's edit undoes as one step, back to the mesh lying on its face
    JAGE_CHECK(s.run("edit.undo").ok && placed_bounds(s, "chars/rig.fbx", named(*s.active()->doc, "Body"), lo, hi) && std::fabs(hi[1] - 1.8f) > 0.1f);
    (void)p::remove_directory(root);
}

// a hand library's takes land in the project as clips and masks on the character's fingers, its notice in build.loose once
JAGE_TEST(commands, hand_library_import_writes_clips_and_lists_the_notice_in_build_loose) {
    const auto dir = temp_project("hand-library");
    const std::string& root = dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/chars")));
    for (const char* f : {"ue5-mannequin-apose.gltf", "ue5-mannequin-apose.bin"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, std::string("engine/animation/tests/fixtures/ue5-mannequin/") + f), bytes) && p::write_file(p::join(p::join(root, "assets/chars"), f), bytes));
    }
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult catalog = s.run("anim.hands.catalog", obj({{"library", j::Value(JAGE_HANDCRAFT_DIR)}, {"group", j::Value("Climbing")}}));
    JAGE_CHECK(catalog.ok && catalog.value.find("takes") != nullptr && catalog.value.find("takes")->as_array().size() == 8);
    const j::Value args = obj({{"library", j::Value(JAGE_HANDCRAFT_DIR)}, {"model", j::Value("chars/ue5-mannequin-apose.gltf")}, {"out", j::Value("hands")}, {"takes", j::Value(j::Array{j::Value("Rail")})}});
    const ed::CommandResult first = s.run("anim.hands.import", args);
    if (!first.ok) std::printf("    %s\n", first.error.c_str());
    JAGE_CHECK(first.ok && first.value.find("clips") != nullptr && first.value.find("clips")->as_double() == 2);
    JAGE_CHECK(p::exists(p::join(root, "assets/hands/Rail_l.clip.json")) && p::exists(p::join(root, "assets/hands/hands_r.avatarmask.json")));
    JAGE_CHECK(s.run("anim.hands.import", args).ok);
    JAGE_CHECK(s.run("anim.hands.import", obj({{"library", j::Value(JAGE_HANDCRAFT_DIR)}, {"model", j::Value("chars/ue5-mannequin-apose.gltf")}, {"out", j::Value("hands/")}, {"takes", j::Value(j::Array{j::Value("Rail")})}})).ok);
    const std::string project = read(p::join(root, "project.json"));
    const std::size_t at = project.find("assets/hands/Handcraft-LICENSE.txt");
    JAGE_CHECK(at != std::string::npos && project.find("assets/hands/Handcraft-LICENSE.txt", at + 1) == std::string::npos);
    JAGE_CHECK(!s.run("anim.hands.import", obj({{"library", j::Value(JAGE_HANDCRAFT_DIR)}, {"model", j::Value("chars/ue5-mannequin-apose.gltf")}, {"out", j::Value("../hands")}})).ok);
    // the CLI twin lists the notice in the build.loose of the project above --out
    s.close_project();
    p::ProcessResult res;
    const std::string cli_out = p::join(root, "assets/cli"), model = p::join(root, "assets/chars/ue5-mannequin-apose.gltf");
    const std::string_view cli[] = {"anim", "hands", "import", JAGE_HANDCRAFT_DIR, model, "--out", cli_out, "--take", "Rail"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli, res) && res.stdout_text.find("lists assets/cli/Handcraft-LICENSE.txt") != std::string::npos);
    JAGE_CHECK(read(p::join(root, "project.json")).find("assets/cli/Handcraft-LICENSE.txt") != std::string::npos);
}

namespace {
// a project with a model of one clip, a model of several, a .clip.json and an .avatarmask.json, and an empty graph
struct ClipProject {
    jage::test::TempDir dir = temp_project("anim-graph-clip");
    ed::Session s;
    std::string graph = "animation/Test.animgraph.json";
    bool open() {
        const std::string& root = dir.path();
        std::vector<std::uint8_t> fbx, glb;
        if (!p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), fbx) || !p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb)) return false;
        if (!p::create_directories(p::join(root, "assets/animals")) || !p::write_file(p::join(root, "assets/animals/scene.fbx"), fbx) || !p::write_file(p::join(root, "assets/animals/adventurer.glb"), glb)) return false;
        if (!p::write_text(p::join(root, "assets/animals/Wave.clip.json"), "{\"format\": \"jage-clip\", \"name\": \"Wave\", \"duration\": 1}\n")) return false;
        if (!p::write_text(p::join(root, "assets/animals/Arm.avatarmask.json"), "{\"format\": \"jage-avatar-mask\", \"bones\": [{\"bone\": \"Arm\", \"weight\": 1}]}\n")) return false;
        { jage::assets::Database db(root); if (!db.open()) return false; db.scan(); if (!db.save()) return false; }
        std::string error;
        return s.open_project(root, error) && s.assets() != nullptr && s.run("anim.graph.new", obj({{"path", j::Value(graph)}})).ok;
    }
    std::string id_at(const char* path) { const auto r = s.assets()->find_path(path); return r != nullptr ? r->id.str() : std::string(); }
    std::string take_at(const char* path, const std::string& name) {
        const auto r = s.assets()->find_path(path);
        if (r != nullptr) for (const jage::assets::SubAsset& x : r->subassets) if (x.name == "clip:" + name) return x.id.str();
        return std::string();
    }
    ed::CommandResult state(const char* command, const char* name, const std::string& clip, const std::string& take = std::string()) {
        j::Object o;
        o.emplace_back("path", j::Value(graph));
        o.emplace_back(std::string_view(command).ends_with("add_state") ? "name" : "state", j::Value(name));
        o.emplace_back("clip", j::Value(clip));
        if (!take.empty()) o.emplace_back("clip_name", j::Value(take));
        return s.run(command, j::Value(std::move(o)));
    }
    // the clip each of the graph's motions stores, and the clip of one state's motion (empty: none)
    std::vector<std::string> clips() {
        std::vector<std::string> out;
        const ed::CommandResult g = s.run("anim.graph.get", obj({{"path", j::Value(graph)}}));
        if (g.ok) for (const j::Value& m : g.value.find("motions")->as_array()) out.push_back(m.find("clip")->as_string());
        return out;
    }
    ed::CommandResult layer(const char* command, const char* name, const std::string& mask) {
        const bool add = std::string_view(command).ends_with("add_layer");
        return s.run(command, obj({{"path", j::Value(graph)}, {add ? "name" : "layer", j::Value(name)}, {"mask", j::Value(mask)}}));
    }
    std::string mask_of(std::size_t layer_index) {
        const ed::CommandResult g = s.run("anim.graph.get", obj({{"path", j::Value(graph)}}));
        if (!g.ok) return "?";
        const j::Array& layers = g.value.find("layers")->as_array();
        return layer_index < layers.size() ? layers[layer_index].find("mask")->as_string() : "?";
    }
    std::string clip_of_state(const char* name) {
        const ed::CommandResult g = s.run("anim.graph.get", obj({{"path", j::Value(graph)}}));
        if (!g.ok) return "?";
        for (const j::Value& st : g.value.find("layers")->as_array()[0].find("states")->as_array()) {
            if (st.find("name")->as_string() != name) continue;
            if (st.find("motion")->type() != j::Type::String) return std::string();
            for (const j::Value& m : g.value.find("motions")->as_array()) if (m.find("name")->as_string() == st.find("motion")->as_string()) return m.find("clip")->as_string();
        }
        return "?";
    }
};
}  // namespace

JAGE_TEST(commands, distance_matching_graph_edits_validate_round_trip_and_undo) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const auto path = j::Value(c.graph);
    const auto state = j::Value("Brake");
    JAGE_CHECK(c.s.run("anim.graph.add_state", obj({{"path", path}, {"name", state}, {"clip", j::Value("animals/Wave.clip.json")}, {"distance", j::Value("stop")}})).ok);
    auto mode = [&]() -> std::string {
        const auto result = c.s.run("anim.graph.get", obj({{"path", path}}));
        if (!result.ok) return "?";
        const auto& states = result.value.find("layers")->as_array()[0].find("states")->as_array();
        const auto* value = states.empty() ? nullptr : states.front().find("distance");
        return value ? value->as_string() : "?";
    };
    JAGE_CHECK(mode() == "stop");
    JAGE_CHECK(!c.s.run("anim.graph.set_state", obj({{"path", path}, {"state", state}, {"distance", j::Value("bogus")}})).ok);
    JAGE_CHECK(c.s.run("anim.graph.set_state", obj({{"path", path}, {"state", state}, {"distance", j::Value("pivot")}})).ok && mode() == "pivot");
    JAGE_CHECK(c.s.run("anim.undo", obj({{"path", path}})).ok && mode() == "stop");
    const auto clip = c.s.run("anim.clip.get", obj({{"clip", j::Value("animals/Wave.clip.json")}}));
    JAGE_CHECK(clip.ok && j::write(clip.value).find("distance_curves") != std::string::npos);
}

// The solvers of a character are listed with what does not resolve, and a walk with a hand on a ball bakes into a clip that plays without the solver.
JAGE_TEST(commands, ik_solvers_are_listed_edited_and_baked_into_a_clip) {
    ClipProject c;
    std::vector<std::uint8_t> avatar;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.avatar.json"), avatar) && p::create_directories(p::join(c.dir.path(), "assets/animals")) && p::write_file(p::join(c.dir.path(), "assets/animals/adventurer.avatar.json"), avatar));
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    std::string error;
    JAGE_CHECK(c.s.open_scene("main", error) != nullptr);
    const auto make = [&](const char* name) { const auto r = c.s.run("entity.create", obj({{"name", j::Value(name)}})); return r.ok ? r.value.find("created")->as_string() : std::string(); };
    const auto add = [&](const std::string& id, const char* type, j::Value value) {
        const auto r = c.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value(type)}, {"value", std::move(value)}}));
        if (!r.ok) std::printf("    %s: %s\n", type, r.error.c_str());
        JAGE_CHECK(r.ok);
    };
    const auto place = [](double x, double y, double z) { j::Array a; for (const double v : {x, y, z}) a.emplace_back(v); return obj({{"position", j::Value(std::move(a))}}); };
    const std::string hero = make("Hero"), ball = make("Ball");
    add(hero, "Transform", place(0, 0, 0));
    add(ball, "Transform", place(.3, 1.1, .35));
    add(hero, "Animator", obj({{"avatar", j::Value(c.id_at("animals/adventurer.avatar.json"))}}));
    j::Array chains;
    chains.emplace_back(obj({{"solver", j::Value("Fabrik")}, {"root", j::Value("upper_arm.L")}, {"tip", j::Value("hand.L")}, {"target", j::Value(ball)}}));
    chains.emplace_back(obj({{"solver", j::Value("Aim")}, {"root", j::Value("neck")}, {"tip", j::Value("antenna")}, {"target", j::Value(ball)}}));
    add(hero, "IkChains", obj({{"chains", j::Value(std::move(chains))}}));
    const auto clip = [&](const char* path) { return obj({{"id", j::Value(hero)}, {"clip", j::Value("animals/adventurer.glb")}, {"clip_name", j::Value("Walk")}, {"path", j::Value(path)}}); };
    JAGE_CHECK(c.s.run("anim.graph.add_state", obj({{"path", j::Value(c.graph)}, {"name", j::Value("Walk")}, {"clip", j::Value("animals/adventurer.glb")}, {"clip_name", j::Value("Walk")}})).ok);
    c.s.assets()->scan();
    JAGE_CHECK(c.s.assets()->save());
    JAGE_CHECK(c.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Animator")}, {"field", j::Value("graph")}, {"value", j::Value(c.id_at(c.graph.c_str()))}})).ok);
    const auto listed = c.s.run("anim.ik.list", obj({{"id", j::Value(hero)}}));
    if (!listed.ok) std::printf("    %s\n", listed.error.c_str());
    JAGE_CHECK(listed.ok);
    if (!listed.ok) return;
    const j::Array& rows = listed.value.find("solvers")->as_array();
    JAGE_CHECK(rows.size() == 2 && rows[0].find("bones")->as_double() == 3 && rows[0].find("target")->as_string() == ball && rows[0].find("issue") == nullptr);
    JAGE_CHECK(rows.size() == 2 && rows[1].find("issue") != nullptr && rows[1].find("issue")->as_string().find("'antenna'") != std::string::npos);
    JAGE_CHECK(c.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("IkChains")}, {"field", j::Value("chains.1.tip")}, {"value", j::Value("head")}})).ok);
    const auto mended = c.s.run("anim.ik.list");
    JAGE_CHECK(mended.ok && mended.value.find("solvers")->as_array().size() == 2 && mended.value.find("solvers")->as_array()[1].find("issue") == nullptr);
    add(hero, "TwistBones", obj({{"enabled", j::Value(false)}}));
    const auto with_twist = c.s.run("anim.ik.list");
    JAGE_CHECK(with_twist.ok && with_twist.value.find("solvers")->as_array().size() == 3);
    if (with_twist.ok) for (const j::Value& row : with_twist.value.find("solvers")->as_array())
        if (row.find("component")->as_string() == "TwistBones") JAGE_CHECK(row.find("solver")->as_string() == "Twist" && !row.find("enabled")->as_bool());
    const auto baked = c.s.run("anim.ik.bake", clip("animals/Reach.clip.json"));
    if (!baked.ok) std::printf("    %s\n", baked.error.c_str());
    JAGE_CHECK(baked.ok && baked.value.find("bones")->as_double() > 3);
    const auto off = [&](const char* path, const char* name) {
        const auto pose = c.s.run("anim.pose", obj({{"clip", j::Value(path)}, {"name", j::Value(name)}, {"rig", j::Value("animals/adventurer.glb")}, {"time", j::Value(0.4)}}));
        if (pose.ok) for (const j::Value& b : pose.value.find("bones")->as_array()) if (b.find("name")->as_string() == "hand.L") {
            const j::Array& at = b.find("position")->as_array();
            return std::hypot(at[0].as_double() - .3, at[1].as_double() - 1.1, at[2].as_double() - .35);
        }
        return 9.0;
    };
    const double walked = off("animals/adventurer.glb", "Walk"), reached = off("animals/Reach.clip.json", "Reach");
    std::printf("    the hand is %.4f m off the ball in the walk, %.5f m in the baked clip\n", walked, reached);
    JAGE_CHECK(walked > .1 && reached < .005);
    // the animator's own graph needs a length, a path outside the assets is refused
    JAGE_CHECK(!c.s.run("anim.ik.bake", obj({{"id", j::Value(hero)}, {"path", j::Value("animals/Own.clip.json")}})).ok);
    JAGE_CHECK(c.s.run("anim.ik.bake", obj({{"id", j::Value(hero)}, {"path", j::Value("animals/Own.clip.json")}, {"seconds", j::Value(0.5)}})).ok);
    JAGE_CHECK(!c.s.run("anim.ik.bake", clip("../Out.clip.json")).ok && !c.s.run("anim.ik.bake", obj({{"id", j::Value(ball)}, {"path", j::Value("animals/Ball.clip.json")}})).ok);
}

// A take that walks two metres a pass at twice its speed bakes in place, over one pass of its own, whatever the animator's speed and a motion matcher say.
JAGE_TEST(commands, a_baked_take_stands_in_place_and_lasts_one_pass_at_its_own_speed) {
    ClipProject c;
    const std::string assets = p::join(c.dir.path(), "assets/animals");
    std::vector<std::uint8_t> avatar;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.avatar.json"), avatar) && p::create_directories(assets) && p::write_file(p::join(assets, "adventurer.avatar.json"), avatar));
    JAGE_CHECK(p::write_text(p::join(assets, "Stride.clip.json"),
        R"({"format": "jage-clip", "version": 1, "name": "Stride", "duration": 1, "sample_rate": 30, "root_bone": "root", "settings": {"loop": true, "speed": 2},
            "bones": [{"bone": "root", "t": [[[0, 0, 0, 0]], [[0, 0, 0, 0]], [[0, 0, 2, 2], [1, 2, 2, 2]]]},
                      {"bone": "spine", "r": [[[0, 0, 0, 0], [0.5, 0.34202, 0, 0], [1, 0, 0, 0]], [[0, 0, 0, 0]], [[0, 0, 0, 0]], [[0, 1, 0, 0], [0.5, 0.93969, 0, 0], [1, 1, 0, 0]]]}],
            "events": [{"time": 0.5, "name": "Step"}], "markers": [{"time": 0.25, "name": "plant.L"}]})"));
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    std::string error;
    JAGE_CHECK(c.s.open_scene("main", error) != nullptr);
    const auto run = [&](const char* command, j::Object args) {
        const auto r = c.s.run(command, j::Value(std::move(args)));
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(r.ok);
        return r;
    };
    (void)run("anim.posedb.new", {{"path", j::Value("animals/loco.posedb.json")}});
    (void)run("anim.posedb.add_clip", {{"path", j::Value("animals/loco.posedb.json")}, {"clip", j::Value("animals/adventurer.glb")}, {"clip_name", j::Value("Idle")}});
    c.s.assets()->scan();
    JAGE_CHECK(c.s.assets()->save());
    const auto made = run("entity.create", {{"name", j::Value("Hero")}});
    if (!made.ok) return;
    const j::Value hero(made.value.find("created")->as_string());
    (void)run("component.add", {{"id", hero}, {"type", j::Value("Transform")}, {"value", obj({})}});
    (void)run("component.add", {{"id", hero}, {"type", j::Value("Animator")}, {"value", obj({{"speed", j::Value(3)}, {"avatar", j::Value(c.id_at("animals/adventurer.avatar.json"))}})}});
    (void)run("component.add", {{"id", hero}, {"type", j::Value("MotionMatcher")}, {"value", obj({{"database", j::Value(c.id_at("animals/loco.posedb.json"))}})}});
    const std::size_t worlds = jage::animation::kept_worlds();
    const auto bake = [&](const char* path, j::Object more) {
        more.insert(more.end(), {{"id", hero}, {"clip", j::Value("animals/Stride.clip.json")}, {"path", j::Value(path)}});
        return run("anim.ik.bake", std::move(more));
    };
    const auto once = bake("animals/Once.clip.json", {});
    (void)bake("animals/Twice.clip.json", {{"seconds", j::Value(1)}});
    (void)run("anim.ik.list", {});
    JAGE_CHECK(jage::animation::kept_worlds() == worlds);
    const auto times = [&](const char* file, const char* list) {
        std::string text, all;
        j::Value doc;
        j::ParseError bad;
        if (p::read_text(p::join(assets, file), text) && j::parse(text, doc, bad)) if (const j::Value* rows = doc.find(list)) for (const j::Value& row : rows->as_array()) {
            char at[32];
            std::snprintf(at, sizeof at, "%.3f ", row.find("time")->as_double());
            all += at;
        }
        return all;
    };
    // a bone's height and how far forward it stands
    const auto at = [&](const char* path, double time, const char* bone) {
        const auto pose = run("anim.pose", {{"clip", j::Value(path)}, {"rig", j::Value("animals/adventurer.glb")}, {"time", j::Value(time)}});
        if (pose.ok) for (const j::Value& b : pose.value.find("bones")->as_array()) if (b.find("name")->as_string() == bone)
            return std::pair(b.find("position")->as_array()[1].as_double(), b.find("position")->as_array()[2].as_double());
        return std::pair(9.0, 9.0);
    };
    double travel = 0, bent = 0;
    for (const double t : {0.0, 0.1, 0.25, 0.4, 0.5}) {
        const auto root = at("animals/Once.clip.json", t, "root"), start = at("animals/Stride.clip.json", 0, "root");
        travel = std::max(travel, std::hypot(root.first - start.first, root.second - start.second));
        const auto head = at("animals/Once.clip.json", t, "head"), source = at("animals/Stride.clip.json", 2 * t, "head"), walked = at("animals/Stride.clip.json", 2 * t, "root");
        bent = std::max(bent, std::hypot(head.first - source.first, head.second - root.second - (source.second - walked.second)));
    }
    const std::string events = times("Once.clip.json", "events"), markers = times("Once.clip.json", "markers"), both = times("Twice.clip.json", "events");
    std::printf("    lasts %.3f s, the root travels %.4f m, the head %.4f m off the take; events %s markers %s over two passes %s\n", once.ok ? once.value.find("duration")->as_double() : 0, travel, bent, events.c_str(), markers.c_str(), both.c_str());
    JAGE_CHECK(once.ok && std::abs(once.value.find("duration")->as_double() - 0.5) < 1e-6 && travel < 0.001 && bent < 0.005);
    JAGE_CHECK(events == "0.250 " && markers == "0.125 " && both == "0.250 0.750 ");
}

// anim.graph.add_state, set_state and the layers' masks store an asset id: a path below the assets folder is resolved to it when the edit is made
JAGE_TEST(commands, a_graph_stores_the_asset_id_of_the_clip_or_mask_a_path_names) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string json = c.id_at("animals/Wave.clip.json"), wave = c.take_at("animals/scene.fbx", "Rig|Wave"), walk = c.take_at("animals/adventurer.glb", "Walk"), mask = c.id_at("animals/Arm.avatarmask.json");
    JAGE_CHECK(json.size() == 16 && wave.size() == 16 && walk.size() == 16 && mask.size() == 16 && json != wave);
    // an id as given
    JAGE_CHECK(c.state("anim.graph.add_state", "ById", walk).ok && c.clip_of_state("ById") == walk);
    // a .clip.json, a model with one clip, a model's clip by name (the motion of an id already in the graph is reused)
    JAGE_CHECK(c.state("anim.graph.add_state", "ByJson", "animals/Wave.clip.json").ok && c.clip_of_state("ByJson") == json);
    JAGE_CHECK(c.state("anim.graph.add_state", "ByModel", "animals/scene.fbx").ok && c.clip_of_state("ByModel") == wave);
    JAGE_CHECK(c.state("anim.graph.add_state", "ByName", "animals/scene.fbx", "Rig|Wave").ok && c.clip_of_state("ByName") == wave);
    JAGE_CHECK(c.state("anim.graph.add_state", "ByWalk", "animals/adventurer.glb", "Walk").ok && c.clip_of_state("ByWalk") == walk);
    JAGE_CHECK((c.clips() == std::vector<std::string>{walk, json, wave}));
    // set_state moves a state to another clip by path and takes its clip away with an empty one
    JAGE_CHECK(c.state("anim.graph.set_state", "ById", "animals/Wave.clip.json").ok && c.clip_of_state("ById") == json);
    JAGE_CHECK(c.state("anim.graph.set_state", "ById", "").ok && c.clip_of_state("ById").empty());
    // a layer's mask
    JAGE_CHECK(c.layer("anim.graph.add_layer", "Upper", "animals/Arm.avatarmask.json").ok && c.mask_of(1) == mask);
    JAGE_CHECK(c.layer("anim.graph.set_layer", "Upper", "").ok && c.mask_of(1).empty());
    JAGE_CHECK(c.layer("anim.graph.set_layer", "Upper", mask).ok && c.mask_of(1) == mask);
}

// a clip or mask path that names no such asset is refused with the forms a graph takes, and the graph stays as it was
JAGE_TEST(commands, a_graph_refuses_a_clip_or_mask_path_that_names_no_clip_or_mask) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string file = p::join(c.dir.path(), "assets/" + c.graph), before = read(file);
    const ed::CommandResult missing = c.state("anim.graph.add_state", "Missing", "animals/nothing.clip.json");
    JAGE_CHECK(!missing.ok && missing.error.find("animals/nothing.clip.json") != std::string::npos && missing.error.find("asset id of 16 hex digits") != std::string::npos);
    JAGE_CHECK(c.state("anim.graph.add_state", "Outside", "../Test.clip.json").error.find("asset id of 16 hex digits") != std::string::npos);
    JAGE_CHECK(c.state("anim.graph.add_state", "Mask", "animals/Arm.avatarmask.json").error.find("is no clip") != std::string::npos);
    const ed::CommandResult many = c.state("anim.graph.add_state", "Many", "animals/adventurer.glb");
    JAGE_CHECK(!many.ok && many.error.find("clip_name") != std::string::npos && many.error.find("Walk") != std::string::npos);
    JAGE_CHECK(c.state("anim.graph.add_state", "Wrong", "animals/adventurer.glb", "Moonwalk").error.find("its clips: ") != std::string::npos);
    JAGE_CHECK(c.state("anim.graph.add_state", "OneOnly", "animals/Wave.clip.json", "Rig|Wave").error.find("is one clip") != std::string::npos);
    JAGE_CHECK(!c.layer("anim.graph.add_layer", "Bad", "animals/Wave.clip.json").ok && !c.layer("anim.graph.add_layer", "Bad", "animals/nothing.avatarmask.json").ok);
    JAGE_CHECK(read(file) == before);
    // set_state refuses the same way and writes nothing
    JAGE_CHECK(c.state("anim.graph.add_state", "Idle", "animals/Wave.clip.json").ok);
    const std::string idle = read(file);
    JAGE_CHECK(!c.state("anim.graph.set_state", "Idle", "animals/nothing.clip.json").ok && read(file) == idle);
}

// Warp windows: anim.clip.set_warp adds and changes a window of a .clip.json and of a model's take (through its import setting),
// anim.clip.remove_warp takes one away, anim.clip.get lists them, and the timeline panel shows and edits them.
JAGE_TEST(commands, a_warp_window_is_set_and_removed_on_a_clip_json_and_a_models_take) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string wave = "animals/Wave.clip.json";
    auto warp_of = [&](const std::string& clip, const char* name) {
        const ed::CommandResult got = c.s.run("anim.clip.get", obj({{"clip", j::Value(clip)}, {"name", j::Value(name)}}));
        return got.ok ? got.value.find("clips")->as_array()[0].find("warp")->as_array() : j::Array{};
    };
    const ed::CommandResult added = c.s.run("anim.clip.set_warp", obj({{"path", j::Value(wave)}, {"target", j::Value("ledge")}, {"start", j::Value(0.2)}, {"end", j::Value(0.8)},
                                                                       {"max_scale", j::Value(j::Array{j::Value(2), j::Value(2.5), j::Value(2)})}}));
    JAGE_CHECK(added.ok && added.value.find("index")->as_int() == 0);
    j::Array w = warp_of(wave, "Wave");
    JAGE_CHECK(w.size() == 1 && w[0].find("target")->as_string() == "ledge" && w[0].find("max_scale")->as_array()[1].as_double() == 2.5 && std::abs(w[0].find("end")->as_double() - 0.8) < 1e-6);
    JAGE_CHECK(c.s.run("anim.clip.set_warp", obj({{"path", j::Value(wave)}, {"index", j::Value(0)}, {"pin", j::Value("LeftHand")}, {"pin_start", j::Value(0.3)}, {"pin_end", j::Value(0.5)}})).ok);
    w = warp_of(wave, "Wave");
    JAGE_CHECK(w.size() == 1 && w[0].find("pin")->as_string() == "LeftHand" && std::abs(w[0].find("start")->as_double() - 0.2) < 1e-6);
    // refusals name the reason and write nothing
    const std::string before = read(p::join(c.dir.path(), "assets/" + wave));
    const ed::CommandResult late = c.s.run("anim.clip.set_warp", obj({{"path", j::Value(wave)}, {"index", j::Value(0)}, {"end", j::Value(2)}}));
    const ed::CommandResult nameless = c.s.run("anim.clip.set_warp", obj({{"path", j::Value(wave)}, {"start", j::Value(0.1)}}));
    JAGE_CHECK(!late.ok && late.error.find("must lie in the clip") != std::string::npos && !nameless.ok && nameless.error.find("names no target") != std::string::npos);
    const ed::CommandResult overlap = c.s.run("anim.clip.set_warp", obj({{"path", j::Value(wave)}, {"target", j::Value("step")}, {"start", j::Value(0.5)}, {"end", j::Value(0.9)}}));
    JAGE_CHECK(!overlap.ok && overlap.error.find("overlaps warp window 0") != std::string::npos);
    JAGE_CHECK(read(p::join(c.dir.path(), "assets/" + wave)) == before);
    // the timeline panel: the window's row, its start moved to the scrub time
    std::unique_ptr<ed::Panel> panel = ed::make_panel("animtimeline");
    auto doc = std::make_unique<jage::ui::Document>();
    panel->build(c.s, doc->root());
    jage::ui::Element* row = doc->root().find("animtimeline-warp-0");
    jage::ui::Element* start_here = doc->root().find("animtimeline-warp-start-0");
    JAGE_CHECK(row != nullptr && start_here != nullptr && start_here->on_click);
    if (start_here != nullptr && start_here->on_click) start_here->on_click(*start_here);
    JAGE_CHECK(warp_of(wave, "Wave")[0].find("start")->as_double() == 0);
    JAGE_CHECK(c.s.run("anim.clip.remove_warp", obj({{"path", j::Value(wave)}, {"index", j::Value(0)}})).ok && warp_of(wave, "Wave").empty());
    // a model's take: the window lands in its import setting and the derived clip carries it
    const ed::CommandResult take = c.s.run("anim.clip.set_warp", obj({{"path", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}, {"target", j::Value("step")}, {"start", j::Value(0.1)}, {"end", j::Value(0.3)}}));
    JAGE_CHECK(take.ok && take.value.find("take")->as_string() == "Walk");
    w = warp_of("animals/adventurer.glb", "Walk");
    JAGE_CHECK(w.size() == 1 && w[0].find("target")->as_string() == "step");
    const ed::CommandResult settings = c.s.run("asset.settings", obj({{"path", j::Value("animals/adventurer.glb")}}));
    JAGE_CHECK(settings.ok && j::write(settings.value).find("\"warp\"") != std::string::npos);
    const ed::CommandResult several = c.s.run("anim.clip.set_warp", obj({{"path", j::Value("animals/adventurer.glb")}, {"target", j::Value("x")}}));
    JAGE_CHECK(!several.ok && several.error.find("several takes") != std::string::npos);
    JAGE_CHECK(c.s.run("anim.clip.remove_warp", obj({{"path", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}, {"index", j::Value(0)}})).ok && warp_of("animals/adventurer.glb", "Walk").empty());
}

// The editor shows the contacts an import finds, and a contact set or removed by hand keeps the others.
JAGE_TEST(commands, contacts_an_import_finds_are_the_ones_the_editor_edits) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string body = "animals/adventurer.glb";
    const auto run = [&](const char* command, j::Object args) {
        const ed::CommandResult r = c.s.run(command, j::Value(std::move(args)));
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        return r;
    };
    // what the editor lists and what the game's derivation holds
    const auto listed = [&] {
        const ed::CommandResult got = run("anim.clip.get", {{"clip", j::Value(body)}, {"name", j::Value("Idle")}});
        return got.ok ? got.value.find("clips")->as_array()[0].find("contacts")->as_array() : j::Array{};
    };
    const auto played = [&] {
        std::vector<std::string> files;
        std::string error;
        JAGE_CHECK(jage::animation::derive_model_clips(c.dir.path(), body, files, error));
        for (const std::string& f : files) {
            std::vector<std::uint8_t> bytes;
            jage::animation::Clip clip;
            if (p::read_file(f, bytes) && jage::animation::deserialize_clip(bytes, clip) && clip.name == "Idle") return jage::animation::contacts_of(clip.markers, clip.duration, clip.settings.loop);
        }
        return std::vector<jage::animation::Contact>{};
    };
    JAGE_CHECK(run("asset.settings.set", {{"path", j::Value(body)}, {"field", j::Value("contacts")}, {"value", j::Value("find")}}).ok);
    JAGE_CHECK(listed().size() == 4 && played().size() == 4);
    // `jage anim` reads the same take
    const std::string model = p::join(c.dir.path(), "assets/" + body), out = p::join(c.dir.path(), "out.clip.json");
    std::vector<jage::animation::Clip> told;
    std::string why;
    JAGE_CHECK(jage::animation::clips_of(model, told, nullptr, why));
    for (const jage::animation::Clip& clip : told) if (clip.name == "Idle") JAGE_CHECK(jage::animation::contacts_of(clip.markers, clip.duration, clip.settings.loop).size() == 4);
    for (const std::vector<std::string_view>& line : {std::vector<std::string_view>{"retarget", model, model, "--clip", "Idle", "--contacts", "off", "--out", out}, {"solve", model, "--clip", "Idle", "--out", out}}) {
        j::Value written;
        jage::animation::ClipSource made;
        JAGE_CHECK(jage::core::run_command(*jage::core::find_command("anim"), line) == 0);
        JAGE_CHECK(jage::animation::load_json_file(out, written, why) && jage::animation::clip_from_json(written, made, why));
        JAGE_CHECK(jage::animation::contacts_of(made.markers, made.duration, made.settings.loop).size() == 4 && p::remove_file(out));
    }

    // a grip beside the feet: they stay, for the editor and for the game
    const ed::CommandResult held = run("anim.clip.set_contact", {{"path", j::Value(body)}, {"name", j::Value("Idle")}, {"limb", j::Value("hand.L")}, {"from", j::Value(0.5)}, {"to", j::Value(1.0)}, {"on", j::Value("RightHand")}});
    JAGE_CHECK(held.ok && listed().size() == 5 && played().size() == 5);

    // no whole number of a contact is no contact
    const std::string manifest = p::join(c.dir.path(), "assets.manifest.json");
    const std::string before = read(manifest);
    JAGE_CHECK(!before.empty());
    for (const double index : {-1.0, 0.5, 5.0}) {
        JAGE_CHECK(!c.s.run("anim.clip.remove_contact", obj({{"path", j::Value(body)}, {"name", j::Value("Idle")}, {"index", j::Value(index)}})).ok);
        JAGE_CHECK(!c.s.run("anim.clip.set_contact", obj({{"path", j::Value(body)}, {"name", j::Value("Idle")}, {"index", j::Value(index)}, {"to", j::Value(0.9)}})).ok);
    }
    JAGE_CHECK(read(manifest) == before && listed().size() == 5);

    // the last one taken away stays away
    for (int left = 5; left > 0; --left) {
        JAGE_CHECK(run("anim.clip.remove_contact", {{"path", j::Value(body)}, {"name", j::Value("Idle")}, {"index", j::Value(0)}}).ok);
        JAGE_CHECK(listed().size() == static_cast<std::size_t>(left - 1));
    }
    JAGE_CHECK(played().empty());
    JAGE_CHECK(run("anim.clip.find_contacts", {{"path", j::Value(body)}, {"name", j::Value("Idle")}}).ok && listed().size() == 4 && played().size() == 4);
    // undone it is none again, and none after another import
    JAGE_CHECK(run("edit.undo", {}).ok && listed().empty() && played().empty());
    JAGE_CHECK(run("edit.undo", {}).ok && listed().size() == 1);
}

// The five commands that write contacts are taken back in one step each, and what is no place, time or index is refused before anything is written.
JAGE_TEST(commands, contact_edits_are_undone_and_bad_values_refused) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string body = "animals/adventurer.glb", clip = "animals/Carried.clip.json", file = p::join(c.dir.path(), "assets/" + clip);
    const auto with = [&](j::Object args) { args.emplace_back("path", j::Value(clip)); return j::Value(std::move(args)); };
    const j::Value aside(j::Array{obj({{"limb", j::Value("foot.L")}, {"time", j::Value(0.5)}, {"by", j::Value(j::Array{j::Value(0.05), j::Value(0), j::Value(0)})}})});
    const std::pair<const char*, j::Object> edits[] = {
        {"anim.clip.retarget", {{"clip", j::Value(body)}, {"name", j::Value("Idle")}, {"avatar", j::Value(body)}}},
        {"anim.clip.set_contact", {{"limb", j::Value("hand.L")}, {"from", j::Value(0.5)}, {"to", j::Value(1.0)}, {"on", j::Value("RightHand")}}},
        {"anim.clip.remove_contact", {{"index", j::Value(0)}}},
        {"anim.clip.find_contacts", {{"avatar", j::Value(body)}}},
        {"anim.clip.solve", {{"avatar", j::Value(body)}, {"moves", aside}}},
    };
    std::vector<std::string> stood{std::string()};
    for (const auto& [command, args] : edits) {
        const ed::CommandResult r = c.s.run(command, with(args));
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(r.ok && read(file) != stood.back());
        stood.push_back(read(file));
    }
    for (std::size_t n = stood.size() - 1; n > 1; --n) JAGE_CHECK(c.s.run("anim.undo", with({})).ok && read(file) == stood[n - 1]);
    JAGE_CHECK(c.s.run("anim.undo", with({})).ok && !p::exists(file));
    for (std::size_t n = 1; n < stood.size(); ++n) JAGE_CHECK(c.s.run("anim.redo", with({})).ok && read(file) == stood[n]);

    const auto refused = [&](const char* command, j::Object args, std::string_view says) {
        const ed::CommandResult r = c.s.run(command, with(std::move(args)));
        const bool told = !r.ok && r.error.find(says) != std::string::npos;
        if (!told) std::printf("    %s: %s\n", command, r.ok ? "taken" : r.error.c_str());
        return told && read(file) == stood.back();
    };
    const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    const auto metres = [](double x) { return j::Value(j::Array{j::Value(x), j::Value(0), j::Value(0)}); };
    const auto move = [&](double x) { return j::Value(j::Array{obj({{"limb", j::Value("foot.L")}, {"time", j::Value(0.5)}, {"by", metres(x)}})}); };
    for (const double x : {inf, nan, 1e30, -1e9}) {
        JAGE_CHECK(refused("anim.clip.solve", {{"avatar", j::Value(body)}, {"end", metres(x)}}, "end is"));
        JAGE_CHECK(refused("anim.clip.solve", {{"avatar", j::Value(body)}, {"end_turn", j::Value(x)}}, "end_turn is"));
        JAGE_CHECK(refused("anim.clip.solve", {{"avatar", j::Value(body)}, {"moves", move(x)}}, "a move names"));
        JAGE_CHECK(refused("anim.clip.set_contact", {{"limb", j::Value("hand.R")}, {"from", j::Value(x)}, {"to", j::Value(1.0)}}, ""));
    }
    // a second contact of the same part at the same time cuts neither
    const j::Object grip{{"limb", j::Value("hand.R")}, {"from", j::Value(0.4)}, {"to", j::Value(0.8)}};
    JAGE_CHECK(c.s.run("anim.clip.set_contact", with(grip)).ok);
    stood.push_back(read(file));
    JAGE_CHECK(refused("anim.clip.set_contact", {{"limb", j::Value("hand.R")}, {"from", j::Value(0.7)}, {"to", j::Value(1.0)}}, "meets the contact hand.R"));
    const ed::CommandResult next = c.s.run("anim.clip.set_contact", with({{"limb", j::Value("hand.R")}, {"from", j::Value(0.9)}, {"to", j::Value(1.0)}}));
    JAGE_CHECK(next.ok);
    stood.push_back(read(file));
    if (next.ok) JAGE_CHECK(refused("anim.clip.set_contact", {{"index", *next.value.find("index")}, {"from", j::Value(0.6)}}, "meets the contact hand.R"));
}

// Contacts of a model's take and of a .clip.json: found, set, removed, checked, carried over and moved, in the commands and in both panels.
JAGE_TEST(commands, contacts_are_found_set_and_solved_in_a_clip_json_and_a_models_take) {
    ClipProject c;
    JAGE_CHECK(c.open());
    if (c.s.assets() == nullptr) return;
    const std::string body = "animals/adventurer.glb", carried = "animals/Carried.clip.json", file = p::join(c.dir.path(), "assets/" + carried);
    const auto run = [&](const char* command, j::Object args) {
        const ed::CommandResult r = c.s.run(command, j::Value(std::move(args)));
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        return r;
    };
    const auto contacts_of = [&](const std::string& clip, const char* name) {
        const ed::CommandResult got = run("anim.clip.get", {{"clip", j::Value(clip)}, {"name", j::Value(name)}});
        return got.ok ? got.value.find("clips")->as_array()[0].find("contacts")->as_array() : j::Array{};
    };
    // a take: the contacts become its markers in the import settings
    JAGE_CHECK(contacts_of(body, "Idle").empty());
    JAGE_CHECK(run("anim.clip.find_contacts", {{"path", j::Value(body)}, {"name", j::Value("Idle")}}).ok);
    JAGE_CHECK(contacts_of(body, "Idle").size() == 4);
    const ed::CommandResult settings = run("asset.settings", {{"path", j::Value(body)}});
    JAGE_CHECK(settings.ok && j::write(settings.value).find("plant.L") != std::string::npos);
    JAGE_CHECK(!c.s.run("anim.clip.find_contacts", obj({{"path", j::Value(body)}})).ok);

    // carried to a body: the file, and the figures before and after
    const ed::CommandResult made = run("anim.clip.retarget", {{"clip", j::Value(body)}, {"name", j::Value("Idle")}, {"avatar", j::Value(body)}, {"path", j::Value(carried)}});
    JAGE_CHECK(made.ok && made.value.find("after") != nullptr && made.value.find("after")->find("slip_mm")->as_double() < 1 && made.value.find("remarks")->as_array().empty());
    JAGE_CHECK(p::exists(file) && contacts_of(carried, "Idle").size() == 4);
    const ed::CommandResult nowhere = c.s.run("anim.clip.retarget", obj({{"clip", j::Value(body)}, {"name", j::Value("Idle")}, {"avatar", j::Value(body)}, {"path", j::Value("../Carried.clip.json")}}));
    JAGE_CHECK(!nowhere.ok && nowhere.error.find("below the assets folder") != std::string::npos);

    // a hand's contact is added, changed and taken away; a refusal writes nothing
    const ed::CommandResult held = run("anim.clip.set_contact", {{"path", j::Value(carried)}, {"limb", j::Value("hand.L")}, {"from", j::Value(0.5)}, {"to", j::Value(1.0)}, {"on", j::Value("RightHand")}});
    JAGE_CHECK(held.ok && contacts_of(carried, "Idle").size() == 5);
    const auto index = held.ok ? static_cast<std::size_t>(held.value.find("index")->as_double()) : 0;
    j::Array now = contacts_of(carried, "Idle");
    JAGE_CHECK(index < now.size() && now[index].find("limb")->as_string() == "hand.L" && now[index].find("on")->as_string() == "RightHand");
    const std::string before = read(file);
    const ed::CommandResult late = c.s.run("anim.clip.set_contact", obj({{"path", j::Value(carried)}, {"index", j::Value(static_cast<std::int64_t>(index))}, {"to", j::Value(9)}}));
    const ed::CommandResult tail = c.s.run("anim.clip.set_contact", obj({{"path", j::Value(carried)}, {"limb", j::Value("tail")}}));
    JAGE_CHECK(!late.ok && late.error.find("must lie in the clip") != std::string::npos && !tail.ok && tail.error.find("limb is foot.L") != std::string::npos);
    JAGE_CHECK(read(file) == before);

    // the timeline: a row and a lane per contact, its start moved to the scrub time, and taken away
    std::unique_ptr<ed::Panel> timeline = ed::make_panel("animtimeline");
    auto doc = std::make_unique<jage::ui::Document>();
    JAGE_CHECK(run("anim.clip.get", {{"clip", j::Value(carried)}}).ok);
    timeline->build(c.s, doc->root());
    const std::string row = std::to_string(index);
    const auto press = [&](jage::ui::Document& in, const std::string& id) {
        jage::ui::Element* e = in.root().find(id);
        JAGE_CHECK(e != nullptr && e->on_click);
        if (e != nullptr && e->on_click) e->on_click(*e);
    };
    JAGE_CHECK(doc->root().find("animtimeline-contact-" + row) != nullptr);
    press(*doc, "animtimeline-contact-from-" + row);
    JAGE_CHECK(contacts_of(carried, "Idle").size() == 5);
    now = contacts_of(carried, "Idle");
    JAGE_CHECK(std::any_of(now.begin(), now.end(), [](const j::Value& v) { return v.find("limb")->as_string() == "hand.L" && v.find("from")->as_double() == 0; }));
    for (std::size_t i = 0; i < now.size(); ++i) if (now[i].find("limb")->as_string() == "hand.L") JAGE_CHECK(run("anim.clip.remove_contact", {{"path", j::Value(carried)}, {"index", j::Value(static_cast<std::int64_t>(i))}}).ok);
    JAGE_CHECK(contacts_of(carried, "Idle").size() == 4);

    // a foot set 5 cm further out, the clip still stands; a take needs a file to write
    const j::Value moves(j::Array{obj({{"limb", j::Value("foot.L")}, {"time", j::Value(0.5)}, {"by", j::Value(j::Array{j::Value(0.05), j::Value(0), j::Value(0)})}})});
    const ed::CommandResult moved = run("anim.clip.solve", {{"path", j::Value(carried)}, {"avatar", j::Value(body)}, {"moves", moves}});
    JAGE_CHECK(moved.ok && moved.value.find("after")->find("slip_mm")->as_double() < 1 && read(file) != before);
    JAGE_CHECK(c.s.run("anim.clip.solve", obj({{"path", j::Value(body)}, {"name", j::Value("Idle")}, {"moves", moves}})).error.find("name a .clip.json as out") != std::string::npos);
    const ed::CommandResult checked = run("anim.clip.check", {{"clip", j::Value(carried)}, {"avatar", j::Value(body)}, {"source", j::Value(body)}, {"source_name", j::Value("Idle")}});
    JAGE_CHECK(checked.ok && checked.value.find("contacts")->as_array().size() == 4 && checked.value.find("fastest_joint") != nullptr);
    JAGE_CHECK(checked.value.find("feet") != nullptr && checked.value.find("feet")->as_array().size() == 2);
    JAGE_CHECK(c.s.run("anim.clip.check", obj({{"clip", j::Value(carried)}})).error.find("has no rig") != std::string::npos);

    // the avatar panel: its Check Clip and Retarget Clip say why nothing was measured
    JAGE_CHECK(run("anim.avatar.new", {{"model", j::Value(body)}, {"path", j::Value("animals/Body.avatar.json")}}).ok);
    std::unique_ptr<ed::Panel> avatar = ed::make_panel("avatar");
    auto page = std::make_unique<jage::ui::Document>();
    avatar->build(c.s, page->root());
    const auto type = [&](const char* id, const std::string& text) {
        jage::ui::Element* e = page->root().find(id);
        JAGE_CHECK(e != nullptr && e->on_change);
        if (e != nullptr && e->on_change) { e->set_text(text); e->on_change(*e); }
    };
    type("avatar-clip", body);
    type("avatar-clip-name", "Idle");
    type("avatar-clip-out", "animals/Panel.clip.json");
    press(*page, "avatar-retarget");
    page = std::make_unique<jage::ui::Document>();
    avatar->build(c.s, page->root());
    JAGE_CHECK(page->root().find("avatar-check-before") != nullptr && page->root().find("avatar-check-after") != nullptr);
    JAGE_CHECK(p::exists(p::join(c.dir.path(), "assets/animals/Panel.clip.json")));
}

// Pose database editor commands: create, add/remove clip, build and undo/redo through write_doc.
JAGE_TEST(commands, anim_posedb_commands_edit_build_and_undo_cleanly) {
    ClipProject c;
    JAGE_CHECK(c.open());
    const std::string pdb = "animals/loco.posedb.json";
    JAGE_CHECK(c.s.run("anim.posedb.new", obj({{"path", j::Value(pdb)}})).ok);
    const ed::CommandResult got0 = c.s.run("anim.posedb.get", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(got0.ok && got0.value.find("clips")->as_array().empty());
    const ed::CommandResult added = c.s.run("anim.posedb.add_clip", obj({{"path", j::Value(pdb)}, {"clip", j::Value("animals/adventurer.glb")}, {"clip_name", j::Value("Walk")}, {"tag_mask", j::Value(1)}, {"no_reselection", j::Value(true)}, {"continuing_bias", j::Value(6)}}));
    JAGE_CHECK(added.ok);
    const ed::CommandResult got1 = c.s.run("anim.posedb.get", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(got1.ok && got1.value.find("clips")->as_array().size() == 1);
    const j::Value& row = got1.value.find("clips")->as_array().front();
    JAGE_CHECK(row.find("no_reselection")->as_bool() && row.find("continuing_bias")->as_double() == 6);
    const ed::CommandResult built = c.s.run("anim.posedb.build", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(built.ok && built.value.find("frames")->as_double() > 0 && built.value.find("blocks")->as_double() > 0);
    JAGE_CHECK(c.s.run("anim.undo", obj({{"path", j::Value(pdb)}})).ok);
    const ed::CommandResult after_undo = c.s.run("anim.posedb.get", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(after_undo.ok && after_undo.value.find("clips")->as_array().empty());
    JAGE_CHECK(c.s.run("anim.redo", obj({{"path", j::Value(pdb)}})).ok);
    const ed::CommandResult after_redo = c.s.run("anim.posedb.get", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(after_redo.ok && after_redo.value.find("clips")->as_array().size() == 1);
    JAGE_CHECK(c.s.run("anim.posedb.remove_clip", obj({{"path", j::Value(pdb)}, {"index", j::Value(0)}})).ok);
    const ed::CommandResult after_rm = c.s.run("anim.posedb.get", obj({{"path", j::Value(pdb)}}));
    JAGE_CHECK(after_rm.ok && after_rm.value.find("clips")->as_array().empty());
}

// The adventurer placed by model.place (bone entities) and as the probe placed it (an entity per mesh, no bone entities), both with
// an Animator playing Walk: in play mode each poses as the runtime sampler poses the model's rig at the animator's clip time.
JAGE_TEST(commands, a_placed_skinned_model_animates_in_play_mode_as_its_clip_preview) {
    jage::animation::link_animation_components();
    const jage::test::TempDir root_dir = temp_project("model-play");
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/animals")) && p::write_file(p::join(root, "assets/animals/adventurer.glb"), glb));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const ed::CommandResult placed = s.run("model.place", obj({{"path", j::Value("animals/adventurer.glb")}, {"clip", j::Value("Walk")}}));
    JAGE_CHECK(placed.ok);
    if (!placed.ok) { std::printf("    %s\n", placed.error.c_str()); return; }
    // the probe's placement: an Animator on a root, an entity per mesh with an empty SkinnedMesh
    const std::string graph = s.active()->doc->find(jage::scene::LocalId::parse(placed.value.find("created")->as_string()))->components.at("Animator").find("graph")->as_string();
    const ed::CommandResult flat = s.run("entity.create", obj({{"name", j::Value("Flat")}}));
    const std::string flat_id = flat.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(flat_id)}, {"type", j::Value("Animator")}, {"value", obj({{"graph", j::Value(graph)}})}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(flat_id)}, {"type", j::Value("AnimationBudget")}, {"value", obj({{"frame_us", j::Value(1550)}})}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(flat_id)}, {"type", j::Value("AnimationLod")}})).ok);
    std::string first_mesh;
    for (const jage::assets::SubAsset& sub : s.assets()->find_path("animals/adventurer.glb")->subassets) {
        if (!sub.name.starts_with("mesh:")) continue;
        const ed::CommandResult part = s.run("entity.create", obj({{"name", j::Value("flat-" + sub.name.substr(5))}, {"parent", j::Value(flat_id)}}));
        const std::string id = part.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"mesh", j::Value(sub.id.str())}})}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("SkinnedMesh")}})).ok);
        if (first_mesh.empty()) first_mesh = sub.id.str() + ":flat-" + sub.name.substr(5);
    }
    JAGE_CHECK(s.run("play.start").ok && s.world() != nullptr);
    if (s.world() == nullptr) return;
    for (int i = 0; i < 20; ++i) JAGE_CHECK(s.run("play.step").ok);
    s.tick(1.0f / 60.0f);  // paused after a step: the presentation alone, at render alpha 1, the stepped pose
    const auto live = s.run("anim.live");
    const auto* counters = live.value.find("stats");
    JAGE_CHECK(live.ok && counters && counters->find("budget_us") && counters->find("budget_us")->as_int() == 1550 && counters->find("interpolated"));
    jage::ecs::World& w = *s.world();
    std::map<std::string, jage::ecs::Entity> by_name;
    for (const jage::scene::LocalId id : s.active()->doc->all()) if (!by_name.contains(s.active()->doc->find(id)->name)) by_name[s.active()->doc->find(id)->name] = s.play_entity(id);
    const jage::ecs::Entity flat_root = s.play_entity(jage::scene::LocalId::parse(flat_id));
    const auto clip_time = [&](jage::ecs::Entity e) {
        const auto* st = w.get_read<jage::animation::AnimatorState>(e);
        return st != nullptr && st->layers.size() > 0 ? jage::animation::normalized(st->layers[0].time) - std::floor(jage::animation::normalized(st->layers[0].time)) : -1.0;
    };
    const double t_placed = clip_time(by_name["adventurer"]), t_flat = clip_time(flat_root);
    std::printf("    presented clip time placed %.4f flat %.4f (normalised)\n", t_placed, t_flat);
    JAGE_CHECK(t_placed > 0 && t_flat > 0);
    const ed::CommandResult runtime = s.run("anim.pose", obj({{"clip", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}}));
    JAGE_CHECK(runtime.ok);
    if (!runtime.ok) return;
    const double duration = runtime.value.find("duration")->as_double();
    const ed::CommandResult at = s.run("anim.pose", obj({{"clip", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}, {"time", j::Value(t_placed * duration)}}));
    const ed::CommandResult rest = s.run("anim.pose", obj({{"clip", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}, {"time", j::Value(0.0)}}));
    // the placed model: each bone entity's presented world against the sampler's model-space position
    const jage::animation::Presented shown = jage::animation::presented(w);
    double worst = 0, moved = 0;
    std::size_t compared = 0;
    for (std::size_t b = 0; b < at.value.find("bones")->as_array().size(); ++b) {
        const j::Value& bone = at.value.find("bones")->as_array()[b];
        const auto it = by_name.find(bone.find("name")->as_string());
        if (it == by_name.end() || shown.worlds == nullptr || !shown.worlds->contains(it->second.id())) continue;
        const jage::scene::Mat4 m = jage::scene::world_of(w, by_name["adventurer"]).inverse() * shown.worlds->at(it->second.id());
        for (int c = 0; c < 3; ++c) {
            worst = std::max(worst, std::fabs(static_cast<double>(m.m[12 + c]) - bone.find("position")->as_array()[static_cast<std::size_t>(c)].as_double()));
            moved = std::max(moved, std::fabs(bone.find("position")->as_array()[static_cast<std::size_t>(c)].as_double() - rest.value.find("bones")->as_array()[b].find("position")->as_array()[static_cast<std::size_t>(c)].as_double()));
        }
        ++compared;
    }
    std::printf("    placed: %zu bones compared, worst %.6f m, moved from rest %.3f m\n", compared, worst, moved);
    JAGE_CHECK(compared >= 20 && worst < 1e-4 && moved > 0.01);
    // the probe's placement: the skinned mesh's palette is the model rig's pose, no bone entities needed
    const std::uint64_t mesh = std::strtoull(first_mesh.substr(0, first_mesh.find(':')).c_str(), nullptr, 16);
    const jage::ecs::Entity part = by_name[first_mesh.substr(first_mesh.find(':') + 1)];
    jage::assets::MeshSkin skin;
    JAGE_CHECK(jage::assets::load_model_skin(*s.assets(), jage::assets::AssetId{mesh}, skin, error));
    std::vector<jage::animation::Mat4> palette(skin.joints.size());
    JAGE_CHECK(!palette.empty() && jage::animation::model_bones(w, part, mesh, palette));
    double flat_worst = 0;
    std::size_t flat_compared = 0;
    for (std::size_t jn = 0; jn < skin.joints.size(); ++jn)
        for (const j::Value& bone : at.value.find("bones")->as_array()) {
            if (bone.find("name")->as_string() != skin.joints[jn]) continue;
            for (int c = 0; c < 3; ++c) flat_worst = std::max(flat_worst, std::fabs(static_cast<double>(palette[jn].m[12 + c]) - bone.find("position")->as_array()[static_cast<std::size_t>(c)].as_double()));
            ++flat_compared;
        }
    std::printf("    probe placement: %zu joints compared, worst %.6f m\n", flat_compared, flat_worst);
    JAGE_CHECK(flat_compared == skin.joints.size() && flat_worst < 1e-4);
    for (const ed::ConsoleEntry& e : s.console()) JAGE_CHECK(e.message.find("is on the skeleton") == std::string::npos);
    JAGE_CHECK(std::fabs(t_flat - t_placed) < 1e-6);
    for (auto e : {flat_root, by_name["adventurer"]})
        w.get<jage::animation::Animator>(e)->culling_mode = jage::animation::AnimatorCulling::CullUpdateTransforms;
    const auto camera = w.create<jage::renderer::Camera, jage::scene::Transform>();
    auto* transform = w.get<jage::scene::Transform>(camera);
    transform->position = {0, 1, -8};
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().hidden == 2 && jage::animation::stats().evaluated == 0);
    jage::animation::set_preview_view(w, [](auto, float) { return jage::animation::LodProjection{8, 0.2f, true}; });
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().evaluated == 2);
    jage::animation::set_preview_view(w, {});
    const auto second = w.create<jage::renderer::Camera, jage::scene::Transform>();
    w.get<jage::scene::Transform>(second)->position = {0, 1, 8};
    w.get<jage::renderer::Camera>(second)->priority = -1;
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().evaluated == 2);
    w.get<jage::renderer::Camera>(second)->target_texture.id = 42;
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().evaluated == 2);
    w.set_enabled(second, false);
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().hidden == 2);
    const auto sun = w.create<jage::renderer::Light, jage::scene::Transform>();
    w.get<jage::renderer::Light>(sun)->kind = jage::renderer::LightKind::Directional;
    jage::animation::present_world(w, 1, 1.0f / 60);
    const auto* caps = jage::animation::presented(w).skin_limits;
    JAGE_CHECK(jage::animation::stats().evaluated == 2 && caps && caps->contains(flat_root.id()) && caps->at(flat_root.id()) == 2);
    w.get<jage::scene::Transform>(camera)->position = {0, 1, 8};
    jage::animation::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(jage::animation::stats().evaluated == 2);
    (void)s.run("play.stop");
    (void)p::remove_directory(root);
}

namespace {
// the adventurer copied into a fresh project and scanned
jage::test::TempDir adventurer_project(const char* tag) {
    jage::test::TempDir root_dir = temp_project(tag);
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/animals")) && p::write_file(p::join(root, "assets/animals/adventurer.glb"), glb));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    return root_dir;
}
// the worst distance of the placed model's presented bones from the take's pose at `seconds` (anim.pose, the import's clip)
double presented_against_pose(ed::Session& s, jage::scene::LocalId root, double seconds) {
    const ed::CommandResult at = s.run("anim.pose", obj({{"clip", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}, {"time", j::Value(seconds)}}));
    if (!at.ok || s.world() == nullptr) return 1e9;
    jage::ecs::World& w = *s.world();
    std::map<std::string, jage::ecs::Entity> by_name;
    for (const jage::scene::LocalId id : s.active()->doc->all()) by_name.emplace(s.active()->doc->find(id)->name, s.play_entity(id));
    const jage::animation::Presented shown = jage::animation::presented(w);
    const jage::scene::Mat4 to_model = jage::scene::world_of(w, s.play_entity(root)).inverse();
    double worst = 0;
    std::size_t compared = 0;
    for (const j::Value& bone : at.value.find("bones")->as_array()) {
        const auto it = by_name.find(bone.find("name")->as_string());
        if (it == by_name.end() || shown.worlds == nullptr || !shown.worlds->contains(it->second.id())) continue;
        const jage::scene::Mat4 m = to_model * shown.worlds->at(it->second.id());
        for (int c = 0; c < 3; ++c) worst = std::max(worst, std::fabs(static_cast<double>(m.m[12 + c]) - bone.find("position")->as_array()[static_cast<std::size_t>(c)].as_double()));
        ++compared;
    }
    return compared >= 20 ? worst : 1e9;
}
}  // namespace

// A take setting changed between two plays reaches the second: the animation library's caches follow the new import.
JAGE_TEST(commands, a_take_setting_changed_between_two_plays_reaches_the_second) {
    jage::animation::link_animation_components();
    const jage::test::TempDir root_dir = adventurer_project("take-second-play");
    const std::string& root = root_dir.path();
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const ed::CommandResult placed = s.run("model.place", obj({{"path", j::Value("animals/adventurer.glb")}, {"clip", j::Value("Walk")}}));
    JAGE_CHECK(placed.ok);
    if (!placed.ok) return;
    const jage::scene::LocalId hero = jage::scene::LocalId::parse(placed.value.find("created")->as_string());
    const double duration = s.run("anim.pose", obj({{"clip", j::Value("animals/adventurer.glb")}, {"name", j::Value("Walk")}})).value.find("duration")->as_double();
    // past the end of the one-second take: looping, then held after the setting
    const auto play_to_the_end = [&](double& at) {
        JAGE_CHECK(s.run("play.start").ok && s.world() != nullptr);
        for (int i = 0; i < 38; ++i) JAGE_CHECK(s.run("play.step").ok);
        const auto* st = s.world() != nullptr ? s.world()->get_read<jage::animation::AnimatorState>(s.play_entity(hero)) : nullptr;
        at = st != nullptr && st->layers.size() > 0 ? jage::animation::normalized(st->layers[0].time) : -1.0;
    };
    double first = 0, second = 0;
    play_to_the_end(first);
    const double looped = presented_against_pose(s, hero, (first - std::floor(first)) * duration);
    JAGE_CHECK(s.run("play.stop").ok);
    // one take's keys merge into the settings: Attack's stays when Walk's is set
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("animals/adventurer.glb")}, {"field", j::Value("clips.Attack")}, {"value", obj({{"speed", j::Value(2.0)}})}})).ok);
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("animals/adventurer.glb")}, {"field", j::Value("clips.Walk")}, {"value", obj({{"loop", j::Value(false)}})}})).ok);
    const j::Value* clips = s.assets()->manifest().find_path("animals/adventurer.glb")->settings.find("clips");
    JAGE_CHECK(clips != nullptr && clips->find("Attack") != nullptr && clips->find("Attack")->find("speed")->as_double() == 2.0 && clips->find("Walk")->find("loop")->as_bool() == false);
    play_to_the_end(second);
    const double held = presented_against_pose(s, hero, duration), wrapped = presented_against_pose(s, hero, (second - std::floor(second)) * duration);
    std::printf("    first play at %.4f: %.6f m from the looped pose; second at %.4f: %.6f m from the last frame, %.3f m from the looped one\n", first, looped, second, held, wrapped);
    JAGE_CHECK(first > 1 && looped < 1e-4 && second > 1 && held < 1e-4 && wrapped > 0.05);
    (void)s.run("play.stop");
    (void)p::remove_directory(root);
}

// A model's takes derive under its entry's settings: another setting is another derivation.
JAGE_TEST(commands, another_take_setting_is_another_derivation_of_the_take) {
    const jage::test::TempDir root_dir = adventurer_project("take-derivation");
    const std::string& root = root_dir.path();
    const auto derive = [&](std::string& walk, bool& loop) {
        std::vector<std::string> files;
        std::string error;
        JAGE_CHECK(jage::animation::derive_model_clips(root, "animals/adventurer.glb", files, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        // the takes in the model's order: Idle, Walk, Attack
        walk = files.size() == 3 ? files[1] : std::string();
        std::vector<std::uint8_t> bytes;
        jage::animation::Clip c;
        loop = p::read_file(walk, bytes) && jage::animation::deserialize_clip(bytes, c) && c.settings.loop;
    };
    std::string before, after;
    bool loop_before = false, loop_after = true;
    derive(before, loop_before);
    {
        jage::assets::Manifest manifest;
        JAGE_CHECK(manifest.load(p::join(root, "assets.manifest.json")));
        const jage::assets::ManifestEntry* found = manifest.find_path("animals/adventurer.glb");
        JAGE_CHECK(found != nullptr);
        jage::assets::ManifestEntry* e = found != nullptr ? manifest.find(found->id) : nullptr;
        if (e != nullptr) manifest.touch(e->id);
        j::ParseError pe;
        if (e != nullptr) JAGE_CHECK(j::parse(R"({"clips": {"Walk": {"loop": false}}})", e->settings, pe));
        JAGE_CHECK(manifest.save());
    }
    derive(after, loop_after);
    std::printf("    Walk derived to %s (loop %d), then %s (loop %d)\n", p::file_name(before).data(), loop_before ? 1 : 0, p::file_name(after).data(), loop_after ? 1 : 0);
    JAGE_CHECK(!before.empty() && before != after && loop_before && !loop_after);
    (void)p::remove_directory(root);
}

// asset.settings of a model lists every take with what the import decided for it and why; a take setting changes that line.
JAGE_TEST(commands, asset_settings_lists_each_takes_import_decision) {
    const jage::test::TempDir root_dir = adventurer_project("take-decisions");
    const std::string& root = root_dir.path();
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const auto take = [&](const ed::CommandResult& r, std::string_view name) -> const j::Value* {
        const j::Value* takes = r.ok ? r.value.find("takes") : nullptr;
        if (takes == nullptr || takes->type() != j::Type::Array) return nullptr;
        for (const j::Value& t : takes->as_array()) if (t.find("name") != nullptr && t.find("name")->as_string() == name) return &t;
        return nullptr;
    };
    const ed::CommandResult before = s.run("asset.settings", obj({{"path", j::Value("animals/adventurer.glb")}}));
    JAGE_CHECK(before.ok && before.value.find("takes") != nullptr && before.value.find("takes")->as_array().size() == 3);
    for (const char* name : {"Idle", "Walk", "Attack"}) {
        const j::Value* t = take(before, name);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return;
        std::printf("    %s: loop %d cycle %d, %s; %s, travel %.3f m, removed %d\n", name, t->find("loop")->as_bool() ? 1 : 0, t->find("cycle")->as_bool() ? 1 : 0, t->find("decision")->as_string().c_str(),
                    t->find("root_travel")->as_string().c_str(), t->find("travel_m")->as_array()[2].as_double(), t->find("travel_removed")->as_bool() ? 1 : 0);
        JAGE_CHECK(t->find("loop")->as_bool() == t->find("cycle")->as_bool() && t->find("root_travel")->as_string() == "in_place" && t->find("travel_m")->as_array().size() == 3);
        JAGE_CHECK(t->find("decision")->as_string().starts_with(t->find("cycle")->as_bool() ? "loops: " : "plays once: "));
    }
    const j::Value* walk = take(before, "Walk");
    JAGE_CHECK(walk != nullptr && walk->find("loop")->as_bool() && walk->find("cycle")->as_bool());
    JAGE_CHECK(s.run("asset.settings.set", obj({{"path", j::Value("animals/adventurer.glb")}, {"field", j::Value("clips.Walk")}, {"value", obj({{"loop", j::Value(false)}})}})).ok);
    const ed::CommandResult after = s.run("asset.settings", obj({{"path", j::Value("animals/adventurer.glb")}}));
    walk = take(after, "Walk");
    const j::Value* idle_before = take(before, "Idle");
    const j::Value* idle_after = take(after, "Idle");
    JAGE_CHECK(walk != nullptr && !walk->find("loop")->as_bool() && walk->find("cycle")->as_bool() && walk->find("decision")->as_string() == "set to play once");
    JAGE_CHECK(idle_before != nullptr && idle_after != nullptr && idle_after->find("decision")->as_string() == idle_before->find("decision")->as_string());
    const auto path = *before.value.find("path");
    const auto set = [&](const char* field, const j::Value& value) {
        return s.run("asset.settings.set", obj({{"path", path}, {"field", j::Value(field)}, {"value", value}})).ok;
    };
    JAGE_CHECK(!set("sample_rate", j::Value(241)));
    JAGE_CHECK(set("sample_rate", j::Value(48)));
    JAGE_CHECK(set("clips.Walk", obj({{"sample_rate", j::Value(72)}})));
    const auto rates = s.run("asset.settings", obj({{"path", path}}));
    const auto at_rate = [](const j::Value* row, int hz, std::string_view origin) {
        return row && row->find("sample_rate") && row->find("sample_rate_source") &&
               row->find("sample_rate")->as_int() == hz && row->find("sample_rate_source")->as_string() == origin;
    };
    JAGE_CHECK(at_rate(take(rates, "Walk"), 72, "take") && at_rate(take(rates, "Idle"), 48, "model"));
    const auto packed = s.run("anim.clip.get", obj({{"clip", path}, {"name", j::Value("Walk")}}));
    const auto* rows = packed.ok ? packed.value.find("clips") : nullptr;
    JAGE_CHECK(rows && rows->as_array().size() == 1 && at_rate(&rows->as_array().front(), 72, "take"));
    JAGE_CHECK(set("clips.Walk", obj({{"sample_rate", j::Value()}})));
    const auto reset = s.run("asset.settings", obj({{"path", path}}));
    JAGE_CHECK(at_rate(take(reset, "Walk"), 48, "model") && !take(reset, "Walk")->find("loop")->as_bool());
    (void)p::remove_directory(root);
}

// A UiDocument is a scene component as any other: component.add, property.set and their CLI twins reach it (manual 13, "UI documents in a scene").
JAGE_TEST(commands, component_add_and_property_set_reach_a_ui_document) {
    const jage::test::TempDir root_dir = temp_project("ui-document");
    const std::string& root = root_dir.path();
    std::string error, id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Hud")}}));
        JAGE_CHECK(c.ok);
        if (!c.ok) return;
        id = c.value.find("created")->as_string();
        const ed::CommandResult added = s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("UiDocument")}}));
        if (!added.ok) std::printf("    component.add: %s\n", added.error.c_str());
        JAGE_CHECK(added.ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("UiDocument")}, {"field", j::Value("sort_order")}, {"value", j::Value(5)}})).ok);
        const std::string shown = j::write(s.run("entity.show", obj({{"id", j::Value(id)}})).value);
        JAGE_CHECK(shown.find("\"sort_order\": 5") != std::string::npos && shown.find("\"scale_mode\": \"ScaleWithScreenSize\"") != std::string::npos);
        JAGE_CHECK(s.run("scene.save").ok);
    }
    // the CLI twins edit headless and persist
    p::ProcessResult res;
    const std::string id_arg = "id=" + id;
    const std::string_view set[] = {"edit", "property.set", "--project", root, "--scene", "main", id_arg, "type=UiDocument", "field=reference_width", "value=1920"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, set, res));
    const std::string_view made[] = {"edit", "entity.create", "--project", root, "--scene", "main", "name=Menu"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, made, res));
    ed::Session check;
    check.autosave_enabled = false;
    JAGE_CHECK(check.open_project(root, error) && check.open_scene("main", error) != nullptr);
    const auto* menu = check.active()->doc->find_name("Menu");
    JAGE_CHECK(menu != nullptr);
    if (menu == nullptr) return;
    const std::string menu_arg = "id=" + menu->id.str();
    const std::string_view add[] = {"edit", "component.add", "--project", root, "--scene", "main", menu_arg, "type=UiDocument"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, add, res));
    ed::Session last;
    last.autosave_enabled = false;
    JAGE_CHECK(last.open_project(root, error) && last.open_scene("main", error) != nullptr);
    const auto* hud = last.active()->doc->find(jage::scene::LocalId::parse(id));
    const auto* menu_after = last.active()->doc->find_name("Menu");
    JAGE_CHECK(hud != nullptr && menu_after != nullptr);
    if (hud == nullptr || menu_after == nullptr) return;
    const auto saved = hud->components.find("UiDocument");
    JAGE_CHECK(saved != hud->components.end() && saved->second.find("sort_order")->as_int() == 5 && saved->second.find("reference_width")->as_double() == 1920);
    JAGE_CHECK(menu_after->components.find("UiDocument") != menu_after->components.end());
}

// Bug: no command chose the boot scene or the scenes a build ships; project.json had to be edited by hand. build.scenes sets both,
// the build leaves the other scenes out (its pack items and the shipped project.json), build.layout and the CLI show them.
JAGE_TEST(commands, build_scenes_sets_the_boot_scene_and_the_scenes_a_build_ships) {
    const jage::test::TempDir root_dir = temp_project("build-scenes");
    const std::string& root = root_dir.path();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error));
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("forest")}})).ok && s.run("scene.save").ok);
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("cave")}})).ok && s.run("scene.save").ok);
        const ed::CommandResult unknown = s.run("build.scenes", obj({{"boot", j::Value("lake")}}));
        JAGE_CHECK(!unknown.ok && unknown.error.find("its scenes: main, forest, cave") != std::string::npos);
        JAGE_CHECK(!s.run("build.scenes", obj({{"ship", j::Value(3.0)}})).ok);
        const ed::CommandResult set = s.run("build.scenes", obj({{"boot", j::Value("forest")}, {"ship", j::Value("cave")}}));
        JAGE_CHECK(set.ok);
        jage::scene::Project saved;
        JAGE_CHECK(saved.open(root, error));
        const jage::scene::DocumentEntry* main = saved.document("main");
        const jage::scene::DocumentEntry* forest = saved.document("forest");
        const jage::scene::DocumentEntry* cave = saved.document("cave");
        JAGE_CHECK(main != nullptr && forest != nullptr && cave != nullptr && !main->boot && !main->ship && forest->boot && forest->ship && cave->ship && !cave->boot);
        JAGE_CHECK(saved.unknown_keys().empty());
        const ed::CommandResult layout = s.run("build.layout");
        JAGE_CHECK(layout.ok && layout.value.find("scenes") != nullptr && layout.value.find("scenes")->as_array().size() == 3 && !layout.value.find("scenes")->as_array()[0].find("ship")->as_bool());
        // Development-only scene validation: refuses boot scene, unknown scene, and scene in both ship and development.
        JAGE_CHECK(!s.run("build.scenes", obj({{"development", j::Value("forest")}})).ok);
        JAGE_CHECK(!s.run("build.scenes", obj({{"development", j::Value("lake")}})).ok);
        JAGE_CHECK(!s.run("build.scenes", obj({{"ship", j::Value("cave")}, {"development", j::Value("cave")}})).ok);
        // Mark main as development-only: shipping layout omits it, development layout includes it, zero unknown keys.
        const ed::CommandResult dev_set = s.run("build.scenes", obj({{"development", j::Value("main")}}));
        JAGE_CHECK(dev_set.ok);
        JAGE_CHECK(saved.open(root, error) && saved.unknown_keys().empty());
        const jage::scene::DocumentEntry* main_dev = saved.document("main");
        JAGE_CHECK(main_dev != nullptr && !main_dev->ship && main_dev->ship_development);
        const ed::CommandResult dev_layout = s.run("build.layout", obj({{"development", j::Value(true)}}));
        JAGE_CHECK(dev_layout.ok && dev_layout.value.find("scenes") != nullptr && dev_layout.value.find("scenes")->as_array()[0].find("development")->as_bool());
        // Clear development flag back so the assertions below check main excluded from shipping as before.
        JAGE_CHECK(s.run("build.scenes", obj({{"development", j::Value("")}})).ok);
    }
    std::vector<jage::build::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(jage::build::collect_items(root, items, warnings, error));
    const auto item = [&](const char* key) { for (const jage::build::PackItem& i : items) if (i.key == key) return &i; return static_cast<const jage::build::PackItem*>(nullptr); };
    JAGE_CHECK(item("document:main") == nullptr && item("document:forest") != nullptr && item("document:cave") != nullptr);
    const jage::build::PackItem* project = item("file:project.json");
    JAGE_CHECK(project != nullptr && project->sources.size() == 1);
    if (project != nullptr && !project->sources.empty()) {
        const std::string shipped = read(p::join(root, project->sources[0]));
        JAGE_CHECK(shipped.find("\"forest\"") != std::string::npos && shipped.find("\"main\"") == std::string::npos);
    }
    // the CLI twin: every scene ships again
    p::ProcessResult res;
    const std::string_view all[] = {"edit", "build.scenes", "--project", root, "ship=main,forest,cave"};
    // a scene left out of the build is a key every reader of project.json knows: a play that fails on warnings runs
    const std::string_view leave_out[] = {"edit", "build.scenes", "--project", root, "ship=forest"};
    const std::string_view play[] = {"play", root, "--headless", "--frames", "2", "--fail-on", "warning"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, leave_out, res) && jage::test::run_process(JAGE_CLI_BINARY, play, res));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, all, res) && res.stdout_text.find("\"ship\": false") == std::string::npos);
    (void)p::remove_directory(root);
}

// Bug: undo knew boot and ship only: development set on a scene already left out made no step, and undone from ship it came back plain.
JAGE_TEST(commands, undo_and_redo_carry_the_development_flag_of_a_scene) {
    const jage::test::TempDir root_dir = temp_project("development-undo");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("sketch")}})).ok && s.run("scene.save").ok);
    const auto is = [&](bool ship, bool development) {
        jage::scene::Project saved;
        const jage::scene::DocumentEntry* d = saved.open(root_dir.path(), error) ? saved.document("sketch") : nullptr;
        return d != nullptr && d->ship == ship && d->ship_development == development;
    };
    JAGE_CHECK(s.run("build.scenes", obj({{"ship", j::Value("main")}})).ok && is(false, false));
    JAGE_CHECK(s.run("build.scenes", obj({{"development", j::Value("sketch")}})).ok && is(false, true));
    JAGE_CHECK(s.run("edit.undo").ok && is(false, false));
    JAGE_CHECK(s.run("edit.redo").ok && is(false, true));
    JAGE_CHECK(s.run("build.scenes", obj({{"ship", j::Value("main,sketch")}, {"development", j::Value("")}})).ok && is(true, false));
    JAGE_CHECK(s.run("edit.undo").ok && is(false, true));
    JAGE_CHECK(s.run("edit.redo").ok && is(true, false));
}

// Bug: scene.new made an empty scene and a boot scene without a camera played black without a word. scene.new adds the template's
// camera and sun unless camera_and_light is false; scene.validate and play mode name a boot scene without a screen camera.
JAGE_TEST(commands, a_new_scene_has_a_camera_and_light_and_a_camera_less_boot_scene_is_named) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root_dir = temp_project("new-scene-camera");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("lit")}})).ok);
    std::size_t cameras = 0, lights = 0;
    for (const jage::scene::LocalId id : s.active()->doc->all()) { cameras += s.active()->doc->find(id)->components.count("Camera"); lights += s.active()->doc->find(id)->components.count("Light"); }
    JAGE_CHECK(cameras == 1 && lights == 1);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("bare")}, {"camera_and_light", j::Value(false)}})).ok && s.active()->doc->all().empty());
    JAGE_CHECK(s.run("build.scenes", obj({{"boot", j::Value("bare")}})).ok);
    const ed::CommandResult v = s.run("scene.validate");
    JAGE_CHECK(v.ok && j::write(v.value).find("boot scene bare has no camera that renders to the screen") != std::string::npos);
    JAGE_CHECK(s.run("play.start").ok && s.run("play.step").ok);
    s.tick(1.0f / 60.0f);
    bool said = false;
    for (const auto& line : s.console()) if (line.message.find("scene bare has no camera that renders to the screen") != std::string::npos) said = true;
    JAGE_CHECK(said);
    (void)s.run("play.stop");
    // a camera that comes from a prefab instance counts, as it does in play
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("CamRig")}, {"prefab", j::Value(true)}})).ok);
    const ed::CommandResult cam = s.run("entity.create", obj({{"name", j::Value("Cam")}}));
    JAGE_CHECK(cam.ok && s.run("component.add", obj({{"id", j::Value(cam.value.find("created")->as_string())}, {"type", j::Value("Camera")}})).ok && s.run("scene.save").ok);
    JAGE_CHECK(s.run("scene.activate", obj({{"name", j::Value("bare")}})).ok && s.run("prefab.instantiate", obj({{"path", j::Value("prefabs/CamRig")}})).ok);
    const ed::CommandResult v2 = s.run("scene.validate");
    JAGE_CHECK(v2.ok && j::write(v2.value).find("has no camera") == std::string::npos);
    (void)p::remove_directory(root);
}

// Bug: entity.reparent kept the local Transform, so the probe's Deer jumped 2 m under its new parent. The world pose stays by
// default (through a turned and scaled parent too), keep_local keeps the local values, and either is one undo step.
JAGE_TEST(commands, reparent_keeps_the_world_pose_unless_asked_to_keep_the_local_transform) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir root_dir = temp_project("reparent");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.new", obj({{"name", j::Value("r")}, {"camera_and_light", j::Value(false)}})).ok);
    const auto make = [&](const char* name, const char* transform) {
        const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value(name)}}));
        const std::string id = c.ok ? c.value.find("created")->as_string() : std::string();
        j::Value v;
        j::ParseError pe;
        (void)j::parse(transform, v, pe);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", v}})).ok);
        return id;
    };
    const std::string station = make("Station1", R"({"position": [0, 0, -2], "rotation": [0, 0.70710678, 0, 0.70710678], "scale": [2, 2, 2]})");
    const std::string deer = make("Deer", R"({"position": [-2, 0, 0]})");
    const auto world = [&](const std::string& id) { const jage::scene::Mat4 m = jage::scene::document_world_matrix(*s.active()->doc, jage::scene::LocalId::parse(id)); return std::array<float, 3>{m.m[12], m.m[13], m.m[14]}; };
    const auto at = [](const std::array<float, 3>& v, float x, float y, float z) { return std::fabs(v[0] - x) < 1e-4f && std::fabs(v[1] - y) < 1e-4f && std::fabs(v[2] - z) < 1e-4f; };
    const std::size_t undo_before = s.active()->undo->undo_count();
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(deer)}, {"parent", j::Value(station)}})).ok);
    JAGE_CHECK(at(world(deer), -2, 0, 0) && s.active()->undo->undo_count() == undo_before + 1);
    const j::Value* scale = s.active()->doc->find(jage::scene::LocalId::parse(deer))->components.at("Transform").find("scale");
    JAGE_CHECK(scale != nullptr && std::fabs(scale->as_array()[0].as_double() - 0.5) < 1e-5);
    JAGE_CHECK(s.run("edit.undo").ok && at(world(deer), -2, 0, 0) && s.active()->doc->find(jage::scene::LocalId::parse(deer))->parent.value == 0);
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(deer)}, {"parent", j::Value(station)}, {"keep_local", j::Value(true)}})).ok && !at(world(deer), -2, 0, 0));
    (void)p::remove_directory(root);
}

// The Hierarchy window's drag: a row dropped onto another reparents it with its world pose kept, dropped onto the empty list makes it a root
JAGE_TEST(panels, a_hierarchy_row_dragged_onto_another_becomes_its_child_in_place) {
    const jage::test::TempDir root_dir = temp_project("hierarchy-drag");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.run("scene.new", obj({{"name", j::Value("d")}, {"camera_and_light", j::Value(false)}})).ok);
    const auto make = [&](const char* name, const char* position) {
        const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value(name)}}));
        const std::string id = c.ok ? c.value.find("created")->as_string() : std::string();
        j::Value v;
        j::ParseError pe;
        (void)j::parse(std::string(R"({"position": )") + position + "}", v, pe);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", v}})).ok);
        return id;
    };
    const std::string station = make("Station1", "[0, 0, -2]"), deer = make("Deer", "[-2, 0, 0]");
    std::unique_ptr<ed::Panel> panel = ed::make_panel("hierarchy");
    std::unique_ptr<jage::ui::Document> doc;
    const auto layout = [&]() -> jage::ui::Element& {
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        doc->set_size(320, 240);
        if (jage::ui::Element* list = doc->root().find("hierarchy-list")) list->set_inline_property("height", "200px");  // the editor's sheet lets it fill the panel
        (void)doc->update();
        return doc->root();
    };
    const auto drag = [&](const std::string& from, float x, float y) {
        jage::ui::Element* row = layout().find("row-" + from);
        JAGE_CHECK(row != nullptr);
        if (row == nullptr) return;
        const jage::ui::Rect r = row->box().world;
        jage::ui::PointerEvent ev;
        ev.x = r.x + 40;
        ev.y = r.y + r.height / 2;
        ev.button = jage::ui::PointerButton::Left;
        doc->pointer_down(ev);
        ev.x = x;
        ev.y = y;
        doc->pointer_move(ev);
        doc->pointer_up(ev);
    };
    const auto parent_of = [&](const std::string& id) { return s.active()->doc->find(jage::scene::LocalId::parse(id))->parent; };
    const jage::scene::Mat4 before = jage::scene::document_world_matrix(*s.active()->doc, jage::scene::LocalId::parse(deer));
    jage::ui::Element* target = layout().find("row-" + station);
    JAGE_CHECK(target != nullptr);
    if (target == nullptr) return;
    const jage::ui::Rect tr = target->box().world;
    drag(deer, tr.x + tr.width / 2, tr.y + tr.height / 2);
    const jage::scene::Mat4 after = jage::scene::document_world_matrix(*s.active()->doc, jage::scene::LocalId::parse(deer));
    JAGE_CHECK(parent_of(deer) == jage::scene::LocalId::parse(station) && std::fabs(after.m[12] - before.m[12]) < 1e-4f && std::fabs(after.m[14] - before.m[14]) < 1e-4f);
    // below the rows: a root again
    jage::ui::Element* last = layout().find("row-" + deer);
    JAGE_CHECK(last != nullptr);
    if (last == nullptr) return;
    const jage::ui::Rect lr = last->box().world;
    drag(deer, lr.x + lr.width / 2, lr.y + lr.height + 12);
    JAGE_CHECK(parent_of(deer).value == 0);
}

// Bug: undoing entity.create or entity.duplicate kept the removed entity selected. Undo gives back the selection the edit
// replaced, redo selects the made entity again, and the selection never names an entity the document lacks.
JAGE_TEST(commands, undoing_a_create_or_duplicate_gives_back_the_selection_it_replaced) {
    const jage::test::TempDir root_dir = temp_project("undo-selection");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.new", obj({{"name", j::Value("u")}, {"camera_and_light", j::Value(false)}})).ok);
    const ed::CommandResult sun = s.run("entity.create", obj({{"name", j::Value("Sun")}}));
    const jage::scene::LocalId sun_id = jage::scene::LocalId::parse(sun.value.find("created")->as_string());
    const ed::CommandResult station = s.run("entity.create", obj({{"name", j::Value("Station1")}}));
    JAGE_CHECK(station.ok && s.selection().size() == 1 && s.selection()[0] != sun_id);
    JAGE_CHECK(s.run("edit.undo").ok && s.selection().size() == 1 && s.selection()[0] == sun_id && s.primary() == sun_id);
    JAGE_CHECK(s.run("edit.redo").ok && s.selection().size() == 1 && s.selection()[0].str() == station.value.find("created")->as_string());
    const ed::CommandResult copy = s.run("entity.duplicate", obj({{"id", j::Value(sun_id.str())}}));
    JAGE_CHECK(copy.ok && s.run("edit.undo").ok);
    for (const jage::scene::LocalId id : s.selection()) JAGE_CHECK(s.active()->doc->find(id) != nullptr);
    JAGE_CHECK(s.selection().size() == 1 && s.selection()[0].str() == station.value.find("created")->as_string());
    (void)p::remove_directory(root);
}

namespace {
// A scene with A (child A1), B and C at the root, each with a Transform at x = 1, 2, 3; the ids by name.
struct SelectionScene {
    jage::test::TempDir root_dir;
    ed::Session s;
    std::map<std::string, std::string> id;
    bool ok = false;
    explicit SelectionScene(const char* tag) : root_dir(temp_project(tag)) {
        s.autosave_enabled = false;
        std::string error;
        if (!s.open_project(root_dir.path(), error) || !s.run("scene.new", obj({{"name", j::Value("sel")}, {"camera_and_light", j::Value(false)}})).ok) return;
        const auto make = [&](const char* name, const std::string& parent, double x) {
            j::Object args{{"name", j::Value(name)}};
            if (!parent.empty()) args.emplace_back("parent", j::Value(parent));
            const ed::CommandResult r = s.run("entity.create", j::Value(std::move(args)));
            if (!r.ok) return false;
            id[name] = r.value.find("created")->as_string();
            j::Array pos{j::Value(x), j::Value(0.0), j::Value(0.0)};
            return s.run("component.add", obj({{"id", j::Value(id[name])}, {"type", j::Value("Transform")}, {"value", obj({{"position", j::Value(std::move(pos))}})}})).ok;
        };
        ok = make("A", "", 1) && make("A1", id["A"], 1.5) && make("B", "", 2) && make("C", "", 3);
    }
    bool select(std::initializer_list<const char*> names) {
        j::Array ids;
        for (const char* n : names) ids.emplace_back(id[n]);
        return s.run("selection.set", obj({{"ids", j::Value(std::move(ids))}})).ok;
    }
    std::size_t steps() { return s.active()->undo->undo_count(); }
    std::vector<std::string> root_names() {
        std::vector<std::string> out;
        for (const jage::scene::LocalId r : s.active()->doc->roots()) out.push_back(s.active()->doc->find(r)->name);
        return out;
    }
};
}  // namespace

// Over the user's limit the oldest steps go after a command, never one of the newest hundred, and the console says how many.
JAGE_TEST(commands, the_oldest_undo_steps_go_over_the_limit_and_the_newest_hundred_stay) {
    SelectionScene f("undo-limit");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    const auto name = [](int i) { return std::to_string(i) + std::string(16384, 'x'); };
    const auto rename = [&](int i) { return s.run("entity.rename", obj({{"id", j::Value(f.id["A"])}, {"name", j::Value(name(i))}})).ok; };
    for (int i = 0; i < 130; ++i) JAGE_CHECK(rename(i));
    const std::size_t place = s.undo_mark();
    JAGE_CHECK(s.undo_megabytes == 1024 && f.steps() == place && place >= 130);
    s.undo_megabytes = 1;  // the steps hold 4 MiB
    JAGE_CHECK(rename(130) && f.steps() == 100 && s.undo_mark() == place + 1);
    const std::string said = "Undo: the " + std::to_string(place + 1 - 100) + " oldest steps are gone";
    JAGE_CHECK(std::any_of(s.console().begin(), s.console().end(), [&](const ed::ConsoleEntry& e) { return e.message.starts_with(said); }));
    for (int i = 0; i < 100; ++i) JAGE_CHECK(s.undo().ok);
    JAGE_CHECK(!s.undo().ok && s.active()->doc->find(jage::scene::LocalId::parse(f.id["A"]))->name == name(30));
    // the choice is the user's: another session has it, a value outside the range changes nothing
    const ed::CommandResult set = s.run("edit.undo_limit", obj({{"megabytes", j::Value(2048)}}));
    JAGE_CHECK(set.ok && set.value.find("megabytes")->as_int() == 2048 && s.undo_megabytes == 2048);
    JAGE_CHECK(!s.run("edit.undo_limit", obj({{"megabytes", j::Value(63)}})).ok && !s.run("edit.undo_limit", obj({{"megabytes", j::Value(65537)}})).ok && s.undo_megabytes == 2048);
    ed::Session other;
    std::string error;
    JAGE_CHECK(other.open_project(f.root_dir.path(), error) && other.undo_megabytes == 2048);
    JAGE_CHECK(s.run("edit.undo_limit", obj({{"megabytes", j::Value(1024)}})).ok);
}

// Bug: Duplicate copied only the primary; it copies every selected subtree in tree order, selects the copies, one undo step
JAGE_TEST(commands, duplicate_copies_the_whole_selection_in_order_and_selects_the_copies) {
    SelectionScene f("dup-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.select({"C", "A", "A1"}));
    const std::size_t steps = f.steps();
    const ed::CommandResult r = f.s.run("entity.duplicate");
    const std::vector<std::string> names = f.root_names();
    std::string joined;
    for (const std::string& n : names) joined += n + ",";
    std::printf("    roots after Duplicate: %s selection %zu, undo steps %zu -> %zu\n", joined.c_str(), f.s.selection().size(), steps, f.steps());
    JAGE_CHECK(r.ok && (names == std::vector<std::string>{"A", "B", "C", "A Copy", "C Copy"}) && f.steps() == steps + 1);
    JAGE_CHECK(f.s.selection().size() == 2);
    const jage::scene::Entity* a_copy = f.s.selection().empty() ? nullptr : f.s.active()->doc->find(f.s.selection()[0]);
    JAGE_CHECK(a_copy != nullptr && a_copy->name == "A Copy" && a_copy->children.size() == 1 && f.s.active()->doc->find(a_copy->children[0])->name == "A1");
    JAGE_CHECK(f.s.run("edit.undo").ok && f.root_names().size() == 3);
}

// Bug: deleting a parent with its selected child refused the whole batch (the child was gone with its parent)
JAGE_TEST(commands, delete_takes_a_selected_parent_and_child_in_one_undo_step) {
    SelectionScene f("delete-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.select({"A", "A1", "B"}));
    const std::size_t steps = f.steps();
    const ed::CommandResult r = f.s.run("entity.delete");
    std::printf("    delete: %s\n", r.ok ? "ok" : r.error.c_str());
    JAGE_CHECK(r.ok && (f.root_names() == std::vector<std::string>{"C"}) && f.steps() == steps + 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.root_names().size() == 3 && f.s.active()->doc->find(jage::scene::LocalId::parse(f.id["A1"])) != nullptr);
}

JAGE_TEST(commands, copy_and_paste_take_the_whole_selection_and_select_the_pasted) {
    SelectionScene f("copy-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.select({"B", "A"}));
    JAGE_CHECK(f.s.run("entity.copy").ok);
    const std::size_t steps = f.steps();
    const ed::CommandResult r = f.s.run("entity.paste");
    JAGE_CHECK(r.ok && (f.root_names() == std::vector<std::string>{"A", "B", "C", "A", "B"}) && f.steps() == steps + 1 && f.s.selection().size() == 2);
    const jage::scene::Entity* pasted = f.s.selection().empty() ? nullptr : f.s.active()->doc->find(f.s.selection()[0]);
    JAGE_CHECK(pasted != nullptr && pasted->name == "A" && pasted->children.size() == 1 && f.s.selection()[0].str() != f.id["A"]);
    JAGE_CHECK(r.resolved.find("copies") != nullptr && r.resolved.find("copies")->as_array().size() == 2);
}

// Cut is Copy and Delete in one undo step, and Paste brings the subtree back.
JAGE_TEST(commands, cut_takes_the_selection_out_in_one_step_and_paste_brings_it_back) {
    SelectionScene f("cut-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.select({"A", "B"}));
    const std::size_t steps = f.steps();
    JAGE_CHECK(f.s.run("entity.cut").ok && f.root_names() == std::vector<std::string>{"C"} && f.steps() == steps + 1);
    JAGE_CHECK(f.s.run("entity.paste").ok && (f.root_names() == std::vector<std::string>{"C", "A", "B"}));
    const jage::scene::Entity* a = f.s.active()->doc->find_name("A");
    JAGE_CHECK(a != nullptr && a->children.size() == 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.run("edit.undo").ok && (f.root_names() == std::vector<std::string>{"A", "B", "C"}) && f.s.selection().size() == 2);
}

// Bug: a paste into another scene went under, and referred to, whatever carried the old numbers there
JAGE_TEST(commands, a_paste_into_another_scene_takes_no_object_there_for_one_it_left) {
    SelectionScene f("paste-foreign");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    const auto follows = [&](const std::string& id, const std::string& group) { return s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("LodMember")}, {"value", obj({{"group", j::Value(group)}})}})).ok; };
    // a component whose script is not compiled: each text that names an object is a reference
    const auto ghost = [&](const char* on, const std::string& to, const std::string& out) { s.active()->doc->find(jage::scene::LocalId::parse(f.id[on]))->components["GhostScript"] = obj({{"target", j::Value(to)}, {"list", j::Value(j::Array{j::Value(out)})}, {"text", j::Value("hello")}}); };
    const auto haunts = [](const jage::scene::Entity& e) { const j::Value& g = e.components.at("GhostScript"); return g.find("target")->as_string() + "|" + g.find("list")->as_array()[0].as_string() + "|" + g.find("text")->as_string(); };
    const auto x_of = [&](jage::scene::LocalId id) { return jage::scene::document_world_matrix(*s.active()->doc, id).transform_point({0, 0, 0}).x; };
    ghost("A", f.id["A1"], f.id["C"]);
    JAGE_CHECK(f.select({"A"}) && s.run("entity.duplicate").ok);
    const jage::scene::Entity* twin = s.active()->doc->find(s.primary());
    JAGE_CHECK(twin != nullptr && twin->children.size() == 1 && haunts(*twin) == twin->children[0].str() + "|" + f.id["C"] + "|hello" && s.run("edit.undo").ok);
    ghost("B", f.id["A1"], f.id["C"]);
    // its parent is gone: the copy stands where the object stood, not at its place below that parent
    const float stood = x_of(jage::scene::LocalId::parse(f.id["A1"]));
    JAGE_CHECK(f.select({"A1"}) && s.run("entity.copy").ok && f.select({"A"}) && s.run("entity.delete").ok && s.run("entity.paste").ok);
    JAGE_CHECK(!s.active()->doc->find(s.primary())->parent.valid() && x_of(s.primary()) == stood && s.run("edit.undo").ok && s.run("edit.undo").ok);
    JAGE_CHECK(follows(f.id["A1"], f.id["C"]) && follows(f.id["B"], f.id["A1"]) && f.select({"A1", "B"}) && s.run("entity.copy").ok);
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    s.set_active("other");
    for (int i = 0; i < 6; ++i) JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Theirs")}})).ok);
    JAGE_CHECK(s.run("entity.paste").ok);
    const jage::scene::Document& d = *s.active()->doc;
    const jage::scene::Entity* a1 = d.find_name("A1");
    const jage::scene::Entity* b = d.find_name("B");
    JAGE_CHECK(a1 != nullptr && b != nullptr);
    if (a1 == nullptr || b == nullptr) return;
    const auto group = [](const jage::scene::Entity& e) { return e.components.at("LodMember").find("group")->as_string(); };
    std::printf("    A1 follows '%s', B '%s', A1 is %s\n", group(*a1).c_str(), group(*b).c_str(), a1->id.str().c_str());
    JAGE_CHECK(!a1->parent.valid() && group(*a1).empty() && group(*b) == a1->id.str());
    std::printf("    B's script names %s, A1 stood at %g and stands at %g\n", haunts(*b).c_str(), static_cast<double>(stood), static_cast<double>(x_of(a1->id)));
    JAGE_CHECK(haunts(*b) == a1->id.str() + "||hello" && x_of(a1->id) == stood);
}

// A move into another open scene: both scenes change in one step, places stay, and what refers across the two is refused by name.
JAGE_TEST(commands, entities_move_into_another_open_scene_as_one_step) {
    SelectionScene f("to-scene");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    if (s.document("sel") == nullptr) { std::string error; JAGE_CHECK(s.open_scene("sel", error) != nullptr); }
    s.set_active("other");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Host")}, {"transform", j::Value(true)}})).ok);
    const auto child = s.active()->doc->find(s.primary())->id;
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(child.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(10.0), j::Value(0.0), j::Value(0.0)})}})).ok);
    std::string error;
    JAGE_CHECK(s.save_all(error));
    const auto count = [&](const char* scene) { return s.document(scene)->doc->entity_count(); };
    const std::size_t steps = s.active()->undo->undo_count(), had = count("sel");
    const auto args = [&](const char* name) { return obj({{"ids", j::Value(j::Array{j::Value(f.id[name])})}, {"from", j::Value("sel")}, {"to", j::Value("other")}, {"parent", j::Value(child.str())}}); };
    const ed::CommandResult r = s.run("entity.to_scene", args("A"));
    std::printf("    %s\n", r.ok ? j::write_line(r.value).c_str() : r.error.c_str());
    const jage::scene::Entity* a = s.document("other")->doc->find_name("A");
    JAGE_CHECK(r.ok && s.active()->name == "other" && count("sel") == had - 2 && count("other") == 3 && a != nullptr && a->parent == child && a->children.size() == 1);
    if (a == nullptr) return;
    JAGE_CHECK(std::fabs(jage::scene::document_world_matrix(*s.active()->doc, a->id).transform_point({0, 0, 0}).x - 1.0f) < 1e-3f);
    JAGE_CHECK(s.document("sel")->dirty && s.document("other")->dirty && s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(s.run("edit.undo").ok && count("sel") == had && count("other") == 1 && s.document("sel")->doc->find(jage::scene::LocalId::parse(f.id["A1"])) != nullptr);
    JAGE_CHECK(s.run("edit.redo").ok && count("sel") == had - 2 && count("other") == 3 && s.run("edit.undo").ok);
    // B follows C by a reference: neither goes alone
    s.set_active("sel");
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(f.id["B"])}, {"type", j::Value("LodMember")}, {"value", obj({{"group", j::Value(f.id["C"])}})}})).ok);
    for (const char* one : {"B", "C"}) {
        const ed::CommandResult held = s.run("entity.to_scene", args(one));
        JAGE_CHECK(!held.ok && held.error.find("B (LodMember)") != std::string::npos);
    }
    JAGE_CHECK(count("sel") == had && count("other") == 1);
    JAGE_CHECK(!s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{})}, {"from", j::Value("sel")}, {"to", j::Value("gone")}})).ok);
}

// Bug: one of two scenes read again after an object went from the one to the other, unsaved, left it in both or in none
JAGE_TEST(commands, a_reload_of_one_scene_alone_is_refused_while_an_object_moved_to_the_other_is_unsaved) {
    SelectionScene f("to-scene-reload");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    for (const char* name : {"sel", "other"}) if (s.document(name) == nullptr) JAGE_CHECK(s.open_scene(name, error) != nullptr);
    const auto in = [&](const char* scene, const char* name) { return s.document(scene)->doc->find_name(name) != nullptr; };
    const auto once_in = [&](const char* scene, const char* not_in) { return in(scene, "A") && in(scene, "A1") && !in(not_in, "A") && !in(not_in, "A1"); };
    const auto reload = [&](const char* scene, const char* also) {
        j::Array more;
        if (also != nullptr) more.emplace_back(also);
        return s.run("scene.reload", obj({{"name", j::Value(scene)}, {"also", j::Value(std::move(more))}, {"discard", j::Value(true)}}));
    };
    JAGE_CHECK(s.save_all(error));
    for (const auto& [end, partner] : {std::pair{"sel", "other"}, std::pair{"other", "sel"}}) {
        const std::string id = s.document("sel")->doc->find_name("A")->id.str();
        JAGE_CHECK(s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok && once_in("other", "sel"));
        const ed::CommandResult alone = reload(end, nullptr);
        JAGE_CHECK(!alone.ok && alone.error.find(partner) != std::string::npos && once_in("other", "sel") && s.document("sel")->dirty && s.document("other")->dirty);
        // the move can still be taken back and made again
        s.set_active("other");
        JAGE_CHECK(s.run("edit.undo").ok && once_in("sel", "other") && s.run("edit.redo").ok && once_in("other", "sel"));
        JAGE_CHECK(reload(end, partner).ok && once_in("sel", "other") && !s.document("sel")->dirty && !s.document("other")->dirty);
        // the kept versions of the two ends open together or not at all, and are an unsaved move again
        const auto kept = [&](const char* scene) { for (const ed::KeptEntry& k : s.kept_versions()) if (k.document == scene) return k.id; return std::string(); };
        const std::string one = kept(end), two = kept(partner);
        const ed::CommandResult lonely = s.run("project.recover", obj({{"from", j::Value(one)}}));
        JAGE_CHECK(!lonely.ok && lonely.error.find(partner) != std::string::npos && lonely.error.find(two) != std::string::npos && once_in("sel", "other") && !s.document("sel")->dirty && !s.document("other")->dirty);
        JAGE_CHECK(s.run("project.recover", obj({{"from", j::Value(one)}, {"also", j::Value(j::Array{j::Value(two)})}})).ok && once_in("other", "sel"));
        JAGE_CHECK(!reload(end, nullptr).ok && reload(end, partner).ok && once_in("sel", "other"));
    }
    // saved at both ends it holds nothing back
    const std::string id = s.document("sel")->doc->find_name("A")->id.str();
    JAGE_CHECK(s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok && s.save_all(error));
    JAGE_CHECK(reload("sel", nullptr).ok && reload("other", nullptr).ok && once_in("other", "sel"));
}

// Bug: after two crashes with Later between them the older copy of the other scene opened alone, and the object was there twice or gone
JAGE_TEST(commands, the_copies_of_two_crashes_bring_an_object_moved_between_scenes_back_once) {
    for (const char* later : {"sel", "other"}) {
        SelectionScene f("to-scene-two-crashes");
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        ed::Session& s = f.s;
        std::string error;
        const std::string root = s.project_folder(), other = later == std::string("sel") ? "other" : "sel";
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
        const auto both_open = [&](ed::Session& in) { return in.open_scene("sel", error) != nullptr && in.open_scene("other", error) != nullptr; };
        JAGE_CHECK(both_open(s) && s.save_all(error));
        const auto standing = [&](const char* scene) { return s.document(scene) != nullptr && s.document(scene)->doc->find_name("A") != nullptr; };
        JAGE_CHECK(s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(s.document("sel")->doc->find_name("A")->id.str())})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok && standing("other") && !standing("sel"));
        JAGE_CHECK(s.write_recovery_copy(error));
        s.close_project();
        {
            ed::Session two;
            two.autosave_enabled = false;
            JAGE_CHECK(two.open_project(root, error) && both_open(two));
            two.set_active(later);
            JAGE_CHECK(two.run("entity.create", obj({{"name", j::Value("Later")}})).ok && two.write_recovery_copy(error));
            two.close_project();
        }
        JAGE_CHECK(s.open_project(root, error) && s.recoverable().size() == 2);
        const ed::CommandResult r = s.run("project.recover", obj({{"choice", j::Value("keep")}}));
        const auto kept = [&](const std::string& scene) { for (const ed::KeptEntry& k : s.kept_versions()) if (k.document == scene) return k.id; return std::string(); };
        JAGE_CHECK(!r.ok && !kept(other).empty() && r.error.find(later) != std::string::npos && r.error.find(kept(other)) != std::string::npos);
        JAGE_CHECK(both_open(s) && standing("sel") && !standing("other") && s.document(later)->dirty && !s.document(other)->dirty && s.document(later)->doc->find_name("Later") != nullptr);
        // the two ends of the first editor open together
        JAGE_CHECK(s.run("project.recover", obj({{"from", j::Value(kept(other))}, {"also", j::Value(j::Array{j::Value(kept(later))})}})).ok && standing("other") && !standing("sel"));
    }
}

// Bug: the first scene's history knew nothing of the move: an earlier edit was lost to undo, a redo overwrote newer ones, and a bare folder jumped
JAGE_TEST(commands, a_move_between_scenes_is_undone_from_either_and_loses_no_edit) {
    SelectionScene f("scene-pair");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    if (s.document("sel") == nullptr) JAGE_CHECK(s.open_scene("sel", error) != nullptr);
    s.set_active("other");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Host")}, {"transform", j::Value(true)}})).ok);
    const auto host = s.primary();
    const auto place = [&](const std::string& id, double x) { return s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok; };
    const auto x_of = [&](const char* scene, const char* name) {
        const jage::scene::Entity* e = s.document(scene)->doc->find_name(name);
        return e != nullptr ? jage::scene::document_world_matrix(*s.document(scene)->doc, e->id).transform_point({0, 0, 0}).x : -1000.0f;
    };
    const auto move = [&](const std::string& id) { return s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"from", j::Value("sel")}, {"to", j::Value("other")}, {"parent", j::Value(host.str())}})); };
    JAGE_CHECK(place(host.str(), 10));
    s.set_active("sel");
    JAGE_CHECK(s.save_all(error));
    const float a = x_of("sel", "A"), child = x_of("sel", "A1");
    // from the scene it left: the move goes back, then the edit before it
    JAGE_CHECK(place(f.id["A"], 4) && move(f.id["A"]).ok && x_of("sel", "A") == -1000 && std::fabs(x_of("other", "A") - 4) < 1e-3f);
    s.set_active("sel");
    JAGE_CHECK(s.run("edit.undo").ok && x_of("sel", "A") == 4 && x_of("other", "A") == -1000);
    JAGE_CHECK(s.run("edit.undo").ok && x_of("sel", "A") == a);
    // from the scene it entered, and an edit made meanwhile is no redo's to destroy
    JAGE_CHECK(move(f.id["A"]).ok && s.run("edit.undo").ok && x_of("sel", "A") == a);
    s.set_active("sel");
    JAGE_CHECK(place(f.id["A"], 6));
    s.set_active("other");
    const ed::CommandResult redo = s.run("edit.redo");
    std::printf("    %s\n", redo.error.c_str());
    JAGE_CHECK(!redo.ok && x_of("sel", "A") == 6 && x_of("other", "A") == -1000);
    // changed where it went, it does not go back by itself
    JAGE_CHECK(move(f.id["A"]).ok && place(s.document("other")->doc->find_name("A")->id.str(), 1));
    s.set_active("sel");
    const ed::CommandResult held = s.run("edit.undo");
    std::printf("    %s\n", held.error.c_str());
    JAGE_CHECK(!held.ok && x_of("sel", "A") == -1000);
    s.set_active("other");
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && x_of("sel", "A") == 6 && x_of("other", "A") == -1000);
    // a folder without a place keeps its children where they stand
    s.set_active("sel");
    const ed::CommandResult folder = s.run("entity.create", obj({{"name", j::Value("Folder")}}));
    const std::string bare = folder.value.find("created")->as_string();
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(f.id["B"])}, {"parent", j::Value(bare)}})).ok);
    const float b = x_of("sel", "B");
    JAGE_CHECK(move(bare).ok && std::fabs(x_of("other", "B") - b) < 1e-3f && s.run("edit.undo").ok && x_of("sel", "B") == b);
    // the question at a close names the other scene; closed unsaved and opened again the first scene has the object, and undo goes on
    JAGE_CHECK(place(host.str(), 12) && s.save_all(error) && move(f.id["A"]).ok);
    const ed::CommandResult ask = s.run("scene.close", obj({{"name", j::Value("sel")}}));
    std::printf("    %s\n", ask.error.c_str());
    JAGE_CHECK(!ask.ok && ask.error.find("moved between it and other") != std::string::npos);
    JAGE_CHECK(s.run("scene.close", obj({{"name", j::Value("sel")}, {"discard", j::Value(true)}})).ok);
    s.set_active("other");
    JAGE_CHECK(!s.run("edit.undo").ok && s.open_scene("sel", error) != nullptr);
    s.set_active("other");
    JAGE_CHECK(s.run("edit.undo").ok && x_of("sel", "A") == 6 && x_of("other", "A") == -1000 && s.run("edit.undo").ok && x_of("other", "Host") == 10);
    // a component whose script is not compiled may name what stays
    jage::scene::Document& sel = *s.document("sel")->doc;
    sel.find(jage::scene::LocalId::parse(f.id["C"]))->components["GhostScript"] = obj({{"target", j::Value(f.id["A"])}});
    const ed::CommandResult ghost = move(f.id["C"]);
    JAGE_CHECK(!ghost.ok && ghost.error.find("GhostScript") != std::string::npos && child != -1000);
}

// Bug: a scene that had lost its half of a move got the change as a step of its own, whose undo there doubled the object or lost it
JAGE_TEST(commands, a_move_whose_step_one_scene_lost_still_turns_in_both) {
    SelectionScene f("scene-pair-lost");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    if (s.document("sel") == nullptr) JAGE_CHECK(s.open_scene("sel", error) != nullptr);
    s.set_active("other");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Host")}, {"transform", j::Value(true)}})).ok);
    const std::string host = s.primary().str();
    const auto in = [&](const char* scene) { s.set_active(scene); return s.active() != nullptr && s.active()->name == scene; };
    const auto turn = [&](const char* scene, const char* command) { return in(scene) && s.run(command).ok; };
    const auto edit = [&](const char* scene, const std::string& id, double x) { return in(scene) && s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok; };
    const auto move = [&](const char* name) { return s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(f.id[name])})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok; };
    const auto stands = [&](const char* name, const char* scene) {
        const bool a = s.document("sel")->doc->find_name(name) != nullptr, b = s.document("other")->doc->find_name(name) != nullptr;
        std::printf("    %s: first scene %d, second %d\n", name, a ? 1 : 0, b ? 1 : 0);
        return a != b && a == (std::string_view(scene) == "sel");
    };
    const auto reopen = [&](const char* scene) { return s.save_all(error) && s.run("scene.close", obj({{"name", j::Value(scene)}})).ok && s.open_scene(scene, error) != nullptr; };
    // an edit of another object ends the redo of the scene it left; the move made again is undone there as one
    JAGE_CHECK(move("A") && turn("other", "edit.undo") && stands("A", "sel") && edit("sel", f.id["C"], 8));
    JAGE_CHECK(turn("other", "edit.redo") && stands("A", "other"));
    JAGE_CHECK(turn("sel", "edit.undo") && stands("A", "sel") && turn("sel", "edit.redo") && stands("A", "other") && turn("sel", "edit.undo") && stands("A", "sel"));
    // closed and opened again, the scene it left has no step; the undo from the other one gives it one
    JAGE_CHECK(move("B") && reopen("sel") && stands("B", "other"));
    JAGE_CHECK(turn("other", "edit.undo") && stands("B", "sel") && turn("sel", "edit.undo") && stands("B", "other"));
    JAGE_CHECK(turn("other", "edit.undo") && stands("B", "sel") && turn("other", "edit.redo") && stands("B", "other"));
    // the same with the scene it entered
    JAGE_CHECK(reopen("other") && reopen("sel") && move("C") && turn("sel", "edit.undo") && stands("C", "sel") && edit("other", host, 3));
    JAGE_CHECK(turn("sel", "edit.redo") && stands("C", "other") && turn("other", "edit.undo") && stands("C", "sel") && turn("other", "edit.redo") && stands("C", "other"));
    JAGE_CHECK(reopen("other") && turn("sel", "edit.undo") && stands("C", "sel") && turn("other", "edit.undo") && stands("C", "other"));
}

// Bug: a move held every older step of a scene once the other scene's files were gone, it ended what could be redone there, and a save of one scene did not name the other
JAGE_TEST(commands, a_move_between_scenes_keeps_the_older_steps_the_redo_and_names_the_scene_to_save) {
    SelectionScene f("scene-pair-gone");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    for (const char* name : {"other", "third"}) {
        JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value(name)}, {"camera_and_light", j::Value(false)}})).ok);
        if (s.document("sel") == nullptr) JAGE_CHECK(s.open_scene("sel", error) != nullptr);
    }
    if (s.document("other") == nullptr) JAGE_CHECK(s.open_scene("other", error) != nullptr);
    const auto in = [&](const char* scene) { s.set_active(scene); return s.active() != nullptr && s.active()->name == scene; };
    const auto turn = [&](const char* scene, const char* command) { const bool there = in(scene); const ed::CommandResult r = s.run(command); if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str()); return there && r.ok; };
    const auto edit = [&](const char* name, double x) { return in("sel") && s.run("property.set", obj({{"id", j::Value(f.id[name])}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok; };
    const auto move = [&](const char* name, const char* to) { return s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(f.id[name])})}, {"from", j::Value("sel")}, {"to", j::Value(to)}})).ok; };
    const auto has = [&](const char* scene, const char* name) { return s.document(scene)->doc->find_name(name) != nullptr; };
    const auto lose = [&](const char* scene) { return s.save_all(error) && s.run("scene.close", obj({{"name", j::Value(scene)}})).ok && p::remove_directory(p::join(f.root_dir.path(), std::string("scenes/") + scene)); };
    const auto redos = [&] { return s.document("sel")->undo->redo_count(); };
    // what can be redone in the scene it leaves stays when it touches something else, and ends when it touches what left
    JAGE_CHECK(edit("C", 8) && turn("sel", "edit.undo") && redos() == 1 && move("A", "other") && redos() == 1);
    JAGE_CHECK(turn("sel", "edit.redo") && jage::scene::document_world_matrix(*s.document("sel")->doc, jage::scene::LocalId::parse(f.id["C"])).transform_point({0, 0, 0}).x == 8);
    JAGE_CHECK(turn("other", "edit.undo") && has("sel", "A") && edit("A", 8) && turn("sel", "edit.undo") && redos() == 1 && move("A", "other") && redos() == 0);
    // a save of one of the two names the other, a save of both nothing
    std::uint64_t notes = s.unmoved_count;
    JAGE_CHECK(s.save_scene(*s.document("sel"), error) && s.unmoved_count == notes + 1 && s.unmoved.find("Save other too") != std::string::npos);
    JAGE_CHECK(s.save_scene(*s.document("other"), error) && s.unmoved_count == notes + 1);
    // the scene it went to is gone from the disk: the undo brings it back, and the older steps follow
    JAGE_CHECK(lose("other") && turn("sel", "edit.undo") && has("sel", "A") && turn("sel", "edit.undo"));
    // the scene it came from is gone: it stays, its step goes, and the next undo is the one before it
    JAGE_CHECK(in("third") && s.run("entity.create", obj({{"name", j::Value("Host")}})).ok && move("B", "third") && has("third", "B"));
    notes = s.unmoved_count;
    JAGE_CHECK(lose("sel") && s.unmoved_count == notes && in("third"));
    const std::size_t steps = f.steps();
    JAGE_CHECK(!turn("third", "edit.undo") && f.steps() == steps - 1 && has("third", "B") && has("third", "Host"));
    JAGE_CHECK(turn("third", "edit.undo") && has("third", "B") && !has("third", "Host"));
}

// Bug: a scene opened anew gave the id of what had left it to a new object, and undoing the move then left the moved one in neither scene
JAGE_TEST(commands, a_move_undone_after_its_id_went_to_another_object_puts_it_back_beside_that_one) {
    SelectionScene f("scene-pair-reused-id");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    if (s.document("sel") == nullptr) JAGE_CHECK(s.open_scene("sel", error) != nullptr);
    const auto in = [&](const char* scene) { s.set_active(scene); return s.active() != nullptr && s.active()->name == scene; };
    const auto turn = [&](const char* scene, const char* command) { const bool there = in(scene); const ed::CommandResult r = s.run(command); if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str()); return there && r.ok; };
    const auto create = [&](const char* scene, const char* name, const std::string& parent = {}) { return in(scene) && s.run("entity.create", obj({{"name", j::Value(name)}, {"transform", j::Value(true)}, {"parent", j::Value(parent)}})).ok ? s.primary().str() : std::string(); };
    const auto reopen = [&](const char* scene) { return s.save_all(error) && s.run("scene.close", obj({{"name", j::Value(scene)}})).ok && s.open_scene(scene, error) != nullptr; };
    const auto count = [&](const char* scene, std::uint64_t stable) { const jage::scene::Document& d = *s.document(scene)->doc; std::size_t n = 0; for (const jage::scene::LocalId id : d.all()) n += d.find(id)->stable == stable ? 1u : 0u; return n; };
    const auto stable_of = [&](const char* scene, const char* name) { const jage::scene::Entity* e = s.document(scene)->doc->find_name(name); return e != nullptr ? e->stable : std::uint64_t{0}; };
    // the scene it left gives its id, and its child's, to new objects
    const std::string late = create("sel", "Late"), child = create("sel", "Child", late);
    const std::uint64_t moved = stable_of("sel", "Late"), below = stable_of("sel", "Child");
    JAGE_CHECK(moved != 0 && below != 0 && s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(late)})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok && reopen("sel"));
    const std::uint64_t arrived = stable_of("other", "Late");  // it is told by an id of its own there
    JAGE_CHECK(arrived != 0 && arrived != moved);
    const std::string stranger = create("sel", "Stranger"), second = create("sel", "Second");
    const std::uint64_t kept = stable_of("sel", "Stranger");
    std::printf("    %s left, %s made after the reload\n", late.c_str(), stranger.c_str());
    JAGE_CHECK(stranger == late && second == child);
    JAGE_CHECK(turn("other", "edit.undo") && count("sel", moved) == 1 && count("sel", below) == 1 && count("other", arrived) == 0 && count("sel", kept) == 1);
    JAGE_CHECK(turn("other", "edit.redo") && count("sel", moved) == 0 && count("sel", below) == 0 && count("other", arrived) == 1 && count("sel", kept) == 1);
    JAGE_CHECK(turn("sel", "edit.redo") && count("sel", moved) == 1 && count("other", arrived) == 0 && turn("sel", "edit.undo") && count("sel", moved) == 0 && count("other", arrived) == 1 && count("sel", kept) == 1);
    // the scene it entered, where it is deleted and a new object has its id: that one stays when the move is undone
    const std::string mine = create("sel", "Mine");
    const std::uint64_t mine_stable = stable_of("sel", "Mine");
    JAGE_CHECK(s.run("entity.to_scene", obj({{"ids", j::Value(j::Array{j::Value(mine)})}, {"from", j::Value("sel")}, {"to", j::Value("other")}})).ok);
    const std::string there = s.primary().str();
    JAGE_CHECK(s.run("entity.delete").ok && reopen("other") && create("other", "Guest") == there);
    const std::uint64_t guest = stable_of("other", "Guest");
    JAGE_CHECK(turn("sel", "edit.undo") && count("sel", mine_stable) == 1 && count("other", guest) == 1);
}

// Create makes a sound, a volume, a probe and a decal ready to use, each one undo step with its file; what it cannot make says why.
JAGE_TEST(commands, create_makes_the_objects_with_their_files_in_one_step) {
    JAGE_CHECK(ed::channel_class("object.create") == ed::ChannelClass::Checked && ed::channel_class("material.new") == ed::ChannelClass::Checked);  // it writes files as they do
    SelectionScene f("create-kinds");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    for (const auto& [kind, type, field] : {std::array<const char*, 3>{"audio-source", "AudioSource", ""}, {"text", "WorldText", ""}, {"label", "WorldLabel", ""}, {"panel", "WorldPanel", ""}, {"volume", "Volume", "profile"}, {"reflection-probe", "ReflectionProbe", ""}, {"decal", "DecalProjector", "material"}}) {
        const std::size_t steps = f.steps(), entities = s.active()->doc->entity_count();
        const ed::CommandResult r = s.run("object.create", obj({{"kind", j::Value(kind)}}));
        std::printf("    %s: %s\n", kind, r.ok ? j::write_line(r.value).c_str() : r.error.c_str());
        const jage::scene::Entity* e = s.active()->doc->find(s.primary());
        JAGE_CHECK(r.ok && e != nullptr && e->components.contains(type) && e->components.contains("Transform") && f.steps() == steps + 1);
        if (!r.ok || e == nullptr || !e->components.contains(type)) continue;
        if (std::string_view(kind) == "label" || std::string_view(kind) == "panel") {
            const auto listed = s.run("ui.world.list", obj({}));
            JAGE_CHECK(listed.ok && j::write_line(listed.value).find(type) != std::string::npos);
            JAGE_CHECK(s.run("ui.world.stats", obj({})).ok);
        }
        if (std::string_view(kind) == "text") {
            const j::Value* text = e->components.at(type).find("text");
            JAGE_CHECK(text != nullptr && text->as_string() == "Text");
        }
        if (*field != 0) {
            const j::Value* id = e->components.at(type).find(field);
            const auto file = id != nullptr ? s.assets()->find(jage::assets::AssetId::parse(id->as_string())) : nullptr;
            JAGE_CHECK(file != nullptr && p::exists(p::join(f.root_dir.path(), "assets/" + file->path)));
            JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->entity_count() == entities && f.steps() == steps && file != nullptr && !p::exists(p::join(f.root_dir.path(), "assets/" + file->path)));
        } else {
            JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->entity_count() == entities && f.steps() == steps);
        }
    }
    for (const char* kind : {"terrain"}) { const ed::CommandResult r = s.run("object.create", obj({{"kind", j::Value(kind)}})); std::printf("    %s: %s\n", kind, r.error.c_str()); JAGE_CHECK(!r.ok); }
}

// Bug: Escape in a drag took back what others did since the press, called changed scenes saved, and emptied the scene's undo after Play
JAGE_TEST(commands, a_drag_taken_back_leaves_every_other_edit_and_no_changed_scene_counts_as_saved) {
    SelectionScene f("take-back");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    if (s.document("sel") == nullptr) JAGE_CHECK(s.open_scene("sel", error) != nullptr);
    s.set_active("sel");
    ed::Seat client;
    client.name = "Claude (client 8)";
    const auto place = [&](const char* name, double x) { return s.run("property.set", obj({{"id", j::Value(f.id[name])}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok; };
    const auto x_of = [&](const char* name) { return jage::scene::document_world_matrix(*s.document("sel")->doc, jage::scene::LocalId::parse(f.id[name])).transform_point({0, 0, 0}).x; };
    JAGE_CHECK(place("B", 1) && s.save_all(error) && !s.document("sel")->dirty);
    const std::size_t steps = s.active()->undo->undo_count();
    const float b = x_of("B");
    // a client moves another object and changes a saved scene while the drag is held
    {
        const ed::Session::EditMark press = s.edit_mark();
        JAGE_CHECK(place("B", 5));
        {
            const ed::SeatScope scope(s, &client);
            JAGE_CHECK(place("C", 7));
            s.set_active("other");
            JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Theirs")}})).ok);
        }
        JAGE_CHECK(place("B", 6));
        s.take_back(press);
        JAGE_CHECK(x_of("B") == b && x_of("C") == 7 && s.active()->undo->undo_count() == steps + 1 && s.active()->undo->redo_count() == 0);
        JAGE_CHECK(s.document("sel")->dirty && s.document("other")->dirty);
        const ed::SeatScope scope(s, &client);
        s.set_active("sel");
        JAGE_CHECK(s.run("edit.undo").ok && x_of("C") != 7);
    }
    // an edit a client folds into its step from before the press leaves the scene changed
    {
        const auto fold = [&](double x) {
            const ed::SeatScope scope(s, &client);
            s.set_active("sel");
            return s.run("property.set", obj({{"id", j::Value(f.id["C"])}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}, {"merge", j::Value(true)}})).ok;
        };
        JAGE_CHECK(fold(7) && s.save_all(error) && !s.document("sel")->dirty);
        const std::size_t had = s.document("sel")->undo->undo_count();
        const ed::Session::EditMark press = s.edit_mark();
        JAGE_CHECK(fold(8) && s.document("sel")->undo->undo_count() == had && place("B", 5));
        s.take_back(press);
        JAGE_CHECK(x_of("B") == b && x_of("C") == 8 && s.document("sel")->dirty);
        // one it made to the same object since keeps the drag, and the view says so
        const ed::Session::EditMark again = s.edit_mark();
        const std::uint64_t notes = s.unmoved_count;
        JAGE_CHECK(place("B", 5));
        { const ed::SeatScope scope(s, &client); s.set_active("sel"); JAGE_CHECK(place("B", 6)); }
        s.take_back(again);
        std::printf("    %s\n", s.unmoved.c_str());
        JAGE_CHECK(x_of("B") == 6 && s.unmoved_count == notes + 1 && s.unmoved.starts_with("The drag was not taken back"));
        { const ed::SeatScope scope(s, &client); s.set_active("sel"); JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok); }
        JAGE_CHECK(s.run("edit.undo").ok && x_of("B") == b);
    }
    // alone, the scene is as saved again; saved with the drag in it, it is not
    JAGE_CHECK(s.save_all(error));
    for (const bool saved : {false, true}) {
        const ed::Session::EditMark press = s.edit_mark();
        JAGE_CHECK(place("B", 9) && (!saved || s.save_all(error)));
        s.take_back(press);
        JAGE_CHECK(x_of("B") == b && s.document("sel")->dirty == saved);
    }
    // Play ends while the handle is held: the scene keeps its steps, and what can be redone
    JAGE_CHECK(place("B", 2) && place("C", 4) && s.run("edit.undo").ok);
    const std::size_t had = s.active()->undo->undo_count();
    JAGE_CHECK(s.play(error));
    const ed::Session::EditMark press = s.edit_mark();
    s.stop();
    s.take_back(press);
    JAGE_CHECK(had > 0 && s.active()->undo->undo_count() == had && s.active()->undo->redo_count() == 1 && x_of("B") == 2);
}

// Bug: Escape in a drag also took back a move of files that ended while the handle was held, and did nothing while one ran
JAGE_TEST(commands, a_drag_taken_back_leaves_the_files_a_step_changed_meanwhile) {
    SelectionScene f("take-back-files");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    std::string error;
    const auto place = [&](double x) { return s.run("property.set", obj({{"id", j::Value(f.id["B"])}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok; };
    const auto b_at = [&] { return jage::scene::document_world_matrix(*s.document("sel")->doc, jage::scene::LocalId::parse(f.id["B"])).transform_point({0, 0, 0}).x; };
    const auto file = [&](const char* name) { return p::exists(p::join(f.root_dir.path(), std::string("data/") + name)); };
    JAGE_CHECK(place(1));
    const std::size_t steps = f.steps();
    {
        const ed::Session::EditMark press = s.edit_mark();
        ed::FilePlan plan("Import");
        plan.write("data/made.json", "made");
        ed::FileResult r;
        JAGE_CHECK(place(5) && s.apply_files(plan, r).ok && place(6));
        s.take_back(press);
        JAGE_CHECK(b_at() == 1 && file("made.json") && f.steps() == steps + 1 && s.active()->undo->redo_count() == 0);
        JAGE_CHECK(s.run("edit.undo").ok && !file("made.json") && b_at() == 1 && f.steps() == steps);
    }
    // the files of a large step still change beside the frame
    s.frame_loop = true;
    std::atomic<bool> open{false};
    {
        const ed::Session::EditMark press = s.edit_mark();
        ed::FilePlan plan("Make 100 files");
        for (int i = 0; i < 100; ++i) plan.write("data/f" + std::to_string(i), "content");
        ed::set_file_fault([&](std::string_view at) { while (at.starts_with("write data/f5") && !open.load()) p::sleep_ns(1'000'000); return ed::FileFault::None; });
        bool made = false;
        JAGE_CHECK(place(7));
        s.run_files(std::move(plan), std::nullopt, [&](ed::Session&, const jage::scene::Result& r, const ed::FileResult&) { made = r.ok; });
        JAGE_CHECK(!s.files_running().empty());
        s.take_back(press);
        JAGE_CHECK(b_at() == 1 && !s.files_running().empty() && f.steps() == steps);
        open = true;
        s.finish_background();
        ed::set_file_fault({});
        JAGE_CHECK(made && file("f99") && b_at() == 1 && f.steps() == steps + 1);
    }
}

// Group: a new parent in the middle, the world places and the order kept, one undo step, and the same ids in a replay.
JAGE_TEST(commands, group_puts_the_selection_under_a_new_parent_and_moves_nothing) {
    SelectionScene f("group-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto world_x = [&](const char* name) { return jage::scene::document_world_matrix(*f.s.active()->doc, jage::scene::LocalId::parse(f.id[name])).transform_point({0, 0, 0}).x; };
    const float ax = world_x("A"), a1x = world_x("A1"), bx = world_x("B"), cx = world_x("C");
    JAGE_CHECK(f.select({"C", "B"}));
    const std::size_t steps = f.steps();
    const ed::CommandResult r = f.s.run("entity.group");
    std::printf("    %s\n", r.ok ? j::write_line(r.value).c_str() : r.error.c_str());
    const jage::scene::Entity* group = f.s.active()->doc->find(f.s.primary());
    JAGE_CHECK(r.ok && (f.root_names() == std::vector<std::string>{"A", "Group"}) && f.steps() == steps + 1 && group != nullptr && group->name == "Group");
    if (group == nullptr) return;
    JAGE_CHECK(group->children.size() == 2 && group->children[0].str() == f.id["B"] && group->children[1].str() == f.id["C"]);
    const float gx = jage::scene::document_world_matrix(*f.s.active()->doc, group->id).transform_point({0, 0, 0}).x;
    JAGE_CHECK(std::fabs(gx - (bx + cx) / 2) < 1e-3f && std::fabs(world_x("B") - bx) < 1e-4f && std::fabs(world_x("C") - cx) < 1e-4f);
    JAGE_CHECK(r.resolved.find("group") != nullptr && r.resolved.find("group")->as_string() == group->id.str());
    JAGE_CHECK(f.s.run("edit.undo").ok && (f.root_names() == std::vector<std::string>{"A", "B", "C"}) && f.s.selection().size() == 2);
    // one with another parent: the group goes under the nearest one they share, here none, in front of what holds the first
    JAGE_CHECK(f.select({"A1", "B"}) && f.s.run("entity.group").ok && std::fabs(world_x("A1") - a1x) < 1e-4f && std::fabs(world_x("B") - bx) < 1e-4f && std::fabs(world_x("A") - ax) < 1e-4f);
    JAGE_CHECK((f.root_names() == std::vector<std::string>{"Group", "A", "C"}));
}

// Bug: a folder without a place moved with its children, and a brush grouped inside its shape left the shape
JAGE_TEST(commands, a_group_moves_no_folders_children_and_takes_no_brush_out_of_its_shape) {
    SelectionScene f("group-folder");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::Session& s = f.s;
    const auto create = [&](const char* name, const std::string& parent) {
        const ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value(name)}, {"parent", j::Value(parent)}}));
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    const std::string folder = create("Folder", ""), inner = create("Inner", folder);
    JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(f.id["B"])}, {"parent", j::Value(inner)}})).ok);
    const auto world_x = [&](const std::string& id) { return jage::scene::document_world_matrix(*s.active()->doc, jage::scene::LocalId::parse(id)).transform_point({0, 0, 0}).x; };
    const float b = world_x(f.id["B"]), c = world_x(f.id["C"]);
    const std::size_t steps = f.steps();
    const ed::CommandResult r = s.run("entity.group", obj({{"ids", j::Value(j::Array{j::Value(folder), j::Value(f.id["C"])})}}));
    const float group = r.ok ? world_x(r.value.find("created")->as_string()) : 0;
    std::printf("    group at %.2f, B %.2f of %.2f, C %.2f of %.2f\n", static_cast<double>(group), static_cast<double>(world_x(f.id["B"])), static_cast<double>(b), static_cast<double>(world_x(f.id["C"])), static_cast<double>(c));
    JAGE_CHECK(r.ok && std::fabs(group) > 0.5f && std::fabs(world_x(f.id["B"]) - b) < 1e-4f && std::fabs(world_x(f.id["C"]) - c) < 1e-4f && f.steps() == steps + 1);
    // two brushes of one shape stay in it; the shape itself can be grouped
    const std::string shape = create("Shape", ""), wall = create("Wall", shape), hole = create("Hole", shape);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(shape)}, {"type", j::Value("CsgCombine")}})).ok);
    for (const std::string& brush : {wall, hole}) JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(brush)}, {"type", j::Value("CsgBrush")}})).ok);
    const std::size_t before = f.steps();
    const ed::CommandResult no = s.run("entity.group", obj({{"ids", j::Value(j::Array{j::Value(wall), j::Value(hole)})}}));
    std::printf("    %s\n", no.error.c_str());
    JAGE_CHECK(!no.ok && no.error.find("Wall is a part of the shape Shape") != std::string::npos && f.steps() == before);
    JAGE_CHECK(s.run("entity.group", obj({{"ids", j::Value(j::Array{j::Value(shape), j::Value(f.id["C"])})}})).ok);
}

JAGE_TEST(commands, component_add_reads_a_value_without_a_version_in_the_fields_of_today) {
    SelectionScene f("components-version");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto light = [&](const char* name, const char* value) {
        j::Object args{{"id", j::Value(f.id[name])}, {"type", j::Value("Light")}};
        j::Value given;
        j::ParseError error;
        if (value != nullptr && j::parse(value, given, error)) args.emplace_back("value", given);
        JAGE_CHECK(f.s.run("component.add", j::Value(std::move(args))).ok);
        const j::Value& held = f.s.active()->doc->find(jage::scene::LocalId::parse(f.id[name]))->components.at("Light");
        return std::pair(held.find("intensity")->as_double(), held.find("unit")->as_string());
    };
    using Held = std::pair<double, std::string>;
    JAGE_CHECK(light("A", nullptr) == Held(800, "Lumen") && light("A1", "null") == Held(800, "Lumen"));
    JAGE_CHECK(light("B", R"({"kind": "Point", "intensity": 60, "unit": "Lumen"})") == Held(60, "Lumen"));
    const Held old = light("C", R"({"$v": 1, "intensity": 2})");  // a value that names its version still migrates
    JAGE_CHECK(old.second == "Candela" && old.first > 247064 && old.first < 247066);
}

JAGE_TEST(commands, component_add_remove_and_property_set_reach_every_named_entity_in_one_step) {
    SelectionScene f("components-selection");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const j::Value ids(j::Array{j::Value(f.id["A"]), j::Value(f.id["B"])});
    const std::size_t steps = f.steps();
    JAGE_CHECK(f.s.run("component.add", obj({{"ids", ids}, {"type", j::Value("Light")}})).ok && f.steps() == steps + 1);
    const auto has = [&](const char* n, const char* t) { return f.s.active()->doc->find(jage::scene::LocalId::parse(f.id[n]))->components.contains(t); };
    JAGE_CHECK(has("A", "Light") && has("B", "Light") && !has("C", "Light"));
    JAGE_CHECK(f.s.run("property.set", obj({{"ids", ids}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"values", j::Value(j::Array{j::Value(j::Array{j::Value(1.0), j::Value(5.0), j::Value(0.0)}), j::Value(j::Array{j::Value(2.0), j::Value(5.0), j::Value(0.0)})})}})).ok && f.steps() == steps + 2);
    JAGE_CHECK(!f.s.run("property.set", obj({{"ids", ids}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"values", j::Value(j::Array{})}})).ok);
    JAGE_CHECK(f.s.run("component.remove", obj({{"ids", ids}, {"type", j::Value("Light")}})).ok && f.steps() == steps + 3 && !has("A", "Light") && !has("B", "Light"));
}


struct PickTexTag { static constexpr std::string_view name = "texture"; };
struct PickTestComp {
    jage::schema::EntityRef link{};
    jage::schema::AssetRef<PickTexTag> tex{};
};
JAGE_COMPONENT(PickTestComp, 1) { JAGE_FIELD(link); JAGE_FIELD(tex); }

JAGE_TEST(commands, inspector_pickers_and_select_reference_commands_work_for_assets_and_entities) {
    const jage::test::TempDir root_dir = temp_project("pickers-cmd");
    const std::string& rpath = root_dir.path();
    jage::assets::Image img; img.width = 16; img.height = 16; img.pixels.assign(16u * 16u * 4u, 200u);
    JAGE_CHECK(p::create_directories(p::join(rpath, "assets/textures")) && p::write_file(p::join(rpath, "assets/textures/albedo.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::create_directories(p::join(rpath, "assets/materials")) && p::write_text(p::join(rpath, "assets/materials/hull.material.json"), R"({"format":"jage-material","version":2,"name":"hull","shader":"ParticlesUnlit","schema":"UrpParticleMaterial","properties":{"_Surface":"transparent"},"textures":{}})"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(rpath, error) && s.open_scene("main", error) != nullptr);
    s.assets()->scan();
    const ed::CommandResult r1 = s.run("entity.create", obj({{"name", j::Value("Alpha")}}));
    const ed::CommandResult r2 = s.run("entity.create", obj({{"name", j::Value("Beta")}}));
    JAGE_CHECK(r1.ok && r2.ok);
    if (!r1.ok || !r2.ok) return;
    const std::string a_id = r1.value.find("created")->as_string(), b_id = r2.value.find("created")->as_string();
    const auto tex = s.assets()->find_path("textures/albedo.png");
    JAGE_CHECK(tex != nullptr);
    if (tex == nullptr) return;
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(a_id)}, {"type", j::Value("PickTestComp")}, {"value", obj({{"link", j::Value(b_id)}, {"tex", j::Value(tex->id.str())}})}})).ok);

    // inspector.pickers: typed texture list carries thumbnail; material list excludes texture; entity list supports query
    const ed::CommandResult tp = s.run("inspector.pickers", obj({{"type", j::Value("PickTestComp")}, {"field", j::Value("tex")}}));
    JAGE_CHECK(tp.ok && tp.value.find("title")->as_string() == "Select Texture");
    const j::Array& titems = tp.value.find("items")->as_array();
    JAGE_CHECK(titems.size() == 1 && titems[0].find("label")->as_string() == "albedo" && titems[0].find("thumbnail")->as_string() == "asset:textures/albedo.png");
    const ed::CommandResult mp = s.run("inspector.pickers", obj({{"type", j::Value("MeshRenderer")}, {"field", j::Value("material")}}));
    JAGE_CHECK(mp.ok && mp.value.find("title")->as_string() == "Select Material" && mp.value.find("items")->as_array().size() == 1 && mp.value.find("items")->as_array()[0].find("label")->as_string() == "hull");
    const ed::CommandResult ep = s.run("inspector.pickers", obj({{"type", j::Value("PickTestComp")}, {"field", j::Value("link")}, {"query", j::Value("bet")}}));
    JAGE_CHECK(ep.ok && ep.value.find("title")->as_string() == "Select Entity" && ep.value.find("items")->as_array().size() == 1 && ep.value.find("items")->as_array()[0].find("label")->as_string() == "Beta");

    // inspector.select_reference selects the referenced entity and reveals the referenced asset
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(a_id)})}, {"primary", j::Value(a_id)}})).ok);
    const ed::CommandResult sel_e = s.run("inspector.select_reference", obj({{"type", j::Value("PickTestComp")}, {"field", j::Value("link")}}));
    JAGE_CHECK(sel_e.ok && s.primary().str() == b_id);
    const ed::CommandResult sel_a = s.run("inspector.select_reference", obj({{"id", j::Value(a_id)}, {"type", j::Value("PickTestComp")}, {"field", j::Value("tex")}}));
    JAGE_CHECK(sel_a.ok && s.asset_selection == "textures/albedo.png");
}

// Material commands: material.shaders, material.preview, shader changes preserving properties, tiling/offset, keywords and multi-material FileTransaction undo/redo.
JAGE_TEST(commands, material_shaders_preview_shader_switch_st_keywords_and_multi_edit_file_transactions) {
    const jage::test::TempDir root_dir = temp_project("mat-lane3e");
    const std::string& rpath = root_dir.path();
    jage::assets::Image red_img; red_img.width = 16; red_img.height = 16; red_img.pixels.resize(16u * 16u * 4u);
    jage::assets::Image blue_img; blue_img.width = 16; blue_img.height = 16; blue_img.pixels.resize(16u * 16u * 4u);
    for (std::size_t i = 0; i < 256; ++i) {
        red_img.pixels[i * 4] = 220; red_img.pixels[i * 4 + 1] = 40; red_img.pixels[i * 4 + 2] = 30; red_img.pixels[i * 4 + 3] = 255;
        blue_img.pixels[i * 4] = 30; blue_img.pixels[i * 4 + 1] = 90; blue_img.pixels[i * 4 + 2] = 230; blue_img.pixels[i * 4 + 3] = 255;
    }
    JAGE_CHECK(p::create_directories(p::join(rpath, "assets/textures")) && p::create_directories(p::join(rpath, "assets/materials")));
    JAGE_CHECK(p::write_file(p::join(rpath, "assets/textures/red.png"), jage::assets::encode_png(red_img)));
    JAGE_CHECK(p::write_file(p::join(rpath, "assets/textures/blue.png"), jage::assets::encode_png(blue_img)));
    JAGE_CHECK(p::write_text(p::join(rpath, "assets/materials/a.material.json"), R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.8,"_Smoothness":0.7},"textures":{"_BaseMap":"textures/red.png"}})"));
    JAGE_CHECK(p::write_text(p::join(rpath, "assets/materials/b.material.json"), R"({"format":"jage-material","version":2,"name":"b","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.2,"_Smoothness":0.4},"textures":{}})"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(rpath, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("shadergraph.new", obj({{"path", j::Value("shaders/Custom.shadergraph.json")}})).ok);
    s.assets()->scan();

    // material.shaders lists built-in shaders and project ShaderGraph assets
    const ed::CommandResult sh = s.run("material.shaders");
    JAGE_CHECK(sh.ok && sh.value.find("all") != nullptr);
    std::vector<std::string> all_sh;
    for (const j::Value& v : sh.value.find("all")->as_array()) all_sh.push_back(v.as_string());
    JAGE_CHECK(std::find(all_sh.begin(), all_sh.end(), "Lit") != all_sh.end());
    JAGE_CHECK(std::find(all_sh.begin(), all_sh.end(), "Unlit") != all_sh.end());
    JAGE_CHECK(std::find(all_sh.begin(), all_sh.end(), "ShaderGraph:shaders/Custom.shadergraph.json") != all_sh.end());

    // material.preview renders distinct hashes across texture/color/shape changes and writes optional PNG
    const std::string png_out = p::join(rpath, "preview.png");
    const ed::CommandResult p1 = s.run("material.preview", obj({{"path", j::Value("materials/a.material.json")}, {"shape", j::Value("sphere")}, {"width", j::Value(96)}, {"height", j::Value(96)}, {"out", j::Value(png_out)}}));
    const ed::CommandResult p_cube = s.run("material.preview", obj({{"path", j::Value("materials/a.material.json")}, {"shape", j::Value("cube")}, {"width", j::Value(96)}, {"height", j::Value(96)}}));
    JAGE_CHECK(p1.ok && p_cube.ok && p::exists(png_out));
    JAGE_CHECK(p1.value.find("hash")->as_string() != p_cube.value.find("hash")->as_string());
    JAGE_CHECK(p1.value.find("center_rgb")->as_array()[0].as_int() > p1.value.find("center_rgb")->as_array()[2].as_int());

    // Switching shader (Lit -> TerrainLit -> ShaderGraph -> Lit) preserves _Metallic in the file and undoes in 1 step
    const std::size_t mark0 = s.undo_mark();
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("TerrainLit")}})).ok);
    JAGE_CHECK(s.undo_mark() == mark0 + 1);
    const ed::CommandResult g_terr = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    JAGE_CHECK(g_terr.ok && g_terr.value.find("shader")->as_string() == "TerrainLit" && g_terr.value.find("schema")->as_string() == "UrpTerrainMaterial");
    JAGE_CHECK(g_terr.value.find("properties")->find("_Metallic")->as_double() == 0.8);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("ShaderGraph:shaders/Custom.shadergraph.json")}})).ok);
    const ed::CommandResult g_sg = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    JAGE_CHECK(g_sg.ok && g_sg.value.find("shader_display")->as_string() == "ShaderGraph:shaders/Custom.shadergraph.json" && g_sg.value.find("properties")->find("_Metallic")->as_double() == 0.8);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("Lit")}})).ok);
    const ed::CommandResult g_back = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    JAGE_CHECK(g_back.ok && g_back.value.find("shader")->as_string() == "Lit" && g_back.value.find("properties")->find("_Metallic")->as_double() == 0.8);
    JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})).value.find("shader")->as_string() == "ShaderGraph");
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})).value.find("shader")->as_string() == "Lit");

    // Tiling, offset and keywords write single FileTransaction changes
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("tiling")}, {"value", j::Value(j::Array{j::Value(3.0), j::Value(2.0)})}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("offset")}, {"value", j::Value(j::Array{j::Value(0.25), j::Value(0.5)})}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("keywords._ALPHATEST_ON")}, {"value", j::Value(true)}})).ok);
    const ed::CommandResult g_st = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    const j::Array& st = g_st.value.find("properties")->find("_BaseMap_ST")->as_array();
    JAGE_CHECK(st.size() == 4 && st[0].as_double() == 3.0 && st[1].as_double() == 2.0 && st[2].as_double() == 0.25 && st[3].as_double() == 0.5);
    JAGE_CHECK(g_st.value.find("properties")->find("_AlphaClip")->as_bool());

    // Multi-material inspect and set writes both files in ONE FileTransaction undo step, keeping foreign edits
    j::Array both{j::Value("materials/a.material.json"), j::Value("materials/b.material.json")};
    const ed::CommandResult mi = s.run("material.inspect", obj({{"paths", j::Value(both)}}));
    JAGE_CHECK(mi.ok && s.inspected_materials.size() == 2);
    const std::size_t mark_multi = s.undo_mark();
    const ed::CommandResult ms = s.run("material.set", obj({{"paths", j::Value(both)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.95)}}));
    JAGE_CHECK(ms.ok && s.undo_mark() == mark_multi + 1);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})).value.find("properties")->find("_Smoothness")->as_double() == 0.95);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}})).value.find("properties")->find("_Smoothness")->as_double() == 0.95);
    // Foreign edit on b._Metallic survives undoing the multi-material _Smoothness step
    std::string btxt;
    j::Value bdoc;
    j::ParseError bpe;
    JAGE_CHECK(p::read_text(p::join(rpath, "assets/materials/b.material.json"), btxt) && j::parse(btxt, bdoc, bpe));
    bdoc.find("properties")->set("_Metallic", j::Value(0.66));
    JAGE_CHECK(p::write_text(p::join(rpath, "assets/materials/b.material.json"), j::write(bdoc)));
    JAGE_CHECK(s.run("edit.undo").ok);
    const ed::CommandResult ga_u = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    const ed::CommandResult gb_u = s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}}));
    JAGE_CHECK(ga_u.value.find("properties")->find("_Smoothness")->as_double() == 0.7);
    JAGE_CHECK(gb_u.value.find("properties")->find("_Smoothness")->as_double() == 0.4);
    JAGE_CHECK(gb_u.value.find("properties")->find("_Metallic")->as_double() == 0.66);
    // Redo restores both files while preserving the foreign _Metallic edit
    JAGE_CHECK(s.run("edit.redo").ok);
    const ed::CommandResult ga_r = s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
    const ed::CommandResult gb_r = s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}}));
    JAGE_CHECK(ga_r.value.find("properties")->find("_Smoothness")->as_double() == 0.95);
    JAGE_CHECK(gb_r.value.find("properties")->find("_Smoothness")->as_double() == 0.95);
    JAGE_CHECK(gb_r.value.find("properties")->find("_Metallic")->as_double() == 0.66);

    // Multi-material slider drag (merge=true) produces ONE undo step across both files
    const std::size_t mark_drag = s.undo_mark();
    JAGE_CHECK(s.run("material.set", obj({{"paths", j::Value(both)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.60)}, {"merge", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"paths", j::Value(both)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.55)}, {"merge", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"paths", j::Value(both)}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.50)}, {"merge", j::Value(true)}})).ok);
    JAGE_CHECK(s.undo_mark() == mark_drag + 1);
    JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})).value.find("properties")->find("_Smoothness")->as_double() == 0.95);
    JAGE_CHECK(s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}})).value.find("properties")->find("_Smoothness")->as_double() == 0.95);

    // _ALPHAPREMULTIPLY_ON is listed only when surface is transparent (alpha/additive) on Lit/ComplexLit/SimpleLit
    auto has_kw = [](const ed::CommandResult& gr, std::string_view name) {
        const j::Value* kws = gr.value.find("keywords");
        if (kws == nullptr || kws->type() != j::Type::Array) return false;
        for (const j::Value& kv : kws->as_array())
            if (kv.find("name") != nullptr && kv.find("name")->as_string() == name) return true;
        return false;
    };
    JAGE_CHECK(!has_kw(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})), "_ALPHAPREMULTIPLY_ON"));
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("_Surface")}, {"value", j::Value("transparent")}})).ok);
    JAGE_CHECK(has_kw(s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}})), "_ALPHAPREMULTIPLY_ON"));

    // material.preview out= requires .png outside assets/
    JAGE_CHECK(!s.run("material.preview", obj({{"path", j::Value("materials/a.material.json")}, {"out", j::Value(p::join(rpath, "bad.txt"))}})).ok);
    JAGE_CHECK(!s.run("material.preview", obj({{"path", j::Value("materials/a.material.json")}, {"out", j::Value(p::join(rpath, "assets/materials/overwrite.png"))}})).ok);
}

JAGE_TEST(commands, material_new_is_matte_v3_and_v2_without_smoothness_keeps_half) {
    const jage::test::TempDir root_dir = temp_project("mat-matte-v3");
    const std::string& rpath = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(rpath, error));

    const ed::CommandResult made = s.run("material.new", obj({{"name", j::Value("MatteBox")}, {"shader", j::Value("Lit")}}));
    JAGE_CHECK(made.ok);
    const ed::CommandResult gnew = s.run("material.get", obj({{"path", j::Value("materials/MatteBox.material.json")}}));
    JAGE_CHECK(gnew.ok && gnew.value.find("version") != nullptr && gnew.value.find("version")->as_int() == 3);
    JAGE_CHECK(gnew.value.find("properties") != nullptr && gnew.value.find("properties")->find("_Smoothness") != nullptr &&
               std::fabs(gnew.value.find("properties")->find("_Smoothness")->as_double() - 0.15) < 1e-4);

    // sparse v2 and v3 files omitting _Smoothness report their versions and keep 0.5 vs 0.15 on load and edit of other fields
    const std::string v2_file = p::join(rpath, "assets/materials/legacy.material.json");
    const std::string v3_file = p::join(rpath, "assets/materials/modern.material.json");
    JAGE_CHECK(p::write_text(v2_file, R"({"format":"jage-material","version":2,"name":"legacy","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.1},"textures":{}})"));
    JAGE_CHECK(p::write_text(v3_file, R"({"format":"jage-material","version":3,"name":"modern","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.1},"textures":{}})"));
    s.assets()->scan();
    const ed::CommandResult gv2 = s.run("material.get", obj({{"path", j::Value("materials/legacy.material.json")}}));
    const ed::CommandResult gv3 = s.run("material.get", obj({{"path", j::Value("materials/modern.material.json")}}));
    JAGE_CHECK(gv2.ok && gv2.value.find("version")->as_int() == 2 && gv3.ok && gv3.value.find("version")->as_int() == 3);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/legacy.material.json")}, {"field", j::Value("_Metallic")}, {"value", j::Value(0.3)}})).ok);
    std::string txt2, txt3, err;
    j::Value doc2, doc3;
    j::ParseError pe;
    jage::renderer::MaterialAsset a2, a3;
    JAGE_CHECK(p::read_text(v2_file, txt2) && j::parse(txt2, doc2, pe) && a2.from_json(doc2, err) && std::fabs(a2.surface.smoothness - 0.5f) < 1e-4f);
    JAGE_CHECK(p::read_text(v3_file, txt3) && j::parse(txt3, doc3, pe) && a3.from_json(doc3, err) && std::fabs(a3.surface.smoothness - 0.15f) < 1e-4f);
    s.shutdown();
}

// Refuses undeclared keywords without modifying the material file.
JAGE_TEST(commands, unknown_material_keyword_is_refused_without_touching_file) {
    const jage::test::TempDir root_dir = temp_project("mat-kw-refuse");
    const std::string& rpath = root_dir.path();
    const std::string mfile = p::join(rpath, "assets/materials/a.material.json");
    JAGE_CHECK(p::create_directories(p::join(rpath, "assets/materials")));
    JAGE_CHECK(p::write_text(mfile, R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.5},"textures":{}})"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(rpath, error) && s.open_scene("main", error) != nullptr);
    s.assets()->scan();
    std::string before;
    JAGE_CHECK(p::read_text(mfile, before));
    const ed::CommandResult res = s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("keywords.UNKNOWN_KW")}, {"value", j::Value(true)}}));
    std::string after;
    JAGE_CHECK(p::read_text(mfile, after));
    JAGE_CHECK(!res.ok);
    JAGE_CHECK(after == before);
}


// Confines material.preview and ShaderGraph targets inside assets/ and validates kept properties on shader change.
JAGE_TEST(commands, material_paths_are_confined_and_shader_change_validates_kept_properties) {
    const jage::test::TempDir root_dir = temp_project("mat-confine-val");
    const std::string& rpath = root_dir.path();
    const std::string mfile = p::join(rpath, "assets/materials/a.material.json");
    const std::string outside_mat = p::join(rpath, "outside.material.json");
    const std::string outside_graph = p::join(rpath, "outside.shadergraph.json");
    JAGE_CHECK(p::create_directories(p::join(rpath, "assets/materials")) && p::create_directories(p::join(rpath, "assets/shaders")));
    JAGE_CHECK(p::write_text(outside_mat, R"({"format":"jage-material","version":2,"name":"out","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.5},"textures":{}})"));
    JAGE_CHECK(p::write_text(mfile, R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.5},"textures":{}})"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(rpath, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("shadergraph.new", obj({{"path", j::Value("shaders/RangeTest.shadergraph.json")}})).ok);
    // Copy the valid graph outside assets/ to confirm ../ escapes are refused
    std::string gtxt;
    JAGE_CHECK(p::read_text(p::join(rpath, "assets/shaders/RangeTest.shadergraph.json"), gtxt));
    JAGE_CHECK(p::write_text(outside_graph, gtxt));
    // Add an unbounded Float property _Metallic to the project graph so the graph accepts 5.0 while Lit refuses it
    j::Value gdoc;
    j::ParseError gpe;
    JAGE_CHECK(j::parse(gtxt, gdoc, gpe));
    j::Value props_arr = gdoc.find("properties") != nullptr ? *gdoc.find("properties") : j::Value(j::Array{});
    props_arr.as_array().push_back(obj({{"id", j::Value("p_metallic")}, {"name", j::Value("Metallic")}, {"reference", j::Value("_Metallic")}, {"type", j::Value("float")}, {"exposed", j::Value(true)}, {"value", j::Value(j::Array{j::Value(5.0)})}}));
    gdoc.set("properties", std::move(props_arr));
    JAGE_CHECK(p::write_text(p::join(rpath, "assets/shaders/RangeTest.shadergraph.json"), j::write(gdoc)));
    s.assets()->scan();

    // material.preview refuses ../ paths outside assets/
    JAGE_CHECK(!s.run("material.preview", obj({{"path", j::Value("../outside.material.json")}})).ok);

    // ShaderGraph target outside assets/ is refused without modifying the material file
    std::string before;
    JAGE_CHECK(p::read_text(mfile, before));
    const ed::CommandResult esc = s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("ShaderGraph:../outside.shadergraph.json")}}));
    std::string after;
    JAGE_CHECK(p::read_text(mfile, after));
    JAGE_CHECK(!esc.ok && after == before);

    // Change to ShaderGraph, set _Metallic = 5.0 (valid in graph), then try changing back to Lit (range 0..1) -> refused naming _Metallic
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("ShaderGraph:shaders/RangeTest.shadergraph.json")}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("_Metallic")}, {"value", j::Value(5.0)}})).ok);
    JAGE_CHECK(p::read_text(mfile, before));
    const ed::CommandResult bad_shader = s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("shader")}, {"value", j::Value("Lit")}}));
    JAGE_CHECK(p::read_text(mfile, after));
    JAGE_CHECK(!bad_shader.ok && bad_shader.error.find("_Metallic") != std::string::npos);
    JAGE_CHECK(after == before);
}

struct DupNestedRef { jage::schema::EntityRef inner{}; };
JAGE_STRUCT(DupNestedRef, 1) { JAGE_FIELD(inner); }
struct DupLink {
    jage::schema::EntityRef primary{};
    std::vector<jage::schema::EntityRef> peers{};
    DupNestedRef nested{};
};
JAGE_COMPONENT(DupLink, 1) { JAGE_FIELD(primary); JAGE_FIELD(peers); JAGE_FIELD(nested); }

// Duplicate (single subtree and multi-selection) and copy/paste remap internal EntityRef fields to the copies while keeping external references and relative transforms in one undo step.
JAGE_TEST(commands, duplicate_and_paste_remap_internal_entity_references_and_keep_external_in_one_undo_step) {
    SelectionScene f("dup-remap-refs");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    auto set_pos = [&](const std::string& id, double x, double y, double z) {
        j::Array p; p.emplace_back(x); p.emplace_back(y); p.emplace_back(z);
        return f.s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(std::move(p))}})).ok;
    };
    JAGE_CHECK(set_pos(f.id["A"], 1.0, 2.0, 3.0) && set_pos(f.id["A1"], 0.5, -1.5, 4.0) && set_pos(f.id["B"], 9.0, 0.0, -2.0));
    auto link = [&](const std::string& id, const std::string& primary, const std::vector<std::string>& peers, const std::string& inner) {
        j::Array arr;
        for (const std::string& p : peers) arr.emplace_back(p);
        j::Value val(j::Object{{"primary", j::Value(primary)}, {"peers", j::Value(std::move(arr))}, {"nested", j::Value(j::Object{{"inner", j::Value(inner)}})}});
        return f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("DupLink")}, {"value", std::move(val)}})).ok;
    };
    // Internal links across A, A1 and B; external links to C must stay pointing at C
    JAGE_CHECK(link(f.id["A"], f.id["B"], {f.id["A1"], f.id["C"]}, f.id["C"]));
    JAGE_CHECK(link(f.id["A1"], f.id["A"], {f.id["B"]}, f.id["A1"]));
    JAGE_CHECK(link(f.id["B"], f.id["A1"], {f.id["A"], f.id["C"]}, f.id["A"]));

    // 1. Multi-selection duplicate {A, A1, B}: remaps internal refs across roots and descendants, keeps external C
    JAGE_CHECK(f.select({"B", "A", "A1"}));
    const std::size_t steps = f.steps();
    const ed::CommandResult dup = f.s.run("entity.duplicate");
    JAGE_CHECK(dup.ok && f.steps() == steps + 1 && f.s.selection().size() == 2);
    if (!dup.ok || f.s.selection().size() != 2) return;
    const jage::scene::Document& doc = *f.s.active()->doc;
    const jage::scene::Entity* ac = doc.find(f.s.selection()[0]);
    const jage::scene::Entity* bc = doc.find(f.s.selection()[1]);
    JAGE_CHECK(ac != nullptr && bc != nullptr && ac->name == "A Copy" && bc->name == "B Copy" && ac->children.size() == 1);
    if (ac == nullptr || bc == nullptr || ac->children.empty()) return;
    const jage::scene::Entity* a1c = doc.find(ac->children[0]);
    JAGE_CHECK(a1c != nullptr && a1c->parent == ac->id);
    if (a1c == nullptr) return;
    auto check_pos = [](const jage::scene::Entity* e, double x, double y, double z) {
        const j::Array& p = e->components.at("Transform").find("position")->as_array();
        return std::fabs(p[0].as_double() - x) < 1e-6 && std::fabs(p[1].as_double() - y) < 1e-6 && std::fabs(p[2].as_double() - z) < 1e-6;
    };
    JAGE_CHECK(check_pos(ac, 1.0, 2.0, 3.0) && check_pos(a1c, 0.5, -1.5, 4.0) && check_pos(bc, 9.0, 0.0, -2.0));
    auto get_link = [](const jage::scene::Entity* e) -> const j::Value& { return e->components.at("DupLink"); };
    const std::string acid = ac->id.str(), a1cid = a1c->id.str(), bcid = bc->id.str();
    JAGE_CHECK(get_link(ac).find("primary")->as_string() == bcid);
    JAGE_CHECK(get_link(ac).find("peers")->as_array()[0].as_string() == a1cid && get_link(ac).find("peers")->as_array()[1].as_string() == f.id["C"]);
    JAGE_CHECK(get_link(ac).find("nested")->find("inner")->as_string() == f.id["C"]);
    JAGE_CHECK(get_link(a1c).find("primary")->as_string() == acid && get_link(a1c).find("peers")->as_array()[0].as_string() == bcid && get_link(a1c).find("nested")->find("inner")->as_string() == a1cid);
    JAGE_CHECK(get_link(bc).find("primary")->as_string() == a1cid && get_link(bc).find("peers")->as_array()[0].as_string() == acid && get_link(bc).find("peers")->as_array()[1].as_string() == f.id["C"]);
    JAGE_CHECK(get_link(bc).find("nested")->find("inner")->as_string() == acid);
    // Originals remain untouched
    const jage::scene::Entity* a_orig = doc.find(jage::scene::LocalId::parse(f.id["A"]));
    JAGE_CHECK(get_link(a_orig).find("primary")->as_string() == f.id["B"]);
    // Undo removes all copies and restores selection; redo restores exact remapped copies
    JAGE_CHECK(f.s.run("edit.undo").ok && f.root_names().size() == 3);
    JAGE_CHECK(f.s.run("edit.redo").ok && f.root_names().size() == 5 && f.s.selection().size() == 2);
    const jage::scene::Entity* ac_redo = f.s.active()->doc->find(f.s.selection()[0]);
    const jage::scene::Entity* bc_redo = f.s.active()->doc->find(f.s.selection()[1]);
    JAGE_CHECK(ac_redo != nullptr && bc_redo != nullptr && get_link(ac_redo).find("primary")->as_string() == bc_redo->id.str());
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // 2. Single-subtree duplicate of A alone: remaps A <-> A1, leaves external ref to B untouched
    JAGE_CHECK(f.select({"A"}));
    JAGE_CHECK(f.s.run("entity.duplicate").ok && f.s.selection().size() == 1);
    const jage::scene::Entity* single = f.s.active()->doc->find(f.s.selection()[0]);
    JAGE_CHECK(single != nullptr && single->children.size() == 1);
    if (single != nullptr && !single->children.empty()) {
        const jage::scene::Entity* single_child = f.s.active()->doc->find(single->children[0]);
        JAGE_CHECK(single_child != nullptr);
        if (single_child != nullptr) {
            JAGE_CHECK(get_link(single).find("primary")->as_string() == f.id["B"]);
            JAGE_CHECK(get_link(single).find("peers")->as_array()[0].as_string() == single_child->id.str());
            JAGE_CHECK(get_link(single_child).find("primary")->as_string() == single->id.str());
        }
    }
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // 3. Copy + Paste {A, B} remaps internal refs on every paste independently
    JAGE_CHECK(f.select({"A", "B"}));
    JAGE_CHECK(f.s.run("entity.copy").ok && f.s.run("entity.paste").ok && f.s.selection().size() == 2);
    const jage::scene::Entity* pa = f.s.active()->doc->find(f.s.selection()[0]);
    const jage::scene::Entity* pb = f.s.active()->doc->find(f.s.selection()[1]);
    JAGE_CHECK(pa != nullptr && pb != nullptr && get_link(pa).find("primary")->as_string() == pb->id.str());
    JAGE_CHECK(pa != nullptr && !pa->children.empty() && get_link(pb).find("primary")->as_string() == pa->children[0].str());
}

// entity.create reports whether it added a Transform (bare by default, transform=true adds one) and vfx.add id= ensures a Transform.
JAGE_TEST(commands, entity_create_transform_option_and_vfx_add_ensures_transform) {
    const jage::test::TempDir root_dir = temp_project("create-transform");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error));
    auto doc = [&]() -> const jage::scene::Document& { return *s.active()->doc; };

    const ed::CommandResult bare = s.run("entity.create", obj({{"name", j::Value("Bare")}}));
    JAGE_CHECK(bare.ok && bare.value.find("transform") != nullptr && !bare.value.find("transform")->as_bool());
    const std::string bare_id = bare.value.find("created")->as_string();
    JAGE_CHECK(!doc().find(jage::scene::LocalId::parse(bare_id))->components.contains("Transform"));

    const std::size_t before_placed = doc().entity_count();
    const ed::CommandResult placed = s.run("entity.create", obj({{"name", j::Value("Placed")}, {"transform", j::Value(true)}}));
    JAGE_CHECK(placed.ok && placed.value.find("transform") != nullptr && placed.value.find("transform")->as_bool());
    const std::string placed_id = placed.value.find("created")->as_string();
    const jage::scene::Entity* placed_e = doc().find(jage::scene::LocalId::parse(placed_id));
    JAGE_CHECK(placed_e != nullptr && placed_e->components.contains("Transform") && s.primary() == placed_e->id);
    JAGE_CHECK(s.undo().ok && doc().entity_count() == before_placed);
    JAGE_CHECK(s.redo().ok && doc().find(jage::scene::LocalId::parse(placed_id)) != nullptr &&
               doc().find(jage::scene::LocalId::parse(placed_id))->components.contains("Transform"));

    // vfx.add id= on a bare entity adds an identity Transform in the same atomic edit and undoes cleanly.
    JAGE_CHECK(s.run("vfx.add", obj({{"id", j::Value(bare_id)}, {"effect", j::Value("sparks")}})).ok);
    const jage::scene::Entity* bare_after_vfx = doc().find(jage::scene::LocalId::parse(bare_id));
    JAGE_CHECK(bare_after_vfx != nullptr && bare_after_vfx->components.contains("Transform") && bare_after_vfx->components.contains("ParticleEmitter"));
    JAGE_CHECK(s.undo().ok && !doc().find(jage::scene::LocalId::parse(bare_id))->components.contains("Transform") &&
               !doc().find(jage::scene::LocalId::parse(bare_id))->components.contains("ParticleEmitter"));

    // vfx.add id= on an entity that already carries a Transform preserves its position.
    j::Array pos;
    pos.emplace_back(4.0); pos.emplace_back(5.0); pos.emplace_back(6.0);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(placed_id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(std::move(pos))}})).ok);
    JAGE_CHECK(s.run("vfx.add", obj({{"id", j::Value(placed_id)}, {"effect", j::Value("sparks")}})).ok);
    const jage::scene::Entity* placed_after = doc().find(jage::scene::LocalId::parse(placed_id));
    JAGE_CHECK(placed_after != nullptr && placed_after->components.contains("ParticleEmitter"));
    const j::Value* kept_pos = placed_after->components.find("Transform")->second.find("position");
    JAGE_CHECK(kept_pos != nullptr && kept_pos->as_array()[0].as_double() == 4.0 && kept_pos->as_array()[1].as_double() == 5.0 && kept_pos->as_array()[2].as_double() == 6.0);
}

// jage shader-cache and MCP shader.cache report and trim the same cache, and blobs two shader-compile processes wrote at once decode
JAGE_TEST(commands, shader_cache_cli_and_mcp_twin_report_and_trim) {
    JAGE_CHECK(ed::channel_class("shader.cache") == ed::ChannelClass::Full);
    const jage::test::TempDir tmp("shader-cache-twin");
    const std::string src_dir = tmp.child("src");
    const std::string mp_cache = tmp.child("mp-cache");
    const std::string twin_cache = tmp.child("twin-cache");
    JAGE_CHECK(p::create_directories(src_dir) && p::create_directories(mp_cache) && p::create_directories(twin_cache));

    std::vector<std::string> sources;
    for (int i = 0; i < 6; ++i) {
        const std::string f = p::join(src_dir, "m" + std::to_string(i) + ".slang");
        JAGE_CHECK(p::write_text(f, "[shader(\"fragment\")] float4 fsMain() : SV_Target { return float4(" + std::to_string(i) + ".0, 0.75, 0.25, 1.0); }\n"));
        sources.push_back(f);
    }

    // Two concurrent jage shader-compile processes writing the same bounded cache folder.
    std::atomic<int> mp_fail{0};
    std::vector<jage::test::Thread> procs;
    for (int w = 0; w < 2; ++w) {
        procs.emplace_back([&, w] {
            const std::pair<std::string, std::string> env[] = {
                {"JAGE_SHADER_CACHE", mp_cache},
                {"JAGE_SHADER_CACHE_MAX_BYTES", "1000"},
            };
            for (int i = w; i < 6; i += 2) {
                p::ProcessResult pr;
                const std::string_view args[] = {"shader-compile", sources[static_cast<std::size_t>(i)], "--entry", "fsMain", "--stage", "fragment", "--target", "spirv"};
                if (!p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, pr, {}, env) || pr.exit_code != 0) mp_fail.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (jage::test::Thread& t : procs) t.join();
    JAGE_CHECK(mp_fail.load() == 0);
    p::ProcessResult mp_trim_res;
    const std::string_view mp_trim_args[] = {"shader-cache", "--cache", mp_cache, "--trim", "--max-size", "1000", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, mp_trim_args, mp_trim_res));
    const jage::shaders::CacheStats mp_after = jage::shaders::cache_stats(mp_cache);
    JAGE_CHECK(mp_after.bytes <= 1000 && mp_after.entries >= 1);
    const std::string saved_shader_cache = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(mp_cache);
    struct MpCacheRestore { std::string prev; ~MpCacheRestore() { jage::shaders::set_cache_directory(prev); } } mp_restore{saved_shader_cache};
    std::vector<p::FileInfo> mp_files;
    JAGE_CHECK(p::list_directory(mp_cache, mp_files));
    for (const p::FileInfo& f : mp_files) {
        if (f.directory || f.name.size() != 20 || !f.name.ends_with(".bin")) continue;
        const std::uint64_t k = std::strtoull(f.name.substr(0, 16).c_str(), nullptr, 16);
        jage::shaders::CompileResult decoded;
        JAGE_CHECK(jage::shaders::read_entry(k, decoded) && decoded.ok && !decoded.code.empty());
    }

    // Populate twin_cache unbounded with 5 distinct blobs and staggered mtimes.
    const std::pair<std::string, std::string> unbounded_env[] = {
        {"JAGE_SHADER_CACHE", twin_cache},
        {"JAGE_SHADER_CACHE_MAX_BYTES", "0"},
    };
    for (int i = 0; i < 5; ++i) {
        p::ProcessResult pr;
        const std::string_view args[] = {"shader-compile", sources[static_cast<std::size_t>(i)], "--entry", "fsMain", "--stage", "fragment", "--target", "spirv"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, pr, {}, unbounded_env) && pr.exit_code == 0);
    }
    std::vector<p::FileInfo> blobs;
    JAGE_CHECK(p::list_directory(twin_cache, blobs));
    std::vector<p::FileInfo> bin_blobs;
    for (const p::FileInfo& f : blobs)
        if (!f.directory && f.name.size() == 20 && f.name.ends_with(".bin")) bin_blobs.push_back(f);
    JAGE_CHECK(bin_blobs.size() == 5);
    std::sort(bin_blobs.begin(), bin_blobs.end(), [](const p::FileInfo& a, const p::FileInfo& b) { return a.name < b.name; });
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    for (std::size_t i = 0; i < bin_blobs.size(); ++i) {
        const std::int64_t stamp = now_ns - static_cast<std::int64_t>(100 - i * 10) * 1'000'000'000LL;
        JAGE_CHECK(p::set_modified_time(p::join(twin_cache, bin_blobs[i].name), stamp));
    }

    // CLI JSON report and MCP shader.cache return the same counts and byte size.
    p::ProcessResult cli_stat;
    const std::string_view stat_args[] = {"shader-cache", "--cache", twin_cache, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, stat_args, cli_stat));
    j::Value cli_json;
    j::ParseError perr;
    JAGE_CHECK(j::parse(cli_stat.stdout_text, cli_json, perr));

    ed::Session s;
    s.autosave_enabled = false;
    ed::McpServer server(s);
    const std::string listed = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(listed.find("\"name\":\"shader.cache\"") != std::string::npos && listed.find("\"name\":\"cli.shader-cache\"") != std::string::npos);

    const ed::CommandResult mcp_stat = s.run("shader.cache", obj({{"cache", j::Value(twin_cache)}}));
    const j::Value* shared = mcp_stat.value.find("shared");
    JAGE_CHECK(shared != nullptr && shared->find("hits") != nullptr && shared->find("misses") != nullptr && shared->find("refused") != nullptr && shared->find("stored") != nullptr);
    JAGE_CHECK(mcp_stat.ok && mcp_stat.value.find("entries")->as_int() == 5);
    JAGE_CHECK(mcp_stat.value.find("entries")->as_int() == cli_json.find("entries")->as_int());
    JAGE_CHECK(mcp_stat.value.find("bytes")->as_int() == cli_json.find("bytes")->as_int());

    // Usage guard: max_size without trim is refused in both CLI and MCP.
    p::ProcessResult bad_cli;
    const std::string_view bad_args[] = {"shader-cache", "--cache", twin_cache, "--max-size", "1M"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_args, bad_cli, 2));
    JAGE_CHECK(!s.run("shader.cache", obj({{"cache", j::Value(twin_cache)}, {"max_size", j::Value("1M")}})).ok);

    // MCP trim keeps only the 2 newest blobs and removes the 3 oldest.
    const std::uint64_t keep_two = bin_blobs[3].size + bin_blobs[4].size;
    const ed::CommandResult mcp_trim = s.run("shader.cache", obj({
        {"cache", j::Value(twin_cache)},
        {"trim", j::Value(true)},
        {"max_size", j::Value(std::to_string(keep_two))},
    }));
    JAGE_CHECK(mcp_trim.ok && mcp_trim.value.find("entries")->as_int() == 2 && mcp_trim.value.find("removed_entries")->as_int() == 3);
    JAGE_CHECK(!p::exists(p::join(twin_cache, bin_blobs[0].name)) && !p::exists(p::join(twin_cache, bin_blobs[1].name)) && !p::exists(p::join(twin_cache, bin_blobs[2].name)));
    JAGE_CHECK(p::exists(p::join(twin_cache, bin_blobs[3].name)) && p::exists(p::join(twin_cache, bin_blobs[4].name)));

    // CLI --trim --max-size 0 empties the remaining 2 blobs.
    p::ProcessResult cli_empty;
    const std::string_view empty_args[] = {"shader-cache", "--cache", twin_cache, "--trim", "--max-size", "0", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, empty_args, cli_empty));
    j::Value empty_json;
    JAGE_CHECK(j::parse(cli_empty.stdout_text, empty_json, perr));
    JAGE_CHECK(empty_json.find("entries")->as_int() == 0 && empty_json.find("bytes")->as_int() == 0 && empty_json.find("removed_entries")->as_int() == 2);
}

JAGE_TEST(commands, cloth_painting_edits_the_shared_asset_and_previews_the_same_region) {
    const auto root = temp_project("cloth-tool");
    std::vector<std::uint8_t> fbx;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), fbx));
    JAGE_CHECK(p::write_file(p::join(root.path(), "assets/scene.fbx"), fbx));
    { jage::assets::Database db(root.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    if (!s.active()) return;
    JAGE_CHECK(s.run("model.place", obj({{"path", j::Value("scene.fbx")}})).ok);
    const auto id = named(*s.active()->doc, "Flag");
    const j::Value ref(id.str());
    const auto create = s.run("cloth.new", obj({{"id", ref}, {"path", j::Value("flag.cloth.json")}}));
    JAGE_CHECK(create.ok);
    if (!create.ok) { std::printf("    cloth.new: %s\n", create.error.c_str()); return; }
    const auto file = p::join(root.path(), "assets/flag.cloth.json");
    std::string before, after;
    JAGE_CHECK(p::read_text(file, before));
    const j::Value stroke(j::Array{j::Value(j::Array{j::Value(0.5), j::Value(0.5)})});
    const auto paint = s.run("cloth.paint", obj({{"id", ref}, {"points", stroke}, {"weight", j::Value(0.5)}, {"radius", j::Value(1.0)}}));
    JAGE_CHECK(paint.ok && p::read_text(file, after) && before != after);
    if (!paint.ok) std::printf("    cloth.paint: %s\n", paint.error.c_str());
    JAGE_CHECK(s.run("edit.undo").ok && p::read_text(file, after) && before == after);
    JAGE_CHECK(s.run("edit.redo").ok && p::read_text(file, after) && before != after);
    JAGE_CHECK(!s.run("cloth.paint", obj({{"id", ref}, {"points", stroke}, {"weight", j::Value(2.0)}})).ok);
    JAGE_CHECK(s.run("cloth.set", obj({{"id", ref}, {"field", j::Value("damping")}, {"value", j::Value(2.0)}})).ok);
    jage::ui::Document doc;
    ed::cloth_inspector(s, doc.root(), *s.active()->doc->find(id));
    auto* field = doc.root().find("cloth-stretch");
    JAGE_CHECK(field && field->on_change);
    if (field && field->on_change) {
        field->set_text("-1");
        field->on_change(*field);
        const auto* warning = doc.root().find("cloth-error");
        JAGE_CHECK(warning && !warning->text().empty());
    }
    JAGE_CHECK(!s.run("cloth.paint", obj({{"id", ref}, {"points", stroke}, {"depth", j::Value("invalid")}})).ok);
    const auto preview = s.run("cloth.preview", obj({{"id", ref}, {"frames", j::Value(12.0)}}));
    if (!preview.ok) std::printf("    preview: %s\n", preview.error.c_str());
    JAGE_CHECK(preview.ok && preview.value.find("vertices")->as_double() > 0 && ed::scene_view(s).cloth_preview());
    JAGE_CHECK(s.run("cloth.preview", obj({{"play", j::Value(false)}})).ok && !ed::scene_view(s).cloth_preview());
}

JAGE_TEST(commands, a_new_cloth_fits_its_capsules_to_the_character_it_hangs_on) {
    const auto root = temp_project("cloth-fit");
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb));
    JAGE_CHECK(p::write_file(p::join(root.path(), "assets/adventurer.glb"), glb));
    { jage::assets::Database db(root.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    if (!s.active()) return;
    JAGE_CHECK(s.run("model.place", obj({{"path", j::Value("adventurer.glb")}})).ok);
    j::Value ref;
    for (const jage::scene::LocalId id : s.active()->doc->all())
        if (const auto* e = s.active()->doc->find(id); e->components.contains("SkinnedMesh") && e->name.ends_with("Cap")) ref = j::Value(id.str());
    const auto count = [](const ed::CommandResult& r) { return r.ok && r.value.find("capsules") ? r.value.find("capsules")->as_int() : std::int64_t{-1}; };
    const auto created = s.run("cloth.new", obj({{"id", ref}, {"path", j::Value("hood.cloth.json")}}));
    std::printf("    %lld capsules %s\n", static_cast<long long>(count(created)), created.error.c_str());
    JAGE_CHECK(count(created) >= 10);
    if (!created.ok) return;
    JAGE_CHECK(count(s.run("cloth.set", obj({{"id", ref}, {"field", j::Value("capsules")}, {"value", j::Value(j::Array{})}}))) == 0);
    JAGE_CHECK(count(s.run("cloth.fit", obj({{"id", ref}}))) == count(created));
    std::string text;
    j::Value asset;
    j::ParseError bad;
    JAGE_CHECK(p::read_text(p::join(root.path(), "assets/hood.cloth.json"), text) && j::parse(text, asset, bad));
    double thickest = 0;
    for (const auto& cap : asset.find("settings")->find("capsules")->as_array()) thickest = std::max(thickest, cap.find("radius")->as_double());
    std::printf("    thickest %.3f m\n", thickest);
    JAGE_CHECK(thickest > 0.05 && thickest < 0.25 && asset.find("settings")->find("bone_radius")->as_double() == 0);
    JAGE_CHECK(s.run("edit.undo").ok && s.run("cloth.new", obj({{"id", ref}, {"path", j::Value("plain.cloth.json")}, {"fit", j::Value(false)}})).value.find("capsules")->as_int() == 0);
}

// A ragdoll built for a character is as wide as its skin, and the mass asked for stays the sum.
JAGE_TEST(commands, a_ragdoll_takes_the_shape_of_the_character_it_is_built_for) {
    const auto root = temp_project("ragdoll-fit");
    for (const auto* file : {"adventurer.glb", "adventurer.avatar.json"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, std::string("engine/animation/tests/fixtures/") + file), bytes) && p::write_file(p::join(root.path(), std::string("assets/") + file), bytes));
    }
    { jage::assets::Database db(root.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    if (!s.active()) return;
    const auto placed = s.run("model.place", obj({{"path", j::Value("adventurer.glb")}}));
    JAGE_CHECK(placed.ok);
    const j::Value character = placed.value.find("created") ? *placed.value.find("created") : j::Value();
    struct Sum { double mass = 0, width = 0; std::vector<std::string> ids; };
    const auto measure = [&](const ed::CommandResult& made) {
        Sum out;
        if (!made.ok) std::printf("    ragdoll: %s\n", made.error.c_str());
        JAGE_CHECK(made.ok);
        if (!made.ok) return out;
        for (const auto& id : made.value.find("bodies")->as_array()) {
            const auto& parts = s.active()->doc->find(jage::scene::LocalId::parse(id.as_string()))->components;
            out.mass += parts.at("RigidBody").find("mass")->as_double();
            const auto& size = parts.at("Collider").find("size")->as_array();
            out.width = std::max(out.width, std::max(size[0].as_double(), size[2].as_double()));
            out.ids.push_back(id.as_string());
        }
        return out;
    };
    const auto bare = measure(s.run("anim.avatar.ragdoll", obj({{"path", j::Value("adventurer.avatar.json")}, {"character", character}, {"mass", j::Value(70)}, {"fit", j::Value(false)}})));
    JAGE_CHECK(s.run("edit.undo").ok);
    const auto worn = measure(s.run("anim.avatar.ragdoll", obj({{"path", j::Value("adventurer.avatar.json")}, {"character", character}, {"mass", j::Value(70)}})));
    std::printf("    widest body %.3f m on bones, %.3f m on the skin, %.2f and %.2f kg\n", bare.width, worn.width, bare.mass, worn.mass);
    JAGE_CHECK(worn.width > 0.25 && worn.width < 0.7 && worn.width > bare.width * 1.2);
    JAGE_CHECK(std::abs(worn.mass - 70) < 0.01 && std::abs(bare.mass - 70) < 0.01 && worn.ids.size() == bare.ids.size());
    // hidden clothes and a character of its own below this one are not its skin
    JAGE_CHECK(s.run("edit.undo").ok);
    j::Array skins;
    for (const jage::scene::LocalId id : s.active()->doc->all())
        if (s.active()->doc->find(id)->components.contains("SkinnedMesh")) skins.push_back(j::Value(id.str()));
    for (const char* type : {"Enabled", "Animator"}) {
        JAGE_CHECK(s.run("component.add", obj({{"ids", j::Value(skins)}, {"type", j::Value(type)}, {"value", std::string_view(type) == "Enabled" ? obj({{"value", j::Value(false)}}) : obj({})}})).ok);
        const auto none = measure(s.run("anim.avatar.ragdoll", obj({{"path", j::Value("adventurer.avatar.json")}, {"character", character}, {"mass", j::Value(70)}})));
        std::printf("    with %s on its %zu skins: widest body %.3f m\n", type, skins.size(), none.width);
        JAGE_CHECK(!skins.empty() && std::abs(none.width - bare.width) < 1e-6);
        JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
    }
    // a mesh that is not there warns and leaves the bones' shapes
    JAGE_CHECK(s.run("component.add", obj({{"ids", j::Value(skins)}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"mesh", j::Value("14450000000000aa")}})}})).ok);
    const auto gone = measure(s.run("anim.avatar.ragdoll", obj({{"path", j::Value("adventurer.avatar.json")}, {"character", character}, {"mass", j::Value(70)}})));
    JAGE_CHECK(std::abs(gone.width - bare.width) < 1e-6);
}

JAGE_TEST(commands, cloth_pin_strokes_can_select_one_side_of_a_coat) {
    const auto root = temp_project("cloth-depth");
    const auto file = p::join(root.path(), "assets/coat.obj");
    JAGE_CHECK(p::write_text(file, "o Coat\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 0.1\nv 1 0 0.1\nv 0 1 0.1\nf 1 2 3\nf 4 6 5\n"));
    { jage::assets::Database db(root.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    if (!s.active()) return;
    JAGE_CHECK(s.run("model.place", obj({{"path", j::Value("coat.obj")}})).ok);
    const j::Value ref(named(*s.active()->doc, "Coat").str());
    const auto create = s.run("cloth.new", obj({{"id", ref}, {"path", j::Value("coat.cloth.json")}}));
    JAGE_CHECK(create.ok);
    if (!create.ok) { std::printf("    coat: %s\n", create.error.c_str()); return; }
    const j::Value stroke(j::Array{j::Value(j::Array{j::Value(0.5), j::Value(0.5)})});
    for (const auto* depth : {"front", "back", "both"}) {
        const bool both = std::string_view(depth) == "both";
        const auto result = s.run("cloth.paint", obj({{"id", ref}, {"points", stroke}, {"weight", j::Value(both ? 0.0 : 0.5)},
            {"radius", j::Value(1.0)}, {"depth", j::Value(depth)}}));
        JAGE_CHECK(result.ok && result.value.find("changed") && result.value.find("changed")->as_int() == (both ? 6 : 3));
    }
}

JAGE_TEST(commands, asset_report_lists_what_a_models_import_made_of_the_file) {
    const auto project = temp_project("asset-report");
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene_ascii.fbx"), bytes) && p::write_file(p::join(root, "assets/props/scene.fbx"), bytes));
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        (void)db.save();
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const ed::CommandResult r = s.run("asset.report", obj({{"path", j::Value("props/scene.fbx")}}));
    JAGE_CHECK(r.ok);
    if (r.ok) {
        const std::string text = j::write(r.value);
        JAGE_CHECK(r.value.find("meshes")->as_array().size() == 3 && r.value.find("skins")->as_array().size() == 1 && r.value.find("skins")->as_array()[0].find("bones")->as_int() > 0);
        JAGE_CHECK(r.value.find("declared")->find("up")->as_string() == "+y" && r.value.find("declared")->find("frame_rate")->as_double() == 24.0);
        JAGE_CHECK(r.value.find("bounds") != nullptr && r.value.find("applied")->find("unit")->as_string() == "file");
        JAGE_CHECK(r.value.find("textures")->as_array().size() == 1 && r.value.find("issues")->as_array().size() == 1 && text.find("crate_albedo.png not found") != std::string::npos);
        JAGE_CHECK(r.value.find("clips")->as_array().size() == 1 && r.value.find("clips")->as_array()[0].find("key_rate") != nullptr);
    }
}

JAGE_TEST(commands, asset_report_bounds_follow_the_skin_in_its_rest_pose) {
    namespace a = jage::assets;
    const auto project = temp_project("jage-skin-bounds");
    a::Model model;
    auto& primitive = model.meshes.emplace_back().primitives.emplace_back();
    primitive.positions = {{0, 0, 0}, {8, 0, 0}, {0, 4, 0}};
    primitive.indices = {0, 1, 2};
    primitive.joints.resize(12);
    primitive.weights = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    model.nodes.resize(3);
    model.nodes[0].mesh = 0;
    model.nodes[0].skin = 0;
    model.nodes[1].scale = {0.01f, 0.01f, 0.01f};
    model.nodes[1].children = {2};
    model.nodes[2].parent = 1;
    model.nodes[2].translation.x = 3;
    auto& skin = model.skins.emplace_back();
    skin.joints = {2};
    skin.inverse_bind.emplace_back().m[12] = -1;
    const auto bytes = a::save_glb(model);
    JAGE_CHECK(!bytes.empty() && p::write_file(project.child("assets/rig.glb"), bytes));
    ed::Session session;
    std::string error;
    JAGE_CHECK(session.open_project(project.path(), error) && session.run("asset.scan").ok);
    const auto r = session.run("asset.report", obj({{"path", j::Value("rig.glb")}}));
    const auto* bounds = r.ok ? r.value.find("bounds") : nullptr;
    JAGE_CHECK(bounds != nullptr);
    if (!bounds) return;
    const double width = bounds->find("size")->as_array()[0].as_double();
    const double left = bounds->find("min")->as_array()[0].as_double();
    std::printf("    skinned rest bounds: x %.4f, width %.4f m\n", left, width);
    JAGE_CHECK(std::abs(width - 0.08) < 1e-5 && std::abs(left - 0.02) < 1e-5);
}

JAGE_TEST(commands, mcp_value_parameters_take_any_json_and_text_as_the_cli_reads_it) {
    JAGE_CHECK(ed::typed_argument("1.5e2").as_double() == 150);
    for (const char* text : {"0x1p2", " 4", "1,5", "nan", "inf"}) JAGE_CHECK(ed::typed_argument(text).type() == j::Type::String);
    jage::renderer::link_renderer_components();
    const auto project = temp_project("mcp-values");
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")));
    std::vector<std::uint8_t> fbx;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/scene.fbx"), fbx) && p::write_file(p::join(root, "assets/models/scene.fbx"), fbx));
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        (void)db.save();
    }
    ed::Session s;
    s.autosave_enabled = false;
    ed::McpServer server(s);
    const std::string list = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(list.find(R"("value":{"type":["string","number","boolean","array","object","null"])") != std::string::npos);
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.new", obj({{"name", j::Value("m")}, {"camera_and_light", j::Value(false)}})).ok);
    const ed::CommandResult e = s.run("entity.create", obj({{"name", j::Value("Deer")}}));
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const std::string id = e.value.find("created")->as_string();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}})).ok);
    const auto call = [&](const std::string& tool, const std::string& args) { return server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":")" + tool + R"(","arguments":)" + args + "}}"); };
    const auto refused = call("property.set", R"({"id":")" + id + R"(","type":"Transform","field":"scale","value":"{\"path\":\"../other\"}"})");
    JAGE_CHECK(refused.find("\"isError\":true") != std::string::npos && refused.find("segment") != std::string::npos);
    JAGE_CHECK(call("property.set", R"({"id":")" + id + R"(","type":"Transform","field":"scale","value":"[100, 100, 100]"})").find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at("Transform").find("scale")->as_array()[0].as_double() == 100.0);
    JAGE_CHECK(call("asset.settings.set", R"({"path":"models/scene.fbx","field":"generate_lods","value":false})").find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("asset.settings.set", R"({"path":"models/scene.fbx","field":"smoothing_angle","value":"0"})").find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(call("app.set", R"({"field":"version","value":"1.0"})").find("\"isError\":false") != std::string::npos);
    const std::string bad = call("asset.settings.set", R"({"path":"models/scene.fbx","field":"normals","value":"smooth"})");
    JAGE_CHECK(bad.find("\"isError\":true") != std::string::npos && bad.find("is not one of import, calculate, none") != std::string::npos);
}

JAGE_TEST(commands, texture_settings_are_checked_by_the_importers_parsers_and_shown_with_defaults) {
    const auto project = temp_project("texture-settings");
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/animals")));
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/crate_albedo.png"), png) && p::write_file(p::join(root, "assets/animals/crate_albedo.png"), png));
    {
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        (void)db.save();
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const auto set = [&](const char* field, j::Value v) { return s.run("asset.settings.set", obj({{"path", j::Value("animals/crate_albedo.png")}, {"field", j::Value(field)}, {"value", std::move(v)}})); };
    const ed::CommandResult shown = s.run("asset.settings", obj({{"path", j::Value("animals/crate_albedo.png")}}));
    JAGE_CHECK(shown.ok && shown.value.find("texture") != nullptr && shown.value.find("texture")->find("max_size")->as_int() == 0 && shown.value.find("texture")->find("compression")->as_string() == "normal");
    if (const auto* t = shown.value.find("texture")) {
        JAGE_CHECK(t->find("mipmaps") && t->find("mipmaps")->as_bool());
        JAGE_CHECK(t->find("aniso_level") && t->find("aniso_level")->as_int() == 1);
        JAGE_CHECK(t->find("alpha_source") && t->find("alpha_source")->as_string() == "input");
    }
    JAGE_CHECK(!set("alpha_source", j::Value("guess")).ok && !set("max_size", j::Value(1.25)).ok);
    JAGE_CHECK(!set("srgb", j::Value("false")).ok && !set("cube_mapping", j::Value("flat")).ok);
    JAGE_CHECK(!set("platforms", obj({{"mobile", obj({{"max_size", j::Value(-1.0)}})}})).ok);
    const ed::CommandResult text_size = set("max_size", j::Value("4"));
    JAGE_CHECK(!text_size.ok && text_size.error.find("max_size must be an integer 0..16384") != std::string::npos);
    JAGE_CHECK(!set("compression", j::Value("best")).ok && !set("max_size", j::Value(20000.0)).ok && !set("role", j::Value("albedo")).ok);
    const ed::CommandResult unknown = set("maxsize", j::Value(4.0));
    JAGE_CHECK(!unknown.ok && unknown.error.find("a texture has no import setting maxsize") != std::string::npos);
    JAGE_CHECK(set("max_size", j::Value(512.0)).ok && set("compression", j::Value("high")).ok && set("role", j::Value("normal")).ok);
    const ed::CommandResult after = s.run("asset.settings", obj({{"path", j::Value("animals/crate_albedo.png")}}));
    JAGE_CHECK(after.ok && after.value.find("texture") != nullptr && after.value.find("texture")->find("max_size")->as_int() == 512 && after.value.find("texture")->find("compression")->as_string() == "high" && !after.value.find("texture")->find("srgb")->as_bool());
    JAGE_CHECK(!set("pixels_per_unit", 0).ok && !set("pivot", j::Array{0}).ok);
    const auto single = set("sprite_mode", "single");
    JAGE_CHECK(single.ok);
    JAGE_CHECK(set("pixels_per_unit", 32).ok);
    JAGE_CHECK(set("pivot", j::Array{0.25, 0.75}).ok);
    JAGE_CHECK(set("border", j::Array{1, 2, 3, 4}).ok);
    JAGE_CHECK(set("alpha_dilate", false).ok);
    JAGE_CHECK(!set("sprite_mode", "sheet").ok);
    JAGE_CHECK(!set("pixels_per_unit", 0).ok);
    JAGE_CHECK(!set("pivot", j::Array{0}).ok);
    JAGE_CHECK(!set("border", j::Array{4, 0, 5, 0}).ok);
    JAGE_CHECK(!set("alpha_dilate", "false").ok);
    const auto record = s.assets()->find_path("animals/crate_albedo.png");
    jage::assets::SpriteImport sprites;
    JAGE_CHECK(record && record->imported && jage::assets::read_sprite_table(record->metadata, sprites, error));
    JAGE_CHECK(sprites.sprites.size() == 1 && sprites.pixels_per_unit == 32 && sprites.sprites[0].pivot.x == 0.25f && sprites.sprites[0].border[3] == 4);
    JAGE_CHECK(set("sprite_mode", "multiple").ok);
    const auto sheet = [&](int x, int y) { return j::Array{obj({{"name", "tile"}, {"rect", j::Array{x, y, 4, 4}}})}; };
    JAGE_CHECK(!set("border", j::Array{7, 0, 2, 0}).ok);
    JAGE_CHECK(set("sprites", sheet(4, 4)).ok);
    const auto saved = read(p::join(root, "assets.manifest.json"));
    JAGE_CHECK(!saved.empty() && !set("sprites", sheet(5, 4)).ok && !set("sprites", sheet(4, 5)).ok);
    JAGE_CHECK(read(p::join(root, "assets.manifest.json")) == saved);
    const auto multiple = s.assets()->find_path("animals/crate_albedo.png");
    JAGE_CHECK(multiple && multiple->imported && jage::assets::read_sprite_table(multiple->metadata, sprites, error));
    JAGE_CHECK(sprites.sprites.size() == 1 && sprites.sprites[0].name == "tile" && sprites.sprites[0].rect.x == 4);
    auto& db = *s.assets();
    const auto imported = [&] {
        const auto current = db.find_path("animals/crate_albedo.png");
        return current && current->imported;
    };
    jage::assets::Image smaller;
    smaller.width = smaller.height = 4;
    smaller.pixels.resize(4 * 4 * 4, 255);
    JAGE_CHECK(p::write_file(p::join(root, "assets/animals/crate_albedo.png"), jage::assets::encode_png(smaller)));
    db.scan();
    JAGE_CHECK(!imported());
    JAGE_CHECK(!set("sprites", sheet(1, 0)).ok);
    JAGE_CHECK(set("sprites", sheet(0, 0)).ok && imported());
    const auto stale = [&](j::Value settings) {
        JAGE_CHECK(multiple && db.set_entry_settings(multiple->id, std::move(settings)));
        db.scan();
        JAGE_CHECK(db.save());
    };
    stale(obj({{"sprite_mode", "single"}, {"filter_mode", "nearest"}}));
    JAGE_CHECK(!imported());
    JAGE_CHECK(set("filter_mode", "point").ok && imported());
    stale(obj({{"max_size", "4"}, {"role", "albedo"}, {"compression", "best"}}));
    JAGE_CHECK(!imported());
    JAGE_CHECK(!set("role", "bad").ok && !set("max_size", 4.5).ok);
    const auto fixed_role = set("role", "color");
    JAGE_CHECK(fixed_role.ok && fixed_role.value.find("issue") && fixed_role.value.find("issue")->as_string().find("max_size") != std::string::npos);
    JAGE_CHECK(set("max_size", ed::typed_argument("4")).ok && !imported());
    JAGE_CHECK(set("compression", "high").ok && imported());
    for (const char* key : {"aniso_level", "mip_fade_end", "mip_fade_start"}) {
        JAGE_CHECK(!set(key, 1.5).ok && !set(key, "4").ok);
        JAGE_CHECK(set(key, ed::typed_argument("4")).ok);
    }
    JAGE_CHECK(set("mip_fade", true).ok);
    JAGE_CHECK(!set("mip_fade_end", 3).ok && !set("mip_fade_start", 5).ok);
    stale(obj({{"max_size", "4"}, {"mip_fade", true}, {"mip_fade_end", 3}}));
    JAGE_CHECK(!set("mip_fade_start", 5).ok);
    JAGE_CHECK(set("max_size", 4).ok && imported());
    jage::renderer::apply_texture_settings(smaller, obj({{"srgb", "false"}}));
    JAGE_CHECK(smaller.srgb);
}

JAGE_TEST(commands, texture_settings_match_imported_normals_colours_and_point_sprites) {
    namespace a = jage::assets;
    const auto project = temp_project("texture-defaults");
    const auto& root = project.path();
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(p::join(JAGE_REPO_ROOT, "engine/assets/tests/fixtures/model/crate_albedo.png"), png));
    for (const char* path : {"wall_n.png", "wall_albedo.png", "icon_n.png", "bad.png"})
        JAGE_CHECK(p::write_file(p::join(root, "assets/" + std::string(path)), png));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto sprite = db.find_path("icon_n.png"), bad = db.find_path("bad.png");
        JAGE_CHECK(sprite && db.set_entry_settings(sprite->id, obj({{"sprite_mode", "single"}, {"filter_mode", "point"}})));
        JAGE_CHECK(bad && db.set_entry_settings(bad->id, obj({{"srgb", "false"}})));
        db.scan();
        JAGE_CHECK(db.save());
    }
    // A cached import treated a non-boolean sRGB flag as false.
    const auto index_path = p::join(root, "cache/index.json");
    j::Value index;
    j::ParseError parse_error;
    JAGE_CHECK(j::parse(read(index_path), index, parse_error));
    auto* records = index.find("records");
    JAGE_CHECK(records && records->type() == j::Type::Array);
    if (!records || records->type() != j::Type::Array) return;
    for (auto& entry : records->as_array()) {
        if (entry.find("path") && entry.find("path")->as_string() == "bad.png" && entry.find("metadata")) {
            entry.erase("key_version");
            entry.find("metadata")->set("srgb", false);
        }
    }
    JAGE_CHECK(p::write_text(index_path, j::write(index)));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1);
        JAGE_CHECK(db.save());
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    const auto compare = [&](const char* path, std::string_view role, bool srgb, std::string_view mode) {
        const auto result = s.run("asset.settings", obj({{"path", path}}));
        const auto record = s.assets()->find_path(path);
        const auto* shown = result.value.find("texture");
        JAGE_CHECK(result.ok && shown && record && record->imported);
        if (!shown || !record) return;
        const auto& meta = record->metadata;
        JAGE_CHECK(meta.find("role") && meta.find("role")->as_string() == role && shown->find("role") && shown->find("role")->as_string() == role);
        JAGE_CHECK(meta.find("srgb") && meta.find("srgb")->as_bool() == srgb && shown->find("srgb") && shown->find("srgb")->as_bool() == srgb);
        JAGE_CHECK(shown->find("sprite_mode") && shown->find("sprite_mode")->as_string() == mode);
        a::SamplerSettings sampler;
        a::MipSettings mips;
        a::TextureFormatSettings format;
        JAGE_CHECK(a::parse_sampler_settings(meta, sampler, error) && a::parse_mip_settings(meta, mips, error) && a::parse_format_settings(meta, format, error));
        JAGE_CHECK(shown->find("wrap_u") && shown->find("wrap_u")->as_string() == a::texture_wrap_name(sampler.wrap_u));
        JAGE_CHECK(shown->find("wrap_v") && shown->find("wrap_v")->as_string() == a::texture_wrap_name(sampler.wrap_v));
        JAGE_CHECK(shown->find("mipmaps") && shown->find("mipmaps")->as_bool() == mips.enabled);
        JAGE_CHECK(shown->find("compression") && shown->find("compression")->as_string() == a::texture_compression_name(format.all.compression));
        if (mode == "single") {
            JAGE_CHECK(!mips.enabled && sampler.wrap_u == a::TextureWrap::Clamp && format.all.compression == a::TextureCompression::None);
            JAGE_CHECK(result.value.find("settings") && !result.value.find("settings")->find("mipmaps"));
        }
    };
    compare("wall_n.png", "normal", false, "none");
    compare("wall_albedo.png", "color", true, "none");
    compare("icon_n.png", "color", true, "single");
    const auto bad = s.run("asset.settings", obj({{"path", "bad.png"}}));
    const auto malformed = s.assets()->find_path("bad.png");
    JAGE_CHECK(malformed && malformed->metadata.find("srgb") && malformed->metadata.find("srgb")->as_bool());
    const auto* t = bad.value.find("texture");
    JAGE_CHECK(bad.ok && t && t->find("srgb") && t->find("srgb")->type() == j::Type::Bool && t->find("srgb")->as_bool());
    JAGE_CHECK(bad.value.find("settings") && bad.value.find("settings")->find("srgb") && bad.value.find("settings")->find("srgb")->type() == j::Type::String);
}

JAGE_TEST(commands, shape_preview_lists_all_parts_and_in_between_thresholds) {
    const auto root = temp_project("shape-preview");
    const auto fixture = [](const char* name) { return read(p::join(JAGE_REPO_ROOT, std::string("engine/assets/tests/fixtures/model/") + name)); };
    auto face = fixture("face.fbx");
    face.replace(face.find("50,100"), 6, "50,150");
    JAGE_CHECK(p::write_text(p::join(root.path(), "assets/face.fbx"), face));
    JAGE_CHECK(p::write_text(p::join(root.path(), "assets/eyes.gltf"), fixture("face.gltf")));
    { jage::assets::Database db(root.path()); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    const auto head = s.run("entity.create", obj({{"name", j::Value("Head")}}));
    if (!head.ok) { JAGE_CHECK(false); return; }
    const auto id = *head.value.find("created");
    for (const char* path : {"face.fbx", "eyes.gltf"}) JAGE_CHECK(s.run("model.place", obj({{"path", j::Value(path)}, {"parent", id}})).ok);
    const auto result = s.run("preview.shapes", obj({{"id", id}}));
    if (!result.ok || !result.value.find("shapes")) { JAGE_CHECK(false); return; }
    const auto& list = result.value.find("shapes")->as_array();
    JAGE_CHECK(list.size() == 2);
    if (list.empty() || !list.front().find("thresholds")) { JAGE_CHECK(false); return; }
    const auto& values = list.front().find("thresholds")->as_array();
    JAGE_CHECK(list.front().find("name")->as_string() == "Smile");
    JAGE_CHECK(values.size() == 3 && values[0].as_double() == 0.5 && values[1].as_double() == 1 && values[2].as_double() == 1.5);
    JAGE_CHECK(list.back().find("name")->as_string() == "Blink");
}

// build.textures_by_path reads and sets project/profile settings, refuses invalid values, and drives the Build panel control.
JAGE_TEST(commands, build_textures_by_path_sets_profile_and_renders_build_panel_controls) {
    const auto root = temp_project("build-tbp-cmd");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error));
    const ed::CommandResult initial = s.run("build.textures_by_path");
    JAGE_CHECK(initial.ok && initial.value.find("mode") && initial.value.find("mode")->as_string() == "auto");

    JAGE_CHECK(!s.run("build.textures_by_path", obj({{"value", j::Value("bogus")}})).ok);
    JAGE_CHECK(!s.run("build.textures_by_path", obj({{"value", j::Value(j::Array{})}})).ok);

    const ed::CommandResult set_none = s.run("build.textures_by_path", obj({{"value", j::Value("none")}}));
    JAGE_CHECK(set_none.ok && set_none.value.find("mode")->as_string() == "none");

    const ed::CommandResult set_folders = s.run("build.textures_by_path", obj({{"profile", j::Value("desktop")}, {"value", j::Value(j::Array{j::Value("textures/ui"), j::Value("textures/dyn")})}}));
    JAGE_CHECK(set_folders.ok && set_folders.value.find("mode")->as_string() == "folders" && set_folders.value.find("folders")->as_array().size() == 2);

    // Undo restores the previous setting.
    JAGE_CHECK(s.run("edit.undo").ok);
    const ed::CommandResult after_undo = s.run("build.textures_by_path", obj({{"profile", j::Value("desktop")}}));
    JAGE_CHECK(after_undo.ok && after_undo.value.find("mode")->as_string() == "none");

    // Build panel exposes the build-textures-by-path dropdown reflecting the active mode.
    std::unique_ptr<ed::Panel> panel = ed::make_panel("build");
    JAGE_CHECK(panel != nullptr);
    jage::ui::Document ui_doc;
    panel->build(s, ui_doc.root());
    jage::ui::Element* drop = ui_doc.root().find("build-textures-by-path");
    JAGE_CHECK(drop != nullptr && drop->selected_index() == 3);
}

JAGE_TEST(commands, validation_names_the_sign_and_plate_and_their_missing_references) {
    const auto project = temp_project("world-ui-validation");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(project.path(), error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("pier")}})).ok);
    const auto made = s.run("entity.create", obj({{"name", j::Value("Kiosk")}}));
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    const auto id = *made.value.find("created");
    const auto add = [&](const char* type, const char* field, const char* name) {
        return s.run("component.add", obj({{"id", id}, {"type", j::Value(type)}, {"value", obj({{field, j::Value(name)}})}})).ok;
    };
    JAGE_CHECK(add("WorldText", "font_family", "MissingFace"));
    JAGE_CHECK(add("WorldLabel", "template_name", "Tickets"));
    const auto report = s.run("scene.validate");
    const auto text = j::write(report.value);
    JAGE_CHECK(report.ok && text.contains("entity Kiosk component WorldText field font_family") && text.contains("MissingFace"));
    JAGE_CHECK(text.contains("entity Kiosk component WorldLabel field template_name") && text.contains("Tickets"));
    auto panel = ed::make_panel("validation");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    std::string lines;
    doc.root().visit([&](const jage::ui::Element& e) { lines += e.text(); });
    JAGE_CHECK(lines.contains("MissingFace") && lines.contains("Tickets"));
    JAGE_CHECK(s.run("scene.save").ok);
    p::ProcessResult run;
    const std::string_view args[] = {"validate", project.path(), "pier"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, run, 1));
    JAGE_CHECK(run.stdout_text.contains("entity Kiosk component WorldText field font_family") && run.stdout_text.contains("MissingFace"));
    JAGE_CHECK(run.stdout_text.contains("entity Kiosk component WorldLabel field template_name") && run.stdout_text.contains("Tickets"));
    std::vector<jage::build::PackItem> items;
    std::vector<std::string> warnings;
    JAGE_CHECK(jage::build::collect_items(project.path(), items, warnings, error));
    const auto warned = [&](std::string_view key) {
        return std::ranges::any_of(warnings, [&](const auto& line) { return line.contains("entity Kiosk") && line.contains(key); });
    };
    JAGE_CHECK(warned("MissingFace") && warned("Tickets"));
    JAGE_CHECK(s.run("property.set", obj({{"id", id}, {"type", j::Value("WorldText")}, {"field", j::Value("font_family")}, {"value", j::Value("NotoSans")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", id}, {"type", j::Value("WorldLabel")}, {"field", j::Value("template_name")}, {"value", j::Value("")}})).ok);
    JAGE_CHECK(s.run("scene.validate").value.find("issues")->as_array().empty());
}

JAGE_TEST(commands, world_labels_and_screens_check_the_fonts_of_their_chosen_elements) {
    const auto root = temp_project("world-ui-families");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root.path(), error));
    const auto labels = obj({{"markup", j::Value(R"(<UI><Template name="Card"><Label style="font-family: MissingPlate"/></Template></UI>)")},
                             {"style", j::Value(".unused { font-family: Unused; }")}});
    project.settings().set("ui", obj({{"world", obj({{"labels", labels}})}}));
    JAGE_CHECK(project.save(error));
    JAGE_CHECK(p::create_directories(p::join(root.path(), "assets/ui")));
    JAGE_CHECK(p::write_text(p::join(root.path(), "assets/ui/screen.xml"), R"(<UI><Style src="screen.uss"/><Button text="Pay"/></UI>)"));
    JAGE_CHECK(p::write_text(p::join(root.path(), "assets/ui/screen.uss"), "Button { font-family: MissingScreen; }"));
    ed::Session s;
    JAGE_CHECK(s.open_project(root.path(), error));
    JAGE_CHECK(s.run("scene.new", obj({{"name", j::Value("pier")}})).ok);
    const auto made = s.run("entity.create", obj({{"name", j::Value("Kiosk")}}));
    JAGE_CHECK(s.run("asset.scan").ok);
    const auto* entry = s.assets()->manifest().find_path("ui/screen.xml");
    JAGE_CHECK(made.ok && entry);
    if (!made.ok || !entry) return;
    const auto id = *made.value.find("created");
    const auto screen = obj({{"markup", j::Value(entry->id.str())}});
    const auto label = obj({{"template_name", j::Value("Card")}});
    JAGE_CHECK(s.run("component.add", obj({{"id", id}, {"type", j::Value("WorldPanel")}, {"value", screen}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", id}, {"type", j::Value("WorldLabel")}, {"value", label}})).ok);
    const auto text = j::write(s.run("scene.validate").value);
    JAGE_CHECK(text.contains("entity Kiosk component WorldLabel field template_name") && text.contains("MissingPlate"));
    JAGE_CHECK(text.contains("entity Kiosk component WorldPanel field markup") && text.contains("MissingScreen"));
    JAGE_CHECK(!text.contains("Unused") && !text.contains("Define template"));
}
