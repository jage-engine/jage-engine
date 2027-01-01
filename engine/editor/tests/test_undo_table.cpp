// What an undo takes back outside the scenes (manual 14, "What an undo takes back"): project files, project.json, import settings, layouts.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "key_presets.hpp"
#include "undo_table.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    if (!j::parse(text, v, e)) std::printf("    no JSON: %s\n", std::string(text).c_str());
    return v;
}

struct Game {
    jage::test::TempDir dir;
    ed::Session s;
    explicit Game(const char* tag) : dir(tag, false) {
        const std::string root = p::join(dir.path(), "game");
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(root, "Game", error));
        jage::assets::Image image;
        image.width = image.height = 8;
        image.pixels.assign(8 * 8 * 4, 255);
        JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_file(p::join(root, "assets/sheet.png"), jage::assets::encode_png(image)));
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error));
        for (const char* name : {"yard", "cellar"}) JAGE_CHECK(run("scene.new", std::string(R"({"name":")") + name + "\"}"));
        JAGE_CHECK(run("sorting_layers.add", R"({"name":"Smoke"})"));
        if (s.assets() != nullptr) { s.assets()->scan(); JAGE_CHECK(s.assets()->save()); }
    }
    bool run(const std::string& name, std::string_view params = "{}") {
        const ed::CommandResult r = s.run(name, parse(params));
        if (!r.ok) std::printf("    %s: %s\n", name.c_str(), r.error.c_str());
        return r.ok;
    }
    // project.json, the assets with the sheet's import settings, the scripts and the languages
    std::map<std::string, std::string> kept() {
        std::map<std::string, std::string> out;
        const std::string root(s.project_folder());
        std::vector<std::string> folders{"assets", "source", "localization"};
        while (!folders.empty()) {
            const std::string at = folders.back();
            folders.pop_back();
            std::vector<p::FileInfo> entries;
            if (!p::list_directory(p::join(root, at), entries)) continue;
            for (const p::FileInfo& e : entries) {
                if (e.directory) folders.push_back(at + "/" + e.name);
                else (void)p::read_text(p::join(root, at + "/" + e.name), out[at + "/" + e.name]);
            }
        }
        (void)p::read_text(p::join(root, "project.json"), out["project.json"]);
        const auto manifest = s.assets()->manifest_snapshot();
        if (const jage::assets::ManifestEntry* e = manifest->find_path("sheet.png")) {
            out["sheet.png settings"] = j::write(e->settings);
        }
        return out;
    }
};
}  // namespace

JAGE_TEST(commands, a_librarys_command_answers_for_undo_in_its_registration) {
    ed::EditorCommand sweep, rake;
    sweep.name = "yard.sweep";
    sweep.undo = ed::UndoAnswer{false, "the dust is gone"};
    rake.name = "yard.rake";
    const auto answer = ed::undo_answer(sweep);
    JAGE_CHECK(answer && !answer->undone && answer->note == "the dust is gone");
    JAGE_CHECK(!ed::undo_answer(rake));
}

JAGE_TEST(commands, every_recorded_command_says_whether_undo_takes_it_back) {
    std::size_t undone = 0, kept = 0;
    for (const ed::EditorCommand& c : ed::editor_commands()) {
        if (!c.records) continue;
        const auto answer = ed::undo_answer(c);
        if (!answer || (!answer->undone && answer->note.empty())) std::printf("    %s has no answer in undo_table.cpp\n", std::string(c.name).c_str());
        JAGE_CHECK(answer && (answer->undone || !answer->note.empty()));
        if (answer) ++(answer->undone ? undone : kept);
    }
    std::printf("    %zu recorded commands are undone, %zu say why not\n", undone, kept);
}

JAGE_TEST(commands, the_project_triangle_budget_takes_zero_and_undo_restores_the_default) {
    Game g("project-triangles");
    const auto read = [&] { return g.s.run("project.settings").value.find("triangle_budget")->as_int(); };
    JAGE_CHECK(read() == 0 && g.run("project.set", R"({"field":"triangle_budget","value":7500000})") && read() == 7500000);
    JAGE_CHECK(!g.s.run("project.set", parse(R"({"field":"triangle_budget","value":-1})")).ok);
    JAGE_CHECK(g.run("edit.undo") && read() == 0);
    JAGE_CHECK(g.run("project.set", R"({"field":"triangle_budget","value":0})"));
}

JAGE_TEST(commands, project_set_writes_the_rate_and_the_window_and_the_next_play_steps_with_it) {
    Game g("editor-project-set");
    const auto number = [&](const char* field) { return g.s.run("project.settings").value.find(field)->as_int(); };
    const std::int64_t rate = number("base_rate_hz");
    JAGE_CHECK(static_cast<std::int64_t>(g.s.sim_base_hz) == rate && rate != 50 && g.run("sim.configure", R"({"hz":100})"));
    JAGE_CHECK(g.run("project.set", R"({"field":"base_rate_hz","value":50})") && g.run("project.set", R"({"field":"default_height","value":900})"));
    JAGE_CHECK(number("base_rate_hz") == 50 && number("default_height") == 900 && g.s.sim_base_hz == 50);
    std::string error;
    jage::scene::Project read;
    JAGE_CHECK(read.open(g.s.project_folder(), error) && jage::scene::project_base_rate(read, 1) == 50);
    for (const char* no : {R"({"field":"base_rate_hz","value":0})", R"({"field":"base_rate_hz","value":59.5})", R"({"field":"default_width","value":20000})", R"({"field":"product_name","value":3})", R"({"field":"default_width","value":"wide"})"})
        JAGE_CHECK(!g.s.run("project.set", parse(no)).ok);
    JAGE_CHECK(g.s.run("project.set", parse(R"({"field":"name","value":3})")).error.find("base_rate_hz, default_width and default_height") != std::string::npos);
    std::string help;
    JAGE_CHECK(jage::core::run_command(*jage::core::find_command("edit"), std::vector<std::string_view>{"project.set", "--help"}, &help) == 0 && help.find("  value (any, required): ") != std::string::npos);
    JAGE_CHECK(g.run("edit.undo") && g.run("edit.undo") && number("base_rate_hz") == rate && static_cast<std::int64_t>(g.s.sim_base_hz) == rate);
}

// Bug: Undo passed over what these commands wrote, so the values, files and slices they replaced were lost.
JAGE_TEST(commands, undo_takes_back_what_a_command_wrote_outside_the_scenes) {
    Game g("editor-undo-files");
    struct Case { const char* command; const char* params; };
    const Case cases[] = {
        {"app.set", R"({"field":"company_name","value":"Silent Future"})"},
        {"project.set", R"({"field":"base_rate_hz","value":50})"},
        {"project.set", R"({"field":"default_width","value":1600})"},
        {"splash.set", R"({"field":"style","value":"DarkOnLight"})"},
        {"build.scenes", R"({"boot":"cellar"})"},
        {"build.textures_by_path", R"({"value":"none"})"},
        {"sorting_layers.rename", R"({"id":1,"name":"Fog"})"},
        {"render_layers.rename", R"({"bit":3,"name":"Actors"})"},
        {"renderer_features.add", R"({"type":"Decal"})"},
        {"rendering.set", R"({"key":"shadows.contact_length","value":0.74})"},
        {"asset.settings.set", R"({"path":"sheet.png","field":"srgb","value":false})"},
        {"sprite.slice", R"({"path":"sheet.png","cell":[4,4],"skip_empty":false})"},
        {"sprite.rename", R"({"path":"sheet.png","from":"sheet_0","to":"head"})"},
        {"sprite.atlas.create", R"({"path":"hud.spriteatlas.json","include":"sheet.png"})"},
        {"audio.window", R"({"enabled":true,"height_db":35})"},
        {"audio.bus.define", R"({"bus":"music"})"},
        {"audio.bus.define", R"({"bus":"music","volume":0.5})"},
        {"audio.surface.define", R"({"surface":"wood"})"},
        {"anim.graph.new", R"({"path":"hero.animgraph.json"})"},
        {"anim.graph.add_parameter", R"({"path":"hero.animgraph.json","name":"speed","type":"float"})"},
        {"diffusion.new", R"({"path":"profiles/skin.diffusion.json"})"},
        {"loc.create", R"({"base_language":"en"})"},
        {"loc.add_language", R"({"code":"de"})"},
        {"loc.set", R"({"term":"hud.hint","language":"de","text":"Hinweis"})"},
        {"loc.rename", R"({"from":"hud.hint","to":"hud.tip"})"},
        {"loc.remove_language", R"({"code":"de"})"},
        {"script.new", R"({"kind":"cs","name":"Door"})"},
    };
    const ed::OpenDocument* scene = g.s.active();
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    for (const Case& c : cases) {
        const auto before = g.kept();
        const std::size_t steps = scene->undo->undo_count();
        const bool dirty = scene->dirty;
        JAGE_CHECK(g.run(c.command, c.params));
        const auto after = g.kept();
        JAGE_CHECK(g.run("edit.undo"));
        const auto undone = g.kept();
        const bool back = undone == before;
        if (!back) for (const auto& [file, text] : undone) if (const auto was = before.find(file); was == before.end() || was->second != text) std::printf("    undone %s is\n%s\n    and was\n%s\n", file.c_str(), text.substr(0, 900).c_str(), was == before.end() ? "absent" : was->second.substr(0, 900).c_str());
        JAGE_CHECK(g.run("edit.redo"));
        const bool again = g.kept() == after;
        if (!back || !again)
            for (const auto& [file, text] : g.kept()) if (const auto was = after.find(file); was == after.end() || was->second != text) std::printf("    %s is\n%s\n    and was\n%s\n", file.c_str(), text.substr(0, 900).c_str(), was == after.end() ? "absent" : was->second.substr(0, 900).c_str());
        if (before == after || !back || !again || scene->undo->undo_count() != steps + 1) std::printf("    %s: changed %d, undone %d, redone %d, %zu steps\n", c.command, before != after, back, again, scene->undo->undo_count() - steps);
        JAGE_CHECK(before != after && back && again && scene->undo->undo_count() == steps + 1 && scene->dirty == dirty);
    }
    // the user's own preset library is no file of the project; a replaced preset comes back all the same
    ed::key_library(g.s).personal_root = p::join(g.dir.path(), "personal");
    JAGE_CHECK(p::create_directories(ed::key_library(g.s).personal_root));
    const auto presets = [&] { return j::write(g.s.run("keys.list").value); };
    jage::vfx::graph::PortValue curve;
    curve.form = jage::vfx::graph::ValueForm::Curve;
    curve.curve = {{0, 0, 0, 0}, {1, 1, 0, 0}};
    const auto save = [&] { return g.s.run("keys.save", j::Value(j::Object{{"scope", j::Value("personal")}, {"name", j::Value("Ease")}, {"replace", j::Value(true)}, {"value", jage::vfx::graph::port_value_json(curve)}})); };
    const ed::CommandResult first = save();
    if (!first.ok) std::printf("    keys.save: %s\n", first.error.c_str());
    const std::string one = presets();
    curve.curve[1].value = 3;
    JAGE_CHECK(first.ok && save().ok && presets() != one && g.run("edit.undo") && presets() == one && g.run("edit.redo") && presets() != one);
    // the whole way back, past the scene's own steps in between
    while (scene->undo->undo_count() > 0) if (!g.run("edit.undo")) { JAGE_CHECK(false); break; }
    JAGE_CHECK(!g.kept().contains("assets/hero.animgraph.json") && !g.kept().contains("source/Door.cs"));
}

JAGE_TEST(commands, an_undo_asks_before_it_takes_a_later_edit_of_the_file_along) {
    Game g("editor-undo-later");
    JAGE_CHECK(g.run("loc.create", R"({"base_language":"en"})") && g.run("loc.set", R"({"term":"a","language":"en","text":"One"})"));
    const std::string file = p::join(std::string(g.s.project_folder()), "localization/en.json");
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && p::write_text(file, text + "\n"));
    const ed::CommandResult refused = g.s.run("edit.undo");
    std::string now;
    JAGE_CHECK(!refused.ok && refused.error.find("localization/en.json was changed since") != std::string::npos && p::read_text(file, now) && now == text + "\n");
    JAGE_CHECK(g.run("edit.undo", R"({"files":"leave"})") && p::read_text(file, now) && now == text + "\n");
    // a value of project.json somebody set later stays, the step's others go back
    JAGE_CHECK(g.run("app.set", R"({"field":"company_name","value":"First"})"));
    g.s.project()->settings().set("player", parse(R"({"company_name":"Later"})"));
    JAGE_CHECK(g.run("edit.undo") && j::write(*g.s.project()->settings().find("player")).find("Later") != std::string::npos);
}

JAGE_TEST(commands, undo_gives_back_the_layout_and_the_game_view_presets) {
    Game g("editor-undo-layout");
    const std::string file = p::join(g.dir.path(), "layouts.json");
    std::string held;
    const bool had = p::get_env("JAGE_EDITOR_LAYOUTS", held);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_LAYOUTS", file));
    ed::DockLayout l;
    JAGE_CHECK(l.close("console"));
    g.s.layout = l.to_json();
    const std::string mine = j::write(g.s.layout);
    JAGE_CHECK(g.run("layout.save", R"({"name":"Mine"})") && g.run("layout.reset") && j::write(g.s.layout) != mine);
    JAGE_CHECK(g.run("edit.undo") && j::write(g.s.layout) == mine && g.s.active_layout == "Mine" && g.s.window_request == "layout_apply:Mine");
    JAGE_CHECK(g.run("edit.undo") && ed::saved_layout_names().empty() && g.run("edit.redo") && ed::saved_layout_names() == std::vector<std::string>{"Mine"});
    JAGE_CHECK(g.run("game.preset.add", R"({"name":"Wall","kind":"resolution","width":1280,"height":800})"));
    const auto listed = [&] { return j::write(g.s.run("game.presets", parse("{}")).value).find("Wall") != std::string::npos; };
    JAGE_CHECK(listed() && g.run("game.preset.remove", R"({"name":"Wall"})") && !listed());
    JAGE_CHECK(g.run("edit.undo") && listed() && g.run("edit.undo") && !listed());
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_LAYOUTS", held) : p::unset_env("JAGE_EDITOR_LAYOUTS"));
}

// Bug: "Replace" promised to keep the later edit for the way back, and a redo wrote the starter file.
JAGE_TEST(commands, a_replaced_later_edit_comes_back_with_redo) {
    Game g("editor-undo-replace");
    const std::string door = p::join(std::string(g.s.project_folder()), "source/Door.cs");
    std::string starter, now;
    JAGE_CHECK(g.run("script.new", R"({"kind":"cs","name":"Door"})") && p::read_text(door, starter));
    const std::string written = starter + "// three hundred lines\n";
    JAGE_CHECK(p::write_text(door, written) && g.run("edit.undo", R"({"files":"replace"})") && !p::exists(door));
    JAGE_CHECK(g.run("edit.redo") && p::read_text(door, now) && now == written);
    JAGE_CHECK(g.run("edit.undo") && !p::exists(door));
}

// Bug: the next id of a layer stood in the comparison, so only the last of several added layers could be undone.
JAGE_TEST(commands, two_added_sorting_layers_are_undone_one_after_the_other) {
    Game g("editor-undo-layers");
    const auto names = [&] { return j::write_line(g.s.run("sorting_layers.list", parse("{}")).value); };
    JAGE_CHECK(g.run("sorting_layers.add", R"({"name":"Fog"})") && g.run("sorting_layers.add", R"({"name":"Rain"})"));
    const std::string both = names();
    JAGE_CHECK(g.run("edit.undo") && names().find("Rain") == std::string::npos && names().find("Fog") != std::string::npos);
    JAGE_CHECK(g.run("edit.undo") && names().find("Fog") == std::string::npos && names().find("Smoke") != std::string::npos);
    JAGE_CHECK(g.run("edit.redo") && g.run("edit.redo") && names() == both);
    JAGE_CHECK(g.run("edit.undo") && g.run("sorting_layers.add", R"({"name":"Snow"})") && names() != both);
    // the first layer of a project goes too, and the ids go on
    const j::Value* sprites = g.s.project()->settings().find("sprites");
    JAGE_CHECK(sprites != nullptr && sprites->find("next_sorting_layer_id")->as_int() == 5);
}

// Bug: the undo of a layout or preset in one scene put back the whole list, with what another scene's step had made since.
JAGE_TEST(commands, an_undo_leaves_a_later_layout_and_other_presets_alone) {
    Game g("editor-undo-apart");
    std::string held;
    const bool had = p::get_env("JAGE_EDITOR_LAYOUTS", held);
    JAGE_CHECK(p::set_env("JAGE_EDITOR_LAYOUTS", p::join(g.dir.path(), "layouts.json")));
    const auto presets = [&] { return j::write(g.s.run("game.presets", parse("{}")).value); };
    g.s.set_active("yard");
    JAGE_CHECK(g.run("game.preset.add", R"({"name":"Wall","kind":"resolution","width":1280,"height":800})") && g.run("layout.save", R"({"name":"Mine"})"));
    g.s.set_active("cellar");
    ed::DockLayout l;
    JAGE_CHECK(l.close("console"));
    g.s.layout = l.to_json();
    JAGE_CHECK(g.run("game.preset.add", R"({"name":"Tower","kind":"resolution","width":390,"height":844})") && g.run("layout.save", R"({"name":"Mine"})"));
    std::string error;
    j::Value newer, now;
    JAGE_CHECK(ed::load_named_layout("Mine", newer, error));
    g.s.set_active("yard");
    JAGE_CHECK(g.run("edit.undo") && ed::load_named_layout("Mine", now, error) && j::write(now) == j::write(newer));
    JAGE_CHECK(g.run("edit.undo") && presets().find("Wall") == std::string::npos && presets().find("Tower") != std::string::npos);
    // what was arranged after a load is what the redo gives back
    JAGE_CHECK(g.run("layout.load", R"({"name":"Default"})") && l.close("assets"));
    g.s.layout = l.to_json();
    const std::string arranged = j::write(g.s.layout);
    JAGE_CHECK(g.run("edit.undo") && j::write(g.s.layout) != arranged && g.run("edit.redo") && j::write(g.s.layout) == arranged);
    JAGE_CHECK(had ? p::set_env("JAGE_EDITOR_LAYOUTS", held) : p::unset_env("JAGE_EDITOR_LAYOUTS"));
}

// Bug: a new style sheet or panel settings file was no step, so Undo took back the edit before it.
JAGE_TEST(commands, new_ui_files_are_undo_steps) {
    Game g("editor-undo-ui");
    JAGE_CHECK(g.run("entity.create", R"({"name":"Crate"})"));
    const std::size_t entities = g.s.active()->doc->entity_count();
    for (const char* command : {"ui.stylesheet.new", "ui.panel.new"}) {
        const auto before = g.kept();
        const ed::CommandResult made = g.s.run(command, parse(R"({"name":"Shop"})"));
        JAGE_CHECK(made.ok && g.kept() != before);
        if (!made.ok) continue;
        const std::string path = made.value.find("path")->as_string(), id = made.value.find("id")->as_string();
        JAGE_CHECK(g.run("edit.undo") && g.kept() == before && g.s.active()->doc->entity_count() == entities && g.s.assets()->find_path(path) == nullptr);
        JAGE_CHECK(g.run("edit.redo") && g.s.assets()->find_path(path) != nullptr && g.s.assets()->find_path(path)->id.str() == id);
    }
}

// Bug: while a rename held the project's files, a command had already written the old project.json over the new one.
JAGE_TEST(commands, a_command_asked_for_while_files_change_writes_nothing_before_its_turn) {
    Game g("editor-undo-held");
    std::atomic<bool> go{false};
    std::string error;
    g.s.frame_loop = g.s.watch_in_background = true;
    JAGE_CHECK(g.s.look_beside_frame("Rename", [&go](jage::core::Work&) { while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }, [](ed::Session&, bool) {}, error));
    JAGE_CHECK(!g.s.files_running().empty());
    const auto before = g.kept();
    const std::string settings = j::write(g.s.project()->settings());
    std::vector<ed::CommandResult> waiting;
    struct Case { const char* command; const char* params; };
    for (const Case& c : {Case{"app.set", R"({"field":"company_name","value":"Late"})"}, Case{"sorting_layers.add", R"({"name":"Late"})"}, Case{"build.scenes", R"({"boot":"cellar"})"},
                          Case{"rendering.set", R"({"key":"aa.sharpness","value":0.31})"}, Case{"renderer_features.add", R"({"type":"Decal"})"}, Case{"asset.settings.set", R"({"path":"sheet.png","field":"srgb","value":false})"}, Case{"loc.create", R"({"base_language":"en"})"},
                          Case{"script.new", R"({"kind":"cs","name":"Late"})"}, Case{"ui.stylesheet.new", R"({"name":"Late"})"}}) {
        const ed::CommandResult r = g.s.run(c.command, parse(c.params));
        const bool still = g.kept() == before && j::write(g.s.project()->settings()) == settings;
        if (r.later == nullptr || !still) std::printf("    %s: %s, %s\n", c.command, r.later != nullptr ? "waits" : r.ok ? "accepted" : r.error.c_str(), still ? "nothing written" : "written");
        JAGE_CHECK(r.ok && r.later != nullptr && still);
        waiting.push_back(r);
    }
    JAGE_CHECK(g.kept() == before);
    go = true;
    // each is made once the files are free, in the order they were asked for
    for (const jage::test::HangDeadline wait(60); !waiting.empty() && wait.open(); jage::platform::sleep_ns(1'000'000)) {
        g.s.tick(0.016f);
        ed::CommandResult ended;
        while (!waiting.empty() && waiting.front().later(g.s, ended)) {
            if (!ended.ok) std::printf("    %s\n", ended.error.c_str());
            JAGE_CHECK(ended.ok);
            waiting.erase(waiting.begin());
        }
    }
    JAGE_CHECK(waiting.empty() && g.kept() != before);
    g.s.finish_background();
    g.s.frame_loop = g.s.watch_in_background = false;
    JAGE_CHECK(g.s.files_running().empty() && g.run("app.set", R"({"field":"company_name","value":"Now"})"));
}

// Bug: a project.json that git had changed was written over from memory, by an undo and by a command alike.
JAGE_TEST(commands, a_project_file_changed_on_disk_keeps_its_changes) {
    Game g("editor-undo-disk");
    const std::string file = p::join(std::string(g.s.project_folder()), "project.json");
    const auto disk = [&] { std::string text; JAGE_CHECK(p::read_text(file, text)); return parse(text); };
    const auto pull = [&](const char* key, const char* value) {
        j::Value v = disk();
        j::Value settings = *v.find("settings"), app = settings.find("player") != nullptr ? *settings.find("player") : j::Value(j::Object{});
        app.set(key, j::Value(value));
        settings.set("player", std::move(app));
        v.set("settings", std::move(settings));
        JAGE_CHECK(p::write_text(file, j::write(v) + "\n"));
    };
    const auto app = [&](const char* key) { const j::Value v = disk(); const j::Value* a = v.find("settings")->find("player"); const j::Value* x = a != nullptr ? a->find(key) : nullptr; return x != nullptr ? x->as_string() : std::string(); };
    JAGE_CHECK(g.run("app.set", R"({"field":"company_name","value":"First"})") && g.run("app.set", R"({"field":"company_name","value":"Second"})"));
    pull("version", "2.5");
    JAGE_CHECK(g.run("edit.undo") && app("version") == "2.5" && app("company_name") == "First");
    pull("company_name", "Pulled");
    JAGE_CHECK(g.run("edit.undo") && app("company_name") == "Pulled");
    pull("version", "2.6");
    JAGE_CHECK(g.run("splash.set", R"({"field":"style","value":"DarkOnLight"})") && app("version") == "2.6" && app("company_name") == "Pulled");
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && p::write_text(file, "<<<<<<< ours\n" + text));
    JAGE_CHECK(!g.run("edit.undo") && !g.run("app.set", R"({"field":"company_name","value":"Third"})") && p::read_text(file, text) && text.starts_with("<<<<<<< ours"));
}

// One press is one step, however long it is held; the next press is the next step, and without an open scene it is the same.
JAGE_TEST(commands, the_values_of_one_press_are_one_step) {
    Game g("editor-undo-press");
    g.s.frame_loop = true;
    const auto company = [&] { const j::Value* a = g.s.project()->settings().find("player"); const j::Value* v = a != nullptr ? a->find("company_name") : nullptr; return v != nullptr ? v->as_string() : std::string(); };
    const auto drag = [&](const char* last) {
        ++g.s.gesture;
        for (const char* value : {"a", "b", last}) JAGE_CHECK(g.s.run("app.set", j::Value(j::Object{{"field", j::Value("company_name")}, {"value", j::Value(value)}})).ok);
    };
    const std::size_t steps = g.s.undo_mark();
    drag("First");
    JAGE_CHECK(g.s.undo_mark() == steps + 1 && g.s.own_step_title(false) == "Set App company_name");
    drag("Second");
    JAGE_CHECK(g.s.undo_mark() == steps + 2 && g.run("edit.undo") && company() == "First" && g.run("edit.undo") && company().empty() && g.run("edit.redo") && company() == "First");
    g.s.frame_loop = false;
}

// Bug: a favorite set after a preset was saved stood in the way of its undo, and the step was used up.
JAGE_TEST(commands, a_favorite_set_since_stays_when_the_preset_goes) {
    Game g("editor-undo-star");
    ed::key_library(g.s).personal_root = p::join(g.dir.path(), "personal");
    JAGE_CHECK(p::create_directories(ed::key_library(g.s).personal_root));
    jage::vfx::graph::PortValue curve;
    curve.form = jage::vfx::graph::ValueForm::Curve;
    curve.curve = {{0, 0, 0, 0}, {1, 1, 0, 0}};
    const auto listed = [&](const char* text) { return j::write(g.s.run("keys.list").value).find(text) != std::string::npos; };
    for (const char* name : {"Ease", "Snap"})
        JAGE_CHECK(g.s.run("keys.save", j::Value(j::Object{{"scope", j::Value("personal")}, {"name", j::Value(name)}, {"value", jage::vfx::graph::port_value_json(curve)}})).ok);
    JAGE_CHECK(g.run("keys.favorite", R"({"scope":"personal","name":"Ease"})") && listed("\"favorite\": true"));
    JAGE_CHECK(g.run("edit.undo") && !listed("Snap") && listed("Ease") && listed("\"favorite\": true"));
    JAGE_CHECK(g.run("edit.redo") && listed("Snap") && listed("\"favorite\": true"));
}

// Bug: the undo of a term's rename wrote the old name into the files of a scene that had been opened since.
JAGE_TEST(commands, an_undo_never_writes_under_a_scene_opened_since) {
    Game g("editor-undo-opened");
    JAGE_CHECK(g.run("loc.create", R"({"base_language":"en"})") && g.run("loc.set", R"({"term":"hud.hint","language":"en","text":"Hint"})"));
    g.s.set_active("cellar");
    JAGE_CHECK(g.run("entity.create", R"({"name":"loc:hud.hint"})") && g.run("scene.save"));
    g.s.close_scene("cellar");
    g.s.set_active("yard");
    const ed::CommandResult renamed = g.s.run("loc.rename", parse(R"({"from":"hud.hint","to":"hud.tip"})"));
    const bool scene_named_it = renamed.ok && j::write(renamed.value).find("cellar") != std::string::npos;
    JAGE_CHECK(scene_named_it);
    std::string error;
    JAGE_CHECK(g.s.open_scene("cellar", error) != nullptr);
    g.s.set_active("yard");
    const auto before = g.kept();
    const ed::CommandResult refused = g.s.run("edit.undo");
    if (refused.ok) std::printf("    the undo went under the open scene\n");
    JAGE_CHECK(!refused.ok && refused.error.find("cellar, which is open") != std::string::npos && g.kept() == before);
}

#if !defined(_WIN32)
JAGE_TEST(commands, an_undo_that_cannot_write_one_file_puts_the_others_back) {
    namespace fs = std::filesystem;
    Game g("editor-undo-failing");
    const std::string root(g.s.project_folder());
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::write_text(p::join(root, "assets/ui/hud.uxml"), "<UXML><Label loc=\"hud.hint\" /></UXML>\n"));
    JAGE_CHECK(g.run("loc.create", R"({"base_language":"en"})") && g.run("loc.set", R"({"term":"hud.hint","language":"en","text":"Hint"})") && g.run("loc.rename", R"({"from":"hud.hint","to":"hud.tip"})"));
    const auto after = g.kept();
    JAGE_CHECK(after.at("assets/ui/hud.uxml").find("hud.tip") != std::string::npos);
    std::error_code failed;
    fs::permissions(p::join(root, "assets/ui"), fs::perms::owner_read | fs::perms::owner_exec, failed);
    const ed::CommandResult refused = g.s.run("edit.undo");
    const bool whole = g.kept() == after;
    fs::permissions(p::join(root, "assets/ui"), fs::perms::owner_all, failed);
    if (refused.ok) std::printf("    the folder could be written all the same, as for root\n");
    JAGE_CHECK(refused.ok || whole);
    if (!refused.ok) JAGE_CHECK(g.run("edit.undo") && g.kept() != after);
}
#endif

// Guarded editor writes and undos refuse unexpected or externally edited files and keep replaced content in cache/recovery/kept.
JAGE_TEST(commands, guarded_writes_refuse_unexpected_or_edited_files_and_keep_replaced_content) {
    Game g("editor-guarded-writes");
    const std::string root(g.s.project_folder());
    const auto kept_has = [&](const std::string& needle) {
        std::vector<std::string> pending{p::join(root, "cache/recovery/kept")};
        while (!pending.empty()) {
            const std::string at = pending.back();
            pending.pop_back();
            std::vector<p::FileInfo> entries;
            if (!p::list_directory(at, entries)) continue;
            for (const p::FileInfo& e : entries) {
                const std::string full = p::join(at, e.name);
                if (e.directory) pending.push_back(full);
                else if (std::string body; e.name != "state.json" && p::read_text(full, body) && body.find(needle) != std::string::npos) return true;
            }
        }
        return false;
    };

    // anim.undo refuses an external edit unattended, replaces and keeps it on FilesChoice::Replace, and anim.redo brings it back.
    JAGE_CHECK(g.run("anim.graph.new", R"({"path":"hero.animgraph.json"})"));
    JAGE_CHECK(g.run("anim.graph.add_parameter", R"({"path":"hero.animgraph.json","name":"speed","type":"float"})"));
    const std::string graph = p::join(root, "assets/hero.animgraph.json");
    std::string text, now;
    JAGE_CHECK(p::read_text(graph, text));
    const std::string foreign_graph = text + "// external-anim-edit\n";
    JAGE_CHECK(p::write_text(graph, foreign_graph));
    const ed::CommandResult anim_refused = g.s.run("anim.undo", parse(R"({"path":"hero.animgraph.json"})"));
    JAGE_CHECK(!anim_refused.ok && p::read_text(graph, now) && now == foreign_graph);
    g.s.ask_changed_files = [](const std::string&, bool) { return ed::FilesChoice::Replace; };
    JAGE_CHECK(g.run("anim.undo", R"({"path":"hero.animgraph.json"})") && p::read_text(graph, now) && now != foreign_graph && kept_has("external-anim-edit"));
    g.s.ask_changed_files = {};
    JAGE_CHECK(g.run("anim.redo", R"({"path":"hero.animgraph.json"})") && p::read_text(graph, now) && now == foreign_graph);

    // diffusion.new refuses an existing file instead of overwriting it.
    const std::string diff_file = p::join(root, "assets/profiles/existing.diffusion.json");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/profiles")) && p::write_text(diff_file, "custom-diffusion-keep\n"));
    JAGE_CHECK(!g.s.run("diffusion.new", parse(R"({"path":"profiles/existing.diffusion.json"})")).ok);
    JAGE_CHECK(p::read_text(diff_file, now) && now == "custom-diffusion-keep\n");

    // vfx.save refuses an existing non-JSON file instead of overwriting it.
    const std::string vfx_file = p::join(root, "assets/vfx/corrupt.particles.json");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/vfx")) && p::write_text(vfx_file, "not-json-vfx\n"));
    JAGE_CHECK(g.run("entity.create", R"({"name":"Spark"})") && g.run("component.add", R"({"type":"ParticleEmitter"})"));
    JAGE_CHECK(!g.s.run("vfx.save", parse(R"({"path":"assets/vfx/corrupt.particles.json"})")).ok);
    JAGE_CHECK(p::read_text(vfx_file, now) && now == "not-json-vfx\n");

    // audio.bus.define and sprite.atlas.include go through FileTransaction and keep replaced files in cache/recovery/kept.
    JAGE_CHECK(g.run("audio.bus.define", R"({"bus":"sfx","volume":0.9})") && g.run("audio.bus.define", R"({"bus":"sfx","volume":0.4})"));
    JAGE_CHECK(kept_has("0.9"));
    JAGE_CHECK(g.run("sprite.atlas.create", R"({"path":"ui.spriteatlas.json"})") && g.run("sprite.atlas.include", R"({"atlas":"ui.spriteatlas.json","add":"sheet.png"})"));
    JAGE_CHECK(kept_has("\"include\": []") || kept_has("\"include\":[]"));

    // build.ship refuses an existing non-index file inside the project and keeps a replaced shipped index in cache/recovery/kept.
    const std::string build_dir = p::join(root, "builds/dummy");
    JAGE_CHECK(p::create_directories(build_dir) && p::write_text(p::join(build_dir, "game.bin"), "payload-v1"));
    const std::string non_index = p::join(root, "builds/notes.json");
    JAGE_CHECK(p::write_text(non_index, "not-a-chunk-index\n"));
    JAGE_CHECK(!g.s.run("build.ship", j::Value(j::Object{{"out", j::Value(build_dir)}, {"shipped", j::Value(non_index)}})).ok);
    JAGE_CHECK(p::read_text(non_index, now) && now == "not-a-chunk-index\n");
    const std::string shipped = p::join(root, "builds/dummy.shipped.json");
    JAGE_CHECK(g.s.run("build.ship", j::Value(j::Object{{"out", j::Value(build_dir)}, {"shipped", j::Value(shipped)}})).ok && p::read_text(shipped, text));
    JAGE_CHECK(p::write_text(p::join(build_dir, "game.bin"), "payload-v2-longer"));
    JAGE_CHECK(g.s.run("build.ship", j::Value(j::Object{{"out", j::Value(build_dir)}, {"shipped", j::Value(shipped)}})).ok && p::read_text(shipped, now) && now != text);
    JAGE_CHECK(kept_has("\"jage-chunks\""));
}
