// EditorApp::project_changed: one path for every project an editor opens or closes (manual 14, "Projects in a running editor").
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jage/core/project_json.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/asset_thumbs.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/text_layout.hpp"
#include "thread_reads.hpp"
#if defined(JAGE_TEST_SEND_QUIT)
#include "pasteboard_apple.hpp"
#endif

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
bool near(float a, double b) { return std::fabs(static_cast<double>(a) - b) < 1e-4; }
std::string text_of(const std::string& file) {
    std::string text;
    (void)p::read_text(file, text);
    return text;
}
jage::ui::Element* shown(ed::EditorApp& app, std::string_view name) { return app.main_window().doc->root().find(name); }

// An editor that treats its frames as a window's: they go on while a project opens and closes.
struct Windowed {
    bool batch = p::batch_mode(), ok = false;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    explicit Windowed(bool start = false) {
        p::set_batch_mode(false);
        s.autosave_enabled = false;
        s.persons_run = s.start_view = start;
        app = std::make_unique<ed::EditorApp>(s, true);
        std::string error;
        ok = app->init(error) && app->frame(0.016f);
        s.open_world_in_background = true;
        JAGE_CHECK(ok && s.in_window());
    }
    Windowed(const Windowed&) = delete;
    Windowed& operator=(const Windowed&) = delete;
    ~Windowed() { quit(); p::set_batch_mode(batch); }
    void quit() {
        if (app == nullptr) return;
        s.shutdown();
        app.reset();
    }
    bool until(const std::function<bool()>& done) {
        const jage::test::HangDeadline deadline(120);
        while (!done() && deadline.open()) {
            JAGE_CHECK(app->frame(0.016f));
            p::sleep_ns(1'000'000);
        }
        return done();
    }
    ed::CommandResult open(const std::string& folder) { return s.run("project.open", obj({{"folder", j::Value(folder)}})); }
    bool answered(ed::CommandResult& r) { return r.later == nullptr || r.later(s, r); }
};

// Sources whose import takes 50 ms, for a project that reads itself for the first time.
constexpr int kSlowSources = 600;
std::atomic<int> g_slow_runs{0}, g_slow_now{0};
std::atomic<bool> g_slow{true};
bool make_slow_project(const std::string& dir) {
    static std::once_flag once;
    std::call_once(once, [] {
        jage::assets::Importer imp;
        imp.name = "test_slow_open";
        imp.extensions = {".jage_slowopen"};
        imp.version = 1;
        imp.kind = jage::assets::Kind::Other;
        imp.fn = [](const jage::assets::ImportInput& in, jage::assets::ImportOutput& out) {
            ++g_slow_now;
            if (g_slow.load()) p::sleep_ns(50'000'000);
            (void)p::write_text(p::join(in.intermediate_dir, "ok.bin"), "OK");
            out.kind = jage::assets::Kind::Other;
            out.files = {"ok.bin"};
            ++g_slow_runs;
            --g_slow_now;
        };
        jage::assets::register_importer(std::move(imp));
    });
    g_slow = true;
    g_slow_runs = 0;
    std::string error;
    if (!jage::scene::Project::create(dir, "Slow", error) || !p::create_directories(p::join(dir, "assets/data"))) return false;
    for (int i = 0; i < kSlowSources; ++i)
        if (!p::write_text(p::join(dir, "assets/data/s" + std::to_string(i) + ".jage_slowopen"), std::to_string(i))) return false;
    return true;
}
// every source of it has its import at the next open: a broken off one left none behind
bool imports_the_rest(const std::string& dir) {
    g_slow = false;
    jage::assets::Database db(dir);
    if (!db.open()) return false;
    db.scan();
    int imported = 0;
    for (const auto& r : db.records()) imported += r.path.ends_with(".jage_slowopen") && r.imported ? 1 : 0;
    std::printf("    %d of %d sources imported after the next open\n", imported, kSlowSources);
    return imported == kSlowSources;
}
}  // namespace

// Bug: project.open in a running editor opened no boot scene and loaded no layout; only the command line's project got them.
JAGE_TEST(project_transition, a_project_opened_in_a_running_editor_gets_its_boot_scene_and_its_template_camera_once) {
    const jage::test::TempDir root_dir("transition", false);
    const std::string orbit = p::join(root_dir.path(), "Orbit"), other = p::join(root_dir.path(), "Other");
    std::string error;
    JAGE_CHECK(ed::new_project(other, "Other", "game", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    // project.new remembers the template, so the first open places the template's camera and records the template
    const ed::CommandResult made = s.run("project.new", obj({{"folder", j::Value(orbit)}, {"name", j::Value("Orbit")}, {"template", j::Value("game")}}));
    JAGE_CHECK(made.ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.has_project() && s.active() != nullptr);
    JAGE_CHECK(near(s.camera.y, 2.2) && near(s.camera.z, 5.0) && near(s.camera.pitch, -13.0 * 3.14159265358979323846 / 180.0) && near(s.camera.fov, 50.0) && near(s.camera.focus, 5.4));
    JAGE_CHECK(s.template_id == "game" && s.created_from.empty());
    const std::string prefs = s.preferences_file();
    JAGE_CHECK(text_of(prefs).find("\"template\": \"game\"") != std::string::npos);
    // another project through the command: its boot scene opens, its camera is the session's own
    s.camera.pitch = 0.5f;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(other)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.has_project() && s.active() != nullptr && s.template_id.empty());
    JAGE_CHECK(!near(s.camera.pitch, -13.0 * 3.14159265358979323846 / 180.0));
    // back to the first one: no first open any more, the template stays recorded and the camera is the stored one
    s.camera.y = 9.0f;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(orbit)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(!s.first_open() && s.template_id == "game" && s.active() != nullptr);
    JAGE_CHECK(near(s.camera.y, 2.2));
    const std::uint64_t open_revision = s.project_revision();
    JAGE_CHECK(s.run("project.close").ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(!s.has_project() && s.project_revision() > open_revision && s.template_id.empty());
}

// Bug: --created-from took any string as a template id and read a template.json outside share/jage/templates.
JAGE_TEST(project_transition, a_created_from_that_is_no_template_id_is_ignored) {
    const jage::test::TempDir root_dir("transition-template", false);
    const std::string orbit = p::join(root_dir.path(), "Orbit");
    std::string error;
    JAGE_CHECK(ed::new_project(orbit, "Orbit", "game", error));
    for (const char* id : {"game", "Game", "-game", "../templates/game", "game/../game", "/game", "game\\x", ""}) JAGE_CHECK(ed::valid_template_id(id) == (std::string_view(id) == "game"));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.frame(0.016f);
    JAGE_CHECK(started);
    if (!started) return;
    const double pitch = static_cast<double>(s.camera.pitch);
    // a path that would reach the game template from its own folder
    s.created_from = "../templates/game";
    JAGE_CHECK(app.open_project(orbit, error));
    JAGE_CHECK(s.first_open() && s.template_id.empty() && near(s.camera.pitch, pitch));
}

JAGE_TEST(project_transition, the_editor_distinguishes_a_persons_start_from_a_scripted_run) {
    std::string batch;
    const bool had_batch = p::get_env("JAGE_BATCH", batch);
    JAGE_CHECK(p::unset_env("JAGE_BATCH"));
    const std::string_view project[] = {"Game"};
    JAGE_CHECK(ed::editor_persons_run({}) && ed::editor_persons_run(project));
    for (const auto& scripted : {std::vector<std::string_view>{"--frames", "3"}, {"--headless"}, {"--layout-dump"}, {"--attach"}, {"--run", "scene.save", "{}"}})
        JAGE_CHECK(!ed::editor_persons_run(scripted));
    JAGE_CHECK(p::set_env("JAGE_BATCH", "1") && !ed::editor_persons_run({}));
    JAGE_CHECK(had_batch ? p::set_env("JAGE_BATCH", batch) : p::unset_env("JAGE_BATCH"));
}

// Bug: a project that did not open at a person's start ended the editor with the reason on a stdout nobody sees.
JAGE_TEST(project_transition, a_project_that_does_not_open_at_a_persons_start_says_why_and_names_the_editors_log) {
    const jage::test::TempDir root_dir("transition-refused", false);
    const std::string broken = p::join(root_dir.path(), "Broken"), logs = p::join(root_dir.path(), "logs");
    JAGE_CHECK(p::create_directories(broken) && p::create_directories(logs) && p::write_text(p::join(broken, "project.json"), "{ this is no JSON"));
    struct Batch {  // no box on a machine where somebody sits
        const bool before = p::batch_mode();
        Batch() { p::set_batch_mode(true); }
        ~Batch() { p::set_batch_mode(before); }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
    };
    const Batch batch;
    struct Said {
        std::string text;
        void* next_user = nullptr;
        jage::core::DiagnosticSink next = jage::core::diagnostic_sink(&next_user);
        Said() {
            jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
                if (d.subsystem == "FatalExit" && d.severity == jage::core::Severity::Error) static_cast<Said*>(u)->text += d.message;
            }, this);
        }
        ~Said() { jage::core::replace_diagnostic_sink(next, next_user); }
        Said(const Said&) = delete;
        Said& operator=(const Said&) = delete;
    };
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_editor_log(logs));
    ed::EditorApp app(s, true);
    {
        Said said;
        std::string why;
        JAGE_CHECK(!s.open_project(broken, why) && !why.empty());
        JAGE_CHECK(ed::open_start_project(app, s, broken, true) == 1);
        std::printf("    %s\n", said.text.c_str());
        JAGE_CHECK(said.text.find("could not start: the project " + broken + " did not open") != std::string::npos && said.text.find(why) != std::string::npos);
        JAGE_CHECK(said.text.find("The log is at " + p::join(logs, "editor.log") + ".") != std::string::npos && said.text.find("player.log") == std::string::npos);
    }
    {
        Said said;
        JAGE_CHECK(ed::open_start_project(app, s, broken, false) == 1 && said.text.empty());
        JAGE_CHECK(ed::open_start_project(app, s, "", true) == 0 && said.text.empty());
    }
}

// Bug: a person who started the editor without a project got empty panels and a line that asked for a terminal command.
// Bug: only the Mac's application menu named the version; Windows and Linux showed it nowhere in the editor.
JAGE_TEST(project_transition, the_start_view_and_about_in_the_help_menu_show_the_engines_version) {
    const jage::test::TempDir dir("about", false);
    std::string before, error;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        ed::EditorApp app(s, true);
        const bool started = app.init(error) && app.frame(0.016f);
        JAGE_CHECK(started);
        if (!started) return;
        const jage::ui::Element* version = shown(app, "start-version");
        JAGE_CHECK(version != nullptr && version->text() == "JAGE Engine " + std::string(jage::core::version_name()));
        const auto rows = ed::menu_rows();
        const auto about = std::ranges::find_if(rows, [](const ed::MenuRow& m) { return m.menu == "Help" && m.command == "help.about"; });
        JAGE_CHECK(about != rows.end() && ed::find_editor_command("help.about") != nullptr && ed::find_editor_command("help.about")->title == "About JAGE Engine");
        const ed::CommandResult r = s.run("help.about");
        JAGE_CHECK(r.ok && r.value.find("text") != nullptr && r.value.find("text")->as_string() == jage::core::version_lines() && app.frame(0.016f));
        const jage::ui::Element* picture = shown(app, "about-picture");
        JAGE_CHECK(picture != nullptr);
        // Bug: the picture's box was empty. Without a graphics device there is no picture to look at
        if (picture != nullptr && app.device()->capabilities().backend != jage::rhi::Backend::Null) {
            std::vector<std::uint8_t> drawn;
            JAGE_CHECK(app.screenshot(drawn, error));
            const jage::ui::HostWindow& w = app.main_window();
            const jage::ui::Rect box = picture->box().world;
            std::set<std::uint32_t> colours;
            for (int i = 1; i < 40; ++i)
                for (int k = 1; k < 20; ++k) {
                    const auto x = static_cast<std::size_t>((box.x + box.width * static_cast<float>(i) / 40) * w.dpi), y = static_cast<std::size_t>((box.y + box.height * static_cast<float>(k) / 20) * w.dpi);
                    const std::size_t at = (y * w.width + x) * 4;
                    if (at + 2 < drawn.size()) colours.insert(static_cast<std::uint32_t>(drawn[at]) << 16 | static_cast<std::uint32_t>(drawn[at + 1]) << 8 | drawn[at + 2]);
                }
            JAGE_CHECK(colours.size() > 200);
        }
        std::string lines;
        for (int i = 0;; ++i) {
            const jage::ui::Element* line = shown(app, "about-line-" + std::to_string(i));
            if (line == nullptr) break;
            lines += (i == 0 ? "" : "\n") + line->text();
        }
        JAGE_CHECK(lines == jage::core::version_lines() && lines.starts_with("JAGE Engine " + std::string(jage::core::version_string())));
        jage::ui::Element* copy = shown(app, "about-copy");
        JAGE_CHECK(copy != nullptr && copy->on_click);
#if defined(JAGE_TEST_SEND_QUIT)
        if (copy != nullptr && copy->on_click) {
            const ed::tests::KeptPasteboard kept;
            std::string copied;
            copy->on_click(*copy);
            JAGE_CHECK(copy->text() == "Copied" && p::clipboard_text(copied) && copied == lines);
        }
#endif
        jage::ui::Element* close = shown(app, "about-close");
        JAGE_CHECK(close != nullptr && close->on_click);
        if (close != nullptr && close->on_click) close->on_click(*close);
        JAGE_CHECK(app.frame(0.016f) && shown(app, "about-copy") == nullptr);
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

JAGE_TEST(start_view, enter_creates_the_chosen_project_without_a_focused_control) {
    const jage::test::TempDir dir("start-keys");
    std::string before, error;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    ed::UserState state;
    state.set_projects_folder(dir.path());
    JAGE_CHECK(state.save(error));
    for (const bool first : {true, false}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        ed::EditorApp app(s, true);
        if (!app.init(error) || !app.frame(0.016f)) { JAGE_CHECK(false); break; }
        auto& doc = *app.main_window().doc;
        const auto press = [&](p::Key key, int times = 1) {
            p::Event event;
            event.type = p::EventType::KeyDown;
            event.key = key;
            for (int i = 0; i < times; ++i) app.handle_event(event);
            JAGE_CHECK(app.frame(0.016f));
        };
        bool opened = false;
        if (!first) {
            auto* open = shown(app, "start-open");
            if (!open) { JAGE_CHECK(false); break; }
            open->on_click = [&](jage::ui::Element&) { opened = true; };
            doc.focus(open);
            press(p::Key::Enter);
            JAGE_CHECK(opened && !s.has_project());
            doc.focus(nullptr);
            const auto selected = [&](std::string_view card) {
                const auto* el = shown(app, card);
                return el && el->has_class("jage-start__card--on");
            };
            press(p::Key::Right);
            JAGE_CHECK(selected("start-template-2d"));
            press(p::Key::Up);
            JAGE_CHECK(selected("start-template-game"));
            press(p::Key::Down, 2);
            JAGE_CHECK(selected("start-template-coop"));
            press(p::Key::Up, 2);
            press(p::Key::Left);
            JAGE_CHECK(selected("start-template-empty"));
        }
        const auto* folder = shown(app, "start-folder");
        if (!folder || folder->text() != dir.path()) { JAGE_CHECK(false); break; }
        const std::string project = p::join(dir.path(), shown(app, "start-name")->text());
        JAGE_CHECK(doc.focused() == nullptr);
        press(first ? p::Key::Enter : p::Key::KpEnter);
        JAGE_CHECK(app.frame(0.016f) && s.has_project() && s.template_id == (first ? "game" : "empty"));
        JAGE_CHECK(p::exists(p::join(project, "project.json")));
        std::string still;
        if (first && p::get_env("JAGE_START_VIEW_STILL", still)) {
            jage::assets::Image img;
            img.width = app.main_window().width;
            img.height = app.main_window().height;
            JAGE_CHECK(app.screenshot(img.pixels, error) && p::write_file(still, jage::assets::encode_png(img)));
        }
        JAGE_CHECK(s.schema_work() == 0 && s.edit_schemas().empty());
        JAGE_CHECK(std::ranges::none_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("unknown component") != std::string::npos; }));
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

JAGE_TEST(project_transition, the_start_view_makes_opens_and_lists_projects_while_none_is_open) {
    const jage::test::TempDir dir("start-view", false);
    const std::string place = p::join(dir.path(), "Meine Spiele \xc3\xbc");
    std::string before, error;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    ed::Session s;
    s.autosave_enabled = false;
    s.persons_run = s.start_view = true;
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.frame(0.016f);
    JAGE_CHECK(started);
    if (!started) return;
    const auto click = [&](std::string_view name) {
        jage::ui::Element* e = shown(app, name);
        JAGE_CHECK(e != nullptr && e->on_click);
        if (e != nullptr && e->on_click) e->on_click(*e);
        JAGE_CHECK(app.frame(0.016f));
    };
    const auto type = [&](std::string_view name, std::string_view text) {
        jage::ui::Element* e = shown(app, name);
        JAGE_CHECK(e != nullptr && e->on_text_changed);
        if (e == nullptr || !e->on_text_changed) return;
        e->set_text(text);
        e->on_text_changed(*e);
    };
    JAGE_CHECK(shown(app, "start") != nullptr && shown(app, "dock-root") == nullptr && shown(app, "start-no-recent") != nullptr);
    JAGE_CHECK(shown(app, "start-name")->text() == "My Game" && !shown(app, "start-folder")->text().empty());
    // a name no folder can have is refused in the view, and nothing is written; any other is the folder and the title, and the code gets its own
    type("start-folder", place);
    type("start-name", "what/if");
    click("start-create");
    JAGE_CHECK(!s.has_project() && shown(app, "start-error") != nullptr && !p::exists(place));
    type("start-name", "2nd Orbit!");
    JAGE_CHECK(shown(app, "start-place")->text() == "Creates " + p::join(place, "2nd Orbit!"));
    click("start-template-empty");
    click("start-create");
    JAGE_CHECK(app.frame(0.016f) && s.has_project() && shown(app, "start") == nullptr && shown(app, "dock-root") != nullptr);
    JAGE_CHECK(p::exists(p::join(place, "2nd Orbit!/project.json")) && s.template_id == "empty");
    const std::string code(s.project()->name());
    JAGE_CHECK(code.find_first_of(" !2") == std::string::npos && j::write(s.project()->settings()).find("\"2nd Orbit!\"") != std::string::npos);
    JAGE_CHECK(s.run("project.close").ok && app.frame(0.016f));
    // the next project is offered beside the first one, and the first one opens from the list
    JAGE_CHECK(shown(app, "start-folder")->text() == place && ed::free_project_name(place, "2nd Orbit!") == "2nd Orbit! 2");
    const ed::CommandResult listed_projects = s.run("project.recent");
    JAGE_CHECK(listed_projects.ok && j::write(listed_projects.value).find("2nd Orbit!") != std::string::npos);
    click("start-recent-0");
    JAGE_CHECK(app.frame(0.016f) && s.has_project() && s.project()->name() == code);
    JAGE_CHECK(s.run("project.close").ok);
    JAGE_CHECK(p::remove_file(p::join(place, "2nd Orbit!/project.json")) && ed::recent_projects(s).empty());
    // a scripted run keeps the empty dock
    s.start_view = false;
    app.rebuild_all();
    JAGE_CHECK(app.frame(0.016f) && shown(app, "start") == nullptr && shown(app, "dock-root") != nullptr);
    // Bug: without a project the Scene view was the error texture's magenta
    std::vector<std::uint8_t> picture;
    std::size_t magenta = 0;
    // without a graphics device there is no picture to look at
    if (app.device()->capabilities().backend != jage::rhi::Backend::Null) JAGE_CHECK(app.screenshot(picture, error) && !picture.empty());
    for (std::size_t i = 0; i + 3 < picture.size(); i += 4) magenta += picture[i] >= 250 && picture[i + 1] <= 5 && picture[i + 2] >= 250;
    JAGE_CHECK(magenta == 0);
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

// Bug: the editor's title and Recent projects showed the code's name, a space at the end was refused in a sentence that did not show it, and the refusal stayed while the name was put right.
JAGE_TEST(project_transition, the_editor_shows_a_new_project_under_the_name_that_was_typed) {
    const jage::test::TempDir dir("start-view-title", false);
    const std::string place = p::join(dir.path(), "Meine Spiele");
    std::string before, error;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        ed::EditorApp app(s, true);
        const bool started = app.init(error) && app.frame(0.016f);
        JAGE_CHECK(started);
        const auto click = [&](std::string_view name) {
            jage::ui::Element* e = shown(app, name);
            JAGE_CHECK(e != nullptr && e->on_click);
            if (e != nullptr && e->on_click) e->on_click(*e);
            JAGE_CHECK(app.frame(0.016f));
        };
        const auto type = [&](std::string_view name, std::string_view text) {
            jage::ui::Element* e = shown(app, name);
            JAGE_CHECK(e != nullptr && e->on_text_changed);
            if (e == nullptr || !e->on_text_changed) return;
            e->set_text(text);
            e->on_text_changed(*e);
        };
        const auto text = [&](std::string_view name) { const jage::ui::Element* e = started ? shown(app, name) : nullptr; return e != nullptr ? std::string(e->text()) : std::string("<none>"); };
        if (started) {
            type("start-folder", place);
            type("start-name", "what/if");
            click("start-create");
            JAGE_CHECK(!s.has_project() && text("start-error") != "<none>");
            type("start-name", "what if");
            JAGE_CHECK(text("start-error") == "<none>" && text("start-name") == "what if");
        }
        for (const auto& [typed, title] : {std::pair<const char*, const char*>{"K\xc3\xa4" "fer", "K\xc3\xa4" "fer"}, {"2D Test", "2D Test"}, {"My Game!", "My Game!"}, {"Pferde & Ponys", "Pferde & Ponys"}, {" Reiten ", "Reiten"}}) {
            if (!started) break;
            type("start-name", typed);
            JAGE_CHECK(text("start-place") == "Creates " + p::join(place, title));
            click("start-template-empty");
            click("start-create");
            JAGE_CHECK(app.frame(0.016f) && s.has_project());
            if (!s.has_project()) { std::printf("    '%s': %s\n", typed, text("start-error").c_str()); break; }
            std::printf("    '%s': %s\n", typed, app.window_title().c_str());
            JAGE_CHECK(p::exists(p::join(place, std::string(title) + "/project.json")) && app.window_title().find(std::string(title) + " - ") != std::string::npos);
            JAGE_CHECK(s.run("project.close").ok && app.frame(0.016f));
            const jage::ui::Element* recent = shown(app, "start-recent-0");
            JAGE_CHECK(recent != nullptr && recent->child_count() > 0 && recent->child(0)->text() == title);
        }
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

// Bug: in a window the made project was not there yet when its title was set, so it kept the code's name for the player to see.
JAGE_TEST(project_transition, a_windows_start_view_gives_the_project_its_title) {
    const jage::test::TempDir dir("start-view-window", false);
    std::string before;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    {
        Windowed w(true);
        if (!w.ok) return;
        for (const auto& [name, text] : {std::pair<const char*, std::string>{"start-folder", dir.path()}, {"start-name", "2nd Orbit!"}}) {
            jage::ui::Element* e = shown(*w.app, name);
            JAGE_CHECK(e != nullptr && e->on_text_changed);
            if (e == nullptr || !e->on_text_changed) return;
            e->set_text(text);
            e->on_text_changed(*e);
        }
        jage::ui::Element* create = shown(*w.app, "start-create");
        JAGE_CHECK(create != nullptr && create->on_click);
        if (create != nullptr && create->on_click) create->on_click(*create);
        JAGE_CHECK(w.until([&] { return w.s.has_project(); }));
        if (!w.s.has_project()) return;
        JAGE_CHECK(j::write(w.s.project()->settings()).find("\"product_name\": \"2nd Orbit!\"") != std::string::npos || j::write(w.s.project()->settings()).find("\"product_name\":\"2nd Orbit!\"") != std::string::npos);
        JAGE_CHECK(text_of(p::join(dir.path(), "2nd Orbit!/project.json")).find("2nd Orbit!") != std::string::npos && w.s.project()->name() != "2nd Orbit!");
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

// Bug: the frame of the click wrote the whole project, so the view stood unchanged for seconds and nobody knew whether the click was taken.
JAGE_TEST(project_transition, create_project_shows_at_once_that_it_works_and_makes_one_project) {
    const jage::test::TempDir dir("start-view-busy", false);
    std::string before;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    const std::string place = p::join(dir.path(), "Meine Spiele");
    {
        Windowed w(true);
        if (!w.ok) return;
        w.s.watch_in_background = true;
        const auto type = [&](std::string_view name, const std::string& text) {
            jage::ui::Element* e = shown(*w.app, name);
            JAGE_CHECK(e != nullptr && e->on_text_changed);
            if (e == nullptr || !e->on_text_changed) return;
            e->set_text(text);
            e->on_text_changed(*e);
        };
        const auto press = [&] {
            jage::ui::Element* create = shown(*w.app, "start-create");
            if (create != nullptr && create->on_click) create->on_click(*create);
            if (jage::ui::Element* name = shown(*w.app, "start-name"); name != nullptr && name->on_confirm) name->on_confirm(*name);
            return create != nullptr;
        };
        const auto rests = [&] {
            const jage::ui::Element* create = shown(*w.app, "start-create");
            return create != nullptr && create->enabled() && create->text() == "Create project";
        };
        const auto error = [&] { const jage::ui::Element* e = shown(*w.app, "start-error"); return e != nullptr ? std::string(e->text()) : std::string(); };
        // a folder below a file: the disk refuses, the view says why and can be used again
        JAGE_CHECK(p::create_directories(dir.path()) && p::write_text(p::join(dir.path(), "a-file"), "x"));
        const std::string closed = p::join(dir.path(), "a-file/in");
        type("start-folder", closed);
        type("start-name", "Orbit");
        JAGE_CHECK(rests() && press() && w.app->frame(0.016f) && !rests());
        JAGE_CHECK(w.until([&] { return rests(); }));
        JAGE_CHECK(!w.s.has_project() && error() == "JAGE cannot write into " + closed + ". Choose another folder.");
        // the command refuses: another program made a file of that name since the click
        JAGE_CHECK(p::create_directories(place));
        type("start-folder", place);
        JAGE_CHECK(press() && w.app->frame(0.016f) && !rests() && error().empty());
        JAGE_CHECK(p::write_text(p::join(place, "Orbit"), "theirs") && w.until([&] { return rests(); }));
        JAGE_CHECK(!w.s.has_project() && !error().empty() && text_of(p::join(place, "Orbit")) == "theirs" && p::remove_file(p::join(place, "Orbit")));
        std::printf("    refused: %s\n", error().c_str());
        // the frame after the click says that it works, and nothing is written in it
        JAGE_CHECK(press() && w.app->frame(0.016f));
        const jage::ui::Element* create = shown(*w.app, "start-create");
        JAGE_CHECK(create != nullptr && !create->enabled() && create->text() == "Creating project...");
        JAGE_CHECK(!w.s.has_project() && w.s.project_opening() == nullptr && !p::exists(p::join(place, "Orbit")));
        // every further click and Enter while it works is dropped
        int clicks = 0;
        std::int64_t longest = 0;
        JAGE_CHECK(w.until([&] {
            const std::int64_t at = p::monotonic_ns();
            if (w.s.project_opening() == nullptr && press()) ++clicks;
            JAGE_CHECK(w.app->frame(0.016f));
            longest = std::max(longest, p::monotonic_ns() - at);
            return w.s.has_project();
        }));
        std::printf("    %d more clicks, the longest frame %.1f ms\n", clicks, static_cast<double>(longest) / 1e6);
        JAGE_CHECK(clicks > 0);
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(place, entries) && entries.size() == 1 && entries.front().name == "Orbit");
        if (!w.s.has_project()) return;
        // the next one is offered beside it
        ed::CommandResult closes = w.s.run("project.close");
        JAGE_CHECK(closes.ok && w.until([&] { return w.answered(closes) && rests(); }));
        JAGE_CHECK(error().empty() && shown(*w.app, "start-name")->text() == "My Game" && shown(*w.app, "start-folder")->text() == place);
    }
    // an editor that ends while the files are written waits for no more than the step they are at, and leaves a whole project or none
    {
        Windowed w(true);
        if (!w.ok) return;
        w.s.watch_in_background = true;
        const std::string late = p::join(place, "Late");
        const ed::CommandResult made = w.s.run("project.new", obj({{"folder", j::Value(late)}}));
        JAGE_CHECK(made.ok && made.later != nullptr && w.s.background_running("project.new") && !w.s.run("project.new", obj({{"folder", j::Value(p::join(place, "Second"))}})).ok);
        w.quit();
        std::printf("    ended: %s\n", p::exists(late) ? "the project stands" : "nothing was left");
        JAGE_CHECK((!p::exists(late) || p::exists(p::join(late, "project.json"))) && !p::exists(p::join(place, "Second")));
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

// project.new with a project open: the frames go on, the answer comes with the new project, and an edit made meanwhile is asked about.
JAGE_TEST(project_transition, a_new_project_is_written_beside_the_open_one) {
    const jage::test::TempDir dir("new-beside", false);
    const std::string first = p::join(dir.path(), "First"), next = p::join(dir.path(), "Next");
    std::string error;
    JAGE_CHECK(ed::new_project(first, "First", "game", error));
    Windowed w;
    if (!w.ok) return;
    w.s.watch_in_background = true;
    ed::CommandResult opens = w.open(first);
    JAGE_CHECK(opens.ok && w.until([&] { return w.answered(opens) && w.s.has_project() && w.s.active() != nullptr; }));
    if (w.s.active() == nullptr) return;
    int asked = 0;
    w.s.ask_unsaved = [&asked](const std::string&) { ++asked; return ed::UnsavedAnswer::Save; };
    ed::CommandResult made = w.s.run("project.new", obj({{"folder", j::Value(next)}}));
    JAGE_CHECK(made.ok && made.later != nullptr && w.s.background_running("project.new") && w.s.project_folder() == p::normalize(first) && asked == 0);
    JAGE_CHECK(w.s.run("entity.create", obj({{"name", j::Value("Meanwhile")}})).ok);
    ed::CommandResult answer = made;
    JAGE_CHECK(w.until([&] { return made.later(w.s, answer); }));
    if (!answer.ok) std::printf("    %s\n", answer.error.c_str());
    JAGE_CHECK(answer.ok && asked == 1 && w.s.has_project() && w.s.project_folder() == p::normalize(next));
    JAGE_CHECK(answer.value.find("project") != nullptr && answer.value.find("project")->as_string() == p::normalize(next) && answer.value.find("name") != nullptr && w.s.template_id == "game");
    jage::scene::Project saved;
    jage::scene::Document scene;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(saved.open(first, error) && saved.load_document("main", scene, issues, error));
    const auto entities = scene.entity_count();
    jage::scene::Project untouched;
    jage::scene::Document whole;
    JAGE_CHECK(untouched.open(next, error) && untouched.load_document("main", whole, issues, error) && entities == whole.entity_count() + 1);
    w.s.ask_unsaved = nullptr;
}

// A template folder has no id in the gallery: nothing of it is remembered for the first open, and the next project takes its own template's.
JAGE_TEST(project_transition, a_project_from_a_template_folder_is_written_beside_the_frames) {
    const jage::test::TempDir dir("new-from-folder", false);
    const std::string source = p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait"), harbour = p::join(dir.path(), "Harbour"), orbit = p::join(dir.path(), "Orbit");
    Windowed w;
    if (!w.ok) return;
    w.s.watch_in_background = true;
    const auto make = [&w](const std::string& folder, const std::string& from) {
        const ed::CommandResult made = w.s.run("project.new", obj({{"folder", j::Value(folder)}, {"template", j::Value(from)}}));
        if (!made.ok) std::printf("    %s\n", made.error.c_str());
        JAGE_CHECK(made.ok && made.later != nullptr && w.s.background_running("project.new") && w.s.created_from.empty() && w.s.project_folder() != p::normalize(folder));
        ed::CommandResult answer = made;
        JAGE_CHECK(w.app->frame(0.016f) && w.until([&] { return w.answered(answer); }));
        if (!answer.ok) std::printf("    %s\n", answer.error.c_str());
        JAGE_CHECK(answer.ok && w.app->frame(0.016f) && w.s.has_project() && w.s.project_folder() == p::normalize(folder) && w.s.active() != nullptr && w.s.created_from.empty());
    };
    make(harbour, source);
    JAGE_CHECK(text_of(p::join(harbour, "assets/ui/home.xml")).find("text=\"Harbour\"") != std::string::npos && !p::exists(p::join(harbour, "template.json")));
    JAGE_CHECK(w.s.template_id.empty() && text_of(w.s.preferences_file()).find("\"template\"") == std::string::npos);
    make(orbit, "game");
    JAGE_CHECK(w.s.template_id == "game" && near(w.s.camera.y, 2.2) && near(w.s.camera.z, 5.0));
}

// Bug: a project.json written while the project opened (git, another program) was taken for the one read before, and the next save undid it.
JAGE_TEST(project_transition, a_project_json_changed_while_the_project_opens_is_not_written_over) {
    const jage::test::TempDir dir("changed-while-opening", false);
    std::string error;
    JAGE_CHECK(ed::new_project(dir.path(), "Orbit", "game", error));
    const std::string file = p::join(dir.path(), "project.json");
    Windowed w;
    if (!w.ok) return;
    JAGE_CHECK(w.open(dir.path()).ok && w.s.project_opening() != nullptr);
    jage::scene::Project pulled;
    JAGE_CHECK(pulled.open(dir.path(), error));
    pulled.settings().set("pulled", j::Value("theirs"));
    JAGE_CHECK(pulled.save(error));
    JAGE_CHECK(w.until([&] { return w.s.has_project(); }));
    if (!w.s.has_project()) return;
    JAGE_CHECK(w.s.project()->settings().find("pulled") != nullptr);
    w.s.project()->settings().set("note", j::Value("mine"));
    const auto saves = [&] {
        const bool taken = w.s.save_project(error);
        (void)w.until([&] { return w.s.project_save_state().empty(); });
        return taken;
    };
    JAGE_CHECK(saves());
    JAGE_CHECK(text_of(file).find("theirs") != std::string::npos && text_of(file).find("mine") != std::string::npos);
    // nor is one changed later, by a command that adds a scene to it
    jage::scene::Project later;
    JAGE_CHECK(later.open(dir.path(), error));
    later.settings().set("later", j::Value("theirs too"));
    JAGE_CHECK(later.save(error));
    JAGE_CHECK(w.s.run("scene.new", obj({{"name", j::Value("level2")}})).ok && w.until([&] { return w.s.project_save_state().empty(); }));
    JAGE_CHECK(text_of(file).find("theirs too") != std::string::npos && text_of(file).find("level2") != std::string::npos);
    // one that does not read is not written over either
    ed::CommandResult closed = w.s.run("project.close");
    JAGE_CHECK(closed.ok && w.until([&] { return w.answered(closed); }));
    JAGE_CHECK(w.open(dir.path()).ok && w.s.project_opening() != nullptr);
    const std::string broken = "{ <<<<<<< theirs";
    JAGE_CHECK(p::write_text(file, broken) && w.until([&] { return w.s.has_project(); }));
    if (!w.s.has_project()) return;
    JAGE_CHECK(!saves() && text_of(file) == broken);
    JAGE_CHECK(!w.s.run("scene.new", obj({{"name", j::Value("level3")}})).ok && text_of(file) == broken);
    JAGE_CHECK(w.s.project()->document("level3") == nullptr && !p::exists(p::join(dir.path(), "scenes/level3")));
}

// A pull while the project is read can bring another engine's update: the frame that takes the project judges the engine once more.
JAGE_TEST(project_transition, a_project_that_names_another_engine_by_the_time_it_is_read_does_not_open) {
    const jage::test::TempDir dir("engine-while-opening", false);
    std::string error;
    JAGE_CHECK(ed::new_project(dir.path(), "Orbit", "game", error));
    const std::string file = p::join(dir.path(), "project.json");
    Windowed w;
    if (!w.ok) return;
    JAGE_CHECK(w.open(dir.path()).ok && w.s.project_opening() != nullptr);
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text_of(file), doc, perr));
    jage::core::set_project_engine(doc, obj({{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(1)}}));
    const std::string theirs = j::write(doc) + "\n";
    JAGE_CHECK(p::write_text(file, theirs));
    JAGE_CHECK(w.until([&] { return w.s.project_opening() == nullptr; }));
    JAGE_CHECK(!w.s.has_project() && text_of(file) == theirs);
}

// Bug: an opening had no end: project.close was refused as "still opening", and a project without an index read and imported every source first.
JAGE_TEST(project_transition, project_close_ends_an_opening_and_the_imports_it_began) {
    const jage::test::TempDir dir("close-an-opening", false);
    JAGE_CHECK(make_slow_project(dir.path()));
    Windowed w;
    if (!w.ok) return;
    JAGE_CHECK(!w.s.run("project.close").ok);  // nothing is open and nothing opens
    const auto closes = [&](const char* when) {
        ed::CommandResult r = w.s.run("project.close");
        if (!r.ok) std::printf("    %s: %s\n", when, r.error.c_str());
        JAGE_CHECK(r.ok && !w.s.has_project() && w.s.project_opening() == nullptr);
        JAGE_CHECK(w.until([&] { return w.answered(r); }) && r.ok);
        const int runs = g_slow_runs, now = g_slow_now;  // the answer comes when nothing of it runs or writes any more
        std::printf("    %s: %d of %d imports ran, %d run still\n", when, runs, kSlowSources, now);
        JAGE_CHECK(now == 0 && runs < kSlowSources / 2);
        return r.ok;
    };
    JAGE_CHECK(w.open(dir.path()).ok && w.s.project_opening() != nullptr);
    if (!closes("at once")) return;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([] { return g_slow_runs > 0; }));
    if (!closes("while it imports")) return;
    w.quit();
    JAGE_CHECK(imports_the_rest(dir.path()));
}

JAGE_TEST(project_transition, quit_waits_for_no_import_that_has_not_begun) {
    const jage::test::TempDir dir("quit-an-opening", false);
    JAGE_CHECK(make_slow_project(dir.path()));
    Windowed w;
    if (!w.ok) return;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([] { return g_slow_runs > 0; }));
    w.quit();
    std::printf("    %d of %d imports ran\n", g_slow_runs.load(), kSlowSources);
    JAGE_CHECK(g_slow_now == 0 && g_slow_runs < kSlowSources / 2);
    JAGE_CHECK(imports_the_rest(dir.path()));
}

// Bug: a client that asked again for the project that opens began the opening anew each time, so it never ended.
JAGE_TEST(project_transition, a_second_open_of_the_folder_that_opens_goes_on_with_it) {
    const jage::test::TempDir dir("open-twice", false);
    std::string error;
    JAGE_CHECK(ed::new_project(dir.path(), "Orbit", "game", error));
    Windowed w;
    if (!w.ok) return;
    ed::CommandResult first = w.open(dir.path());
    const jage::scene::Project* coming = w.s.project_opening();
    ed::CommandResult second = w.open(dir.path());
    JAGE_CHECK(first.ok && second.ok && coming != nullptr && w.s.project_opening() == coming);
    JAGE_CHECK(w.until([&] { return w.answered(first); }) && first.ok && w.answered(second) && second.ok);
    JAGE_CHECK(w.s.has_project() && w.s.project() == coming && w.s.active() != nullptr);
}

// Bug: scene.open, prefab.open and play.scene read a closed scene's files on the window's thread.
JAGE_TEST(project_transition, a_window_reads_a_scene_beside_its_frames_and_what_waits_for_it_keeps_its_order) {
    const jage::test::TempDir dir("transition-scenes");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "Scenes", error));
    {
        ed::Session made;
        made.autosave_enabled = false;
        JAGE_CHECK(made.open_project(dir.path(), error) && made.open_scene("main", error) != nullptr);
        for (const char* name : {"attic", "cellar"}) JAGE_CHECK(made.run("scene.new", obj({{"name", j::Value(name)}})).ok);
        JAGE_CHECK(made.run("prefab.new", obj({{"name", j::Value("Lamp")}})).ok && made.save_all(error));
        for (const char* name : {"attic", "cellar", "Lamp"}) made.close_scene(name);
        made.set_active("main");
        made.shutdown();
    }
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    std::size_t documents = 0;  // read on this thread
    const auto ask = [&](const char* command, const char* name, const char* param = "name") {
        ed::CommandResult r;
        documents += ed::test::thread_reads([&] { r = s.run(command, obj({{param, j::Value(name)}})); }).documents;
        JAGE_CHECK(r.ok && r.value.find("opening") != nullptr && s.commands_wait());
        return r;
    };
    const auto settled = [&] {
        const jage::test::HangDeadline deadline(60);
        while (s.commands_wait() && deadline.open()) {
            documents += ed::test::thread_reads([&] { JAGE_CHECK(w.app->frame(0.016f)); }).documents;
            p::sleep_ns(1'000'000);
        }
        std::printf("    %s is active, %zu scenes read on the window's thread\n", s.active()->name.c_str(), documents);
        return !s.commands_wait() && documents == 0;
    };
    const auto active = [&](std::string_view name) { return s.active() != nullptr && s.active()->name == name; };
    ed::CommandResult attic = ask("scene.open", "attic"), cellar = ask("scene.open", "cellar");
    JAGE_CHECK(active("main") && s.document("attic") == nullptr);
    JAGE_CHECK(settled() && active("cellar") && s.document("attic") != nullptr);
    JAGE_CHECK(w.answered(attic) && attic.ok && attic.value.find("entities") != nullptr && w.answered(cellar) && cellar.ok);
    (void)ask("prefab.open", "prefabs/Lamp", "path");
    JAGE_CHECK(active("cellar") && settled() && active("Lamp"));
    JAGE_CHECK(s.run("prefab.back").ok && active("cellar"));
    // Play goes on with the scene once it is there, and play.stop before that starts none
    s.close_scene("attic");
    (void)ask("play.scene", "attic");
    JAGE_CHECK(s.play_waits() && !s.run("play.scene", obj({{"name", j::Value("main")}})).ok && active("cellar"));
    JAGE_CHECK(s.run("play.stop").ok && !s.commands_wait() && active("cellar") && !s.playing());
    // the read the first one asked for may have ended: this one opens the scene at once then, or waits as the first did
    documents += ed::test::thread_reads([&] { JAGE_CHECK(s.run("play.scene", obj({{"name", j::Value("attic")}})).ok); }).documents;
    JAGE_CHECK(settled() && active("attic") && (s.play_ready() || s.play_starting() || s.playing()));
    JAGE_CHECK(s.run("play.stop").ok && w.until([&] { return !s.playing() && !s.play_ready() && !s.play_starting(); }));
    // a Play pressed for a scene that does not open does not start in another one
    std::string at;
    s.close_scene("cellar");
    JAGE_CHECK(s.project()->scene_path("cellar", "scene.json", at, error) && p::write_text(at, "{"));
    ed::CommandResult broken = ask("scene.open", "cellar"), play = s.run("play.start");
    JAGE_CHECK(play.ok && s.play_waits() && settled() && active("attic") && !s.play_ready() && !s.play_starting() && !s.playing());
    JAGE_CHECK(w.answered(broken) && !broken.ok && w.answered(play) && !play.ok && play.error.find("cellar is not open") != std::string::npos);
    // a close answers what still waits
    ed::CommandResult late = ask("scene.open", "cellar");
    JAGE_CHECK(s.run("project.close").ok && !s.commands_wait() && w.answered(late) && !late.ok && late.error.find("closed") != std::string::npos);
}

namespace {
// main, and attic, cellar and the prefab Lamp, closed; each scene holds two entities named after it
bool make_scenes(const std::string& dir) {
    std::string error;
    ed::Session made;
    made.autosave_enabled = false;
    bool ok = jage::scene::Project::create(dir, "Scenes", error) && made.open_project(dir, error) && made.open_scene("main", error) != nullptr;
    for (const char* name : {"attic", "cellar"}) ok = ok && made.run("scene.new", obj({{"name", j::Value(name)}})).ok && made.run("entity.create", obj({{"name", j::Value(std::string("In-") + name)}})).ok && made.run("entity.create", obj({{"name", j::Value(std::string("Under-") + name)}})).ok;
    ok = ok && made.run("prefab.new", obj({{"name", j::Value("Lamp")}})).ok && made.save_all(error);
    for (const char* name : {"attic", "cellar", "Lamp"}) made.close_scene(name);
    made.set_active("main");
    made.shutdown();
    JAGE_CHECK(ok);
    return ok;
}
// An attached client with a seat of its own: its calls, and the answers that came so far.
struct SeatedClient {
    Windowed& w;
    ed::McpServer mcp;
    std::int64_t id = 0;
    std::vector<std::string> answers;
    explicit SeatedClient(Windowed& window) : w(window), mcp(window.s) { mcp.take_seat(1); }
    void call(const char* tool, j::Value arguments) {
        std::string line = mcp.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(++id)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(arguments)}})}})));
        if (!line.empty()) answers.push_back(std::move(line));
    }
    bool answered(std::size_t count) {
        return w.until([&] { for (std::string& line : mcp.poll()) answers.push_back(std::move(line)); return answers.size() >= count; });
    }
    [[nodiscard]] bool failed(std::size_t at) const {
        j::Value v;
        j::ParseError e;
        const j::Value* result = at < answers.size() && j::parse(answers[at], v, e) ? v.find("result") : nullptr;
        const j::Value* is_error = result != nullptr ? result->find("isError") : nullptr;
        return is_error == nullptr || is_error->as_bool();
    }
    [[nodiscard]] bool says(std::size_t at, std::string_view text) const { return at < answers.size() && answers[at].find(text) != std::string::npos; }
};
}  // namespace

// Bug: a scene that a client at a seat of its own opened in a window opened for the person, and the client's next edit landed in the person's scene.
JAGE_TEST(project_transition, a_client_at_a_seat_opens_a_scene_for_itself_and_the_window_keeps_its_own) {
    const jage::test::TempDir dir("transition-seat");
    if (!make_scenes(dir.path())) return;
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    const auto active = [&](std::string_view name) { return s.active() != nullptr && s.active()->name == name; };
    const auto tree = [&] { return j::write(s.run("scene.tree").value); };
    SeatedClient client(w);
    client.call("scene.open", obj({{"name", j::Value("attic")}}));
    client.call("entity.create", obj({{"name", j::Value("Made")}}));
    JAGE_CHECK(client.answers.empty() && !s.commands_wait() && active("main") && s.document("attic") == nullptr);
    client.call("scene.tree", obj({}));
    JAGE_CHECK(client.answered(3) && !client.failed(0) && client.says(0, "entities") && !client.failed(1));
    for (const std::string& line : client.answers) std::printf("    %.200s\n", line.c_str());
    JAGE_CHECK(client.says(2, "Made") && client.says(2, "In-attic") && active("main") && s.document("attic") != nullptr && tree().find("Made") == std::string::npos);
    // the window's own order does not hold the client's scene, and the client's does not stand in it
    s.set_pointer_drag_active(true);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("cellar")}})).ok && s.commands_wait());
    client.call("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}}));
    JAGE_CHECK(client.answered(4) && !client.failed(3) && s.commands_wait() && active("main") && s.document("Lamp") != nullptr && s.document("cellar") == nullptr);
    s.set_pointer_drag_active(false);
    JAGE_CHECK(w.until([&] { return !s.commands_wait(); }) && active("cellar"));
    // a close answers a client that waits
    s.close_scene("attic");
    client.call("scene.open", obj({{"name", j::Value("attic")}}));
    JAGE_CHECK(client.answers.size() == 4 && s.run("project.close", obj({{"discard", j::Value(true)}})).ok && client.answered(5) && client.failed(4) && client.says(4, "the project was closed"));
}

// Bug: an undo from a seated client that waited for a file step ran in tick without its seat and took the window's last step.
JAGE_TEST(project_transition, a_seated_clients_undo_that_waited_for_a_file_step_keeps_its_seat) {
    const jage::test::TempDir dir("transition-seated-undo");
    if (!make_scenes(dir.path())) return;
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    const auto has_entity = [&](std::string_view name) { return j::write(s.run("scene.tree").value).find(name) != std::string::npos; };
    const std::string mat = p::join(dir.path(), "assets/materials/seated.material.json");
    SeatedClient client(w);
    // create the client's file step synchronously so it already stands on the stack under the client's seat
    client.call("material.new", obj({{"name", j::Value("seated")}}));
    JAGE_CHECK(client.answered(1) && !client.failed(0) && w.until([&] { return s.files_running().empty(); }) && p::exists(mat));
    s.watch_in_background = true;
    JAGE_CHECK(s.saves_beside() && s.beside_frame());
    if (!s.saves_beside() || !s.beside_frame()) return;
    std::atomic<bool> go{false};
    std::string error;
    const auto hold = [&go](jage::core::Work&) {
        const jage::test::HangDeadline guard(30);
        while (!go.load() && guard.open()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    JAGE_CHECK(s.look_beside_frame("Held", hold, [](ed::Session&, bool) {}, error));
    JAGE_CHECK(!s.files_running().empty());
    client.call("edit.undo", obj({}));
    JAGE_CHECK(client.answers.size() == 1);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("WindowMade")}})).ok && has_entity("WindowMade"));
    go = true;
    JAGE_CHECK(client.answered(2) && !client.failed(1) && w.until([&] { return s.files_running().empty(); }));
    std::printf("    answer=%.200s window_kept=%d mat_exists=%d\n", client.answers[1].c_str(), has_entity("WindowMade"), p::exists(mat));
    JAGE_CHECK(has_entity("WindowMade") && !p::exists(mat));
    // closing the project while a seated client's undo waits answers with the close error
    client.call("material.new", obj({{"name", j::Value("later")}}));
    JAGE_CHECK(client.answered(3) && !client.failed(2) && w.until([&] { return s.files_running().empty(); }));
    go = false;
    JAGE_CHECK(s.look_beside_frame("Held2", hold, [](ed::Session&, bool) {}, error));
    client.call("edit.undo", obj({}));
    JAGE_CHECK(client.answers.size() == 3);
    go = true;
    JAGE_CHECK(s.run("project.close", obj({{"discard", j::Value(true)}})).ok);
    JAGE_CHECK(client.answered(4) && client.failed(3) && client.says(3, "the project was closed"));
}

// Bug: a client's replay in a window held a scene's opening back and made the steps after it in the scene before.
JAGE_TEST(project_transition, a_replay_a_client_asks_for_in_a_window_opens_a_scene_before_its_next_step) {
    const jage::test::TempDir dir("transition-replay"), logs("transition-replay-log");
    if (!make_scenes(dir.path())) return;
    const std::string log = p::join(logs.path(), "steps.log");
    JAGE_CHECK(p::write_text(log, "{\"command\":\"scene.open\",\"params\":{\"name\":\"attic\"}}\n{\"command\":\"entity.create\",\"params\":{\"name\":\"Made\"}}\n"));
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    const std::size_t before = s.active()->doc->entity_count();
    ed::CommandResult r;
    {
        const ed::Session::Unattended nobody(s);
        JAGE_CHECK(s.client_beside());
        r = s.run("session.replay", obj({{"log", j::Value(log)}}));
    }
    std::printf("    %s %s\n", j::write(r.value).c_str(), r.error.c_str());
    JAGE_CHECK(r.ok && !s.commands_wait() && s.active() != nullptr && s.active()->name == "attic" && j::write(s.run("scene.tree").value).find("Made") != std::string::npos);
    JAGE_CHECK(s.document("main") != nullptr && s.document("main")->doc->entity_count() == before);
}

// Bugs: a scene's switch, a new scene and a second Play asked while a scene opened ran before it; the toolbar pressed Play again for one
// that waited; the failure of one scene ended the Play of the scene asked after it; an opening switched the scene under a drag.
JAGE_TEST(project_transition, what_is_asked_while_a_scene_opens_runs_after_it_and_the_shell_knows_a_play_that_waits) {
    const jage::test::TempDir dir("transition-order");
    if (!make_scenes(dir.path())) return;
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    const auto active = [&](std::string_view name) { return s.active() != nullptr && s.active()->name == name; };
    const auto named = [](const char* name) { return obj({{"name", j::Value(name)}}); };
    const auto waits = [&](const char* command, j::Value params) { ed::CommandResult r = s.run(command, params); JAGE_CHECK(r.ok && r.value.find("opening") != nullptr); return r; };
    const auto settled = [&] { return w.until([&] { return !s.commands_wait(); }); };
    // a drag keeps the scene it works in until the pointer is released
    s.set_pointer_drag_active(true);
    (void)waits("scene.open", named("attic"));
    for (int i = 0; i < 40; ++i) { JAGE_CHECK(w.app->frame(0.016f)); p::sleep_ns(2'000'000); }
    JAGE_CHECK(s.commands_wait() && active("main") && s.document("attic") == nullptr);
    // the switch and the new scene asked meanwhile come after the opening
    ed::CommandResult back = waits("scene.activate", named("main")), loft = waits("scene.new", named("loft"));
    JAGE_CHECK(s.document("loft") == nullptr);
    s.set_pointer_drag_active(false);
    JAGE_CHECK(settled() && active("loft") && s.document("attic") != nullptr && w.answered(back) && back.ok && w.answered(loft) && loft.ok);
    // a Play that waits: Stop is what the toolbar and the menu offer, and no second Play starts beside it
    s.set_pointer_drag_active(true);
    (void)waits("scene.open", named("cellar"));
    ed::CommandResult play = waits("play.start", obj({}));
    JAGE_CHECK(s.play_waits() && w.app->frame(0.016f) && s.play_waits());
    const ed::CommandResult status = s.run("play.status");
    const ed::EditorCommand* const start = ed::find_editor_command("play.start"), *const stop = ed::find_editor_command("play.stop");
    JAGE_CHECK(status.value.find("starting") != nullptr && !ed::command_refusal(s, *start).empty() && ed::command_refusal(s, *stop).empty());
    const ed::CommandResult second = s.run("net.play");
    JAGE_CHECK(!second.ok && !second.later && s.net_play() == nullptr);
    jage::ui::Element* const toggle = w.app->main_window().doc->root().find("play-toggle");
    JAGE_CHECK(toggle != nullptr && toggle->on_click);
    if (toggle != nullptr && toggle->on_click) toggle->on_click(*toggle);
    JAGE_CHECK(!s.play_waits() && s.commands_wait() && w.answered(play) && !play.ok);
    // multiplayer Play waits for the scene as a pressed Play does
    ed::CommandResult many = waits("net.play", obj({}));
    JAGE_CHECK(s.play_waits() && s.net_play() == nullptr && s.run("play.stop").ok && !s.play_waits() && w.answered(many) && !many.ok);
    s.set_pointer_drag_active(false);
    JAGE_CHECK(settled() && active("cellar"));
    // the scene that does not open ends no Play of the scene asked after it
    std::string at, error;
    s.close_scene("attic");
    s.close_scene("loft");
    JAGE_CHECK(s.run("scene.activate", named("main")).ok && active("main"));
    s.close_scene("cellar");
    JAGE_CHECK(s.project()->scene_path("attic", "scene.json", at, error) && p::write_text(at, "{"));
    s.set_pointer_drag_active(true);
    ed::CommandResult broken = waits("scene.open", named("attic"));
    (void)waits("scene.open", named("cellar"));
    play = waits("play.start", obj({}));
    s.set_pointer_drag_active(false);
    JAGE_CHECK(settled() && w.answered(broken) && !broken.ok && active("cellar") && (s.play_ready() || s.play_starting() || s.playing()));
    JAGE_CHECK(s.run("play.stop").ok && w.until([&] { return !s.playing() && !s.play_ready() && !s.play_starting(); }));
}

// Bug: with a scene opening, a drop or a right click on a row of another open scene worked in the scene before: its switch waited in the order.
JAGE_TEST(project_transition, a_row_of_another_scene_switches_to_it_at_once_while_a_scene_opens) {
    const jage::test::TempDir dir("transition-rows");
    if (!make_scenes(dir.path())) return;
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    const auto active = [&](std::string_view name) { return s.active() != nullptr && s.active()->name == name; };
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("attic")}})).ok && w.until([&] { return !s.commands_wait() && active("attic"); }));
    if (!active("attic")) return;
    std::string in, under;
    const jage::scene::Document& attic = *s.active()->doc;
    for (const jage::scene::LocalId id : attic.all()) {
        if (attic.find(id)->name == "In-attic") in = id.str();
        if (attic.find(id)->name == "Under-attic") under = id.str();
    }
    s.set_active("main");
    const std::size_t before = s.active()->doc->entity_count();
    JAGE_CHECK(!in.empty() && !under.empty() && s.active()->doc->find(jage::scene::LocalId::parse(in)) == nullptr);
    s.set_pointer_drag_active(true);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("cellar")}})).ok && s.commands_wait());
    // a row of attic while main is the active scene: attic's head is unfolded first
    const auto row = [&](const std::string& id) {
        jage::ui::Element& root = w.app->main_window().doc->root();
        for (int i = 0; i < 4; ++i) JAGE_CHECK(w.app->frame(0.016f));
        if (root.find("row-attic:" + id) == nullptr) {
            jage::ui::Element* const head = root.find("scene-attic");
            jage::ui::Element* const arrow = head != nullptr && head->child_count() > 0 ? head->child(0) : nullptr;
            if (arrow != nullptr && arrow->on_click) arrow->on_click(*arrow);
            for (int i = 0; i < 4; ++i) JAGE_CHECK(w.app->frame(0.016f));
        }
        return root.find("row-attic:" + id);
    };
    // the drop of one of attic's rows onto another stays in attic
    jage::ui::DragData dragged;
    dragged.type = "entities";
    dragged.origin = "attic";
    dragged.items = {in};
    jage::ui::DragEvent drop{dragged, 0, 0, false, false, false, 0, false, jage::ui::DropPlace::Into, 0, {}, false};
    if (jage::ui::Element* on = row(under); on != nullptr && on->on_drop) on->on_drop(*on, drop); else JAGE_CHECK(false);
    JAGE_CHECK(active("attic") && s.commands_wait() && attic.find(jage::scene::LocalId::parse(in)) != nullptr && attic.find(jage::scene::LocalId::parse(in))->parent.str() == under);
    JAGE_CHECK(s.document("main")->doc->entity_count() == before);
    // a right click on a row of attic selects that row's entity
    s.set_active("main");
    if (jage::ui::Element* on = row(under); on != nullptr && on->on_context_menu) on->on_context_menu(*on, jage::ui::PointerEvent{}); else JAGE_CHECK(false);
    JAGE_CHECK(active("attic") && s.selection().size() == 1 && s.primary().str() == under && s.document("main")->doc->entity_count() == before);
    s.set_pointer_drag_active(false);
    JAGE_CHECK(w.until([&] { return !s.commands_wait(); }) && active("cellar"));
}

// Bug: a client's Play Scene that waited for the scene left the client's seat at the scene before, where it went on after Stop.
JAGE_TEST(project_transition, a_client_whose_play_scene_waited_goes_on_in_that_scene_after_stop) {
    const jage::test::TempDir dir("transition-seat-play");
    if (!make_scenes(dir.path())) return;
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    SeatedClient client(w);
    client.call("scene.tree", obj({}));
    JAGE_CHECK(client.answered(1) && !client.says(0, "In-cellar"));
    client.call("play.scene", obj({{"name", j::Value("cellar")}}));
    JAGE_CHECK(client.answers.size() == 1 && s.play_waits() && client.answered(2) && !client.failed(1));
    JAGE_CHECK(s.active() != nullptr && s.active()->name == "cellar" && (s.play_ready() || s.play_starting() || s.playing()));
    // the person stops it
    JAGE_CHECK(s.run("play.stop").ok && w.until([&] { return !s.playing() && !s.play_ready() && !s.play_starting(); }));
    client.call("scene.tree", obj({}));
    JAGE_CHECK(client.answered(3) && client.says(2, "In-cellar"));
}

// A playback asked for while a scene opens plays the scene that comes, as a pressed Play does.
JAGE_TEST(project_transition, a_playback_asked_for_while_a_scene_opens_waits_for_it_and_plays_that_scene) {
    const jage::test::TempDir dir("transition-playback"), runs("transition-playback-run");
    if (!make_scenes(dir.path())) return;
    const std::string recording = p::join(runs.path(), "run");
    {
        ed::Session recorded;
        recorded.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(recorded.open_project(dir.path(), error) && recorded.open_scene("cellar", error) != nullptr);
        JAGE_CHECK(recorded.run("play.start").ok && recorded.run("run.record").ok && recorded.run("run.finish", obj({{"out", j::Value(recording)}})).ok && recorded.run("play.stop").ok);
        recorded.close_scene("cellar");
        recorded.shutdown();
    }
    Windowed w;
    if (!w.ok) return;
    ed::Session& s = w.s;
    JAGE_CHECK(w.open(dir.path()).ok && w.until([&] { return s.active() != nullptr; }));
    if (s.active() == nullptr) return;
    JAGE_CHECK(s.active()->name == "main" && s.document("cellar") == nullptr);
    s.set_pointer_drag_active(true);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("cellar")}})).ok && s.commands_wait() && !s.play_waits());
    ed::CommandResult playback = s.run("run.replay", obj({{"dir", j::Value(recording)}, {"play", j::Value(true)}}));
    JAGE_CHECK(playback.ok && playback.value.find("opening") != nullptr && s.play_waits() && !s.replay_waits() && s.replay() == nullptr && !s.play_starting());
    JAGE_CHECK(!s.run("play.start").ok && s.active()->name == "main");
    s.set_pointer_drag_active(false);
    JAGE_CHECK(w.until([&] { return !s.commands_wait(); }) && s.active() != nullptr && s.active()->name == "cellar");
    const bool began = s.replay_waits() || s.replay() != nullptr;
    if (!began) std::printf("    %s\n", s.play_refusal().c_str());
    JAGE_CHECK(began);
    JAGE_CHECK(s.run("play.stop").ok && w.until([&] { return !s.playing() && !s.play_ready() && !s.play_starting(); }) && s.active()->name == "cellar");
}

// Bug: closing a project waited on the window's thread until its cache was cleared.
JAGE_TEST(project_transition, a_close_does_not_wait_for_the_cache_that_is_cleared_and_an_opening_of_its_folder_does) {
    const jage::test::TempDir one("transition-clear"), two("transition-clear-other");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(one.path(), "One", error) && jage::scene::Project::create(two.path(), "Two", error));
    Windowed w;
    if (!w.ok) return;
    const auto opened = [&](const jage::test::TempDir& dir) { return w.open(dir.path()).ok && w.until([&] { return w.s.has_project(); }); };
    JAGE_CHECK(opened(one));
    const auto held = std::make_shared<std::atomic<bool>>(true), over = std::make_shared<std::atomic<bool>>(false);
    const auto clear = [held, over] {
        const jage::test::HangDeadline deadline(20);  // without the cure the close waits for this
        while (held->load() && deadline.open()) p::sleep_ns(1'000'000);
        over->store(true);
    };
    JAGE_CHECK(w.s.start_cache_clear(clear, {}, error) && w.s.clearing_cache());
    w.s.close_project();
    JAGE_CHECK(!w.s.has_project() && !over->load());
    JAGE_CHECK(opened(two) && !w.s.clearing_cache() && !over->load());
    w.s.close_project();
    JAGE_CHECK(w.open(one.path()).ok);
    for (int i = 0; i < 60; ++i) { JAGE_CHECK(w.app->frame(0.016f)); p::sleep_ns(5'000'000); }
    JAGE_CHECK(!w.s.has_project() && w.s.project_opening() != nullptr && !over->load());
    held->store(false);
    JAGE_CHECK(w.until([&] { return w.s.has_project(); }) && over->load());
}

namespace {
struct GrantProbeRow { float value = 0; };
std::string g_grant_file;
std::atomic<int> g_grant_asked{0}, g_grant_open{0};
// Runs where a scene is read: whether that thread reaches the folder of the preferences.
void ask_for_grant(j::Value&) {
    if (g_grant_file.empty()) return;
    std::string text;
    ++g_grant_asked;
    if (p::read_text(g_grant_file, text)) ++g_grant_open;
}
}  // namespace

// Bug: the job of an opening kept the preferences' folder open to its thread while it read the project's scenes.
JAGE_TEST(project_transition, an_opening_reads_the_scenes_with_the_preferences_folder_closed_again) {
    const jage::test::TempDir user("transition-grant-user"), dir("transition-grant");
    std::string prior, error, at, text;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", prior);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", user.path()));
    if (jage::schema::find_type("GrantProbe") == nullptr) {
        jage::schema::register_declared<GrantProbeRow>("GrantProbe", 2, true, [](jage::schema::Builder<GrantProbeRow>& b) { b.field("value", &GrantProbeRow::value); });
        jage::schema::register_migration("GrantProbe", 1, &ask_for_grant);
    }
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "Grant", error));
    {
        ed::Session made;
        made.autosave_enabled = false;
        JAGE_CHECK(made.open_project(dir.path(), error) && made.open_scene("main", error) != nullptr);
        const ed::CommandResult e = made.run("entity.create", obj({{"name", j::Value("Probe")}}));
        JAGE_CHECK(e.ok && made.run("component.add", obj({{"id", j::Value(made.primary().str())}, {"type", j::Value("GrantProbe")}})).ok && made.save_all(error));
        g_grant_file = p::join(std::string(p::parent_path(made.preferences_file())), "other.json");
        made.shutdown();
    }
    JAGE_CHECK(g_grant_file.starts_with(p::normalize(user.path())) && p::create_directories(std::string(p::parent_path(g_grant_file))) && p::write_text(g_grant_file, "{}"));
    // the probe's component as an older version wrote it
    std::vector<p::FileInfo> files;
    bool older = false;
    {
        jage::scene::Project project;
        JAGE_CHECK(project.open(dir.path(), error) && project.scene_path("main", "objects", at, error) && p::list_directory(at, files));
    }
    for (const p::FileInfo& f : files) {
        const std::string file = p::join(at, f.name);
        if (!p::read_text(file, text) || text.find("GrantProbe") == std::string::npos) continue;
        const std::size_t v = text.find("\"$v\"", text.find("GrantProbe")), two = v == std::string::npos ? v : text.find('2', v);
        JAGE_CHECK(two != std::string::npos);
        if (two == std::string::npos) break;
        text[two] = '1';
        older = p::write_text(file, text);
    }
    JAGE_CHECK(older);
    g_grant_asked = g_grant_open = 0;
    {
        Windowed w;
        if (w.ok) {
            const p::ConfinementScope held({{p::resolved_path(dir.path())}, {}});
            JAGE_CHECK(w.s.open_project_beside(dir.path(), error));
            const jage::test::HangDeadline deadline(60);
            while (!w.s.has_project() && deadline.open()) { w.s.tick(0); p::sleep_ns(1'000'000); }
            std::printf("    %d of %d reads of the scene's thread reached the preferences' folder\n", g_grant_open.load(), g_grant_asked.load());
            JAGE_CHECK(w.s.has_project() && g_grant_asked > 0 && g_grant_open == 0);
        }
    }
    g_grant_file.clear();
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", prior) : p::unset_env("JAGE_USER_DATA_DIR"));
}

JAGE_TEST(project_transition, the_start_view_makes_every_template_and_says_why_it_cannot) {
    const jage::test::TempDir dir("start-view-each", false);
    const std::string place = p::join(dir.path(), "Meine Spiele"), other = p::join(dir.path(), "Woanders/Alt"), shut = p::join(dir.path(), "Zu");
    std::string before, error;
    const bool had = p::get_env("JAGE_EDITOR_STATE", before);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", p::join(dir.path(), "editor-state.json")));
    JAGE_CHECK(ed::new_project(other, "Alt", "empty", error));
    std::vector<std::string> made;
    // two starts of the editor: the second finds what the first one opened
    for (const bool again : {false, true}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = s.start_view = true;
        ed::EditorApp app(s, true);
        const bool started = app.init(error) && app.frame(0.016f);
        JAGE_CHECK(started);
        if (!started) return;
        const auto click = [&](std::string_view name) {
            jage::ui::Element* e = shown(app, name);
            JAGE_CHECK(e != nullptr && e->on_click);
            if (e != nullptr && e->on_click) e->on_click(*e);
            JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
        };
        const auto type = [&](std::string_view name, std::string_view text) {
            jage::ui::Element* e = shown(app, name);
            JAGE_CHECK(e != nullptr && e->on_text_changed);
            if (e == nullptr || !e->on_text_changed) return;
            e->set_text(text);
            e->on_text_changed(*e);
        };
        const auto said = [&] { const jage::ui::Element* e = shown(app, "start-error"); return e != nullptr ? std::string(e->text()) : std::string(); };
        if (again) {
            // the newest first, and the one opened by hand among them
            for (std::size_t i = 0; i <= made.size(); ++i) JAGE_CHECK(shown(app, "start-recent-" + std::to_string(i)) != nullptr);
            JAGE_CHECK(shown(app, "start-recent-" + std::to_string(made.size() + 1)) == nullptr && shown(app, "start-folder")->text() == place);
            click("start-recent-0");
            JAGE_CHECK(s.has_project() && s.project()->name() == "Alt" && s.run("project.close").ok);
            continue;
        }
        for (const ed::ProjectTemplate& t : ed::project_templates()) {
            const std::string name = "Mein " + t.id;
            type("start-folder", place);
            type("start-name", name);
            click("start-template-" + t.id);
            click("start-create");
            JAGE_CHECK(said().empty() && s.has_project() && s.template_id == t.id && p::exists(p::join(place, name + "/project.json")));
            made.push_back(name);
            JAGE_CHECK(s.run("project.close").ok && app.frame(0.016f) && app.frame(0.016f));
        }
        JAGE_CHECK(made.size() >= 4);
        // a name that is there already, a folder nobody can write into
        type("start-name", made.front());
        click("start-create");
        JAGE_CHECK(!s.has_project() && said() == made.front() + " already exists in " + place + ". Choose another name.");
        // Bug: Windows makes no folder of these names, or one of another name
        for (const std::string_view name : {"CON", "com1.game", "Mein Spiel.", ".."}) {
            type("start-name", name);
            click("start-create");
            JAGE_CHECK(!s.has_project() && said() == "No folder can be called " + std::string(name) + " on every system. Choose another name.");
        }
#ifndef _WIN32
        // root writes into every folder
        if (::geteuid() != 0) {
            JAGE_CHECK(p::create_directories(shut) && ::chmod(shut.c_str(), 0555) == 0);
            type("start-folder", shut);
            type("start-name", "Neu");
            click("start-create");
            JAGE_CHECK(!s.has_project() && said() == "JAGE cannot write into " + shut + ". Choose another folder." && !p::exists(p::join(shut, "Neu")));
            JAGE_CHECK(::chmod(shut.c_str(), 0755) == 0);
            type("start-folder", place);
        }
#endif
        // the folder dialog answers: a folder without a project stays in the view with its reason, one with a project opens
        p::queue_dialog_answer({true, {dir.path()}});
        click("start-open");
        JAGE_CHECK(!s.has_project() && !said().empty());
        p::queue_dialog_answer({true, {other}});
        click("start-open");
        JAGE_CHECK(s.has_project() && s.project()->name() == "Alt" && s.run("project.close").ok);
    }
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE"));
}

// Bug: projects opened as "." shared one preferences file, camera and layout of one in the other.
JAGE_TEST(project_transition, a_project_opened_as_a_dot_keeps_the_preferences_of_its_folder) {
    const jage::test::TempDir dir("transition-dot", false);
    std::string error;
    JAGE_CHECK(ed::new_project(dir.path(), "Dot", "game", error));
    const std::string before = p::current_directory();
    JAGE_CHECK(p::set_current_directory(dir.path()));
    const std::string folder = p::current_directory();  // without the links of the temporary folder's path
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(".", error));
    const std::string as_dot = s.preferences_file();
    JAGE_CHECK(s.open_project(folder, error) && s.preferences_file() == as_dot);
    s.close_project();
    JAGE_CHECK(p::set_current_directory(before));
}

// Bug: a renamed or moved project lost its editor preferences; then a new project of a deleted one's name took over the deleted one's.
JAGE_TEST(project_transition, a_renamed_and_moved_project_keeps_its_preferences_and_another_project_of_its_name_gets_its_own) {
    const jage::test::TempDir dir("transition-moved", false);
    std::string error;
    const std::string name = "Moved" + std::to_string(p::current_process_id());
    // a project of the same name made and deleted before, as a test's temporary one: its preferences are not the next one's
    const std::string gone = p::join(dir.path(), "gone");
    JAGE_CHECK(p::create_directories(gone) && ed::new_project(gone, name, "game", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(gone, error));
    const std::string gone_prefs = s.preferences_file();
    s.close_project();
    JAGE_CHECK(p::exists(gone_prefs) && p::remove_directory(gone));
    const std::string first = p::join(dir.path(), "first");
    JAGE_CHECK(p::create_directories(first) && ed::new_project(first, name, "game", error));
    JAGE_CHECK(s.open_project(first, error));
    JAGE_CHECK(s.first_open() && p::exists(gone_prefs));
    s.camera.y = 7.5f;
    const std::string old_prefs = s.preferences_file();
    s.close_project();
    JAGE_CHECK(p::exists(old_prefs));
    const std::string parent = p::join(dir.path(), "Other Parent \xC3\xA4");
    const std::string moved = p::join(parent, "Moved G\xC3\xA4m\xC3\xA9");
    JAGE_CHECK(p::create_directories(parent) && p::rename(first, moved));
    JAGE_CHECK(s.open_project(moved, error));
    JAGE_CHECK(!s.first_open() && near(s.camera.y, 7.5) && s.preferences_file() != old_prefs && p::exists(s.preferences_file()) && !p::exists(old_prefs));
    const std::string moved_prefs = s.preferences_file();
    s.close_project();
    // a second project of the same name in another folder: the living one's preferences stay where they are
    const std::string beside = p::join(dir.path(), "beside");
    JAGE_CHECK(p::create_directories(beside) && ed::new_project(beside, name, "game", error));
    JAGE_CHECK(s.open_project(beside, error));
    JAGE_CHECK(s.first_open() && s.preferences_file() != moved_prefs && p::exists(moved_prefs));
    const std::string beside_prefs = s.preferences_file();
    s.close_project();
    (void)p::remove_file(moved_prefs);
    (void)p::remove_file(beside_prefs);
    (void)p::remove_file(gone_prefs);
}

namespace {
// Every folder and file below `root`, a file with its bytes.
std::map<std::string, std::string> all_below(const std::string& root) {
    std::map<std::string, std::string> out;
    const std::function<void(const std::string&)> walk = [&](const std::string& at) {
        std::vector<p::FileInfo> entries;
        (void)p::list_directory(at, entries);
        for (const p::FileInfo& e : entries) {
            const std::string path = p::join(at, e.name);
            if (e.directory) { out[path + "/"]; walk(path); } else out[path] = text_of(path);
        }
    };
    walk(root);
    return out;
}
}  // namespace

JAGE_TEST(project_transition, a_close_stops_only_the_logs_inside_the_project) {
    const jage::test::TempDir dir("close-logs");
    const std::string root = dir.child("project"), outside = dir.child("project-more");
    std::string error, file, text;
    ed::Session s;
    JAGE_CHECK(jage::scene::Project::create(root, "Project", error) && s.open_project(root, error));
    JAGE_CHECK(s.cache_file("session.log", file, error) && s.set_command_log(file, error));
    JAGE_CHECK(s.open_console_log(p::join(root, "cache/console.log"), error));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.open_project(root, error) && s.command_log() == file);
    s.close_project();
    JAGE_CHECK(s.command_log().empty() && s.console_log_file().empty() && p::read_text(file, text) && !text.empty());
    JAGE_CHECK(std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.find(file) != std::string::npos; }));
    JAGE_CHECK(s.open_project(root, error) && s.command_log().empty() && p::create_directories(outside));
    const std::string log = p::join(outside, "commands.log"), console = p::join(outside, "console.log");
    std::size_t applied = 0;
    JAGE_CHECK(s.set_command_log(*s.resolved_root(), "paused.log", error) && p::write_text(log, R"({"command":"project.close"})"));
    JAGE_CHECK(s.replay(log, applied, error) && applied == 1 && s.command_log().empty() && !s.has_project());
    JAGE_CHECK(s.open_project(root, error));
    JAGE_CHECK(s.set_command_log(log, error) && s.open_console_log(console, error));
    s.close_project();
    JAGE_CHECK(s.command_log() == log && s.console_log_file() == console && p::remove_directory(root));
}

// Bug: the glyph pages of a stopped game's fonts made the folder of a project again that was closed and removed ten seconds before.
JAGE_TEST(project_transition, the_jobs_of_a_project_that_closed_write_nothing_into_it) {
    namespace jobs = jage::jobs;
    namespace ui = jage::ui;
    jage::physics::link_physics_components();
    for (const bool swapped : {true, false}) {
        const jage::test::TempDir dir("jobs-outlive");
        const std::string root = dir.child("game"), other = dir.child("other");
        std::string error;
        jage::scene::WorldSpec spec;
        spec.count_x = spec.count_z = 2;
        spec.cell = 64;
        spec.entities = jage::scene::Distribution{4, 4, 4, 4, 13};
        spec.colliders = jage::scene::Distribution{2, 2, 2, 2, 7};
        jage::scene::WorldReport made;
        jage::assets::Image red;
        red.width = red.height = 128;
        for (int i = 0; i < 128 * 128; ++i) red.pixels.insert(red.pixels.end(), {255, 0, 0, 255});
        JAGE_CHECK(jage::scene::generate_synthetic_world(root, spec, made, error) && jage::scene::Project::create(other, "Other", error));
        JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_file(p::join(root, "assets/red.png"), jage::assets::encode_png(red)) &&
                   p::write_text(p::join(root, "assets/grey.material.json"), "{\"format\": 1, \"shader\": \"lit\"}"));
        const jobs::ScopedStart pool(4);
        const jage::test::HangDeadline wait(120);
        std::atomic<bool> go_on{false}, run{false}, began{false}, refused{false}, ended{false};
        jobs::Counter held;
        ui::FontSet fonts;
        jage::streaming::PackResult pack;
        std::map<std::string, std::string> before;
        std::thread later;
        {
            ed::Session s;
            s.autosave_enabled = s.reopen_world = false;
            JAGE_CHECK(s.open_project(root, error) && s.run("asset.scan").ok);
            s.frame_loop = s.open_world_in_background = true;
            // one job of the project has written and goes on; the others are of each kind and have not begun
            jobs::run({.name = "writes", .fn = [&] {
                JAGE_CHECK(p::create_directories(p::join(root, "cache/first")));
                began = true;
                while (!go_on && wait.open()) p::sleep_ns(1'000'000);
                for (int i = 0; i < 10'000 && !refused; ++i) {
                    refused = !p::create_directories(p::join(root, "cache/later"));
                    p::sleep_ns(1'000'000);
                }
                p::sleep_ns(20'000'000);
                ended = true;
            }, .background = true});
            while (!began && wait.open()) p::sleep_ns(1'000'000);
            for (unsigned i = 0; i < jobs::worker_count(); ++i)
                jobs::run({.name = "held", .fn = [&] { while (!run && wait.open()) p::sleep_ns(1'000'000); }, .signal = &held, .top_level = true, .background = true});
            const auto sets = std::make_shared<ui::ProjectGlyphSets>(root, ui::engine_font_directory());
            fonts.set_page_source([sets](const std::string& path, const jage::assets::Font& font, const jage::core::Sha256& hash, const jage::assets::GlyphPageParams& params,
                                         jage::assets::GlyphPageSet& out) { return sets->set_for(path, font, hash, out, params); });
            fonts.set_clock(ui::GlyphClock::Wall);
            (void)fonts.add_file("Roboto", p::join(ui::engine_font_directory(), "Roboto-Regular.ttf"), ui::kDefaultFaceSdfSize);
            ui::TextStyle style;
            style.font_family = "Roboto";
            (void)ui::layout_text("Hello", style, fonts);
            s.poll_assets_in_background();
            ed::AssetThumbs thumbs(s, false);
            ui::TextureRef picture;
            (void)thumbs.resolve("red.png", 32, picture);
            (void)thumbs.pump();
            const std::unique_ptr<jage::scene::Project> project = std::make_unique<jage::scene::Project>();
            JAGE_CHECK(project->open(root, error) && jage::streaming::pack_world(*project, "world", jage::streaming::PackageTarget::Client, 2, pack, error, 0, nullptr, true) && pack.pending != nullptr);
            if (pack.pending == nullptr) { std::printf("    %s\n", error.c_str()); run = go_on = true; return; }
            pack.pending->start();
            JAGE_CHECK(fonts.pending() > 0 && !s.asset_walk_ended() && !refused);
            JAGE_CHECK(thumbs.busy());
            JAGE_CHECK(!jage::renderer::project_uses_stencil_async(root).has_value());
            if (swapped) {
                const jage::core::FrameThread frames("test");
                jage::core::reset_frame_load_waits();
                JAGE_CHECK(s.open_project_beside(other, error) && !ended && s.writes_closed(root));  // the window waited for no job
                go_on = true;
                while ((s.writes_closed(root) || !s.has_project()) && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
                JAGE_CHECK(refused && ended && s.has_project() && jage::core::frame_load_waits().count == 0);
                for (const std::string& cause : jage::core::frame_load_waits().causes) std::printf("    %s\n", cause.c_str());
                JAGE_CHECK(pack.pending->closed() && !jage::streaming::pack_running(*project, "world"));
                before = all_below(root);
                run = true;
                while (thumbs.busy() && wait.open()) { (void)thumbs.pump(); p::sleep_ns(1'000'000); }
            } else {
                later = std::thread([&] { p::sleep_ns(100'000'000); go_on = true; });
            }
            s.shutdown();
        }
        if (later.joinable()) later.join();
        JAGE_CHECK(refused && ended);
        if (!swapped) {
            JAGE_CHECK(pack.pending->closed());
            JAGE_CHECK(p::remove_directory(root));
        }
        run = true;
        jobs::wait(held);
        while (jobs::outstanding() != 0 && wait.open()) p::sleep_ns(1'000'000);
        fonts.place_finished();
        JAGE_CHECK(wait.open() && fonts.stats().faces_read_on_jobs > 0 && pack.pending->closed());
        const std::map<std::string, std::string> after = all_below(root);
        for (const auto& [path, text] : after) if (!before.contains(path) || before.at(path) != text) std::printf("    written after the close: %s\n", path.c_str());
        JAGE_CHECK(after == before && p::exists(root) == swapped);
    }
}
