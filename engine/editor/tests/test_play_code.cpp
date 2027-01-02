// Play compiles the project's C# as an operation, loads it, refuses on a compile error, and writes Play's timed steps (manual 14).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/text_layout.hpp"
#include "pretended_debugger.hpp"
#include "view_sources.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
// a game whose Setup and first step log what Screen answers, so a test sees what the game saw
std::string game_source(std::string_view body) {
    return "[assembly: Jage.Game(typeof(PlayCode.Game))]\nnamespace PlayCode {\n"
           "public sealed class Game : Jage.IGame { " + std::string(body) +
           " public void Setup(Jage.GameSetup game) { Jage.Log.Info(\"playcode\", $\"setup screen {Jage.Screen.Width}x{Jage.Screen.Height}\"); game.Add(new First()); } }\n"
           "public sealed class First : Jage.ISystem { private bool _seen;\n"
           " public void Declare(Jage.SystemBuilder b) => b.Name(\"PlayCode.first\").Doc(\"logs the first step\");\n"
           " public void OnUpdate(ref Jage.SystemContext ctx) { if (_seen) return; _seen = true; Jage.Log.Info(\"playcode\", $\"first step screen {Jage.Screen.Width}x{Jage.Screen.Height}\"); } }\n}\n";
}
std::size_t console_count(const ed::Session& s, std::string_view text) {
    std::size_t n = 0;
    for (const ed::ConsoleEntry& e : s.console()) n += e.message.find(text) != std::string::npos ? e.count : 0;
    return n;
}
std::string console_line(const ed::Session& s, std::string_view text) {
    for (auto it = s.console().rbegin(); it != s.console().rend(); ++it)
        if (it->message.find(text) != std::string::npos) return it->message;
    return {};
}
// How many entities of the played world have the component `name`.
std::size_t holders(ed::Session& s, std::string_view name) {
    const jage::schema::Type* type = jage::schema::find_type(name);
    if (type == nullptr || s.world() == nullptr) return 0;
    jage::ecs::Query q(*s.world(), jage::ecs::QueryDesc{{type->hash}, {}, {}, {}, true});
    return q.entity_count();
}
// Shows frames until an answer that comes later is there; how many it showed.
int frames_until_answered(ed::EditorApp& app, ed::Session& s, ed::CommandResult& r) {
    int frames = 0;
    const jage::test::HangDeadline wait(300);
    while (r.later && wait.open()) {
        if (ed::CommandResult out; r.later(s, out)) { r = std::move(out); break; }
        JAGE_CHECK(app.frame(0.016f));
        ++frames;
        p::sleep_ns(5'000'000);
    }
    if (r.later) r = ed::CommandResult::fail("the compile or the load of its types did not end");
    return frames;
}
// a project whose source/ holds one small game; false without a C# toolchain, which the suite then skips
bool code_project(const std::string& root, std::string& error) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return false;
    const bool made = jage::scene::Project::create(root, "PlayCode", error) && p::create_directories(p::join(root, "source")) &&
                      p::write_text(p::join(root, "source/Game.cs"), game_source("public const int Value = 1;"));
    if (!made) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made);
    return made;
}
}  // namespace

// Bug: a test program that found no C# toolchain said so and ended green; such a test is skipped, and it fails where the run has to have C#.
JAGE_TEST(play_code, a_run_without_the_csharp_toolchain_is_skipped_or_fails_and_never_passes) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir none("play-code-no-sdk");
    const std::string_view args[] = {"play_code.play_compiles_the_projects_code_reuses_it_unchanged_and_refuses_on_a_compile_error"};
    for (const bool required : {false, true}) {
        p::ProcessResult r;
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_DOTNET_ROOT", none.path()}, {"JAGE_REQUIRE_CSHARP", required ? "1" : "0"}};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r, {}, env) && r.exit_code == (required ? 1 : 77));
        JAGE_CHECK(r.stdout_text.find("no C#: no .NET SDK") != std::string::npos);
        JAGE_CHECK(r.stdout_text.find(required ? "1 tests, 1 failures, 0 skipped" : "1 tests, 0 failures, 1 skipped") != std::string::npos);
    }
}

// A template folder somebody opened and played gives a new project the same files as an untouched one, and each project a life of its own.
JAGE_TEST(play_code, two_projects_from_a_template_folder_that_was_played_share_nothing_of_it_and_play) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir root("play-code-template", false);
    const std::string used = p::join(root.path(), "used/portrait"), untouched = p::join(root.path(), "untouched/portrait");
    std::string error;
    for (const std::string& to : {used, untouched})
        JAGE_CHECK(jage::test::copy_project(p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait"), to, error));
    const auto play = [](const std::string& folder) {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(folder)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.playing() && s.run("play.stop").ok);
        std::string why, id;
        JAGE_CHECK(s.save_preferences(why));
        s.shutdown();
        JAGE_CHECK(p::read_text(p::join(folder, "cache/project-id.txt"), id) && id.size() == 33);
        return id;
    };
    const std::string id = play(used);
    const std::function<void(const std::string&, const std::string&, std::vector<std::string>&)> list = [&list](const std::string& folder, const std::string& rel, std::vector<std::string>& out) {
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(rel.empty() ? folder : p::join(folder, rel), entries));
        for (const p::FileInfo& e : entries) {
            const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
            if (e.directory) list(folder, path, out);
            else out.push_back(path);
        }
    };
    const auto make = [&](const char* place, const std::string& from) {
        const std::string folder = p::join(root.path(), std::string(place) + "/Harbour");
        const bool made = ed::new_project(folder, "Harbour", from, error);
        if (!made) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(made);
        std::vector<std::string> files;
        list(folder, "", files);
        std::sort(files.begin(), files.end());
        return files;
    };
    const std::vector<std::string> plain = make("plain", untouched), one = make("one", used), two = make("two", used);
    for (const std::string& f : one) if (!std::binary_search(plain.begin(), plain.end(), f)) std::printf("    only from the played folder: %s\n", f.c_str());
    JAGE_CHECK(!plain.empty() && one == plain && two == plain && !std::binary_search(plain.begin(), plain.end(), std::string("cache/project-id.txt")));
    const std::string first = play(p::join(root.path(), "one/Harbour")), second = play(p::join(root.path(), "two/Harbour"));
    JAGE_CHECK(first != id && second != id && first != second);
}

// Bug: Play loaded only the assemblies project.json names, so a game made from a template played in the editor without its code.
JAGE_TEST(play_code, play_compiles_the_projects_code_reuses_it_unchanged_and_refuses_on_a_compile_error) {
    const jage::test::TempDir root_dir("play-code", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.play_compiles());
    // without a frame loop Play waits for the compile, then plays with the game's code loaded
    ed::CommandResult r = s.run("play.start");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.playing() && console_count(s, "compiled ") == 1);
    const jage::scripting::RunningCode first = jage::scripting::running_code();
    JAGE_CHECK(first.kind == jage::scripting::CodeKind::Hash);
    JAGE_CHECK(s.run("play.stop").ok);
    // unchanged code starts no compiler
    r = s.run("play.start");
    JAGE_CHECK(r.ok && s.playing() && console_count(s, "reused ") == 1 && console_count(s, "compiled ") == 1);
    JAGE_CHECK(s.run("play.stop").ok);
    // other code compiles again and its assembly replaces the one played before
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), game_source("public const int Value = 2;")));
    r = s.run("play.start");
    JAGE_CHECK(r.ok && s.playing() && console_count(s, "compiled ") == 2);
    JAGE_CHECK(jage::scripting::running_code().kind == jage::scripting::CodeKind::Hash && jage::scripting::running_code().value != first.value);
    JAGE_CHECK(s.run("play.stop").ok);
    // a compile error refuses Play and names the compiler's error, each line printable: no escape, the direction override shown by name
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "#error \x1b[31mred\xE2\x80\xAE" "evil\n" + game_source("public const int Value = ;")));
    r = s.run("play.start");
    std::printf("    %s\n", r.error.substr(0, 300).c_str());
    JAGE_CHECK(!r.ok && !s.playing() && r.error.starts_with("Play is refused: ") && r.error.find("did not compile") != std::string::npos && r.error.find("CS1525") != std::string::npos);
    if (const std::size_t at = r.error.find("CS1029"); at != std::string::npos) std::printf("    %s\n", r.error.substr(at, r.error.find('\n', at) - at).c_str());
    JAGE_CHECK(r.error.find('\x1b') == std::string::npos && r.error.find("\xE2\x80\xAE") == std::string::npos && r.error.find("<U+202E>") != std::string::npos);
    JAGE_CHECK(s.play_build() == 0 && s.play_refusal() == r.error);
    // the console holds the sentence and each compiler line as an entry of its own
    std::size_t compiler_lines = 0, multi_line = 0, sentences = 0;
    for (const ed::ConsoleEntry& e : s.console()) {
        compiler_lines += e.subsystem == "play" && e.message.find("CS1525") != std::string::npos ? 1 : 0;
        sentences += e.subsystem == "play" && e.message.starts_with("Play is refused: script build: the project's C# did not compile") ? 1 : 0;
        multi_line += e.message.find('\n') != std::string::npos ? 1 : 0;
    }
    std::printf("    console: %zu compiler lines with CS1525, %zu refusal sentences, %zu entries of several lines\n", compiler_lines, sentences, multi_line);
    JAGE_CHECK(compiler_lines == 1 && sentences == 1 && multi_line == 0);
    // named assemblies are played as they are: compile false is Play without the project's code
    r = s.run("play.start", obj({{"compile", j::Value(false)}}));
    JAGE_CHECK(r.ok && s.playing() && jage::scripting::running_code().kind == jage::scripting::CodeKind::None);
    JAGE_CHECK(s.run("play.stop").ok);
    // without the .NET SDK the compile refuses with the sentence that names the version, the folder and JAGE_DOTNET_ROOT
    const jage::test::TempDir no_sdk("play-code-no-sdk", false);
    std::string dotnet_root;
    const bool had_root = p::get_env("JAGE_DOTNET_ROOT", dotnet_root);
    JAGE_CHECK(p::set_env("JAGE_DOTNET_ROOT", no_sdk.path()));
    r = s.run("play.start");
    JAGE_CHECK(had_root ? p::set_env("JAGE_DOTNET_ROOT", dotnet_root) : p::unset_env("JAGE_DOTNET_ROOT"));
    std::printf("    %s\n", r.error.substr(0, 300).c_str());
    JAGE_CHECK(!r.ok && !s.playing() && r.error.find("no .NET SDK") != std::string::npos && r.error.find("JAGE_DOTNET_ROOT") != std::string::npos);
    // a Cancel taken after the compiler's success record still cancels Play
    jage::platform::OperationState late;
    late.id = 4242;
    late.stage = jage::platform::OperationState::Stage::Succeeded;
    late.cancel_asked = true;
    late.result = obj({{"assembly", j::Value(p::join(root, "cache/code/none.dll"))}, {"built", j::Value(false)}});
    s.begin_play_build(late.id);
    s.end_play_build(late);
    JAGE_CHECK(!s.play_ready() && !s.playing() && s.play_build_outcome(late.id) < 0 && s.play_refusal().find("cancelled") != std::string::npos);
    s.shutdown();
}

// Bug: Play filled its world before the types of a project that was never compiled were known, so the first Play left the game's components out
// and nothing moved.
JAGE_TEST(play_code, the_first_play_of_a_new_project_holds_the_games_components_and_moves) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir root_dir("play-code-first", false);
    const std::string root = p::join(root_dir.path(), "Fresh");
    std::string error;
    JAGE_CHECK(p::exists(p::join(JAGE_REPO_ROOT, "templates/2d/source/Game.cs")) && ed::new_project(root, "Fresh", "2d", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(jage::schema::find_type("Hero") == nullptr && s.play_compiles());
    std::vector<std::string> held[2];
    for (std::vector<std::string>& names : held) {
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.playing());
        if (!s.playing()) return;
        const auto part = [&](std::string_view name) {
            std::uint64_t hash = 0;
            for (const auto world = jage::ecs::hash_world(*s.world()); const jage::ecs::WorldHashPart& of : world.parts) if (of.name == name) hash = of.hash;
            return hash;
        };
        for (const auto world = jage::ecs::hash_world(*s.world()); const jage::ecs::WorldHashPart& of : world.parts) names.emplace_back(of.name);
        names.push_back(std::to_string(part("layout")));
        const std::size_t heroes = holders(s, "Hero"), tile_layers = holders(s, "TileLayer2D"), pickups = holders(s, "Pickup");
        const std::uint64_t before = part("Transform");
        for (int i = 0; i < 60; ++i) s.tick(1.0f / 60.0f);
        const bool moved = part("Transform") != before;
        std::printf("    %zu heroes, %zu tile layers, %zu pickups, %s\n", heroes, tile_layers, pickups, moved ? "moved" : "nothing moved");
        JAGE_CHECK(heroes == 1 && tile_layers == 3 && pickups == 5 && moved);
        JAGE_CHECK(s.run("play.stop").ok);
    }
    for (std::size_t i = 0; i < held[0].size() && i < held[1].size(); ++i) if (held[0][i] != held[1][i]) std::printf("    first Play %s, second %s\n", held[0][i].c_str(), held[1][i].c_str());
    JAGE_CHECK(held[0] == held[1] && console_count(s, "not a component type") == 0);
    // a component that came to the scripts and the scene after the last compile
    std::string code;
    JAGE_CHECK(p::read_text(p::join(root, "source/Game.cs"), code) && p::write_text(p::join(root, "source/Late.cs"), "using Jage;\nnamespace Fresh { [Component(\"FreshLate\")] public partial struct FreshLate { public float rate = 3f; public FreshLate() {} } }\n"));
    JAGE_CHECK(s.active() != nullptr && s.run("entity.create", obj({{"name", j::Value("Late")}})).ok);
    if (s.active() == nullptr || s.active()->doc->find(s.primary()) == nullptr) return;
    s.active()->doc->find(s.primary())->components["FreshLate"] = obj({{"rate", j::Value(5.0)}});
    JAGE_CHECK(s.run("play.start").ok && holders(s, "FreshLate") == 1 && holders(s, "Hero") == 1);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Replaying tests/play.input.json on the 2d template wins in Editor Play Mode with the exact same world hash as standalone jage play.
JAGE_TEST(play_code, the_2d_template_wins_from_recorded_keys_with_matching_editor_and_player_world_hash) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const jage::test::TempDir root_dir("play-code-2d-hash", false);
    const std::string root = p::join(root_dir.path(), "LanternRun");
    std::string error;
    JAGE_CHECK(ed::new_project(root, "LanternRun", "2d", error));
    const std::string script_path = p::join(root, "tests/play.input.json");
    std::string script_text;
    j::Value script_val;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(script_path, script_text) && j::parse(script_text, script_val, perr) && script_val.type() == j::Type::Array);
    if (script_val.type() != j::Type::Array) return;

    struct KeyEv { int frame = 0; p::Key key = p::Key::Unknown; bool down = false; };
    std::vector<KeyEv> key_evs;
    for (const j::Value& row : script_val.as_array()) {
        if (row.type() != j::Type::Object) continue;
        const j::Value* f = row.find("frame");
        if (f == nullptr || !f->is_number()) continue;
        const j::Value* down = row.find("down");
        const j::Value* up = row.find("up");
        const j::Value* kv = down != nullptr ? down : up;
        if (kv == nullptr || kv->type() != j::Type::String) continue;
        const std::string& nm = kv->as_string();
        const std::uint32_t code = jage::scripting::api().input_key_named(nm.data(), static_cast<std::uint32_t>(nm.size()));
        JAGE_CHECK(code != 0);
        if (code != 0) key_evs.push_back({static_cast<int>(f->as_int()), static_cast<p::Key>(code), down != nullptr});
    }

    // 1. Standalone jage play (headless, 180 frames at 60 Hz with tests/play.input.json).
    const std::string_view play_args[] = {"play", root, "--headless", "--frames", "180", "--fixed-hz", "60", "--input", script_path, "--fail-on", "warning", "--json"};
    p::ProcessResult pr;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, play_args, pr, root));
    if (pr.exit_code != 0) std::printf("    player failed (%d):\n%s\n%s\n", pr.exit_code, pr.stdout_text.c_str(), pr.stderr_text.c_str());
    JAGE_CHECK(pr.exit_code == 0);
    const std::size_t jpos = pr.stdout_text.find('{');
    j::Value pjson;
    JAGE_CHECK(jpos != std::string::npos && j::parse(pr.stdout_text.substr(jpos), pjson, perr));
    const j::Value* phash_v = pjson.find("world_hash");
    JAGE_CHECK(phash_v != nullptr && phash_v->type() == j::Type::String && !phash_v->as_string().empty());
    const std::string player_hash = phash_v != nullptr && phash_v->type() == j::Type::String ? phash_v->as_string() : std::string();

    // 2. Editor Play Mode with the exact same recorded keys and 180 exact simulation steps at 60 Hz.
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult started = s.run("play.start");
    if (!started.ok) std::printf("    play.start failed: %s\n", started.error.c_str());
    JAGE_CHECK(started.ok && s.playing() && s.world() != nullptr);
    if (!s.playing() || s.world() == nullptr) { s.shutdown(); return; }
    JAGE_CHECK(s.run("play.pause").ok);

    std::vector<p::Event> events;
    for (int f = 1; f <= 180; ++f) {
        for (const KeyEv& ev : key_evs) if (ev.frame == f) p::inject_key(p::WindowId{0}, ev.key, ev.down);
        events.clear();
        (void)p::poll_events(events);
        JAGE_CHECK(s.run("play.step").ok);
        s.tick(0.0f);
    }
    for (const KeyEv& ev : key_evs) p::inject_key(p::WindowId{0}, ev.key, false);
    events.clear();
    (void)p::poll_events(events);

    int collected = 0, won = 0;
    if (const jage::schema::Type* htype = jage::schema::find_type("Hero")) {
        jage::ecs::Query q(*s.world(), jage::ecs::QueryDesc{{htype->hash}, {}, {}, {}, true});
        for (const jage::ecs::ChunkView& ch : q.chunks()) {
            if (ch.count == 0) continue;
            const auto* bytes = static_cast<const std::byte*>(ch.column_read(htype->hash));
            if (bytes != nullptr) {
                for (const jage::schema::Field& fld : htype->fields) {
                    if (fld.name == "collected") std::memcpy(&collected, bytes + fld.offset, sizeof(int));
                    else if (fld.name == "won") std::memcpy(&won, bytes + fld.offset, sizeof(int));
                }
            }
        }
    }
    const std::string editor_hash = jage::ecs::hash_text(jage::ecs::world_hash(*s.world()));
    std::printf("    2d parity: collected=%d won=%d editor=%s player=%s\n", collected, won, editor_hash.c_str(), player_hash.c_str());
    JAGE_CHECK(collected == 5 && won == 1);
    JAGE_CHECK(!player_hash.empty() && editor_hash == player_hash);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// A window waits for those types in a step of the start: at the first Play, and at one that brings a new type while the last game's code is still unloaded.
JAGE_TEST(play_code, a_windows_play_waits_for_the_types_of_its_scene_in_a_step_that_cancel_ends) {
    const jage::test::TempDir root_dir("play-code-types", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    const auto write_game = [&](std::string_view more) {
        return p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Waits.Game))]\nnamespace Waits {\n"
            "[Component(\"WaitsSpin\")] public partial struct WaitsSpin { public float rate = 3f; public WaitsSpin() {} }\n" + std::string(more) +
            "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n");
    };
    JAGE_CHECK(write_game(""));
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
        doc.create("Spinner", {}).components["WaitsSpin"] = obj({{"rate", j::Value(5.0)}});
        JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(jage::schema::find_type("WaitsSpin") == nullptr && s.run("play.start").ok);
    until([&] { return s.play_frames() > 0; });
    JAGE_CHECK(holders(s, "WaitsSpin") == 1 && console_count(s, "start of Play: loading the types of the game's components") == 1);
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves());
        // the types of the first Play stay known: only a new one is lacking
        JAGE_CHECK(jage::schema::find_type("WaitsSpin") != nullptr && write_game("[Component(\"WaitsTurn\")] public partial struct WaitsTurn { public float speed = 2f; public WaitsTurn() {} }\n"));
        JAGE_CHECK(s.active() != nullptr && s.run("entity.create", obj({{"name", j::Value("Turner")}})).ok);
        if (s.active() == nullptr || s.active()->doc->find(s.primary()) == nullptr) return;
        s.active()->doc->find(s.primary())->components["WaitsTurn"] = obj({{"speed", j::Value(7.0)}});
        const auto waits_for_code = [&] {
            JAGE_CHECK(s.run("play.start").ok);
            until([&] { return s.playing() || s.play_start_step() == "unloading the last game's code"; });
            for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(0.016f));
            return !s.playing() && s.play_starting() && jage::schema::find_type("WaitsTurn") == nullptr;
        };
        JAGE_CHECK(waits_for_code());
        JAGE_CHECK(s.run("play.stop").ok && !s.play_starting() && s.play_refusal().find("cancelled: unloading the last game's code") != std::string::npos);
        JAGE_CHECK(waits_for_code());
    }
    until([&] { return s.playing() && s.play_frames() > 0; });
    JAGE_CHECK(holders(s, "WaitsSpin") == 1 && holders(s, "WaitsTurn") == 1 && console_count(s, "not a component type") == 0);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Debug Code of the Play menu: Play, script.build and the types of Edit Mode take the project's Debug code, the choice stays with the project, and a
// running game keeps the code it started with.
JAGE_TEST(play_code, a_project_with_debug_code_chosen_plays_it_until_the_choice_is_taken_back) {
    const jage::test::TempDir root_dir("play-code-debug", false), bare_dir("play-code-bare", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Asserting.cs"),
                             "using System.Diagnostics;\nusing Jage;\n[assembly: GameSystem(typeof(PlayCode.Asserting))]\nnamespace PlayCode { public sealed class Asserting : ISystem {\n"
                             "    public void Declare(SystemBuilder b) => b.Name(\"asserting\");\n"
                             "    public void OnUpdate(ref SystemContext ctx) => Debug.Assert(ctx.DeltaTime < 0, \"time goes back\");\n} }\n"));
    const auto member = [](const ed::CommandResult& r, std::string_view key) {
        const j::Value* v = r.ok ? r.value.find(key) : nullptr;
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    };
    const auto open = [&](ed::Session& s, const std::string& folder) {
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(folder)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    };
    const auto shown = [](ed::Session& s) {
        for (const jage::ui::MenuItem& m : ed::menu_items(s, ed::DockLayout{}, "Play", {})) if (m.name == "play.debug_code") return m;
        JAGE_CHECK(false);
        return jage::ui::MenuItem{};
    };
    {
        ed::Session s;
        open(s, root);
        JAGE_CHECK(!s.debug_code && member(s.run("play.status"), "code") == "release" && shown(s).enabled && !shown(s).checked && shown(s).text == "Debug Code");
        JAGE_CHECK(member(s.run("play.debug_code"), "code") == "debug" && s.debug_code && shown(s).checked);
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.playing() && jage::scripting::running_code().debug && console_line(s, "compiled ").find("/csharp/out-debug/PlayCode/Debug/net10.0/PlayCode.dll") != std::string::npos);
        JAGE_CHECK(member(s.run("play.status"), "code") == "debug" && console_count(s, "this Play runs Debug code") == 1);
        // a failed assertion of the game stops its system: the editor and its Play go on
        for (int i = 0; i < 10; ++i) s.tick(1.0f / 60.0f);
        JAGE_CHECK(s.playing() && console_count(s, "asserting threw and is stopped: Jage.Hosting.AssertionFailed: Assertion failed: time goes back") == 1);
        const ed::CommandResult back = s.run("play.debug_code", obj({{"enabled", j::Value(false)}}));
        JAGE_CHECK(!back.ok && back.error.find("stop play mode first") != std::string::npos && s.debug_code && !shown(s).enabled);
        JAGE_CHECK(s.run("play.debug_code", obj({{"enabled", j::Value(true)}})).ok && s.run("play.stop").ok);
        const ed::CommandResult built = s.run("script.build");
        JAGE_CHECK(member(built, "code") == "debug" && member(built, "assembly").find("/csharp/out-debug/") != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(root, "cache/code/csharp/out")));
        s.shutdown();
    }
    {
        ed::Session s;
        open(s, root);
        JAGE_CHECK(s.debug_code && s.edit_schema_assemblies().size() == 1 && s.edit_schema_assemblies()[0].find("/csharp/out-debug/") != std::string::npos);
        JAGE_CHECK(member(s.run("play.debug_code", obj({{"enabled", j::Value(false)}})), "code") == "release");
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && s.playing() && !jage::scripting::running_code().debug && console_line(s, "compiled ").find("/csharp/out/PlayCode/Release/net10.0/PlayCode.dll") != std::string::npos);
        for (int i = 0; i < 10; ++i) s.tick(1.0f / 60.0f);
        JAGE_CHECK(console_count(s, "Assertion failed") == 0 && s.run("play.stop").ok);
        s.shutdown();
    }
    {
        // a session that compiles nothing reads the newest output, whoever wrote it, and the other kind when its own is missing
        jage::scripting::CodeBuild build;
        jage::scripting::CodeResult built;
        build.project = root;
        build.debug = build.force = true;
        JAGE_CHECK(jage::scripting::build_project_code(build, built, error));
        ed::Session s;
        open(s, root);
        JAGE_CHECK(!s.debug_code && s.edit_schema_assemblies().size() == 1 && s.edit_schema_assemblies()[0].find("/csharp/out-debug/") != std::string::npos);
        s.shutdown();
        build.debug = false;
        JAGE_CHECK(jage::scripting::build_project_code(build, built, error));
        ed::Session after;
        open(after, root);
        JAGE_CHECK(after.edit_schema_assemblies().size() == 1 && after.edit_schema_assemblies()[0].find("/csharp/out/") != std::string::npos);
        after.shutdown();
    }
    // the choice is the project's: another one starts with Release code, and one without C# has nothing to choose
    JAGE_CHECK(jage::scene::Project::create(bare_dir.path(), "Bare", error));
    ed::Session s;
    open(s, bare_dir.path());
    const ed::CommandResult none = s.run("play.debug_code");
    JAGE_CHECK(!s.debug_code && !none.ok && none.error == "the project has no C#");
    // a choice from before its C# went can be taken back
    s.debug_code = true;
    JAGE_CHECK(member(s.run("play.status"), "code") == "release" && s.run("play.debug_code", obj({{"enabled", j::Value(false)}})).ok && !s.debug_code);
    s.shutdown();
}

// Play in a running editor compiles off the frame thread behind a toolbar row with Cancel; it starts at a frame boundary as a pressed Play.
JAGE_TEST(play_code, play_in_a_running_editor_compiles_behind_a_cancel_and_starts_at_the_next_frame) {
    const jage::test::TempDir root_dir("play-code-app", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.open_project(root, error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    const auto frames_until = [&](auto done) {
        const jage::test::HangDeadline wait(300);
        while (!done() && wait.open()) { if (!app.frame(0.016f)) return false; p::sleep_ns(10'000'000); }
        return done();
    };
    const auto find = [&](std::string_view name) { return app.main_window().doc->root().find(name); };
    // the press returns at once with the compile's operation; the toolbar shows it with Cancel, Play is disabled and a second press refused
    ed::CommandResult r = s.run("play.start");
    JAGE_CHECK(r.ok && r.value.find("building") != nullptr && r.value.find("operation") != nullptr && s.play_build() != 0 && !s.playing());
    JAGE_CHECK(app.frame(0.016f));
    jage::ui::Element* cancel = find("play-compiling-cancel");
    JAGE_CHECK(cancel != nullptr && cancel->on_click && find("play-compiling") != nullptr && find("play-toggle") != nullptr && !find("play-toggle")->enabled());
    JAGE_CHECK(!s.run("play.start").ok);
    const ed::CommandResult status = s.run("play.status");
    const j::Value* compiling = status.value.find("compiling");
    JAGE_CHECK(compiling != nullptr && compiling->as_uint() == s.play_build());
    if (cancel != nullptr && cancel->on_click) cancel->on_click(*cancel);
    JAGE_CHECK(frames_until([&] { return s.play_build() == 0; }));
    JAGE_CHECK(!s.playing() && s.play_refusal().find("cancelled") != std::string::npos && find("play-compiling") == nullptr);
    // closing the project ends the compile, and Play does not start when the project is open again
    JAGE_CHECK(s.run("play.start").ok);
    const std::uint64_t closed = s.play_build();
    JAGE_CHECK(closed != 0 && s.run("project.close").ok && s.play_build() == 0);
    jage::platform::OperationState o;
    JAGE_CHECK(s.operations().wait(closed, 60'000, o) && o.stage == jage::platform::OperationState::Stage::Cancelled);
    JAGE_CHECK(app.frame(0.016f) && app.open_project(root, error) && frames_until([&] { return s.has_project(); }));
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(!s.playing() && s.play_refusal().find("the project was closed") != std::string::npos);
    // Play with wait over MCP answers once play mode started; the frame thread runs on, and the compile's end waits behind an idle frame of 0.5 s
    ed::McpServer mcp(s);
    const std::string call = R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"play.start","arguments":{"wait":true}}})";
    JAGE_CHECK(mcp.handle(call).empty() && s.play_build() != 0);
    JAGE_CHECK(s.operations().wait(s.play_build(), 300'000, o) && o.stage == jage::platform::OperationState::Stage::Succeeded);
    std::vector<std::string> answers;
    {
        const jage::test::HangDeadline wait(60);
        while (!(s.playing() && s.play_frames() > 0) && wait.open()) {
            JAGE_CHECK(app.frame(0.5f));
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
        }
    }
    // the first stepped frame was capped at 0.1 s, and the game's Setup and first step saw the Game View's size (its tab unshown: the project's)
    const std::uint64_t first_steps = s.simulation() != nullptr ? s.simulation()->step() : 0;
    std::printf("    first stepped frame: %llu steps at %u Hz\n", static_cast<unsigned long long>(first_steps), s.sim_base_hz);
    JAGE_CHECK(s.playing() && first_steps > 0 && first_steps <= static_cast<std::uint64_t>(std::ceil(0.1 * s.sim_base_hz)) + 1);
    JAGE_CHECK(answers.size() == 1 && answers[0].find("\"id\":7") != std::string::npos && answers[0].find("entities") != std::string::npos && answers[0].find("\"isError\":false") != std::string::npos);
    const bool picture = jage::test::require_native_backend("Play's time to the first Game View picture in the console");
    const auto stepped = [&](bool first, std::size_t count) {
        const char* const line = first ? "start: play-first " : "start: play-again ";
        const bool ran = frames_until([&] { return s.playing() && s.play_frames() > 0 && (!picture || console_count(s, line) == count); });
        if (picture) std::printf("    %s\n", console_line(s, line).c_str());
        return ran && s.play_first() == first;
    };
    JAGE_CHECK(stepped(true, 1));
    std::uint32_t game_width = 0, game_height = 0;
    float game_scale = 1;
    ed::game_view(s).target_size(game_width, game_height, game_scale);
    const std::string size = std::to_string(game_width) + "x" + std::to_string(game_height);
    std::printf("    %s; %s; the Game View %s\n", console_line(s, "setup screen ").c_str(), console_line(s, "first step screen ").c_str(), size.c_str());
    JAGE_CHECK(game_width > 0 && console_count(s, "setup screen " + size) == 1 && console_count(s, "first step screen " + size) == 1);
    JAGE_CHECK(console_count(s, "compiled ") == 1 && jage::scripting::running_code().kind == jage::scripting::CodeKind::Hash);
    JAGE_CHECK(s.run("play.stop").ok && app.frame(0.016f));
    // nothing changed: the code is reused and the line is play-again
    JAGE_CHECK(s.run("play.start").ok);
    JAGE_CHECK(stepped(false, 1));
    JAGE_CHECK(console_count(s, "reused ") == 1);
    if (picture) JAGE_CHECK(console_count(s, "start: play-first ") == 1);
    JAGE_CHECK(s.run("play.stop").ok && app.frame(0.016f));
    // an edit compiles again: play-first, not the session's count
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), game_source("public const int Value = 2;")));
    JAGE_CHECK(s.run("play.start").ok);
    JAGE_CHECK(stepped(true, 2));
    JAGE_CHECK(console_count(s, "compiled ") == 2);
    if (picture) JAGE_CHECK(console_count(s, "start: play-again ") == 1);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Bug: the runtime's start and the read and the compile of the game's assembly stood on the window's thread, method by method inside Setup.
JAGE_TEST(play_code, a_window_prepares_the_games_code_beside_the_frame_and_its_setup_compiles_nothing) {
    const jage::test::TempDir root_dir("play-code-prepared", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "#pragma warning disable CA2255\nusing Jage;\nusing System.Runtime;\n[assembly: Jage.Game(typeof(Ready.Game))]\nnamespace Ready {\n"
        "public static class Once { public static int Module; [System.Runtime.CompilerServices.ModuleInitializer] internal static void Enter() => Module = System.Environment.CurrentManagedThreadId; }\n"
        "public static class Lazy { public static readonly int Thread = System.Environment.CurrentManagedThreadId; }\n"
        "public static class Work {\n"
        " [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)] public static int One(int x) => x * 3 + Two(x);\n"
        " [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)] private static int Two(int x) => x ^ 5; }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {\n"
        " int here = System.Environment.CurrentManagedThreadId; Log.Info(\"ready\", $\"initialised on this thread: {Once.Module == here} {Lazy.Thread == here}\");\n"
        " JitInfo.GetCompiledMethodCount(true); long before = JitInfo.GetCompiledMethodCount(true); int got = Work.One(7); long after = JitInfo.GetCompiledMethodCount(true);\n"
        " Log.Info(\"ready\", $\"setup compiled {after - before} methods, got {got}\"); } }\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    const auto prepares = [&] { return s.play_start_step() == "preparing the game's code" || s.play_frames() > 0; };
    struct Held { Held() { jage::scripting::hold_assembly_preparation(true); } ~Held() { jage::scripting::hold_assembly_preparation(false); } };
    for (int play = 0; play < 2; ++play) {
        {
            const Held held;
            JAGE_CHECK(s.run("play.start").ok);
            until(prepares);
            for (int i = 0; i < 30; ++i) JAGE_CHECK(app.frame(0.016f));
            JAGE_CHECK(s.playing() && s.code_preparing() && s.play_frames() == 0 && console_count(s, "setup compiled") == 0);
            // the first start ends here: nothing of it is left for the next
            if (play == 0) JAGE_CHECK(s.run("play.stop").ok);
        }
        if (play == 1) until([&] { return s.play_frames() > 0; });
    }
    std::printf("    %s\n", console_line(s, "setup compiled").c_str());
    JAGE_CHECK(s.playing() && console_count(s, "setup compiled 0 methods, got 23") == 1);
    JAGE_CHECK(console_count(s, "initialised on this thread: True True") == 1);  // the game's code runs on the thread that plays only
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Bug: the thread that started .NET counted as the script thread. An editor starts it on a job, so its first Play refused every render object and
// Stop ended the process.
JAGE_TEST(play_code, a_play_owns_its_render_objects_when_another_thread_started_the_runtime) {
    const jage::test::TempDir root_dir("play-code-owner", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\nusing Jage.Rendering;\n[assembly: Jage.Game(typeof(Owner.Game))]\nnamespace Owner {\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) { _ = new Mesh(); _ = new Material(); Log.Info(\"owner\", \"the setup made a mesh and a material\"); game.Add(new First()); } }\n"
        "public sealed class First : ISystem { private int _steps;\n public void Declare(SystemBuilder b) => b.Name(\"Owner.first\").Doc(\"asks for a capture\");\n"
        " public void OnUpdate(ref SystemContext ctx) { if (++_steps != 1) return; Screen.Capture(_ => Log.Info(\"owner\", \"captured\")); Log.Info(\"owner\", \"a step asked for a capture\"); } }\n}\n"));
    // the thread that started the runtime lives on, so no other thread takes its managed id
    struct Starter {
        std::atomic<int> state{0};
        std::thread thread{[this] {
            std::string why;
            const bool ok = jage::scripting::clr_start(jage::scripting::default_gc_profile(), why) && jage::scripting::managed_control(JAGE_CONTROL_RENDER_ADOPT) == 0;
            state.store(ok ? 1 : 2);
            while (state.load() != 3) p::sleep_ns(1'000'000);
        }};
        ~Starter() { while (state.load() == 0) p::sleep_ns(1'000'000); state.store(3); thread.join(); }
    } starter;
    const jage::test::HangDeadline wait(300);
    while (starter.state.load() == 0 && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(starter.state.load() == 1);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    JAGE_CHECK(s.run("play.start").ok);
    while (s.play_frames() < 4 && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
    std::printf("    %s\n", console_line(s, "script thread").c_str());
    JAGE_CHECK(console_count(s, "the setup made a mesh and a material") == 1 && console_count(s, "a step asked for a capture") == 1);
    JAGE_CHECK(s.run("play.stop").ok && !s.playing() && app.frame(0.016f));
    JAGE_CHECK(console_count(s, "script thread") == 0 && console_count(s, "threw") == 0);
    s.shutdown();
}

// Bug: the first text of the game's Setup read every term file and every font of the project on the window's thread, 0.66 s in one frame of a real game.
JAGE_TEST(play_code, a_windows_play_reads_the_games_terms_and_fonts_beside_its_frames_and_the_setup_finds_them) {
    const jage::test::TempDir root_dir("play-code-texts", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Texts.Game))]\nnamespace Texts { public sealed class Game : IGame { public void Setup(GameSetup game) {\n"
        " var d = new Jage.UI.Document(400, 200); d.Load(\"<UI><Label name=\\\"a\\\" text=\\\"x\\\" style=\\\"font-family: 'PlayTexts'; font-size: 32px\\\"/><Label name=\\\"b\\\" text=\\\"x\\\" style=\\\"font-family: 'NoSuch'; font-size: 32px\\\"/></UI>\");\n"
        " d.Update(0); float Wide(string label) => d.Root.Find<Jage.UI.TextElement>(label)!.MeasureText(\"Hamburgefonstiv\").x; bool own = Wide(\"a\") != Wide(\"b\");\n"
        " LocalizationManager.Current.TryLocalize(\"Title\", out string title); Log.Info(\"texts\", $\"setup has its own font {own}, title {title}\"); d.Destroy();\n"
        " System.Threading.Thread.Sleep(20); game.Add(new First()); } }\npublic sealed class First : ISystem { public void Declare(SystemBuilder b) => b.Name(\"Texts.first\").Doc(\"the part of the setup\"); public void OnUpdate(ref SystemContext ctx) { } } }\n"));
    std::vector<std::uint8_t> ttf;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf));
    for (const char* folder : {"assets/fonts", "localization"}) JAGE_CHECK(p::create_directories(p::join(root, folder)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/fonts/PlayTexts.ttf"), ttf));
    JAGE_CHECK(p::write_text(p::join(root, "localization/source.json"), R"({"format": "jage-localization", "name": "main", "base_language": "en", "languages": [{"code": "en", "name": "English", "native_name": "English"}], "terms": {"Title": {"type": "text"}}})"));
    JAGE_CHECK(p::write_text(p::join(root, "localization/en.json"), R"({"format": "jage-language", "code": "en", "terms": {"Title": {"value": "Beside"}}})"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    std::size_t read_here = 0;
    std::int64_t part = 0;  // the setup's part that ends with its system
    const auto frame = [&] {
        jage::core::reset();
        { JAGE_PROFILE_ZONE("test.frame", "test"); JAGE_CHECK(app.frame(0.016f)); }
        const auto shot = jage::core::capture();
        for (const auto& t : shot.zones) if (t.name == "test.frame")
            for (const auto& z : shot.zones) read_here += (z.name == "ui.font_read" || z.name == "localization.read") && z.thread == t.thread && z.start >= t.start && z.end <= t.end ? 1u : 0u;
        for (const auto& z : shot.zones) if (z.name == "Texts.first") part = std::max<std::int64_t>(part, z.end - z.start);
        p::sleep_ns(5'000'000);
    };
    const auto until = [&](const auto& done) { while (!done() && wait.open()) frame(); };
    const auto ran = [&] { return console_count(s, "setup has its own font") != 0; };
    struct Held { Held() { jage::scripting::bindings::hold_project_text_reads(true); } ~Held() { jage::scripting::bindings::hold_project_text_reads(false); } };
    {
        const Held held;
        JAGE_CHECK(s.run("play.start").ok);
        until([&] { return s.play_start_step() == "reading the texts and fonts" || ran(); });
        for (int i = 0; i < 30; ++i) frame();
        JAGE_CHECK(s.playing() && s.texts_loading() && s.play_frames() == 0 && !ran());
        // a Play stopped meanwhile leaves none of it behind
        JAGE_CHECK(s.run("play.stop").ok && s.run("play.start").ok);
        until([&] { return s.play_start_step() == "reading the texts and fonts" || ran(); });
    }
    until([&] { return ran() && s.play_frames() > 2; });
    JAGE_CHECK(s.run("play.stop").ok);
    // the second Play has its fonts and the Game View its canvases: its frames wait for the terms no more than the first's
    bool stood = false;
    {
        const Held held;
        std::atomic<int> drawn{0};
        std::atomic<bool> over{false};
        std::thread watchdog([&] {
            for (int seen = -1; !over.load(); p::sleep_ns(5'000'000'000)) if (const int now = drawn.load(); std::exchange(seen, now) == now) { jage::scripting::bindings::hold_project_text_reads(false); break; }
        });
        JAGE_CHECK(s.run("play.start").ok);
        until([&] { return s.play_start_step() == "reading the texts and fonts" || console_count(s, "setup has its own font") > 1; });
        for (int i = 0; i < 30; ++i) { frame(); ++drawn; }
        stood = !s.texts_loading();
        over = true;
        watchdog.join();
    }
    until([&] { return console_count(s, "setup has its own font") > 1; });
    JAGE_CHECK(!stood);
    std::printf("    %s; %zu reads of terms or fonts on the window's thread\n", console_line(s, "setup has its own font").c_str(), read_here);
    JAGE_CHECK(console_count(s, "setup has its own font True, title Beside") == 2 && read_here == 0);
    std::printf("    the setup's part that ends with Texts.first: %.1f ms\n", static_cast<double>(part) * 1e-6);
    JAGE_CHECK(part >= 20'000'000);  // the setup sleeps that long before it adds the system
    JAGE_CHECK(s.run("play.stop").ok);
    // the view of the scene binds them again once the play is over, and a font the project gets then is one more read beside the frames
    if (jage::test::require_native_backend("the Scene view binding the terms and fonts again after Stop")) {
        const std::uint64_t came = s.texts_revision();
        until([&] { return s.texts_revision() != came && !s.view_texts_loading(); });
        JAGE_CHECK(s.texts_revision() != came && !s.view_texts_loading() && read_here == 0);
    }
    s.shutdown();
}

// Bug: Stop collected the game's code on the window's thread, up to 2 s while a task of the game still ran. A job does it, and the next Play waits
// for it in a step of its start.
JAGE_TEST(play_code, a_stop_leaves_the_games_code_to_a_job_and_the_next_play_waits_for_it_in_a_step) {
    const jage::test::TempDir root_dir("play-code-leaves", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Leaves.Game))]\nnamespace Leaves {\n"
        "public static class Slow { public static void Run() { for (long end = System.Environment.TickCount64 + 600; System.Environment.TickCount64 < end;) System.Threading.Thread.Sleep(10); } }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) { System.Threading.ThreadPool.QueueUserWorkItem(_ => Slow.Run()); Log.Info(\"leaves\", \"the game enters\"); } }\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_frames() > 0; });
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok);
        JAGE_CHECK(!s.playing() && s.background_running("play-code-leaves"));
        std::printf("    %s\n", console_line(s, "play mode stopped").c_str());
        JAGE_CHECK(s.run("play.start").ok);
        until([&] { return s.play_start_step() == "unloading the last game's code" || (s.playing() && s.play_frames() > 0); });
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(s.playing() && s.play_frames() == 0 && console_count(s, "the game enters") == 1);
    }
    until([&] { return s.play_frames() > 0; });
    JAGE_CHECK(console_count(s, "the game enters") == 2 && !s.background_running("play-code-leaves"));
    // Cancel while that step waits, and the end of the session with the job running
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.run("play.start").ok);
        until([&] { return s.play_start_step() == "unloading the last game's code" || (s.playing() && s.play_frames() > 0); });
        JAGE_CHECK(s.run("play.stop").ok && !s.playing() && s.background_running("play-code-leaves"));
    }
    s.shutdown();
    JAGE_CHECK(!s.background_running("play-code-leaves") && console_count(s, "was not collected") == 0);
}

// Code that left with a breakpoint in it held the editor for good once the debugger detached, and a Play under one stopped at no line: the code of a
// stopped game stays, the next Play waits, and both go on by themselves after the detach. The collection is held meanwhile: no frame waits for it.
JAGE_TEST(play_code, a_stop_keeps_the_code_under_a_debugger_and_the_next_play_waits_for_the_detach) {
    const jage::test::TempDir root_dir("play-code-debugger", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app.frame(0.016f)); };
    const auto status = [&](const char* key) {
        const ed::CommandResult r = s.run("play.status");
        const j::Value* v = r.ok ? r.value.find(key) : nullptr;
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_frames() > 0; });
    jage::scene::LocalId late;
    {
        const Held held;
        const jage::test::PretendedDebugger debugger;
        JAGE_CHECK(s.run("play.stop").ok && !s.playing() && !s.game_code_leaves() && jage::scripting::kept_code() != 0);
        JAGE_CHECK(console_count(s, "the game's code stays loaded while a debugger is attached. Detach it in your code editor: the next Play waits for that") == 1);
        // the editor stays usable: the script types come, a scene is edited and saved
        until([&] { return s.schema_work() == 0 && !s.edit_schemas().empty(); });
        JAGE_CHECK(!s.edit_schemas().empty() && s.run("entity.create", obj({{"name", j::Value("Made meanwhile")}})).ok && s.active()->dirty);
        ed::CommandResult saved = s.run("scene.save");
        (void)frames_until_answered(app, s, saved);
        JAGE_CHECK(saved.ok && !s.active()->dirty);
        JAGE_CHECK(s.run("play.start").ok);
        until([&] { return s.playing() || s.play_waits_for_debugger(); });
        frames(30);
        std::printf("    %s\n", s.play_note().c_str());
        JAGE_CHECK(!s.playing() && s.play_waits_for_debugger() && s.play_note() == "Play starts: waiting until the debugger is detached in your code editor" && status("starting") == s.play_note());
        JAGE_CHECK(console_count(s, "Play waits: a debugger is attached") == 1 && !s.run("play.start").ok && s.run("entity.create", obj({{"name", j::Value("Made while Play waits")}})).ok);
        // Cancel ends the wait, and a caller that waits for its Play hears what it waits for
        JAGE_CHECK(s.run("play.stop").ok && !s.play_waits_for_debugger() && s.play_refusal() == "Play was cancelled: waiting until the debugger is detached in your code editor");
        ed::CommandResult asked = s.run("play.start", obj({{"wait", j::Value(true)}}));
        (void)frames_until_answered(app, s, asked);
        const j::Value* why = asked.ok ? asked.value.find("waits_for") : nullptr;
        JAGE_CHECK(why != nullptr && why->as_string() == "Play waits until the debugger is detached in your code editor" && !s.playing() && s.play_waits_for_debugger());
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Made before the detach")}})).ok);
        late = s.primary();
        frames(30);
        JAGE_CHECK(!s.playing() && jage::scripting::kept_code() != 0);
    }
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), game_source("public Game() => Jage.Log.Info(\"playcode\", \"written while Play waited\");")));
    until([&] { return s.playing() && s.play_frames() > 0; });
    // the Play that comes runs the scripts and the scene as they are at the detach, and the old code is gone before
    JAGE_CHECK(s.playing() && console_count(s, "written while Play waited") == 1 && s.world() != nullptr && s.world()->alive(s.play_entity(late)));
    JAGE_CHECK(jage::scripting::kept_code() == 0 && !s.background_running("kept-code-leaves") && console_count(s, "was not collected") == 0);
    // one that attached to the running game holds nothing until the next Stop
    jage::test::pretend_debugger(true);
    frames(10);
    JAGE_CHECK(s.playing() && s.run("play.stop").ok);
    jage::test::pretend_debugger(false);
    until([&] { return s.schema_work() == 0 && jage::scripting::kept_code() == 0 && !s.background_running("kept-code-leaves"); });
    // multiplayer play runs no C# and waits for nothing
    {
        const jage::test::PretendedDebugger debugger;
        JAGE_CHECK(s.run("net.play", obj({{"clients", j::Value(1.0)}})).ok);
        until([&] { return s.playing() || s.play_waits_for_debugger(); });
        JAGE_CHECK(s.playing() && s.run("play.stop").ok);
    }
    until([&] { return jage::scripting::kept_code() == 0 && !s.background_running("kept-code-leaves"); });
    s.shutdown();
}

// The project and the editor close under a debugger as they do without: no wait, and the unsaved scene has its recovery copy.
JAGE_TEST(play_code, a_project_and_the_editor_close_under_a_debugger_and_an_unsaved_scene_is_kept) {
    const jage::test::TempDir root_dir("play-code-debugger-ends", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    s.autosave_quiet_seconds = 1e6f;  // the end alone writes the copy
    {
        ed::EditorApp app(s, true);
        s.open_world_in_background = true;
        JAGE_CHECK(app.init(error));
        const jage::test::HangDeadline wait(300);
        const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
        const auto plays = [&] {
            JAGE_CHECK(app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr) && s.run("play.start").ok);
            until([&] { return s.playing() && s.play_frames() > 0; });
            return s.playing();
        };
        JAGE_CHECK(plays());
        const jage::test::PretendedDebugger debugger;
        JAGE_CHECK(s.run("project.close").ok && !s.has_project() && !s.playing() && jage::scripting::kept_code() != 0);
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(0.016f));
        jage::test::pretend_debugger(false);
        JAGE_CHECK(plays());
        jage::test::pretend_debugger(true);
        JAGE_CHECK(s.run("play.stop").ok && jage::scripting::kept_code() != 0 && s.run("entity.create", obj({{"name", j::Value("Unsaved")}})).ok && s.active()->dirty);
        s.end_session();
        s.shutdown();
    }
    std::printf("    %s\n", s.recovery_note().c_str());
    JAGE_CHECK(console_count(s, "the session ended with unsaved edits: a recovery copy was written") == 1);
    (void)jage::scripting::let_kept_code_go();
}

// Bug: Edit Mode systems ran again before the memory of the stopped game was freed, so an array of theirs read and wrote a freed slot.
JAGE_TEST(play_code, no_edit_mode_system_starts_before_the_stopped_games_memory_is_freed) {
    if (!jage::test::require_native_backend("the scene view's edit systems")) return;
    const jage::test::TempDir root_dir("play-code-keeps", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    // every update fills new blocks of the size the arrays' versions lie in, so a freed one is soon written over
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using System.Collections.Generic;\nusing Jage;\nusing Jage.Collections;\n"
        "[assembly: Jage.Game(typeof(Keeps.Game))]\n[assembly: Jage.EditModeSetup(typeof(Keeps.Look))]\nnamespace Keeps {\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n"
        "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Keep()); }\n"
        "public sealed class Keep : ISystem {\n    private NativeArray<int> _kept;\n    private readonly List<NativeArray<byte>> _more = new List<NativeArray<byte>>();\n"
        "    public void Declare(SystemBuilder b) => b.Name(\"keeps\").Group(SystemGroup.LateSimulation);\n"
        "    public void OnCreate(World world) { _kept = new NativeArray<int>(4, Allocator.Persistent); for (int i = 0; i < 4; ++i) _kept[i] = 40 + i; }\n"
        "    public void OnDestroy() { _kept.Dispose(); for (int i = 0; i < _more.Count; ++i) { var a = _more[i]; a.Dispose(); } }\n"
        "    public void OnUpdate(ref SystemContext ctx) {\n"
        "        for (int i = 0; i < 256; ++i) { var a = new NativeArray<byte>(4096, Allocator.Persistent, false); a.AsSpan().Fill(255); _more.Add(a); }\n"
        "        for (int i = 0; i < 4; ++i) if (_kept[i] != 40 + i) throw new System.InvalidOperationException(\"the array was freed\");\n    }\n}\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    const auto picture = [&] {
        const ed::CommandResult r = s.run("viewport.render", obj({{"width", j::Value(64.0)}, {"height", j::Value(64.0)}, {"frames", j::Value(8.0)}}));
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
        const j::Value* systems = r.ok ? r.value.find("edit_systems") : nullptr;
        return systems != nullptr ? systems->as_string() : ed::edit_systems(s).state();
    };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_frames() > 0; });
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves());
        const std::string state = picture();
        std::printf("    while the last game's code leaves: %s\n", state.c_str());
        JAGE_CHECK(state == "waiting until the last game's code is unloaded" && s.game_code_leaves() && !ed::edit_systems(s).due());
    }
    until([&] { return !s.game_code_leaves(); });
    JAGE_CHECK(picture() == "running" && picture() == "running" && console_count(s, "is off in the Scene view") == 0);
    s.shutdown();
}

namespace {
// A game whose module initialiser makes an array, and a sum over it after every freed slot and block got another value.
constexpr const char* kEarlySource = "#pragma warning disable CA2255\nusing Jage;\nusing Jage.Collections;\n[assembly: Jage.Game(typeof(Early.Game))]\nnamespace Early {\n"
    "public static class Once {\n    private static NativeArray<int> s_kept;\n    private static readonly NativeArray<byte>[] s_more = new NativeArray<byte>[600];\n"
    "    [System.Runtime.CompilerServices.ModuleInitializer] internal static void Enter() {\n"
    "        s_kept = new NativeArray<int>(4, Allocator.Persistent); for (int i = 0; i < 4; ++i) s_kept[i] = 40 + i;\n        Log.Info(\"early\", \"modules entered\"); }\n"
    "    public static int Sum() {\n"
    "        for (int i = 0; i < s_more.Length; ++i) { s_more[i] = new NativeArray<byte>(4096, Allocator.Persistent, false); s_more[i].AsSpan().Fill(255); }\n"
    "        for (int i = 0; i < s_more.Length; ++i) s_more[i].Dispose();\n"
    "        int sum = 0; for (int i = 0; i < 4; ++i) sum += s_kept[i]; return sum; }\n}\n"
    "[SchemaStruct(\"EarlySum\"), InspectorWindow(\"Tools/Early\")]\npublic partial struct EarlySum { public int sum = 0; public EarlySum() {} [Button(\"Read\")] public void Read() { sum = Once.Sum(); } }\n"
    "public sealed class Game : IGame { public void Setup(GameSetup game) => game.Add(new Reads()); }\n"
    "public sealed class Reads : ISystem { private int _steps; public void Declare(SystemBuilder b) => b.Name(\"early.reads\");\n"
    " public void OnUpdate(ref SystemContext ctx) { if (++_steps == 2) Log.Info(\"early\", $\"the game reads {Once.Sum()}\"); } }\n}\n";
}  // namespace

// Bug: a second Play ran the game's module initialisers while the last game's code was unloaded, whose end freed the version of an array made there.
JAGE_TEST(play_code, a_second_play_enters_the_games_modules_once_the_last_games_code_is_unloaded) {
    const jage::test::TempDir root_dir("play-code-early", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), kEarlySource));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_frames() > 8; });
    JAGE_CHECK(console_count(s, "modules entered") == 1 && console_count(s, "the game reads 166") == 1);
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves() && s.run("play.start").ok);
        until([&] { return s.play_start_step() == "unloading the last game's code" || (s.playing() && s.play_frames() > 0); });
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(0.016f));
        std::printf("    modules entered while the last game's code leaves: %zu\n", console_count(s, "modules entered") - 1);
        JAGE_CHECK(s.playing() && s.play_frames() == 0 && console_count(s, "modules entered") == 1);
    }
    until([&] { return s.play_frames() > 8; });
    JAGE_CHECK(console_count(s, "modules entered") == 2 && console_count(s, "the game reads 166") == 2);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Bug: the script types loaded while the last game's code was unloaded, so an array of their module initialiser lost its version and a button read it.
JAGE_TEST(play_code, the_script_types_load_once_the_last_games_code_is_unloaded) {
    const jage::test::TempDir root_dir("play-code-early-types", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), kEarlySource));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    const auto read = [&] { return s.run("inspector.invoke", obj({{"window", j::Value("EarlySum")}, {"method", j::Value("Read")}})); };
    struct Held { Held() { jage::scripting::hold_code_collection(true); } ~Held() { jage::scripting::hold_code_collection(false); } };
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.play_frames() > 0; });
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves() && s.script_types_loading());
        for (int i = 0; i < 200; ++i) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
        // a load asked for meanwhile waits too and says so
        ed::CommandResult asked = s.run("script.schemas");
        (void)frames_until_answered(app, s, asked);
        const j::Value* why = asked.ok ? asked.value.find("reason") : nullptr;
        std::printf("    %s\n", why != nullptr ? why->as_string().c_str() : asked.error.c_str());
        JAGE_CHECK(why != nullptr && why->as_string().find("still being unloaded") != std::string::npos && !asked.value.find("loaded")->as_bool());
        JAGE_CHECK(s.game_code_leaves() && s.edit_schemas().empty() && console_count(s, "modules entered") == 1 && !read().ok);
    }
    until([&] { return !s.script_types_loading(); });
    const ed::CommandResult sum = read();
    if (!sum.ok) std::printf("    %s\n", sum.error.c_str());
    JAGE_CHECK(s.edit_schemas().size() == 1 && !s.game_code_leaves() && sum.ok && sum.value.find("value")->find("sum")->as_double() == 166);
    // Bug: with the built code gone in that wait nobody ended it, and the check of a world that waited for the types never ran.
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.playing() && s.play_frames() > 0; });
    {
        const Held held;
        JAGE_CHECK(s.run("play.stop").ok && s.game_code_leaves() && s.script_types_loading());
        JAGE_CHECK(s.prepare_world_open("absent", {}, error) && s.world_checking() && console_count(s, "world absent is not open") == 0);
        JAGE_CHECK(p::remove_file(jage::scripting::find_built_project_assembly(root)));
        JAGE_CHECK(s.run("script.schemas", obj({{"compile", j::Value(false)}})).ok);
        until([&] { return !s.script_types_loading(); });
        JAGE_CHECK(!s.script_types_loading() && s.game_code_leaves());
        until([&] { return !s.world_checking(); });
        JAGE_CHECK(console_count(s, "world absent is not open") == 1);
    }
    s.shutdown();
}

// Bug: a window loads named assemblies in a later tick, so a replay into play mode attached before the game's systems and was refused.
JAGE_TEST(play_code, a_replay_into_a_window_plays_the_projects_named_assemblies) {
    const jage::test::TempDir root_dir("play-code-replay", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    const std::string dll = p::join(root, "code/PlayCode.dll"), run_dir = p::join(root, "run");
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("play.start").ok);
        JAGE_CHECK(s.scripts() != nullptr && s.scripts()->units().size() == 1);
        std::vector<std::uint8_t> bytes;
        if (s.scripts() != nullptr && !s.scripts()->units().empty())
            JAGE_CHECK(p::read_file(s.scripts()->units()[0].path, bytes) && p::create_directories(p::join(root, "code")) && p::write_file(dll, bytes));
        JAGE_CHECK(s.run("play.stop").ok);
    }
    // the project names what it compiled and has no source of its own
    std::string text, named;
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && j::parse(text, doc, pe) && doc.type() == j::Type::Object);
    const auto section = [](const j::Value& of, const char* name) { return of.find(name) != nullptr ? *of.find(name) : obj({}); };
    j::Value settings = section(doc, "settings"), player = section(settings, "player");
    player.set("assemblies", j::Value(j::Array{j::Value("code/PlayCode.dll")}));
    settings.set("player", player);
    doc.set("settings", settings);
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(doc)) && p::remove_directory(p::join(root, "source")));
    const auto systems = [](ed::Session& s) { return s.simulation() != nullptr ? s.simulation()->systems().size() : std::size_t{0}; };
    std::size_t recorded = 0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("play.start").ok && s.run("run.record").ok);
        JAGE_CHECK(s.run("sim.step", obj({{"count", j::Value(5.0)}})).ok);
        recorded = systems(s);
        JAGE_CHECK(s.run("run.finish", obj({{"out", j::Value(run_dir)}})).ok && s.run("play.stop").ok);
    }
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    ed::CommandResult r = s.run("run.replay", obj({{"dir", j::Value(run_dir)}, {"play", j::Value(true)}}));
    JAGE_CHECK(r.ok && r.later && s.play_starting() && s.replay_waits());
    (void)frames_until_answered(app, s, r);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.playing() && s.replay() != nullptr && s.paused() && !s.code_preparing() && recorded != 0 && systems(s) == recorded);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Bug: a script made in an empty project never ran: its code named no game class, so its assembly had no entry and did not start.
JAGE_TEST(play_code, a_new_script_runs_on_play_in_a_project_without_a_game_class) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir root_dir("play-code-no-game", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "NoGame", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Turner")}})).ok);
    JAGE_CHECK(s.run("script.schemas").ok && s.run("entity.create", obj({{"name", j::Value("Top")}})).ok);
    const jage::scene::LocalId top = s.primary();
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("Turner")}})).ok);
    // Play starts, and the script's system has moved the value of its component
    const auto moves = [&] {
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        if (!r.ok || !s.playing() || s.scripts() == nullptr || s.scripts()->units().size() != 1) return false;
        for (int i = 0; i < 30; ++i) s.tick(1.0f / 60.0f);
        const jage::schema::Type* const type = jage::schema::find_type("Turner");
        const auto* const value = type != nullptr ? static_cast<const float*>(s.world()->get_read(s.play_entity(top), type->hash)) : nullptr;
        const bool moved = value != nullptr && *value > 0.0f;
        std::printf("    Turner.value %.3f after 30 frames\n", value != nullptr ? static_cast<double>(*value) : -1.0);
        return s.run("play.stop").ok && moved;
    };
    JAGE_CHECK(moves());
    // a system without the line that has it run is told once, by name, and the script beside it still runs
    JAGE_CHECK(p::write_text(p::join(root, "source/Idle.cs"), "using Jage;\npublic sealed class Idle : ISystem { public void Declare(SystemBuilder b) => b.Name(\"Idle\"); public void OnUpdate(ref SystemContext ctx) { } }\n"));
    // a behaviour goes onto an object and the Scene view's system is made by its setup: neither is told to add the line
    JAGE_CHECK(p::write_text(p::join(root, "source/Others.cs"), "using Jage;\n[assembly: EditModeSetup(typeof(Look))]\n"
        "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Drawn()); }\n"
        "public sealed class Drawn : ISystem { public void Declare(SystemBuilder b) => b.Name(\"Drawn\").Group(SystemGroup.Presentation); public void OnUpdate(ref SystemContext ctx) { } }\n"
        "public sealed class Door : IBehaviour {\n    public Entity HostEntity { get; private set; }\n    public void Attach(World world, Entity host) => HostEntity = host;\n"
        "    public void Declare(SystemBuilder b) => b.Name(\"Door\"); public void OnUpdate(ref SystemContext ctx) { }\n}\n"));
    JAGE_CHECK(moves() && console_count(s, "JAGE0023") == 1 && console_count(s, "add [assembly: Jage.GameSystem(typeof(Idle))]") == 1);
    // a game class no line names is refused with the line to add; with it the project's own class is the one that starts
    const std::string file = p::join(root, "source/Own.cs"), own = "public sealed class Own : IGame { public void Setup(GameSetup game) => Log.Info(\"playcode\", \"own setup ran\"); }\n";
    JAGE_CHECK(p::write_text(file, "using Jage;\n" + own));
    const ed::CommandResult refused = s.run("play.start");
    std::printf("    %s\n", refused.error.substr(0, 400).c_str());
    JAGE_CHECK(!refused.ok && !s.playing() && refused.error.find("JAGE0022") != std::string::npos && refused.error.find("add [assembly: Jage.Game(typeof(Own))]") != std::string::npos);
    JAGE_CHECK(p::write_text(file, "using Jage;\n[assembly: Jage.Game(typeof(Own))]\n" + own));
    JAGE_CHECK(moves() && console_count(s, "own setup ran") == 1 && console_count(s, "JAGE0023") == 1);
    s.shutdown();
}

// Bug: the component of a new C# script was no choice of Add Component until Build Scripts or the first Play.
JAGE_TEST(play_code, a_new_csharp_script_compiles_beside_the_frame_and_add_component_offers_it) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir root_dir("play-code-new-script", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "NewScripts", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr) && s.schema_build() == 0);
    std::vector<std::uint64_t> compiles;  // each compile for the Inspector once, in its order
    const jage::test::HangDeadline wait(300);
    const auto frame = [&] {
        JAGE_CHECK(app.frame(0.016f));
        if (const std::uint64_t id = s.schema_build(); id != 0 && (compiles.empty() || compiles.back() != id)) compiles.push_back(id);
        p::sleep_ns(5'000'000);
    };
    const auto settle = [&] {
        for (int quiet = 0; quiet < 3 && wait.open(); quiet = s.schema_work() == 0 ? quiet + 1 : 0) frame();
        return s.schema_work() == 0;
    };
    const auto add = [&](const char* name) { return s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value(name)}})).ok; };
    const auto known = [](const char* name) { return jage::schema::find_type(name) != nullptr; };
    // an editor nobody looks at compiles nothing by itself
    JAGE_CHECK(add("NewAlone") && settle() && compiles.empty() && !known("NewAlone"));
    s.auto_compile_schemas = true;
    // three in one go are one compile; two more while it runs are one more
    JAGE_CHECK(add("NewOne") && add("NewTwo") && add("NewThree"));
    frame();
    const bool runs = s.schema_build() != 0;
    JAGE_CHECK(runs);
    if (!runs) return;
    JAGE_CHECK(add("NewFour") && add("NewFive") && settle() && compiles.size() == 2);
    for (const char* name : {"NewAlone", "NewOne", "NewTwo", "NewThree", "NewFour", "NewFive"}) JAGE_CHECK(known(name));
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Top")}})).ok && s.run("component.add", obj({{"type", j::Value("NewFour")}})).ok);
    // code that does not compile: the compiler's words in one entry for two scripts, and the types of before stay
    const std::string broken = p::join(root, "source/Broken.cs");
    JAGE_CHECK(p::write_text(broken, "#error broken by hand\n") && add("NewSix"));
    frame();
    JAGE_CHECK(s.schema_build() != 0 && add("NewSeven") && settle() && compiles.size() == 4);
    std::printf("    %s\n", console_line(s, "broken by hand").substr(0, 300).c_str());
    JAGE_CHECK(console_count(s, "broken by hand") == 1 && console_line(s, "broken by hand").starts_with("the project's C# does not compile, the Inspector keeps the types"));
    JAGE_CHECK(known("NewOne") && !known("NewSix"));
    // Play pressed while it compiles, a script made during Play: both are offered after Stop
    JAGE_CHECK(p::remove_file(broken) && add("NewEight"));
    frame();
    JAGE_CHECK(s.schema_build() != 0 && s.run("play.start").ok && s.schema_build() == 0);
    while (s.play_frames() == 0 && wait.open()) frame();
    JAGE_CHECK(s.playing());
    const bool made_in_play = add("NewNine");
    JAGE_CHECK(s.run("play.stop").ok && settle() && known("NewSix") && known("NewSeven") && known("NewEight") && known("NewNine") == made_in_play);
    // Bug: a Play cancelled while it compiled had ended the compile of the new script, and its component never came
    JAGE_CHECK(add("NewTen"));
    frame();
    JAGE_CHECK(s.schema_build() != 0 && s.run("play.start").ok && s.schema_build() == 0 && s.play_build() != 0 && s.run("play.stop").ok);
    while (s.play_build() != 0 && wait.open()) frame();
    JAGE_CHECK(!s.playing() && s.play_refusal().starts_with("Play was cancelled") && !known("NewTen") && settle() && known("NewTen"));
    s.shutdown();
}

// Bug: run.record between the press of Play and the tick that loads the game's code kept the systems of a play without the game: nothing could play it back.
JAGE_TEST(play_code, a_recording_asked_for_as_a_play_starts_holds_the_games_systems_and_plays_back) {
    const jage::test::TempDir root_dir("play-code-record", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const jage::test::HangDeadline wait(300);
    const auto until = [&](const auto& done) { while (!done() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); } };
    const auto mode = [&] { const ed::CommandResult now = s.run("run.status"); return now.value.find("mode")->as_string() + (now.value.find("starting") != nullptr ? " starts" : ""); };
    const j::Value out = obj({{"out", j::Value(p::join(root, "run"))}}), playback = obj({{"dir", j::Value(p::join(root, "run"))}, {"play", j::Value(true)}});
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.playing(); });
    ed::CommandResult r = s.run("run.record");
    JAGE_CHECK(r.ok && r.later && mode() == "recording starts" && !s.run("run.finish", out).ok && !s.run("run.record").ok);
    (void)frames_until_answered(app, s, r);
    JAGE_CHECK(r.ok && r.value.find("first_step")->as_int() == 0 && mode() == "recording");
    until([&] { return s.simulation()->step() >= 5; });
    const std::size_t played = s.simulation()->systems().size();
    JAGE_CHECK(s.run("run.finish", out).ok && s.run("play.stop").ok);
    r = s.run("run.replay", playback);
    JAGE_CHECK(r.ok && r.later && mode() == "playback starts" && !s.run("run.seek", obj({{"step", j::Value(1.0)}})).ok);
    (void)frames_until_answered(app, s, r);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.replay() != nullptr && mode() == "playback" && s.paused() && s.simulation()->step() == 0 && s.simulation()->systems().size() == played);
    JAGE_CHECK(s.run("play.stop").ok);
    // Stop ends a playback that has not begun, and the next Play is the game's own
    r = s.run("run.replay", playback);
    JAGE_CHECK(r.ok && s.run("play.stop").ok);
    (void)frames_until_answered(app, s, r);
    JAGE_CHECK(!r.ok && r.error.find("cancelled") != std::string::npos && mode() == "none");
    JAGE_CHECK(s.run("play.start").ok);
    until([&] { return s.playing() && s.play_frames() > 0; });
    JAGE_CHECK(s.replay() == nullptr && !s.paused() && s.run("play.stop").ok);
    s.shutdown();
}

// Bug: Cancel on Play's row in the status bar while the C# compiled stopped the editor's tick: it compiled for ever, no autosave ran.
JAGE_TEST(play_code, cancel_of_the_play_row_during_the_compile_ends_the_start_while_the_editor_ticks_and_autosaves) {
    const jage::test::TempDir root_dir("play-code-row", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = s.open_world_in_background = true;
    s.autosave_quiet_seconds = 0.05f;
    JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const jage::test::HangDeadline wait(120);
    while (s.commands_wait() && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }  // with a job pool the scene is read beside the frames
    JAGE_CHECK(s.run("play.start").ok && s.play_build() != 0 && s.play_starting());
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Edited")}})).ok);
    const std::vector<ed::Session::RunningWork> rows = s.running_work();
    const auto play = std::find_if(rows.begin(), rows.end(), [](const ed::Session::RunningWork& w) { return w.title == "Play"; });
    JAGE_CHECK(play != rows.end() && s.cancel_work(play->id, error));
    while ((s.play_build() != 0 || console_count(s, "autosaved a recovery copy") == 0) && wait.open()) { s.tick(0.016f); p::sleep_ns(5'000'000); }
    JAGE_CHECK(s.play_build() == 0 && !s.play_starting() && !s.playing() && s.play_refusal().find("cancelled") != std::string::npos);
    JAGE_CHECK(console_count(s, "autosaved a recovery copy") == 1);
    s.shutdown();
}

// Bug: a compile that could not start left "Play starts" standing, which refused every later Play and which nothing but closing the project ended.
JAGE_TEST(play_code, a_play_whose_compile_cannot_start_says_why_and_the_next_press_starts) {
    const jage::test::TempDir root_dir("play-code-refused", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = s.open_world_in_background = true;
    JAGE_CHECK(s.open_project(root, error));
    const auto refused = [&](std::string_view why) {
        const ed::CommandResult r = s.run("play.start");
        std::printf("    %s\n", s.play_note().c_str());
        JAGE_CHECK(!r.ok && r.error.find(why) != std::string::npos && !s.play_starting() && s.play_build() == 0 && s.play_note().find(why) != std::string::npos);
    };
    JAGE_CHECK(!s.run("play.start").ok && !s.play_starting());  // no active scene: refused before the press counts
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const jage::test::HangDeadline wait(120);
    while (s.commands_wait() && wait.open()) { s.tick(0.016f); p::sleep_ns(1'000'000); }
    s.jage_program.clear();
    refused("is no jage");
    // the compile of an earlier Play still runs after the press waited for it
    s.jage_program = JAGE_CLI_BINARY;
    const std::uint64_t held = s.operations().start({"Held compile", p::ProgramClass::Engine, p::executable_path(), {"operation-hold"}, "play"}, error);
    JAGE_CHECK(held != 0);
    refused("\"Held compile\" is running");
    JAGE_CHECK(s.operations().cancel(held));
    JAGE_CHECK(s.run("play.start").ok && s.play_build() != 0 && s.run("play.stop").ok);
    while (s.play_build() != 0 && wait.open()) { s.tick(0.016f); p::sleep_ns(5'000'000); }
    JAGE_CHECK(s.play_build() == 0 && !s.play_starting());
    // the start's line names the parts of the code check
    JAGE_CHECK(s.run("play.start").ok);
    while (!s.playing() && s.play_starting() && wait.open()) { s.tick(0.016f); (void)s.start_ready_play(); p::sleep_ns(5'000'000); }
    std::printf("    %s\n", console_line(s, "code check: ").c_str());
    JAGE_CHECK(s.playing() && console_line(s, "code check: ").find(" files)") != std::string::npos && s.run("play.stop").ok);
    s.shutdown();
}

// Play starts once its compile's process has ended, so the next press meets none; a compile that the close of its project left ending goes first
JAGE_TEST(play_code, play_pressed_while_the_compile_before_still_ends_starts_after_it) {
    const jage::test::TempDir root_dir("play-code-ending", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = p::executable_path();
    s.install_console_sink();
    ed::EditorApp app(s, true);
    const bool started = app.init(error) && app.open_project(root, error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    const auto frames_until = [&](auto done) {
        const jage::test::HangDeadline wait(300);
        while (!done() && wait.open()) { if (!app.frame(0.016f)) return false; p::sleep_ns(10'000'000); }
        return done();
    };
    const auto press = [&] {
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r.ok;
    };
    // the stand-in holds its process 1 s after its result: Play waits for the process too
    JAGE_CHECK(press() && s.play_build() != 0);
    const std::uint64_t first = s.play_build();
    JAGE_CHECK(frames_until([&] { return s.playing(); }));
    jage::platform::OperationState o;
    JAGE_CHECK(s.operations().find(first, o) && o.stage == jage::platform::OperationState::Stage::Succeeded && !s.operations().running("play"));
    JAGE_CHECK(s.run("play.stop").ok && press() && frames_until([&] { return s.playing(); }));
    JAGE_CHECK(console_count(s, "reused ") == 1 && s.run("play.stop").ok);
    // closed during its compile, whose process still ends at the next press
    JAGE_CHECK(press());
    s.close_project();
    JAGE_CHECK(s.operations().running("play"));
    JAGE_CHECK(app.open_project(root, error) && press() && frames_until([&] { return s.playing(); }) && s.run("play.stop").ok);
    s.shutdown();
}

// Bug: the line above the Game view ended in a colon with nothing behind it
JAGE_TEST(play_code, a_play_refused_by_a_compile_error_names_the_first_one_above_the_game_view) {
    const jage::test::TempDir root_dir("play-code-note", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), game_source("public const int Value = ;")));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f));
    const auto above = [&] {
        const jage::ui::Element* label = app.main_window().doc->root().find("game-play-note");
        return label != nullptr ? label->text() : std::string("no line");
    };
    JAGE_CHECK(above().empty() && s.run("play.start").ok);
    const jage::test::HangDeadline wait(300);
    while (s.play_build() != 0 && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
    JAGE_CHECK(!s.playing() && app.frame(0.016f));
    std::printf("    %s\n", above().c_str());
    JAGE_CHECK(above().starts_with("Play is refused: Game.cs(") && above().find("): error CS1525: ") != std::string::npos && !above().ends_with("]"));
    // a refusal without a compiler's line ends in a full stop
    jage::platform::OperationState bare;
    bare.id = 4243;
    bare.stage = jage::platform::OperationState::Stage::Failed;
    bare.error = "script build: the project's C# did not compile (Game.csproj):";
    s.begin_play_build(bare.id);
    s.end_play_build(bare);
    JAGE_CHECK(s.play_note() == "Play is refused: script build: the project's C# did not compile (Game.csproj).");
    s.shutdown();
}

// Bug: the mistake was mended and the game ran, and the status bar kept the old error in red
JAGE_TEST(play_code, a_good_compile_takes_the_compilers_errors_out_of_the_status_bar) {
    const jage::test::TempDir root_dir("play-code-mended", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && app.frame(0.016f));
    const auto compile = [&](const char* how, bool good) {
        JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), game_source(good ? "public const int Value = 1;" : "public const int Value = ;")));
        ed::CommandResult r = s.run(how);
        JAGE_CHECK(r.ok);
        if (r.later) (void)frames_until_answered(app, s, r);
        const jage::test::HangDeadline wait(300);
        while ((s.play_build() != 0 || s.play_starting() || s.play_ready() || s.schema_work() != 0) && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
        JAGE_CHECK(s.playing() == (good && std::string_view(how) == "play.start"));
        if (s.playing()) JAGE_CHECK(s.run("play.stop").ok);
        JAGE_CHECK(app.frame(0.016f));
    };
    const auto red = [&] {
        const jage::ui::Element* line = app.main_window().doc->root().find("status-text");
        return line != nullptr && line->has_class("jage-console--error") ? line->text() : std::string();
    };
    // an error of another kind that nobody read stands below the compiler's and is there again after them
    const std::string other = "import failed: pier.glb";
    s.log(jage::core::Severity::Error, "assets", other);
    const char* const ways[][2] = {{"play.start", "script.build"}, {"script.build", "script.schemas"}, {"script.schemas", "play.start"}};
    for (const auto& [breaks, mends] : ways) {
        compile(breaks, false);
        const std::string broken = red();
        const std::size_t kept = console_count(s, "CS1525");
        compile(mends, true);
        std::printf("    %s: %s; %s: %s\n", breaks, broken.substr(0, 120).c_str(), mends, red().substr(0, 120).c_str());
        JAGE_CHECK(!broken.empty() && broken != other && red() == other && kept > 0 && console_count(s, "CS1525") == kept);
    }
    // a newer one of another kind stays
    compile("play.start", false);
    s.log(jage::core::Severity::Error, "assets", "import failed: gate.glb");
    compile("play.start", true);
    JAGE_CHECK(red() == "import failed: gate.glb");
    s.shutdown();
}

// Edit Mode exposes a project's own C# components, attributes and methods before the first Play and across Play stop.
// script.build takes the role and the OS as `jage script build` does: a Linux server compile loads no Edit Mode types, an unknown OS is refused
JAGE_TEST(play_code, script_build_compiles_the_role_and_platform_it_names) {
    const jage::test::TempDir root_dir("play-code-platform", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/PlayCode.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup>\n    <AssemblyName>PlayCode</AssemblyName>\n  </PropertyGroup>\n"
                             "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
                             "  <PropertyGroup Condition=\"'$(JageTargetOs)' == 'linux'\"><DefineConstants>$(DefineConstants);PLAY_CODE_LINUX</DefineConstants></PropertyGroup>\n</Project>\n"));
    JAGE_CHECK(p::write_text(p::join(root, "source/Os.cs"), "namespace PlayCode { public static class Os {\n#if PLAY_CODE_LINUX && JAGE_SERVER\n    public static int Value() => 3;\n#else\n    public static int Value() => missing;\n#endif\n} }\n"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok);
    const ed::CommandResult refused = s.run("script.build", obj({{"server", j::Value(true)}, {"platform", j::Value("beos")}}));
    JAGE_CHECK(!refused.ok && refused.error.find("macos, windows or linux") != std::string::npos && refused.error.find("beos") != std::string::npos);
    const ed::CommandResult built = s.run("script.build", obj({{"server", j::Value(true)}, {"platform", j::Value("linux")}}));
    if (!built.ok) std::printf("    script.build error: %s\n", built.error.c_str());
    const j::Value* assembly = built.ok ? built.value.find("assembly") : nullptr;
    JAGE_CHECK(assembly != nullptr && assembly->as_string().find("/csharp/out-server-linux/") != std::string::npos && p::exists(assembly->as_string()));
    const j::Value* loaded = built.ok ? built.value.find("schemas_loaded") : nullptr;
    JAGE_CHECK(loaded != nullptr && !loaded->as_bool() && s.edit_schema_assemblies().empty());
    s.shutdown();
}

// The game's types leave the registry at Stop, before the scene can take a step: a kept value of a script component is made ready before that.
JAGE_TEST(play_code, a_kept_value_of_a_script_component_reaches_the_scene_after_its_type_left) {
    const jage::test::TempDir root_dir("play-code-keep", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(KeepGame.Game))]\nnamespace KeepGame {\n"
        "[Component(\"KeepSpin\")] public partial struct KeepSpin { public float speed = 5f; public int level = 2; public KeepSpin() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("script.schemas").ok && s.run("entity.create", obj({{"name", j::Value("Spinner")}})).ok);
    const jage::scene::LocalId spinner = s.primary();
    JAGE_CHECK(s.run("component.add", obj({{"type", j::Value("KeepSpin")}})).ok);
    const auto field = [&](const char* name) { return s.active()->doc->find(spinner)->components.at("KeepSpin").find(name)->as_double(); };
    const auto before = s.active()->doc->content_hash();
    JAGE_CHECK(s.run("play.start").ok && s.playing());
    s.tick(1.0f / 60.0f);
    const auto set = [&](const char* name, double v) { return s.run("property.set", obj({{"id", j::Value(spinner.str())}, {"type", j::Value("KeepSpin")}, {"field", j::Value(name)}, {"value", j::Value(v)}})).ok; };
    JAGE_CHECK(set("speed", 9) && set("level", 7));
    JAGE_CHECK(s.run("play.keep", obj({{"id", j::Value(spinner.str())}, {"type", j::Value("KeepSpin")}, {"field", j::Value("speed")}})).ok);
    const ed::CommandResult stopped = s.run("play.stop");
    for (const std::string& lost : s.kept_values().lost) std::printf("    %s\n", lost.c_str());
    JAGE_CHECK(stopped.ok && s.kept_values().values == 1 && s.kept_values().lost.empty() && field("speed") == 9 && field("level") == 2);
    JAGE_CHECK(s.run("edit.undo").ok && field("speed") == 5 && s.active()->doc->content_hash() == before);
}

JAGE_TEST(play_code, csharp_components_are_editable_in_edit_mode_before_first_play) {
    const jage::test::TempDir root_dir("play-code-edit-schemas", false);
    const std::string& root = root_dir.path();
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const auto make_source = [](std::string_view extra_field) {
        return "using Jage;\n"
               "[assembly: Jage.Game(typeof(EditSchemaGame.Game))]\n"
               "namespace EditSchemaGame {\n"
               "[SchemaEnum(\"EditSpinMode\")]\n"
               "public enum EditSpinMode { Idle = 0, Fast = 1 }\n"
               "[Component(\"EditSpin\")]\n"
               "public partial struct EditSpin {\n"
               "    public float speed = 5f;\n"
               "    [Range(0, 100)] public int level = 2;\n"
               "    public EditSpinMode mode = EditSpinMode.Idle;\n"
               "    [ShowIf(nameof(IsFast))] public float boost = 1.5f;\n" +
               std::string(extra_field) +
               "    public EditSpin() {}\n"
               "    public readonly bool IsFast() => mode == EditSpinMode.Fast;\n"
               "    [Button(\"Boost\")] public void Boost() { speed += 10f; level += 1; }\n"
               "}\n"
               "[SchemaStruct(\"EditSpinTool\"), InspectorWindow(\"Tools/EditSpin\")]\n"
               "public partial struct EditSpinTool {\n"
               "    public int count = 1;\n"
               "    public EditSpinTool() {}\n"
               "    [Button(\"Double\")] public void Double() { count *= 2; }\n"
               "}\n"
               "public sealed class Game : IGame {\n"
               "    public void Setup(GameSetup game) { Log.Info(\"editschema\", \"editschema setup ran\"); }\n"
               "}\n"
               "}\n";
    };
    JAGE_CHECK(jage::scene::Project::create(root, "EditSchemaGame", error));
    JAGE_CHECK(p::create_directories(p::join(root, "source")));
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), make_source("")));

    // Seed a pre-existing scene entity carrying the C# component before the assembly has ever been compiled or played.
    const auto seed_entity = [&](const std::string& proj, std::string_view name, std::string_view comp_json) {
        JAGE_CHECK(p::create_directories(p::join(proj, "scenes/main/objects")));
        JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/scene.json"),
            R"({"format":"jage-scene","version":2,"name":"main","kind":"scene","objects":["aaaaab"],"next_id":2})"));
        JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaab.json"),
            std::string(R"({"id":"aaaaab","stable":"0000000000000001","name":")") + std::string(name) +
            R"(","components":{)" + std::string(comp_json) + R"(},"children":[]})"));
    };
    seed_entity(root, "Spinner", R"("EditSpin":{"speed":5.0,"level":2,"mode":"Idle","boost":1.5},"UndeclaredSpin":{})");
    const std::string id = "aaaaab";
    {
        ed::Session first;
        JAGE_CHECK(first.open_project(root, error) && first.open_scene("main", error) && first.save_preferences(error));
        JAGE_CHECK(console_count(first, "unknown component") == 0);
    }

    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && app.frame(0.016f));
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}})).ok);
    JAGE_CHECK(app.frame(0.016f));

    // Uncompiled project with a C# component shows the Load Script Types action beside the unknown-type hint.
    JAGE_CHECK(app.main_window().doc->root().find("inspector-load-scripts-EditSpin") != nullptr);
    JAGE_CHECK(console_count(s, "unknown component") == 0);

    // MCP classification: script.schemas is Full.
    JAGE_CHECK(ed::channel_class("script.schemas") == ed::ChannelClass::Full);

    // Sync script components without starting Play: compiles and loads C# schemas into Edit Mode.
    ed::CommandResult synced = s.run("script.schemas");
    (void)frames_until_answered(app, s, synced);
    if (!synced.ok) std::printf("    script.schemas error: %s\n", synced.error.c_str());
    JAGE_CHECK(synced.ok && synced.value.find("loaded") != nullptr && synced.value.find("loaded")->as_bool());
    JAGE_CHECK(!s.playing() && console_count(s, "editschema setup ran") == 0);
    JAGE_CHECK(jage::schema::find_type("EditSpin") != nullptr);
    JAGE_CHECK(jage::schema::find_type("EditSpinTool") != nullptr);
    JAGE_CHECK(console_count(s, "unknown component") == 1 && console_count(s, "unknown component UndeclaredSpin") == 1);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(app.main_window().doc->root().find("inspector-load-scripts-EditSpin") == nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("field-EditSpin-speed") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("field-EditSpin-level") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("field-EditSpin-mode") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("button-EditSpin-Boost") != nullptr);

    // ShowIf evaluates live in Edit Mode, property.set edits fields, and inspector.invoke runs Boost as one undo step.
    const auto row_visible = [&](std::string_view field) {
        const ed::CommandResult l = s.run("inspector.layout", obj({{"id", j::Value(id)}, {"type", j::Value("EditSpin")}}));
        if (!l.ok) return false;
        const j::Value* comps = l.value.find("components");
        const j::Value* rows = comps != nullptr ? comps->find("EditSpin") : nullptr;
        if (rows == nullptr || rows->type() != j::Type::Array) return false;
        for (const j::Value& row : rows->as_array())
            if (const j::Value* f = row.find("name"); f != nullptr && f->as_string() == field)
                return row.find("visible") != nullptr && row.find("visible")->as_bool();
        return false;
    };
    JAGE_CHECK(!row_visible("boost"));
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("EditSpin")}, {"field", j::Value("mode")}, {"value", j::Value("Fast")}})).ok);
    JAGE_CHECK(row_visible("boost"));
    const ed::CommandResult invoked = s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("EditSpin")}, {"method", j::Value("Boost")}}));
    JAGE_CHECK(invoked.ok);
    const auto spin_speed = [&]() {
        const jage::scene::Entity* ent = s.active() != nullptr ? s.active()->doc->find(jage::scene::LocalId::parse(id)) : nullptr;
        if (ent == nullptr) return -1.0;
        const auto it = ent->components.find("EditSpin");
        return it != ent->components.end() && it->second.find("speed") != nullptr ? it->second.find("speed")->as_double() : -1.0;
    };
    JAGE_CHECK(spin_speed() == 15.0);
    JAGE_CHECK(s.run("edit.undo").ok && spin_speed() == 5.0);

    // Adding the C# component to a fresh entity with schema defaults and using an [InspectorWindow] work before Play.
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Second")}})).ok);
    const std::string second_id = s.primary().str();
    JAGE_CHECK(!second_id.empty() && s.run("component.add", obj({{"id", j::Value(second_id)}, {"type", j::Value("EditSpin")}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}})).ok);
    const ed::CommandResult wins = s.run("inspector.windows");
    JAGE_CHECK(wins.ok && j::write_line(*wins.value.find("windows")).find("window:EditSpinTool") != std::string::npos);
    JAGE_CHECK(s.run("inspector.window", obj({{"type", j::Value("EditSpinTool")}, {"field", j::Value("count")}, {"value", j::Value(std::int64_t{4})}})).ok);
    const ed::CommandResult doubled = s.run("inspector.invoke", obj({{"window", j::Value("EditSpinTool")}, {"method", j::Value("Double")}}));
    JAGE_CHECK(doubled.ok && doubled.value.find("value")->find("count")->as_double() == 8.0);

    // Editing C# and running script.build refreshes Edit Mode schemas with the new field without Play.
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), make_source("    public float drag = 0.25f;\n")));
    ed::CommandResult built = s.run("script.build");
    (void)frames_until_answered(app, s, built);
    if (!built.ok) std::printf("    script.build error: %s\n", built.error.c_str());
    JAGE_CHECK(built.ok && built.value.find("schemas_loaded") != nullptr && built.value.find("schemas_loaded")->as_bool());
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(app.main_window().doc->root().find("field-EditSpin-drag") != nullptr);
    JAGE_CHECK(s.run("scene.save").ok);
    s.shutdown();

    // Reopening the project loads schemas immediately from the cached assembly without compiling,
    // and starting + stopping Play keeps Edit Mode inspector methods usable afterwards.
    ed::Session s2;
    s2.autosave_enabled = false;
    s2.jage_program = JAGE_CLI_BINARY;
    s2.install_console_sink();
    JAGE_CHECK(s2.run("project.open", obj({{"folder", j::Value(root)}})).ok && s2.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s2.edit_schema_assemblies().size() == 1);
    JAGE_CHECK(jage::scripting::has_inspector_method("EditSpin", "Boost"));
    // an MCP client of a server with --no-code: its layout calls no C# condition, and the play it ends leaves the person's types loaded
    ed::McpAllowance no_code;
    no_code.no_code = true;
    ed::McpServer client(s2, ed::ToolSurface::Full, no_code);
    const auto ask = [&client](const char* tool, j::Value args) {
        const j::Value params = obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}});
        return client.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")}, {"params", params}})));
    };
    const std::string rows = ask("inspector.layout", obj({{"id", j::Value(id)}, {"type", j::Value("EditSpin")}}));
    if (rows.find("IsFast() is not evaluated") == std::string::npos) std::printf("    %s\n", rows.c_str());
    JAGE_CHECK(rows.find("IsFast() is not evaluated for a caller without project code") != std::string::npos);
    JAGE_CHECK(s2.run("play.start").ok && s2.playing() && console_count(s2, "editschema setup ran") == 1);
    JAGE_CHECK(ask("play.stop", obj({})).find("\"isError\":false") != std::string::npos && !s2.playing() && s2.edit_schema_assemblies().size() == 1);
    JAGE_CHECK(jage::scripting::has_inspector_method("EditSpin", "Boost"));
    // a project it opens keeps its code unloaded, also what an earlier build left, until the person loads it
    JAGE_CHECK(ask("project.open", obj({{"folder", j::Value(root)}})).find("\"isError\":false") != std::string::npos && s2.edit_schema_assemblies().empty());
    JAGE_CHECK(console_count(s2, "the project's C# stays unloaded") == 1 && !jage::scripting::has_inspector_method("EditSpin", "Boost"));
    JAGE_CHECK(s2.run("project.open", obj({{"folder", j::Value(root)}})).ok && s2.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    const ed::CommandResult after_stop = s2.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("EditSpin")}, {"method", j::Value("Boost")}}));
    JAGE_CHECK(after_stop.ok);
    s2.shutdown();

    const jage::test::TempDir bare("play-code-no-schemas", false);
    JAGE_CHECK(jage::scene::Project::create(bare.path(), "NoScripts", error));
    seed_entity(bare.path(), "Spinner", R"("UndeclaredSpin":{})");
    {
        ed::Session plain;
        JAGE_CHECK(plain.open_project(bare.path(), error) && plain.open_scene("main", error));
        JAGE_CHECK(console_count(plain, "unknown component UndeclaredSpin") == 1);
    }

    // Interactive auto_compile_schemas compiles an uncompiled project off-thread on open and transitions the Inspector live.
    const jage::test::TempDir auto_dir("play-code-auto-schemas", false);
    const std::string& auto_root = auto_dir.path();
    JAGE_CHECK(jage::scene::Project::create(auto_root, "AutoSchemaGame", error));
    JAGE_CHECK(p::create_directories(p::join(auto_root, "source")));
    JAGE_CHECK(p::write_text(p::join(auto_root, "source/Game.cs"),
        "using Jage;\n"
        "[assembly: Jage.Game(typeof(AutoSchemaGame.Game))]\n"
        "namespace AutoSchemaGame {\n"
        "[Component(\"AutoSpin\")]\n"
        "public partial struct AutoSpin { public float rate = 3f; public AutoSpin() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n"
        "}\n"));
    seed_entity(auto_root, "AutoSpinner", R"("AutoSpin":{"rate":3.0})");
    ed::Session s3;
    s3.autosave_enabled = false;
    s3.auto_compile_schemas = true;
    s3.jage_program = JAGE_CLI_BINARY;
    s3.install_console_sink();
    ed::EditorApp app3(s3, true);
    // Bug: a new project of a template opened with a warning for every component its own code brings
    const auto unknown = [&] { return std::count_if(s3.console().begin(), s3.console().end(), [](const ed::ConsoleEntry& e) { return e.message.find("unknown component") != std::string::npos; }); };
    JAGE_CHECK(app3.init(error) && app3.open_project(auto_root, error) && s3.schema_build() != 0 && unknown() == 0);
    JAGE_CHECK(s3.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value("aaaaab")})}, {"primary", j::Value("aaaaab")}})).ok);
    JAGE_CHECK(app3.frame(0.016f));
    const jage::test::HangDeadline wait(180);
    while (s3.schema_work() != 0 && wait.open()) {
        JAGE_CHECK(app3.frame(0.016f));
        p::sleep_ns(10'000'000);
    }
    JAGE_CHECK(s3.schema_work() == 0 && app3.frame(0.016f));
    JAGE_CHECK(jage::schema::find_type("AutoSpin") != nullptr && unknown() == 0);
    JAGE_CHECK(app3.main_window().doc->root().find("field-AutoSpin-rate") != nullptr);
    s3.shutdown();

    // Bug: a compile that failed was followed by a warning per component of its types, and its reason scrolled away
    const jage::test::TempDir broken_dir("play-code-broken-schemas", false);
    const std::string& broken_root = broken_dir.path();
    JAGE_CHECK(jage::scene::Project::create(broken_root, "BrokenGame", error) && p::create_directories(p::join(broken_root, "source")));
    JAGE_CHECK(p::write_text(p::join(broken_root, "source/Game.cs"), "#error broken\n"));
    seed_entity(broken_root, "Broken", R"("BrokenOne":{"rate":3.0},"BrokenTwo":{"rate":3.0},"BrokenThree":{"rate":3.0})");
    ed::Session s4;
    s4.autosave_enabled = false;
    s4.auto_compile_schemas = true;
    s4.jage_program = JAGE_CLI_BINARY;
    s4.install_console_sink();
    ed::EditorApp app4(s4, true);
    JAGE_CHECK(app4.init(error) && app4.open_project(broken_root, error) && s4.schema_build() != 0);
    const jage::test::HangDeadline broken_wait(180);
    while (s4.schema_build() != 0 && broken_wait.open()) {
        JAGE_CHECK(app4.frame(0.016f));
        p::sleep_ns(10'000'000);
    }
    std::vector<std::string> said;
    for (const ed::ConsoleEntry& e : s4.console())
        if (e.message.find("unknown component") != std::string::npos || e.message.starts_with("the project's script types are not loaded")) said.push_back(e.message);
    for (const std::string& line : said) std::printf("    %s\n", line.substr(0, 160).c_str());
    JAGE_CHECK(said.size() == 2 && said[0].starts_with("the project's script types are not loaded") && said[1].starts_with("3 components of types this project's C# brings"));
    s4.shutdown();
}

// Bug: Build Scripts and Sync Script Components compiled on the window's thread, which stood from the click to the compiler's end.
JAGE_TEST(play_code, a_compile_asked_for_in_a_window_leaves_the_frames_going_and_cancel_ends_it) {
    const jage::test::TempDir root_dir("play-code-asked", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    const auto source = [&](const char* rate) {
        return p::write_text(p::join(root, "source/Game.cs"), std::string("using Jage;\n[assembly: Jage.Game(typeof(Asked.Game))]\nnamespace Asked {\n"
            "[Component(\"AskedSpin\")] public partial struct AskedSpin { public float rate = ") + rate + "; public AskedSpin() {} }\n"
            "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n");
    };
    JAGE_CHECK(source("3f"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && app.frame(0.016f) && s.schema_work() == 0);
    ed::CommandResult ended = s.run("script.build");
    const j::Value* id = ended.ok ? ended.value.find("operation") : nullptr;
    const bool beside = ended.later != nullptr && id != nullptr && s.operations().running("script-build");
    JAGE_CHECK(beside);
    if (!beside) return;  // the rows below are a running compile's
    JAGE_CHECK(app.frame(0.016f) && s.run("operation.cancel", obj({{"id", *id}})).ok);
    (void)frames_until_answered(app, s, ended);
    JAGE_CHECK(!ended.ok && ended.error.find("was cancelled") != std::string::npos && console_count(s, "was cancelled") == 1);
    JAGE_CHECK(!s.operations().running("script-build") && s.edit_schemas().empty() && jage::schema::find_type("AskedSpin") == nullptr);
    ed::CommandResult built = s.run("script.build");
    const int frames = frames_until_answered(app, s, built);
    if (!built.ok) std::printf("    script.build error: %s\n", built.error.c_str());
    std::printf("    %d frames between the command and its answer\n", frames);
    JAGE_CHECK(frames > 1 && built.ok && built.value.find("schemas_loaded") != nullptr && built.value.find("schemas_loaded")->as_bool());
    JAGE_CHECK(s.edit_schema_assemblies().size() == 1 && jage::schema::find_type("AskedSpin") != nullptr);
    JAGE_CHECK(source("three"));
    for (const char* command : {"script.build", "script.schemas"}) {
        ed::CommandResult broken = s.run(command);
        JAGE_CHECK(broken.ok && broken.later != nullptr);
        (void)frames_until_answered(app, s, broken);
        JAGE_CHECK(!broken.ok && broken.error.find("Game.cs") != std::string::npos);
    }
    JAGE_CHECK(console_count(s, "Game.cs") > 0);
    s.shutdown();
}

// Bug: the first frames drew a scene before the project's script types came, and its components stayed out of the Scene view's world.
JAGE_TEST(play_code, a_scene_drawn_before_the_script_types_holds_the_projects_components_once_they_come) {
    const jage::test::TempDir root_dir("play-code-late", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Late.Game))]\nnamespace Late {\n"
        "[Component(\"LateSpin\")] public partial struct LateSpin { public float rate = 3f; public LateSpin() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n"));
    // the build is another process, so this one meets the type for the first time
    const std::vector<std::string_view> args{"script", "build", root};
    p::ProcessResult built;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, built));
    jage::scene::LocalId spinner;
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
        jage::scene::Entity& e = doc.create("Spinner", {});
        e.components["LateSpin"] = obj({{"rate", j::Value(5.0)}});
        spinner = e.id;
        JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    s.open_world_in_background = true;  // a window
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && s.schema_work() != 0 && s.active() != nullptr);
    ed::EditMirror& mirror = ed::edit_mirror(s);
    JAGE_CHECK(mirror.sync(error) && mirror.entity(spinner).valid() && jage::schema::find_type("LateSpin") == nullptr);
    const jage::test::HangDeadline wait(180);
    while (s.schema_work() != 0 && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
    const jage::schema::Type* type = jage::schema::find_type("LateSpin");
    JAGE_CHECK(s.schema_work() == 0 && type != nullptr && mirror.sync(error));
    const void* held = type != nullptr ? mirror.world()->get_read(mirror.entity(spinner), type->hash) : nullptr;
    float rate = 0;
    if (held != nullptr) std::memcpy(&rate, held, sizeof rate);
    JAGE_CHECK(held != nullptr && rate == 5.0f);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(spinner.str())}, {"type", j::Value("LateSpin")}, {"field", j::Value("rate")}, {"value", j::Value(7.0)}})).ok && mirror.sync(error));
    if (held != nullptr) std::memcpy(&rate, mirror.world()->get_read(mirror.entity(spinner), type->hash), sizeof rate);
    JAGE_CHECK(rate == 7.0f && console_count(s, "LateSpin") == 0);  // no warning of an unknown component either
    s.shutdown();
}

// A save while the script types still load, and one after they came: a component of the project stays byte for byte, a field its type lacks too.
JAGE_TEST(play_code, a_save_before_and_after_the_script_types_come_keeps_every_field_of_a_component) {
    const jage::test::TempDir root_dir("play-code-keeps", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Keeps.Game))]\nnamespace Keeps {\n"
        "[Component(\"KeepsMark\")] public partial struct KeepsMark { public float rate = 3f; public KeepsMark() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n"));
    const std::vector<std::string_view> args{"script", "build", root};
    p::ProcessResult built;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, built));
    const std::string scene = p::join(root, "scenes/main");
    jage::scene::LocalId id;
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene, issues));
        j::Value mark;
        j::ParseError why;
        JAGE_CHECK(j::parse(R"({"rate": 0.10000000149011612, "seed": 18446744073709551615, "older": {"tags": [], "owner": null, "note": "K\u00f6nig"}})", mark, why));
        jage::scene::Entity& e = doc.create("Holder 0", {});
        e.components["KeepsMark"] = mark;
        id = e.id;
        JAGE_CHECK(doc.save(scene, issues));
    }
    // the file that holds the object
    const auto held = [&] {
        std::string text;
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(p::join(scene, "objects"), files));
        for (const p::FileInfo& f : files) if (std::string t; p::read_text(p::join(p::join(scene, "objects"), f.name), t) && t.find("KeepsMark") != std::string::npos) text = t;
        return text;
    };
    std::string expected = held();
    JAGE_CHECK(expected.find("18446744073709551615") != std::string::npos);
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    s.open_world_in_background = true;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && s.schema_work() != 0 && (s.active() != nullptr || s.open_scene("main", error) != nullptr));
    const auto saved = [&](const char* from, const char* to) {
        const bool ok = s.run("entity.rename", obj({{"id", j::Value(id.str())}, {"name", j::Value(to)}})).ok && s.run("scene.save").ok;
        expected.replace(expected.find(from), std::string_view(from).size(), to);
        const std::string now = held();
        if (now != expected) std::printf("%s\n---\n%s\n", expected.c_str(), now.c_str());
        return ok && now == expected;
    };
    JAGE_CHECK(saved("Holder 0", "Holder 1") && jage::schema::find_type("KeepsMark") == nullptr);
    const jage::test::HangDeadline wait(180);
    while (s.schema_work() != 0 && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
    JAGE_CHECK(jage::schema::find_type("KeepsMark") != nullptr && saved("Holder 1", "Holder 2"));
    s.shutdown();
}

// A window opens a project before its scripts load: beside the frame, and code that does not load costs one Console error and nothing else.
JAGE_TEST(play_code, a_window_loads_the_script_types_beside_the_frame_and_broken_code_is_one_error) {
    const jage::test::TempDir root_dir("play-code-beside", false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Beside.Game))]\n[assembly: Jage.EditModeSetup(typeof(Beside.Look))]\nnamespace Beside {\n"
        "[Component(\"BesideSpin\")] public partial struct BesideSpin { public float rate = 3f; public BesideSpin() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n"
        "public sealed class Look : IEditModeSetup { public void Setup(EditModeSystems systems) => systems.Add(new Turn()); }\n"
        "public sealed class Turn : ISystem {\n    private Query _all;\n"
        "    public void Declare(SystemBuilder b) => b.Name(\"beside-turn\").Group(SystemGroup.LateSimulation).Read<BesideSpin>();\n"
        "    public void OnCreate(World world) => _all = world.Query<BesideSpin>();\n    public void OnDestroy() => _all.Dispose();\n"
        "    public void OnUpdate(ref SystemContext ctx) { foreach (var chunk in _all.Chunks) _ = chunk.Count; }\n}\n}\n"));
    const auto settled = [&](ed::Session& s, ed::EditorApp& app) {
        const jage::test::HangDeadline wait(180);
        while (s.schema_work() != 0 && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(5'000'000); }
        return s.schema_work() == 0 && app.frame(0.016f);
    };
    const auto build = [](const std::string& folder) {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        JAGE_CHECK(s.run("project.open", obj({{"folder", j::Value(folder)}})).ok);
        const ed::CommandResult built = s.run("script.build");
        s.shutdown();
        return built.ok ? built.value.find("assembly")->as_string() : std::string();
    };
    // another process builds it, so the runtime starts in this one with the first open that has types
    std::string assembly;
    {
        const std::vector<std::string_view> args{"script", "build", root};
        p::ProcessResult built;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, built));
        assembly = p::join(root, "cache/code/csharp/out/PlayCode/Release/net10.0/PlayCode.dll");
        JAGE_CHECK(p::exists(assembly));
        if (!p::exists(assembly)) return;
    }
    // what an open costs the window's thread: the call, its longest frame until the types are there, the first picture with the systems, the next
    const auto opened = [&](bool types) {
        if (!types) JAGE_CHECK(p::rename(assembly, assembly + ".off"));
        const auto timed = [](const auto& work) { const std::int64_t start = p::monotonic_ns(); work(); return static_cast<double>(p::monotonic_ns() - start) / 1e6; };
        const bool before = jage::scripting::clr_status().started;
        {
            ed::Session s;
            s.autosave_enabled = false;
            s.open_world_in_background = true;  // a window
            ed::EditorApp app(s, true);
            JAGE_CHECK(app.init(error));
            const double open = timed([&] { JAGE_CHECK(app.open_project(root, error)); });
            double longest = 0;
            const auto frame = [&] { longest = std::max(longest, timed([&] { JAGE_CHECK(app.frame(0.016f)); })); };
            for (const jage::test::HangDeadline wait(180); s.schema_work() != 0 && wait.open(); p::sleep_ns(5'000'000)) frame();
            frame();
            const auto picture = [&] { return timed([&] { if (std::string why; !ed::scene_view(s).render_now(why)) std::printf("    no picture: %s\n", why.c_str()); }); };
            const double first = picture(), next = picture();
            std::printf("    %s script types, .NET %s: open %.1f ms, longest frame %.1f ms, first picture %.1f ms, the next %.1f ms\n", types ? "with" : "without",
                        before ? "up before" : jage::scripting::clr_status().started ? "started meanwhile" : "not started", open, longest, first, next);
            s.shutdown();
        }
        if (!types) JAGE_CHECK(p::rename(assembly + ".off", assembly));
    };
    for (const bool types : {false, false, true, false, true}) opened(types);
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        s.open_world_in_background = true;  // a window
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(root, error));
        JAGE_CHECK(s.schema_work() != 0 && s.edit_schemas().empty());
        JAGE_CHECK(settled(s, app) && s.edit_schema_assemblies().size() == 1 && jage::schema::find_type("BesideSpin") != nullptr);
        std::printf("    %s\n", console_line(s, "loaded script types").c_str());
        // the switch holds for the next session, saved at once
        JAGE_CHECK(s.run("view.systems", obj({{"on", j::Value(false)}})).ok);
        std::string kept;
        JAGE_CHECK(p::read_text(s.preferences_file(), kept) && kept.find("\"edit_systems\": false") != std::string::npos);
        s.shutdown();
    }
    JAGE_CHECK(p::write_text(assembly, "no assembly at all"));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    s.open_world_in_background = true;  // a window
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(root, error) && settled(s, app));
    std::printf("    %s\n", console_line(s, "script types are not loaded").c_str());
    std::size_t errors = 0;
    for (const ed::ConsoleEntry& e : s.console()) errors += e.severity == jage::core::Severity::Error ? e.count : 0;
    JAGE_CHECK(errors == 1 && console_count(s, "script types are not loaded") == 1 && s.edit_schemas().empty() && !s.edit_systems_on);
    s.refresh_edit_schemas_beside_frame();
    JAGE_CHECK(settled(s, app) && console_count(s, "script types are not loaded") == 1);
    // another project opened while these still load gets its own types
    const jage::test::TempDir other_dir("play-code-beside-next", false);
    const std::string& other = other_dir.path();
    JAGE_CHECK(code_project(other, error) && p::write_text(p::join(other, "source/Game.cs"), "using Jage;\n[assembly: Jage.Game(typeof(Next.Game))]\nnamespace Next {\n"
        "[Component(\"NextSpin\")] public partial struct NextSpin { public float rate = 3f; public NextSpin() {} }\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) {} }\n}\n"));
    JAGE_CHECK(!build(other).empty());
    JAGE_CHECK(app.open_project(root, error) && s.schema_work() != 0 && app.open_project(other, error));
    JAGE_CHECK(settled(s, app) && s.edit_schema_assemblies().size() == 1 && jage::schema::find_type("NextSpin") != nullptr);
    JAGE_CHECK(app.open_project(root, error) && settled(s, app));
    JAGE_CHECK(s.open_scene("main", error) != nullptr && s.run("entity.create", obj({{"name", j::Value("Still works")}})).ok && s.run("scene.save").ok && app.frame(0.016f));
    s.shutdown();
}

namespace {
// The user's data folder below a test's own for the test's life.
struct UserData {
    jage::test::TempDir dir;
    std::string before;
    bool had = false;
    explicit UserData(const char* tag) : dir(tag, false) { had = p::get_env("JAGE_USER_DATA_DIR", before); JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", dir.path())); }
    ~UserData() { JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", before) : p::unset_env("JAGE_USER_DATA_DIR")); }
    UserData(const UserData&) = delete;
    UserData& operator=(const UserData&) = delete;
    [[nodiscard]] std::string file(std::string_view name) const { return p::join(p::normalize(dir.path()), name); }
};
// a game that says what its Setup finds of an earlier run, then writes a preference and a file of its own when it found none
bool saving_project(const std::string& root, std::string_view name, std::string& error) {
    return jage::scene::Project::create(root, name, error) && p::create_directories(p::join(root, "source")) &&
           p::write_text(p::join(root, "source/Game.cs"), "using System.IO;\nusing Jage;\n[assembly: Jage.Game(typeof(Saves.Game))]\nnamespace Saves {\n"
               "public sealed class Game : IGame { public void Setup(GameSetup game) {\n"
               " string file = Path.Combine(Application.PersistentDataPath, \"slot.txt\"), owner = Preferences.GetString(\"owner\", \"nobody\");\n"
               " Log.Info(\"saves\", $\"{Application.Name} finds {owner} and {(File.Exists(file) ? File.ReadAllText(file) : \"no slot\")}\");\n"
               " if (owner != \"nobody\") return;\n"
               " Preferences.Set(\"owner\", Application.Name); Preferences.Save(); File.WriteAllText(file, \"a slot of \" + Application.Name); } }\n}\n");
}
}  // namespace

// Bug: the editor's Play kept the engine's name, so the games of every project shared one folder and one preferences file, and the built game found neither.
JAGE_TEST(play_code, each_projects_play_saves_where_its_built_game_looks_and_no_other_game_reads_it) {
    const UserData user("play-saves-user");
    const jage::test::TempDir one_dir("play-saves-one", false), two_dir("play-saves-two", false);
    const std::string &one = one_dir.path(), &two = two_dir.path(), engine = p::application_name(), shared = p::persistent_data_path();
    std::string error;
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    JAGE_CHECK(saving_project(one, "SavesOne", error) && saving_project(two, "SavesTwo", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    const auto opens = [&](const std::string& root) { return s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok; };
    const auto plays = [&](std::string_view says) {
        const std::size_t before = console_count(s, says);
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        std::printf("    %s\n", console_line(s, " finds ").c_str());
        const bool said = r.ok && console_count(s, says) == before + 1;
        JAGE_CHECK(s.run("play.stop").ok && p::application_name() == engine);
        return said;
    };
    JAGE_CHECK(opens(one) && plays("SavesOne finds nobody and no slot"));
    // the name of the built game counts, not the project's
    jage::scene::Project named;
    JAGE_CHECK(named.open(two, error));
    named.settings().set("player", obj({{"product_name", j::Value("Saves Two, the Game")}}));
    JAGE_CHECK(named.save(error) && opens(two) && plays("Saves Two, the Game finds nobody and no slot"));
    JAGE_CHECK(opens(one) && plays("SavesOne finds SavesOne and a slot of SavesOne"));
    JAGE_CHECK(p::exists(user.file("SavesOne/preferences.json")) && p::exists(user.file("Saves Two, the Game/slot.txt")));
    JAGE_CHECK(!p::exists(p::join(shared, "preferences.json")) && !p::exists(p::join(shared, "slot.txt")));
    // jage play is the same game to its saves, and its first start moves them into its role folder
    p::ProcessResult played;
    const std::string_view args[] = {"play", one, "--headless", "--frames", "2"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, played) && played.exit_code == 0);
    std::string log;
    JAGE_CHECK(p::read_text(user.file("SavesOne/client/player.log"), log) && log.find("SavesOne finds SavesOne and a slot of SavesOne") != std::string::npos);
    JAGE_CHECK(p::exists(user.file("SavesOne/client/slot.txt")) && !p::exists(user.file("SavesOne/slot.txt")) && plays("SavesOne finds SavesOne and a slot of SavesOne"));
    // a networked play has the game's name as well
    const ed::CommandResult net = s.run("net.play", obj({{"clients", j::Value(1.0)}, {"content", j::Value("sea")}}));
    if (!net.ok) std::printf("    %s\n", net.error.c_str());
    JAGE_CHECK(net.ok && p::application_name() == "SavesOne" && s.run("play.stop").ok && p::application_name() == engine);
    s.shutdown();
}

// What earlier plays left in the engine's folder stays there; the first play of a person says where it lies, once for this user.
JAGE_TEST(play_code, the_folder_every_play_shared_is_named_once_and_left_as_it_is) {
    const UserData user("play-saves-old");
    const jage::test::TempDir root_dir("play-saves-named", false);
    const std::string& root = root_dir.path();
    const std::string shared = p::engine_data_directory(), slot = p::join(shared, "slot.txt");
    std::string error, kept;
    JAGE_CHECK(jage::scene::Project::create(root, "SavesNamed", error) && p::create_directories(shared) && p::write_text(slot, "old"));
    const auto lines_of = [&](int plays) {
        ed::Session s;
        s.autosave_enabled = false;
        s.jage_program = JAGE_CLI_BINARY;
        s.install_console_sink();
        s.frame_loop = s.open_world_in_background = true;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        for (int i = 0; i < plays; ++i) {
            JAGE_CHECK(s.play(error));
            s.finish_background();
            JAGE_CHECK(s.run("play.stop").ok);
        }
        const std::string line = console_line(s, "Earlier plays in the editor");
        if (!line.empty()) std::printf("    %s\n", line.c_str());
        JAGE_CHECK(line.empty() || (line.find("copy preferences.json") != std::string::npos && line.find(shared + ". ") != std::string::npos && line.find(user.file("SavesNamed") + ", ") != std::string::npos));
        const std::size_t count = console_count(s, "Earlier plays in the editor");
        s.shutdown();
        return count;
    };
    JAGE_CHECK(lines_of(2) == 1 && lines_of(1) == 0);
    JAGE_CHECK(p::read_text(slot, kept) && kept == "old");
}

JAGE_TEST(script_extensions, a_game_with_named_assemblies_explains_the_source_requirement) {
    const jage::test::TempDir dir("tools-named", false);
    std::string error, text;
    if (!code_project(dir.path(), error)) return;
    const auto file = p::join(dir.path(), "project.json");
    j::Value project;
    j::ParseError why;
    JAGE_CHECK(p::read_text(file, text) && j::parse(text, project, why));
    project.set("settings", obj({{"player", obj({{"assemblies", j::Value(j::Array{j::Value("code/PlayCode.dll")})}})}}));
    JAGE_CHECK(p::write_text(file, j::write(project)) && p::create_directories(p::join(dir.path(), "editor")));
    JAGE_CHECK(p::write_text(p::join(dir.path(), "editor/Tools.cs"), "class Tool {}"));
    ed::Session s;
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(dir.path(), error));
    const auto list = s.run("extension.list");
    const auto* reason = list.value.find("reason");
    JAGE_CHECK(list.ok && reason && reason->as_string().contains("player.assemblies") && console_count(s, reason->as_string()) == 1);
    s.shutdown();
}

JAGE_TEST(script_extensions, editor_code_starts_and_stops_with_its_game_and_every_unit_leaves) {
    const jage::test::TempDir dir("editor-extension", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    const std::string source = p::join(root, "editor/Tools.cs");
    JAGE_CHECK(p::write_text(p::join(root, "source/Row.cs"), "[Jage.Component(\"RowData\")] public partial struct RowData { public int value; }"));
    JAGE_CHECK(p::write_text(source, R"(using Jage.Editor;
[InspectorSection(typeof(RowData))]
public sealed class Rows : InspectorSection {
    public override void Build(InspectorBuilder b) {
        b.Add(new Jage.UI.Label("Added row"));
        _ = new Jage.UI.Label("Detached row");
    }
}
[EditorExtension("First")]
public sealed class Broken : EditorExtension {
    public override void Start(EditorContext context) => throw new System.Exception("not ready");
}
[EditorExtension("Second")]
public sealed class Tools : EditorExtension {
    public override void Start(EditorContext context) => Jage.Log.Info("tools", "started " + PlayCode.Game.Value + " in " + context.ProjectFolder);
    public override void Stop(EditorContext context) => Jage.Log.Info("tools", "tools stopped");
}
)"));
    ed::Session s;
    s.install_console_sink();
    int questions = 0;
    s.ask_extensions = [&](const std::string&) { ++questions; return false; };
    {
        const jage::core::McpCallScope client;
        JAGE_CHECK(s.open_project(root, error) && !s.extensions_allowed() && questions == 0);
    }
    JAGE_CHECK(s.open_project(root, error) && !s.extensions_allowed() && questions == 1);
    JAGE_CHECK(s.run("script.build").ok && !p::exists(p::join(root, "editor/PlayCode.Editor.csproj")));
    JAGE_CHECK(s.open_project(root, error) && !s.extensions_allowed() && questions == 1);
    s.ask_extensions = [&](const std::string&) { ++questions; return true; };
    const auto trust = s.run("extension.trust");
    if (!trust.ok || trust.value.find("editor_error")) std::printf("%s %s\n", trust.error.c_str(), j::write(trust.value).c_str());
    JAGE_CHECK(trust.ok && s.extensions_allowed() && trust.value.find("editor") != nullptr);
    if (!trust.ok || trust.value.find("editor") == nullptr) return;
    const auto starts = [&] { return console_count(s, "started 1 in " + p::absolute_path(root)); };
    JAGE_CHECK(starts() == 1 && console_count(s, "not ready") == 1);
    const auto units = [&] {
        std::int32_t count = -1;
        JAGE_CHECK(jage::scripting::clr_call(jage::scripting::find_script_file("Jage.Editor.dll"), "Jage.Editor.EditorRegistration, Jage.Editor", "Run", {}, count, error));
        return count;
    };
    JAGE_CHECK(s.open_scene("main", error) && s.run("entity.create", obj({{"name", j::Value("List")}})).ok && s.run("component.add", obj({{"type", j::Value("RowData")}})).ok);
    const auto handles = jage::scripting::bindings::ui_element_handles();
    const std::size_t kept = jage::scripting::kept_code();
    for (std::size_t i = 1; i <= 50; ++i) {
        JAGE_CHECK(j::write(s.run("inspector.read").value).contains("Added row"));
        s.unload_edit_schemas();
        JAGE_CHECK(jage::scripting::bindings::ui_element_handles() == handles);
        JAGE_CHECK(units() == 0 && s.edit_schemas().empty() && jage::scripting::kept_code() == kept && console_count(s, "tools stopped") == i);
        JAGE_CHECK(s.refresh_edit_schemas_from_disk(&error) && s.edit_schemas().size() == 1 && units() == 1 && starts() == i + 1);
    }
    JAGE_CHECK(console_count(s, "was not collected") == 0 && console_count(s, "not ready") == 51);
    const auto choice = [&](std::string_view title) {
        bool ran = false;
        const auto choose = [&](std::string_view name, const j::Value& params) { ran = s.run(name, params).ok; };
        for (const auto& item : ed::menu_items(s, ed::DockLayout{}, "Tools", choose)) {
            if (item.name != "extension.trust") continue;
            if (item.text != title || !item.enabled || !item.run) return false;
            if (s.extensions_trusted()) item.run(); else return true;
            return ran;
        }
        return false;
    };
    JAGE_CHECK(choice("Turn Off Editor Extensions") && !s.extensions_allowed() && console_count(s, "tools stopped") == 51);
    JAGE_CHECK(choice("Trust Editor Extensions"));
    JAGE_CHECK(s.open_project(root, error) && questions == 2 && !s.extensions_allowed());
    s.shutdown();
}

JAGE_TEST(script_extensions, a_save_swaps_editor_tools_and_a_bad_save_leaves_the_game_component) {
    const jage::test::TempDir dir("editor-save", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    const std::string file = p::join(root, "editor/Tools.cs");
    const auto save = [&](std::string_view word) {
        const std::string action = word == "first edition" ? "garden.start" : "garden.trim";
        return p::write_text(file, "using Jage.Editor; [EditorExtension(\"Tool\")] public sealed class Tool : EditorExtension { "
                             "public override void Start(EditorContext c) => Jage.Log.Info(\"test\", \"" + std::string(word) + "\"); "
                             "[EditorCommand(\"" + action + "\")] public static void Act(EditorContext c, int branches) {} }");
    };
    JAGE_CHECK(save("first edition") && p::write_text(p::join(root, "source/Spin.cs"), "[Jage.Component(\"SavedSpin\")] public partial struct SavedSpin { public float speed; }"));
    ed::Session s;
    s.install_console_sink();
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = s.auto_compile_schemas = s.open_world_in_background = true;
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error) && s.extensions_allowed());
    ed::McpServer client(s);
    (void)client.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize"})");
    const auto listed = [&](std::string_view present, std::string_view gone) {
        const auto updates = client.poll();
        const auto response = client.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
        return updates.size() == 1 && updates.front().contains("notifications/tools/list_changed") &&
               (present.empty() || (response.contains(present) && response.contains("branches"))) && !response.contains(gone);
    };
    const auto until = [&](std::string_view word) {
        const jage::test::HangDeadline wait(90);
        int frames = 0;
        while (console_count(s, word) == 0 && wait.open()) {
            s.tick(0.016f);
            if (s.schema_build() != 0) ++frames;
            p::sleep_ns(5'000'000);
            if (s.schema_work() == 0 && !s.schema_error().empty()) break;
        }
        if (console_count(s, word) == 0) for (const auto& entry : s.console()) std::printf("    %s\n", entry.message.c_str());
        return frames > 1 && console_count(s, word) == 1;
    };
    const bool ready = until("first edition");
    JAGE_CHECK(ready && jage::schema::find_type("SavedSpin") != nullptr);
    if (ready) {
        JAGE_CHECK(listed("garden.start", "garden.trim"));
        JAGE_CHECK(save("middle edition") && save("last edition") && until("last edition") && !console_count(s, "middle edition"));
        JAGE_CHECK(listed("garden.trim", "garden.start"));
        JAGE_CHECK(p::write_text(file, "#error bad editor save\n") && until("bad editor save"));
        s.wait_script_types();
        JAGE_CHECK(jage::schema::find_type("SavedSpin") != nullptr && s.schema_error().empty());
        JAGE_CHECK(listed({}, "garden.trim"));
        JAGE_CHECK(save("fixed edition") && until("fixed edition"));
        JAGE_CHECK(listed("garden.trim", "garden.start"));
    }
    s.shutdown();
}

JAGE_TEST(script_extensions, play_uses_the_game_alone_and_stop_restores_the_tools_and_inspector) {
    const jage::test::TempDir dir("extension-play", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    JAGE_CHECK(p::write_text(p::join(root, "source/Lamp.cs"), "[Jage.Component(\"ToolLamp\")] public partial struct ToolLamp { public float watts; }"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/LampTools.cs"), R"(using Jage.Editor;
[EditorExtension("Lamp tools")]
public sealed class LampTools : EditorExtension {
    public override void Start(EditorContext context) => Jage.Log.Info("tools", "active " + nameof(ToolLamp.watts));
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.jage_program = JAGE_CLI_BINARY;
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const auto built = s.run("script.schemas");
    JAGE_CHECK(built.ok && built.value.find("editor") && console_count(s, "active watts") == 1);
    if (!built.ok || !built.value.find("editor")) return;
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Desk")}})).ok && s.run("component.add", obj({{"type", j::Value("ToolLamp")}})).ok);
    const auto params = obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("ToolLamp")}});
    const auto fields = [&] {
        const auto layout = s.run("inspector.layout", params);
        return layout.ok && j::write(layout.value).contains("watts");
    };
    JAGE_CHECK(fields() && s.run("play.start").ok && s.playing() && s.edit_schemas().empty());
    JAGE_CHECK(s.run("extension.remove", obj({{"name", j::Value("beds")}})).error.contains("Stop Play"));
    s.tick(0.016f);
    const auto before = console_count(s, "active watts");
    JAGE_CHECK(s.run("play.stop").ok && fields() && console_count(s, "active watts") == before + 1);
    const std::string tools = built.value.find("editor")->as_string();
    s.unload_edit_schemas();
    s.frame_loop = s.open_world_in_background = true;
    JAGE_CHECK(p::rename(tools, tools + ".held"));
    s.refresh_edit_schemas_beside_frame();
    s.refresh_edit_schemas_beside_frame();
    JAGE_CHECK(s.script_types_loading() && p::rename(tools + ".held", tools));
    s.wait_script_types();
    JAGE_CHECK(!s.script_types_loading() && console_count(s, "active watts") == before + 2 && fields());
    s.frame_loop = s.open_world_in_background = false;
    s.unload_edit_schemas();
    JAGE_CHECK(p::write_text(tools, "broken") && s.refresh_edit_schemas_from_disk(&error) && fields());
    JAGE_CHECK(console_count(s, "Cannot load " + tools) == 1);
    s.shutdown();
}

JAGE_TEST(script_extensions, a_fault_stops_one_tool_once_and_the_profiler_and_commands_share_the_counts) {
    const jage::test::TempDir dir("extension-guard", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    const auto path = p::join(root, "editor/Tools.cs");
    JAGE_CHECK(p::write_text(path, R"(using Jage.Editor;
[EditorExtension("Bad")]
public sealed class Broken : EditorExtension {
    public override void Start(EditorContext c) => throw new System.Exception("start failed here");
    public override void Stop(EditorContext c) => Jage.Log.Info("test", "bad stop called");
}
[EditorExtension("Ctor")]
public sealed class Ctor : EditorExtension {
    public Ctor() => throw new System.Exception("constructor failed here");
}
[EditorExtension("Good")]
public sealed class Tool : EditorExtension {
    public override void Start(EditorContext c) => Jage.Log.Info("test", "alive in " + c.ProjectFolder + new string('x', 5000));
    public override void Stop(EditorContext c) => Jage.Log.Info("test", "leaving tool");
}
[EditorExtension("Stopper")]
public sealed class Stopper : EditorExtension {
    public override void Stop(EditorContext c) => throw new System.Exception("stop failed here");
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.trust_on_open = true;
    const jage::core::ProfilerConsumer consumer;
    JAGE_CHECK(s.open_project(root, error));
    const auto built = s.run("script.schemas");
    if (!built.ok || !built.value.find("editor")) std::printf("%s %s\n", built.error.c_str(), j::write(built.value).c_str());
    JAGE_CHECK(built.ok && built.value.find("editor"));
    if (!built.ok || !built.value.find("editor")) return;
    const auto row = [&](const char* name) {
        const auto report = s.run("extension.list");
        if (report.ok) for (const auto& entry : report.value.find("extensions")->as_array())
            if (entry.find("name")->as_string() == name) return entry;
        return j::Value();
    };
    const auto state = [&](const char* name, const char* status, int calls) {
        const auto tool = row(name);
        return tool.find("state") && tool.find("state")->as_string() == status && tool.find("calls")->as_int() == calls;
    };
    JAGE_CHECK(state("Bad", "faulted", 1) && state("Ctor", "faulted", 1) && state("Good", "enabled", 1));
    const auto good = row("Good");
    JAGE_CHECK(good.find("bytes") && good.find("bytes")->as_int() > 0 && good.find("time_ns")->as_int() > 0);
    const auto samples = jage::core::capture();
    JAGE_CHECK(std::ranges::any_of(samples.counters, [](const auto& c) { return c.name == "Good" && c.subsystem == "extension-calls" && c.value == 1; }));
    const auto fault = std::ranges::find_if(s.console(), [](const auto& e) { return e.message.contains("start failed here"); });
    JAGE_CHECK(fault != s.console().end() && fault->file == path && fault->line == 4);
    if (fault != s.console().end()) {
        const auto open = s.run("console.open", obj({{"sequence", j::Value(fault->sequence)}, {"dry_run", j::Value(true)}}));
        JAGE_CHECK(open.ok && j::write(open.value).contains("Tools.cs"));
    }
    const auto change = [&](const char* name, bool on) { return s.run(on ? "extension.enable" : "extension.disable", obj({{"name", j::Value(name)}})).ok; };
    JAGE_CHECK(!change("Bad", true) && !change("Bad", false) && !change("Ctor", true));
    JAGE_CHECK(!change("Stopper", false) && !change("Stopper", true) && state("Stopper", "faulted", 2));
    JAGE_CHECK(console_count(s, "stop failed here") == 1 && console_count(s, "start failed here") == 1 && console_count(s, "constructor failed here") == 1);
    auto panel = ed::make_panel("profiler");
    jage::ui::Document page;
    panel->build(s, page.root());
    auto* button = page.root().find("profiler-extensions");
    JAGE_CHECK(button && button->on_click);
    if (button && button->on_click) button->on_click(*button);
    jage::ui::Document list;
    panel->build(s, list.root());
    auto* counts = list.root().find("profiler-extension-3-counts");
    JAGE_CHECK(counts && counts->text().find("Calls 1") != std::string_view::npos && list.root().find("profiler-extension-1-fault"));
    auto* off = list.root().find("profiler-extension-3-toggle");
    if (off && off->on_click) off->on_click(*off);
    JAGE_CHECK(state("Good", "disabled", 2) && console_count(s, "leaving tool") == 1);
    s.unload_edit_schemas();
    JAGE_CHECK(s.refresh_edit_schemas_from_disk(&error) && state("Good", "disabled", 0));
    const auto again = s.run("extension.list");
    const auto& unit = again.value.find("units")->as_array().front();
    JAGE_CHECK(unit.find("collected")->as_bool() && unit.find("loads")->as_int() == 2 && unit.find("reload_ns")->as_int() > 0);
    JAGE_CHECK(console_count(s, "bad stop called") == 0 && console_count(s, "start failed here") == 2);
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error) && state("Good", "disabled", 0));
    JAGE_CHECK(change("Good", true) && change("Good", true) && state("Good", "enabled", 1));
    s.shutdown();
}

JAGE_TEST(script_extensions, a_project_command_has_one_schema_one_undo_step_and_the_same_files_from_the_palette_cli_and_mcp) {
    const jage::test::TempDir dir("extension-command", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    const auto source = p::join(root, "editor/Names.cs");
    JAGE_CHECK(p::write_text(source, R"(using Jage.Editor;
public static class Names {
    [EditorCommand("garden.label", "Label Pair")]
    public static void Label(EditorContext context, string first, string second, int start, bool plural) {
        context.Apply(SceneEdit.Rename(first, "Plant " + start));
        context.Apply(SceneEdit.Rename(second, (plural ? "Plants " : "Plant ") + (start + 1)));
    }
    [EditorCommand("garden.scale")]
    public static void Scale(EditorContext context, float size) {}
    [EditorCommand("garden.broken")]
    public static void Broken(EditorContext context, string id) {
        context.Apply(SceneEdit.Rename(id, "Never"));
        throw new System.Exception("label failed here");
    }
}
)"));
    const std::string scene = p::join(root, "scenes/main");
    std::string first, second;
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene, issues));
        first = doc.create("One", {}).id.str();
        second = doc.create("Two", {}).id.str();
        JAGE_CHECK(doc.save(scene, issues));
    }
    const auto files = [&] {
        std::vector<std::pair<std::string, std::string>> all;
        std::string text;
        JAGE_CHECK(p::read_text(p::join(scene, "scene.json"), text));
        all.emplace_back("scene.json", text);
        const auto objects = p::join(scene, "objects");
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(objects, entries));
        for (const auto& file : entries) if (file.name.ends_with(".json")) {
            JAGE_CHECK(p::read_text(p::join(objects, file.name), text));
            all.emplace_back(file.name, text);
        }
        std::ranges::sort(all);
        return all;
    };
    ed::Session s;
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error));
    ed::McpServer mcp(s);
    const auto init = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    JAGE_CHECK(init.find("listChanged") != std::string::npos);
    const auto changed = [&] {
        const auto notes = mcp.poll();
        return notes.size() == 1 && notes[0].find("notifications/tools/list_changed") != std::string::npos && mcp.poll().empty();
    };
    const auto build = s.run("script.schemas");
    if (!build.ok || !build.value.find("editor")) std::printf("%s %s\n", build.error.c_str(), j::write(build.value).c_str());
    const auto* command = ed::find_editor_command(s, "garden.label");
    JAGE_CHECK(build.ok && command && s.active() && changed());
    if (!command || !s.active()) return;
    JAGE_CHECK(!ed::find_editor_command("garden.label") && command->extension && command->params.size() == 4);
    JAGE_CHECK(j::write(s.run("help.commands").value).find("garden.label") != std::string::npos);
    const auto tools = mcp.tools();
    const auto* tool = [&]() -> const j::Value* {
        for (const auto& t : tools.as_array()) if (t.find("name")->as_string() == "garden.label") return &t;
        return nullptr;
    }();
    JAGE_CHECK(tool && tool->find("inputSchema"));
    if (!tool || !tool->find("inputSchema")) return;
    const auto& schema = *tool->find("inputSchema");
    JAGE_CHECK(schema.find("required") && schema.find("required")->as_array().size() == 4);
    JAGE_CHECK(j::write(schema).find("integer") != std::string::npos && j::write(schema).find("boolean") != std::string::npos);
    JAGE_CHECK(schema.find("additionalProperties") && !schema.find("additionalProperties")->as_bool() && j::write(schema).contains("2147483647"));
    ed::McpServer channel(s, ed::ToolSurface::Channel);
    JAGE_CHECK(j::write(channel.tools()).find("garden.label") == std::string::npos);
    const auto before = s.active()->doc->content_hash();
    const auto mark = s.undo_mark();
    const auto args = obj({{"first", j::Value(first)}, {"second", j::Value(second)}, {"start", j::Value(4)}, {"plural", j::Value(true)}});
    const auto call = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"garden.label","arguments":)" + j::write(args) + "}}";
    ed::McpAllowance closed;
    closed.no_code = true;
    ed::McpServer without_code(s, ed::ToolSurface::Full, std::move(closed));
    JAGE_CHECK(without_code.handle(call).contains("--no-code") && s.active()->doc->content_hash() == before);
    auto bad = args;
    bad.set("start", j::Value(4.5));
    JAGE_CHECK(!s.run("garden.label", bad).ok && s.run("garden.label").error.find("first") != std::string::npos);
    bad = args;
    bad.set("second", j::Value("zzzzzz"));
    JAGE_CHECK(!s.run("garden.label", bad).ok && s.active()->doc->content_hash() == before);
    JAGE_CHECK(!s.run("garden.broken", obj({{"id", j::Value(first)}})).ok);
    JAGE_CHECK(s.run("garden.broken", obj({{"id", j::Value(first)}})).error.find("faulted") != std::string::npos);
    JAGE_CHECK(console_count(s, "label failed here") == 1 && s.active()->doc->content_hash() == before && s.undo_mark() == mark);
    const auto log = p::join(root, "changes.log");
    JAGE_CHECK(s.set_command_log(log, error));
    std::string chosen;
    j::Value given;
    const auto choose = [&](std::string_view name, const j::Value& params) { chosen = name; given = params; };
    {
        auto picker = ed::make_panel("picker");
        picker->choose = choose;
        picker->state = obj({{"command", j::Value("garden.scale")}, {"params", obj({})}, {"query", j::Value("1e40")}});
        jage::ui::Document prompt;
        picker->build(s, prompt.root());
        JAGE_CHECK(picker->key(s, p::Key::Enter) && chosen.empty() && prompt.root().find("picker-error") &&
                   prompt.root().find("picker-error")->text().contains("size"));
    }
    auto palette = ed::make_panel("palette");
    palette->state = obj({{"query", j::Value("Label Pair")}});
    palette->choose = choose;
    jage::ui::Document page;
    palette->build(s, page.root());
    JAGE_CHECK(page.root().find("palette-command-garden.label") && palette->key(s, p::Key::Enter) && chosen == "garden.label");
    for (const auto& [key, value] : args.as_object()) {
        const auto* ask = ed::command_ask(s, chosen, given);
        JAGE_CHECK(ask && ask->param == key);
        if (!ask) return;
        auto picker = ed::make_panel("picker");
        picker->choose = choose;
        const auto text = value.type() == j::Type::String ? value.as_string() : key == "start" ? "4" : "true";
        picker->state = obj({{"command", j::Value(chosen)}, {"params", given}, {"query", j::Value(text)}});
        jage::ui::Document prompt;
        picker->build(s, prompt.root());
        JAGE_CHECK(prompt.root().find("picker-field") && picker->key(s, p::Key::Enter));
    }
    JAGE_CHECK(!ed::command_ask(s, chosen, given) && s.run(chosen, given).ok);
    JAGE_CHECK(s.set_command_log("", error));
    JAGE_CHECK(s.undo_mark() == mark + 1 && s.save_all(error));
    const auto expected = files();
    JAGE_CHECK(std::ranges::any_of(expected, [](const auto& f) { return f.second.find("Plants 5") != std::string::npos; }));
    const auto undo = [&] {
        JAGE_CHECK(s.run("edit.undo").ok && s.active()->doc->content_hash() == before);
        JAGE_CHECK(s.save_all(error) && files() != expected);
    };
    undo();
    const auto reply = mcp.handle(call);
    JAGE_CHECK(reply.find("edits") != std::string::npos && s.save_all(error) && files() == expected);
    undo();
    std::size_t applied = 0;
    JAGE_CHECK(s.replay(log, applied, error) && applied == 1 && s.save_all(error) && files() == expected);
    undo();
    const auto label = obj({{"name", j::Value("garden.label")}});
    JAGE_CHECK(s.run("extension.disable", label).ok && changed() && !ed::find_editor_command(s, "garden.label"));
    JAGE_CHECK(s.run("extension.enable", label).ok && changed() && ed::find_editor_command(s, "garden.label"));
    s.unload_edit_schemas();
    JAGE_CHECK(changed() && j::write(mcp.tools()).find("garden.label") == std::string::npos && !s.run("garden.label", args).ok);
    s.shutdown();
    const std::string a = "first=" + first, b = "second=" + second;
    p::ProcessResult run;
    const std::string_view list[] = {"edit", "list", "--project", root, "--trust-extensions"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, list, run, 0) && run.stdout_text.find("garden.label") != std::string::npos);
    const std::string_view help[] = {"edit", "help", "garden.label", "--project", root, "--trust-extensions"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, help, run, 0) && run.stdout_text.find("integer, required") != std::string::npos);
    const std::string_view edit[] = {"edit", "garden.label", "--project", root, "--trust-extensions", "--scene", "main", a, b, "start=4", "plural=true"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, edit, run, 0) && files() == expected);
}

JAGE_TEST(script_extensions, sections_bind_the_generated_fields_and_read_back_the_same_rows_for_a_selection) {
    const jage::test::TempDir dir("inspector-section", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    JAGE_CHECK(p::write_text(p::join(root, "source/Harvest.cs"), R"(using Jage;
[Component("Crop")]
public partial struct Harvest {
    [Range(0, 100)] public int ripe;
    public int price;
    public int debug;
    public int days;
}
)"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Crop.uss"), ".crop-note { font-size: var(--type-xs); }"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Bad.uss"), ".bad {\n color: red;\n}"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Inspector.cs"), R"(using Jage.Editor;
using Jage.UI;
using System.Text.Json.Nodes;

[InspectorSection(typeof(Harvest))]
public sealed class CropInspector : InspectorSection {
    public override void Build(InspectorBuilder inspector) {
        Jage.Log.Info("crop", "built the crop rows");
        inspector.StyleSheet("Crop.uss");
        inspector.Hide("debug");
        inspector.Group("Fruit", group => {
            group.Field("ripe");
            group.Info(v => "Selected " + v.Count + " at " + v.Component.GetProperty("ripe").GetInt32());
            group.Button("Ripen", "garden.ripen", new JsonObject { ["id"] = inspector.Entity });
        });
        var label = new Label("Fresh fruit") { Name = "fresh" };
        label.AddClass("crop-note");
        inspector.Add(label);
    }
    [EditorCommand("garden.ripen")]
    public static void Ripen(EditorContext c, string id) => c.Apply(SceneEdit.SetProperty(id, "Crop", "ripe", 100));
}
[InspectorSection(typeof(Harvest))]
public sealed class BrokenInspector : InspectorSection {
    public override void Build(InspectorBuilder b) { b.Hide("days"); throw new System.Exception("broken crop row"); }
}
[InspectorSection(typeof(Harvest))]
public sealed class DuplicateField : InspectorSection {
    public override void Build(InspectorBuilder b) { b.Hide("ripe"); }
}
[InspectorSection(typeof(Harvest))]
public sealed class RawStyle : InspectorSection {
    public override void Build(InspectorBuilder b) { b.Hide("price"); b.StyleSheet("Bad.uss"); }
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error));
    const auto built = s.run("script.schemas");
    if (!built.ok || !built.value.find("editor")) std::printf("%s %s\n", built.error.c_str(), j::write(built.value).c_str());
    JAGE_CHECK(built.ok && built.value.find("editor") && s.open_scene("main", error));
    if (!s.active() || !built.value.find("editor")) return;
    auto& doc = *s.active()->doc;
    std::vector<jage::scene::LocalId> ids;
    for (int i = 0; i < 1000; ++i) {
        auto& e = doc.create("Plant", {});
        e.components["Crop"] = obj({{"ripe", j::Value(i % 2)}, {"price", j::Value(5)}, {"debug", j::Value(9)}, {"days", j::Value(7)}});
        ids.push_back(e.id);
        if (i == 0) {
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
        }
    }
    s.select({ids[0]}, ids[0]);
    auto panel = ed::make_panel("inspector");
    jage::ui::Document page;
    auto& body = page.root();
    panel->build(s, body);
    JAGE_CHECK(console_count(s, "built the crop rows") == 1 && console_count(s, "broken crop row") == 1 && console_count(s, "editor/Bad.uss:2:") == 1);
    auto* section = body.find("section-CropInspector");
    JAGE_CHECK(section && section->find("fresh") && section->find("fresh")->text() == "Fresh fruit");
    JAGE_CHECK(!body.find("field-Crop-debug") && body.find("field-Crop-price") && body.find("field-Crop-days"));
    auto* row = section ? section->find("field-Crop-ripe") : nullptr;
    JAGE_CHECK(row);
    if (!row) {
        for (const auto& entry : s.console()) std::printf("    %s\n", entry.message.c_str());
        return;
    }
    const auto read = [&] {
        auto result = s.run("inspector.read");
        JAGE_CHECK(result.ok);
        return result.value;
    };
    const auto snapshot = read();
    const auto initial = j::write(snapshot);
    const auto matches = [](const auto& self, const jage::ui::Element& parent, const j::Array& rows, std::size_t offset) -> bool {
        if (parent.child_count() != offset + rows.size()) return false;
        for (const auto& item : rows) {
            const auto* child = parent.child(offset++);
            const auto& kind = item.find("kind")->as_string();
            if (kind == "group") {
                if (!child->has_class("jage-struct") || !child->child(0) || child->child(0)->text() != item.find("text")->as_string() ||
                    !self(self, *child, item.find("rows")->as_array(), 1)) return false;
            } else if (kind == "field") {
                if (!child->has_class("jage-field") || child->name() != "field-Crop-" + item.find("path")->as_string()) return false;
            } else if (kind == "element") {
                const auto& tree = *item.find("tree");
                if (child->type() != tree.find("type")->as_string() || child->name() != tree.find("name")->as_string() ||
                    child->text() != tree.find("text")->as_string()) return false;
            } else {
                if (kind != "info" && kind != "button" && kind != "error") return false;
                if (child->type() != (kind == "button" ? "Button" : "Label") || child->text() != item.find("text")->as_string()) return false;
                if (child->has_class("jage-palette-error") != (kind == "error")) return false;
            }
        }
        return true;
    };
    std::vector<std::string> displayed, reported;
    body.visit([&](jage::ui::Element& e) { if (e.name().starts_with("section-")) displayed.push_back(e.name()); });
    if (const auto* cards = snapshot.find("components")) for (const auto& card : cards->as_array()) {
        for (const auto& part : card.find("sections")->as_array()) {
            const auto& name = reported.emplace_back("section-" + part.find("name")->as_string());
            const auto* placed = body.find(name);
            JAGE_CHECK(placed && matches(matches, *placed, part.find("rows")->as_array(), 0));
        }
    }
    JAGE_CHECK(reported.size() == 4 && reported == displayed);
    for (const char* text : {"Fruit", "Selected 1 at 0", "garden.ripen", "Fresh fruit", "broken crop row", "Bad.uss:2:", "Another section already uses", "price", "days", "ripe"})
        JAGE_CHECK(initial.contains(text));
    JAGE_CHECK(!initial.contains("\"debug\"") && console_count(s, "built the crop rows") == 1 && console_count(s, "broken crop row") == 1);
    jage::ui::Element* field = nullptr;
    jage::ui::Element* slider = nullptr;
    jage::ui::Element* button = nullptr;
    row->visit([&](jage::ui::Element& e) { if (e.type() == "TextField") field = &e; if (e.type() == "Slider") slider = &e; });
    section->visit([&](jage::ui::Element& e) { if (e.type() == "Button" && e.text() == "Ripen") button = &e; });
    JAGE_CHECK(field && field->on_change && slider && slider->on_change && button && button->on_click);
    if (!field || !field->on_change || !slider || !slider->on_change || !button || !button->on_click) return;
    const auto log = p::join(root, "edit.log");
    const auto before = s.undo_mark();
    JAGE_CHECK(s.set_command_log(log, error));
    field->set_text("20");
    field->on_change(*field);
    JAGE_CHECK(s.set_command_log("", error));
    std::string recorded;
    JAGE_CHECK(p::read_text(log, recorded) && recorded.contains("property.set") && recorded.find("property.set") == recorded.rfind("property.set"));
    JAGE_CHECK(s.undo_mark() == before + 1 && j::write(read()).contains("Selected 1 at 20"));
    JAGE_CHECK(console_count(s, "built the crop rows") == 1);
    JAGE_CHECK(slider->attribute("data-scale") == "log");
    const auto position = [](double percent) { return std::log10(1.0 + percent * 99.99) / 4.0; };
    slider->set_value(position(30));
    slider->on_change(*slider);
    slider->set_pseudo(jage::ui::Pseudo::Active, true);
    for (int i = 31; i <= 50; ++i) { slider->set_value(position(i)); slider->on_change(*slider); }
    slider->set_pseudo(jage::ui::Pseudo::Active, false);
    JAGE_CHECK(s.undo_mark() == before + 2);
    JAGE_CHECK(j::write(read()).contains("Selected 1 at 50"));
    JAGE_CHECK(s.run("edit.undo").ok && j::write(read()).contains("Selected 1 at 20"));
    button->on_click(*button);
    JAGE_CHECK(j::write(read()).contains("Selected 1 at 100"));
    s.select(ids, ids.front());
    jage::test::timing_bound("Inspector section for 1000 selected entities", jage::test::Bound::AtMost, 5.0, "ms", [&] {
        body.clear_children();
        const auto start = p::monotonic_ns();
        panel->build(s, body);
        return static_cast<double>(p::monotonic_ns() - start) / 1e6;
    });
    JAGE_CHECK(console_count(s, "built the crop rows") == 2);
    auto* mixed = body.find("field-Crop-ripe");
    JAGE_CHECK(mixed && mixed->has_class("jage-field--mixed"));
    const auto many = read();
    JAGE_CHECK(j::write(many).contains("Selected 1000 at 100") && many.find("count") && many.find("count")->as_int() == 1000);
    JAGE_CHECK(console_count(s, "broken crop row") == 1 && console_count(s, "editor/Bad.uss:2:") == 1);
    field = nullptr;
    if (mixed) mixed->visit([&](jage::ui::Element& e) { if (e.type() == "TextField") field = &e; });
    JAGE_CHECK(field && field->on_change);
    if (field && field->on_change) {
        field->set_text("75");
        field->on_change(*field);
        const auto all = [&](int expected) {
            return std::ranges::all_of(ids, [&](const auto id) {
                const auto* e = doc.find(id);
                const auto it = e->components.find("Crop");
                return it != e->components.end() && it->second.find("ripe") && it->second.find("ripe")->as_int() == expected;
            });
        };
        JAGE_CHECK(all(75) && s.run("edit.undo").ok && !all(75));
        JAGE_CHECK(j::write(read()).contains("Selected 1000 at 100"));
    }
    s.select({ids[0]}, ids[0]);
    JAGE_CHECK(j::write(read()).contains("Selected 1 at 100"));
    const auto calls = console_count(s, "built the crop rows");
    s.close_scene("main");
    JAGE_CHECK(s.open_scene("main", error));
    s.select({ids[0]}, ids[0]);
    JAGE_CHECK(j::write(read()).contains("Selected 1 at 0") && console_count(s, "built the crop rows") == calls + 1);
    const auto ripen = obj({{"name", j::Value("garden.ripen")}});
    JAGE_CHECK(s.run("extension.disable", ripen).ok && j::write(read()).contains("Enable garden.ripen"));
    JAGE_CHECK(s.run("extension.enable", ripen).ok && !j::write(read()).contains("Enable garden.ripen"));
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Plant")}})).ok);
    const auto* plant = s.active()->doc->find(ids[0]);
    JAGE_CHECK(plant && plant->prefab && !plant->components.contains("Crop"));
    if (!plant || !plant->prefab) return;
    const auto folder = p::join(root, "prefabs/Plant/objects");
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(folder, files) && !files.empty());
    if (files.empty()) return;
    const auto file = p::join(folder, files.front().name);
    std::string original, after;
    JAGE_CHECK(p::read_text(file, original) && original.contains("Crop"));
    const auto mark = s.undo_mark();
    JAGE_CHECK(s.run("garden.ripen", obj({{"id", j::Value(ids[0].str())}})).ok);
    const auto& overrides = s.active()->doc->find(ids[0])->prefab->overrides;
    JAGE_CHECK(overrides.size() == 1 && overrides[0].path == "Crop/ripe" && overrides[0].value.as_int() == 100);
    JAGE_CHECK(s.undo_mark() == mark + 1 && p::read_text(file, after) && after == original);
    JAGE_CHECK(s.run("edit.undo").ok && s.undo_mark() == mark && s.active()->doc->find(ids[0])->prefab->overrides.empty());
    JAGE_CHECK(s.run("extension.disable", obj({{"name", j::Value("CropInspector")}})).ok && j::write(read()).contains("\"debug\""));
    s.unload_edit_schemas();
    JAGE_CHECK(!console_count(s, "was not collected"));
    s.shutdown();
}

JAGE_TEST(script_extensions, a_window_and_scene_overlay_keep_state_and_place_without_painting_while_idle) {
    const jage::test::TempDir dir("project-windows", false);
    const auto& root = dir.path();
    std::string error;
    if (!code_project(root, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Planner.cs"), R"(using Jage.Editor;
using Jage.UI;
using System.Text.Json.Nodes;

[EditorPanel("waves.plan", "Wave Planner")]
public sealed class Planner : EditorPanel {
    private Label summary = null!;
    public override void Build(Element root) {
        State["builds"] = (State["builds"]?.GetValue<int>() ?? 0) + 1;
        summary = new Label { Name = "wave-count" };
        root.Add(summary);
        var button = CommandButton("Place marker", "entity.create", new JsonObject { ["name"] = "Runner" });
        button.Name = "place-marker";
        root.Add(button);
    }
    public override void Refresh() => summary.Text = "Selected " + Selection.Count;
}
[EditorPanel("waves.count", "Waves", PanelCorner.BottomLeft)]
public sealed class Counter : EditorPanel {
    public override void Build(Element root) => root.Add(new Label("Three waves") { Name = "in-corner" });
}
[EditorPanel("waves.duplicate")]
public sealed class Duplicate : EditorPanel {
    public override void Build(Element root) {
        root.Add(new ModelPreview("runner", ""));
        root.Add(new ModelPreview("runner", ""));
    }
}
[EditorPanel("waves.fault")]
public sealed class Failed : EditorPanel {
    public override void Build(Element root) {
        root.Add(new Label("Incomplete"));
        throw new System.Exception("wave build stopped");
    }
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error));
    const auto built = s.run("script.schemas");
    if (!built.ok || !built.value.find("editor")) std::printf("%s %s\n", built.error.c_str(), j::write(built.value).c_str());
    JAGE_CHECK(built.ok && built.value.find("editor"));
    if (!built.ok || !built.value.find("editor")) return;
    const auto handles = jage::scripting::bindings::ui_element_handles();
    const auto args = [](const char* id) { return obj({{"panel", j::Value(id)}}); };
    const auto read = [&](const char* id) { return s.run("panel.read", args(id)); };
    JAGE_CHECK(j::write(read("waves.duplicate").value).contains("unique name"));
    JAGE_CHECK(read("waves.fault").value.find("error") && read("waves.fault").value.find("error"));
    JAGE_CHECK(console_count(s, "wave build stopped") == 1 && jage::scripting::bindings::ui_element_handles() == handles);
    {
        ed::EditorApp app(s, true);
        if (!app.init(error) || !s.open_scene("main", error) || !app.frame(0.016f)) {
            std::printf("    opening the planner: %s\n", error.c_str());
            JAGE_CHECK(false);
            return;
        }
        const auto frame = [&] { JAGE_CHECK(app.frame(0.016f)); };
        const auto find = [&](std::string_view name) { return app.main_window().doc->root().find(name); };
        const auto menu = ed::menu_items(s, app.layout(), "Window", {});
        JAGE_CHECK(std::ranges::any_of(menu, [](const auto& item) { return item.text == "Wave Planner"; }));
        JAGE_CHECK(s.run("window.dock", obj({{"panel", j::Value("waves.plan")}, {"beside", j::Value("inspector")}, {"edge", j::Value("left")}})).ok);
        frame();
        JAGE_CHECK(app.layout().contains("waves.plan") && find("place-marker") && find("wave-count"));
        if (!find("place-marker") || !find("place-marker")->on_click) return;
        const auto place = app.layout().text();
        JAGE_CHECK(s.run("window.show", args("waves.count")).ok);
        frame();
        JAGE_CHECK(find("corner-BottomLeft") && find("in-corner") && !app.layout().contains("waves.count"));
        const auto before = s.undo_mark();
        find("place-marker")->on_click(*find("place-marker"));
        frame();
        JAGE_CHECK(s.undo_mark() == before + 1 && find("wave-count") && find("wave-count")->text() == "Selected 1");
        const auto view = read("waves.plan");
        JAGE_CHECK(view.ok && view.value.find("state") && view.value.find("state")->find("builds") && view.value.find("state")->find("builds")->as_int() == 1 &&
                   j::write(view.value).contains("Selected 1") && j::write(view.value).contains("entity.create"));
        JAGE_CHECK(s.run("edit.undo").ok);
        for (int i = 0; i < 10; ++i) frame();
        const auto paints = app.repaints();
        const auto kept = j::write(s.run("extension.list").value);
        for (int i = 0; i < 5; ++i) frame();
        JAGE_CHECK(app.repaints() == paints && j::write(s.run("extension.list").value) == kept);
        s.unload_edit_schemas();
        JAGE_CHECK(jage::scripting::bindings::ui_element_handles() == handles && s.refresh_edit_schemas_from_disk(&error));
        frame();
        const auto again = read("waves.plan");
        JAGE_CHECK(again.ok && again.value.find("state") && again.value.find("state")->find("builds") && again.value.find("state")->find("builds")->as_int() == 2);
        JAGE_CHECK(app.layout().text() == place && find("place-marker") && find("in-corner"));
        JAGE_CHECK(s.run("window.close", args("waves.count")).ok);
        frame();
        JAGE_CHECK(!find("in-corner"));
        s.unload_edit_schemas();
        frame();
        JAGE_CHECK(!read("waves.plan").ok && !find("place-marker") && !app.layout().contains("waves.plan"));
        JAGE_CHECK(jage::scripting::bindings::ui_element_handles() == handles);
    }
    s.shutdown();
}

namespace {
void live_model(ed::Session& s, ed::EditorApp& app, const std::string& source) {
    auto& device = *app.host().device();
    if (device.capabilities().backend == jage::rhi::Backend::Null) return;
    auto& canvas = *app.host().renderer();
    ed::EditorImageProvider images(s);
    auto& views = images.views();
    views.use_device(&device);
    jage::ui::TextureRef ref;
    JAGE_CHECK(images.resolve(source, ref, nullptr));
    jage::ui::DrawList visible;
    visible.image({0, 0, 320, 240}, ref, {1, 1, 1, 1});
    const auto draw = [&] {
        const jage::core::FrameThread thread("model preview");
        views.begin_frame();
        views.painted(app.main_window(), visible);
        device.begin_frame();
        canvas.begin_frame();
        views.draw(canvas);
        device.end_frame();
    };
    jage::core::reset_frame_load_waits();
    const jage::test::HangDeadline deadline;
    do {
        draw();
        if (views.texture(source).valid() && !views.stale(app.main_window())) break;
        p::sleep_ns(1'000'000);
    } while (deadline.open());
    const auto texture = views.texture(source);
    JAGE_CHECK(texture.valid() && !views.stale(app.main_window()) && images.take_pending().empty());
    views.retain({}, &canvas);
    JAGE_CHECK(!device.alive(texture));
    const auto waits = jage::core::frame_load_waits();
    if (waits.count) std::printf("    preview waited for %s\n", waits.longest.c_str());
    JAGE_CHECK(waits.count == 0);
}
}  // namespace

JAGE_TEST(script_extensions, a_drag_orbits_the_model_in_a_project_window_and_leaves_the_scene_alone) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir dir("model-preview", false);
    const auto root = dir.child("Studio");
    std::string error;
    JAGE_CHECK(ed::new_project(root, "Studio", "game", error));
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Studio.cs"), R"(using Jage.Editor;
using Jage.UI;
[EditorPanel("studio.model", "Model Studio")]
public sealed class ModelStudio : EditorPanel {
    private ModelPreview figure = null!;
    public override void Build(Element root) {
        var group = new Element();
        figure = new ModelPreview("figure", "aaaaal", 320, 240);
        group.Add(figure);
        root.Add(group);
    }
    public override void Refresh() => figure.Entity = Selection.Count == 0 ? "aaaaal" : Selection[0];
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.trust_on_open = true;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1280, 900);
    JAGE_CHECK(app.open_project(root, error));
    s.jage_program = JAGE_CLI_BINARY;
    auto built = s.run("script.schemas");
    (void)frames_until_answered(app, s, built);
    if (!built.ok || !built.value.find("editor")) std::printf("%s %s\n", built.error.c_str(), j::write(built.value).c_str());
    JAGE_CHECK(built.ok && built.value.find("editor"));
    if (!built.ok || !built.value.find("editor")) return;
    const auto args = obj({{"panel", "studio.model"}});
    const auto read = [&] { return s.run("panel.read", args).value; };
    const auto first = read();
    JAGE_CHECK(j::write(first).contains("panel:studio.model:figure"));
    JAGE_CHECK(app.layout().dock("studio.model", "viewport", ed::DockEdge::Right));
    JAGE_CHECK(app.show_panel("studio.model") && app.frame(0.016f));
    auto& doc = *app.main_window().doc;
    const auto* picture = doc.root().find("figure");
    JAGE_CHECK(picture && picture->attribute("src") == "panel:studio.model:figure");
    if (!picture) { std::printf("%s\n", j::write(read()).c_str()); return; }
    live_model(s, app, picture->attribute("src"));
    const auto box = picture->box().world;
    JAGE_CHECK(box.width > 100 && std::abs(box.width * 0.75f - box.height) < 1);
    const auto mark = s.undo_mark();
    const auto camera = s.camera;
    const auto pixels = [&] {
        std::vector<std::uint8_t> screen, result;
        if (app.host().device()->capabilities().backend == jage::rhi::Backend::Null) return result;
        JAGE_CHECK(app.screenshot(screen, error));
        for (int y = 0; y < 120; ++y) {
            const auto row = static_cast<std::size_t>(box.y + box.height / 2 - 60) + static_cast<std::size_t>(y);
            const auto at = (row * 1280 + static_cast<std::size_t>(box.x + box.width / 2 - 60)) * 4;
            if (at + 480 <= screen.size()) result.insert(result.end(), screen.data() + at, screen.data() + at + 480);
        }
        JAGE_CHECK(result.size() == 120 * 120 * 4);
        return result;
    };
    const auto original = pixels();
    const auto turn = [&](int yaw, int pitch) {
        return s.run("panel.orbit", obj({{"panel", "studio.model"}, {"preview", "figure"}, {"yaw", yaw}, {"pitch", pitch}}));
    };
    const auto angle = [&] {
        const auto panel = read();
        const auto& group = panel.find("tree")->find("children")->as_array().front();
        return *group.find("children")->as_array().front().find("preview");
    };
    JAGE_CHECK(angle().find("width")->as_int() == 320 && angle().find("height")->as_int() == 240);
    const float x = box.x + box.width / 2, y = box.y + box.height / 2;
    doc.pointer_down({x, y, jage::ui::PointerButton::Left});
    JAGE_CHECK(doc.explicit_capture(0) == picture);
    doc.pointer_move({x - 120, y + 20});
    doc.pointer_up({x - 120, y + 20, jage::ui::PointerButton::Left});
    JAGE_CHECK(!doc.explicit_capture(0));
    JAGE_CHECK(angle().find("yaw")->as_double() == 85 && angle().find("pitch")->as_double() == 22);
    const auto rotated = pixels();
    if (!original.empty()) {
        std::size_t changes = 0;
        for (std::size_t i = 0; i < original.size() && i < rotated.size(); i += 4)
            if (std::abs(original[i] - rotated[i]) > 12) ++changes;
        std::printf("    %zu changed red samples at the middle of the preview\n", changes);
        JAGE_CHECK(changes > 200);
    }
    JAGE_CHECK(turn(360, 100).ok && angle().find("yaw")->as_double() == 0 && angle().find("pitch")->as_double() == 85);
    JAGE_CHECK(!s.run("panel.orbit", args).ok);
    ed::McpServer mcp(s);
    const auto call = R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"panel.orbit","arguments":{"panel":"studio.model","preview":"figure","yaw":90,"pitch":12}}})";
    JAGE_CHECK(mcp.handle(call).contains("\"isError\":false") && angle().find("yaw")->as_double() == 90);
    doc.pointer_down({x, y, jage::ui::PointerButton::Left});
    doc.pointer_cancel(0);
    doc.pointer_move({x + 25, y + 10});
    JAGE_CHECK(!doc.explicit_capture(0) && angle().find("yaw")->as_double() == 90);
    JAGE_CHECK(s.undo_mark() == mark && s.camera.yaw == camera.yaw && s.camera.pitch == camera.pitch);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Array{"aaaaab"}}})).ok && app.frame(0.016f));
    JAGE_CHECK(angle().find("message") && !turn(0, 0).ok);
    JAGE_CHECK(s.run("selection.clear").ok && app.frame(0.016f));
    JAGE_CHECK(!angle().find("message") && turn(0, 0).ok);
    JAGE_CHECK(s.run("window.close", args).ok && app.frame(0.016f) && !doc.root().find("figure"));
    JAGE_CHECK(angle().find("pitch")->as_double() == 0);
}

namespace {
bool patrol_project(const std::string& root, std::string& error) {
    if (!code_project(root, error)) return false;
    JAGE_CHECK(p::create_directories(p::join(root, "editor")));
    for (const auto* file : {"source/Patrol.cs", "editor/Guard.cs"}) {
        std::string code;
        JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT "/tests/testgame/gizmos", file), code) && p::write_text(p::join(root, file), code));
    }
    return true;
}

}  // namespace

JAGE_TEST(gizmo_extensions, a_game_draws_its_patrol_in_the_scene_stream) {
    const jage::test::TempDir dir("guard-gizmos", false);
    const auto& root = dir.path();
    std::string error;
    if (!patrol_project(root, error)) return;
    JAGE_CHECK(p::write_text(p::join(root, "source/Post.cs"), R"(using Jage;
[Component("GuardPost")]
public partial struct Post { public Vec3 half; public float offset; }
)"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/Failures.cs"), R"(using Jage;
using Jage.Editor;

public static class Failures {
    [GizmoDrawer(typeof(Post))]
    public static void Bounds(GizmoChunk<Post> posts, GizmoWriter w) {
        for (int i = 0; i < posts.Count; i++) if (w.Begin(i)) {
            w.Box(nameof(Post.half), default, posts[i].half);
            w.Axis(nameof(Post.offset), Vec3.Up, Vec3.Right, posts[i].offset);
        }
    }

    [GizmoDrawer(typeof(Patrol), Volatile = true)]
    public static void Broken(GizmoChunk<Patrol> guards, GizmoWriter w) {
        if (w.Begin(0)) w.Line(Vec3.Zero, Vec3.Up);
        throw new System.Exception("patrol drawer failed");
    }

    [GizmoDrawer(typeof(Patrol))]
    public static void Slow(GizmoChunk<Patrol> guards, GizmoWriter w) {
        if (w.Begin(0)) w.Line(Vec3.Zero, Vec3.Up);
        System.Threading.Thread.Sleep(125);
    }

    [GizmoDrawer(typeof(Patrol), MaxDistance = 1)]
    public static void Near(GizmoChunk<Patrol> guards, GizmoWriter w) {
        if (!w.Begin(0)) return;
        w.Icon(Vec3.Up, GizmoIcon.Camera);
        w.Label(Vec3.Up, "Wächter");
        w.Triangle(Vec3.Zero, Vec3.Up, Vec3.Right);
        w.Arc(default, Vec3.Right, Vec3.Up, 0, 1, GizmoFill.Solid);
        w.Box(default, Vec3.One, GizmoFill.Solid);
        w.Cylinder(default, Vec3.Up, 1);
        w.Capsule(default, Vec3.Up, 1);
        w.Sphere(default, 1, GizmoFill.Solid);
        if (!w.Mesh(stackalloc Vec3[] { default, Vec3.Up, Vec3.Right }, stackalloc int[] {0, 1, 2}) ||
            w.Mesh(default, stackalloc int[] {0, 1, 2})) throw new System.Exception("bad triangle list");
    }
}
)"));
    ed::Session s;
    s.install_console_sink();
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error));
    const auto built = s.run("script.schemas");
    if (!built.ok || !built.value.find("editor")) std::printf("%s %s\n", built.error.c_str(), j::write(built.value).c_str());
    JAGE_CHECK(built.ok && built.value.find("editor") && s.open_scene("main", error));
    if (!s.active() || !built.value.find("editor")) return;
    auto& e = s.active()->doc->create("Lookout", {});
    e.components["GuardPatrol"] = obj({{"range", j::Value(3)}, {"next", j::Value(j::Array{j::Value(2), j::Value(1), j::Value(0)})}});
    e.components["GuardPost"] = obj({{"half", j::Value(j::Array{j::Value(1), j::Value(1), j::Value(1)})}, {"offset", j::Value(-2)}});
    const auto id = e.id;
    s.camera = {0, 0, 10, 0, 0, 10, 60};
    const auto list = [&] {
        auto result = s.run("gizmo.list", obj({{"type", j::Value("GuardPatrol")}, {"width", j::Value(800)}, {"height", j::Value(600)}}));
        JAGE_CHECK(result.ok);
        return j::write_line(result.value);
    };
    const auto path = list();
    if (!path.contains("Guard.Path")) std::printf("    %s %s\n", path.c_str(), j::write(s.run("extension.list").value).c_str());
    JAGE_CHECK(!path.contains("Failures.") && !list().contains("Failures."));
    const auto report = j::write(s.run("extension.list").value);
    JAGE_CHECK(report.contains("patrol drawer failed") && report.contains("exceeded 100 ms"));
    JAGE_CHECK(console_count(s, "Failures.Slow stopped") == 1 && console_count(s, "Failures.Broken stopped") == 1);
    JAGE_CHECK(path.contains("Guard.Path") && path.contains("\"pickable\":true") && !path.contains("Guard.Sight"));
    s.select({id}, id);
    const auto selected = list();
    JAGE_CHECK(selected.contains("Lookout") && selected.contains("Wächter") && selected.contains("triangle") && selected.contains("icon"));
    JAGE_CHECK(selected.contains("Guard.Sight:range") && selected.contains("Guard.Sight:next"));
    ed::DockLayout layout;
    const auto menu = ed::menu_items(s, layout, "View/Overlays", {});
    JAGE_CHECK(std::ranges::any_of(menu, [](const auto& item) { return item.text == "Guard.Sight" && item.checked; }));
    JAGE_CHECK(s.run("extension.disable", obj({{"name", j::Value("Guard.Sight")}})).ok);
    JAGE_CHECK(!list().contains("Guard.Sight") && list().contains("Guard.Path"));
    JAGE_CHECK(s.run("extension.enable", obj({{"name", j::Value("Guard.Sight")}})).ok && list().contains("Guard.Sight"));
    s.snap.enabled = true;
    s.snap.move = 0.5f;
    const auto drag = [&](const char* binding, float from, float to, float y) {
        auto screen = [&](float x) {
            float px, py, depth;
            const float at[3] = {x, y, 0};
            JAGE_CHECK(ed::world_to_view(s.camera, 800, 600, at, px, py, depth));
            return std::pair{j::Value(static_cast<double>(px)), j::Value(static_cast<double>(py))};
        };
        const auto press = screen(from), end = screen(to);
        const auto handle = "field:" + id.str() + ":Failures.Bounds:" + binding;
        const auto result = s.run("gizmo.drag", obj({{"handle", j::Value(handle)}, {"width", j::Value(800)}, {"height", j::Value(600)},
                                      {"x0", press.first}, {"y0", press.second}, {"x", end.first}, {"y", end.second}}));
        JAGE_CHECK(result.ok);
        return result.value;
    };
    const auto box = drag("half:x-", -1, -1.6f, 0);
    JAGE_CHECK(box.find("value") && box.find("value")->as_array()[0].as_double() == 1.5);
    const auto axis = drag("offset", -2, -1.4f, 1);
    JAGE_CHECK(axis.find("value") && axis.find("value")->as_double() == -1.5);
    JAGE_CHECK(s.run("extension.trust", obj({{"allow", j::Value(false)}})).ok);
    JAGE_CHECK(!s.extensions_allowed() && !list().contains("Guard."));
}

namespace {
auto scene_files(const std::string& root) {
    std::vector<std::pair<std::string, std::string>> files;
    const auto scene = p::join(root, "scenes/main");
    std::string text;
    JAGE_CHECK(p::read_text(p::join(scene, "scene.json"), text));
    files.emplace_back("scene.json", text);
    std::vector<p::FileInfo> entries;
    const auto objects = p::join(scene, "objects");
    JAGE_CHECK(p::list_directory(objects, entries));
    for (const auto& file : entries) if (file.name.ends_with(".json")) {
        JAGE_CHECK(p::read_text(p::join(objects, file.name), text));
        files.emplace_back(file.name, text);
    }
    std::ranges::sort(files);
    return files;
}

void patrol_drag(bool flat) {
    const jage::test::TempDir dir(flat ? "patrol-flat" : "patrol-space", false);
    const auto& root = dir.path();
    std::string error;
    if (!patrol_project(root, error)) return;
    std::vector<std::string> arguments;
    decltype(scene_files(root)) expected;
    {
        ed::Session s;
        s.autosave_enabled = false;
        s.trust_on_open = true;
        ed::EditorApp app(s, true);
        if (!app.init(error) || !app.open_project(root, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        app.set_size(1280, 800);
        s.jage_program = JAGE_CLI_BINARY;
        auto built = s.run("script.schemas");
        (void)frames_until_answered(app, s, built);
        if (!built.ok || !jage::schema::find_type("GuardPatrol")) {
            std::printf("    schemas %s %s\n", built.error.c_str(), j::write(built.value).c_str());
            JAGE_CHECK(false);
            return;
        }
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Guard")}})).ok);
        const auto id = s.primary();
        const j::Value target(id.str());
        if (!s.active()->doc->find(id)->components.contains("Transform"))
            JAGE_CHECK(s.run("component.add", obj({{"id", target}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", target}, {"type", j::Value("GuardPatrol")}})).ok);
        const auto set = [&](const char* name, const j::Value& v) {
            JAGE_CHECK(s.run("property.set", obj({{"id", target}, {"type", j::Value("GuardPatrol")}, {"field", j::Value(name)}, {"value", v}})).ok);
        };
        set("range", j::Value(3));
        set("next", j::Value(j::Array{j::Value(2), j::Value(1), j::Value(0)}));
        s.select({id}, id);
        s.tool = "select";
        if (flat) JAGE_CHECK(s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
        s.camera.x = s.camera.y = 0;
        s.camera.z = 10;
        s.camera.pitch = s.camera.yaw = 0;
        s.camera.fov = 60;
        s.camera.ortho_size = 5;
        s.snap.enabled = !flat;
        s.snap.move = 0.5f;
        s.snap.world = true;
        s.snap.cell = flat;
        s.snap.neighbour = s.snap.pixel = false;
        JAGE_CHECK(s.save_all(error) && s.save_preferences(error));
        JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
        const auto canvas = [&] { return app.main_window().doc->root().find("viewport-canvas"); };
        JAGE_CHECK(canvas());
        if (!canvas()) return;
        const auto r = canvas()->box().world;
        const auto project = [&](float x, float& px, float& py) {
            const float world[3] = {x, flat ? 1.0f : 1.6f, 0};
            float depth = 0;
            JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, world, px, py, depth));
            px = std::round(px);
            py = std::round(py);
        };
        float x0, y0, x, y;
        project(flat ? 2 : 3, x0, y0);
        project(flat ? 3.3f : 4.1f, x, y);
        const auto num = [](float f) { return j::Value(static_cast<double>(f)); };
        const auto pick = s.run("gizmo.pick", obj({{"x", num(x0)}, {"y", num(y0)}, {"width", num(r.width)}, {"height", num(r.height)}}));
        if (!pick.ok || !pick.value.find("field")) {
            std::printf("    pick at %.0f %.0f: %s %s\n", static_cast<double>(x0), static_cast<double>(y0), pick.error.c_str(), j::write(pick.value).c_str());
            JAGE_CHECK(false);
            return;
        }
        if (jage::test::require_native_backend("field handle ids")) {
            auto& view = ed::scene_view(s);
            const auto scale = view.scale();
            view.set_size(static_cast<std::uint32_t>(r.width * scale), static_cast<std::uint32_t>(r.height * scale));
            std::uint32_t width = 1, height = 1;
            std::vector<std::uint32_t> ids;
            JAGE_CHECK(view.read_ids(static_cast<std::uint32_t>(x0 * scale), static_cast<std::uint32_t>(y0 * scale), width, height, ids, error));
            if (ids.empty() || (ids.front() >> 29) != 7)
                std::printf("    pick at %d %d in %u x %u gave %x\n", static_cast<int>(x0), static_cast<int>(y0), view.width(), view.height(), ids.empty() ? 0u : ids.front());
            JAGE_CHECK(!ids.empty() && (ids.front() >> 29) == 7 && !view.drawn_entities(ids).empty());
        }
        const auto field = flat ? "next" : "range";
        JAGE_CHECK(pick.value.find("field")->as_string() == field);
        const auto args = obj({{"handle", *pick.value.find("handle")}, {"x0", num(x0)}, {"y0", num(y0)},
                               {"x", num(x)}, {"y", num(y)}, {"width", num(r.width)}, {"height", num(r.height)}});
        for (const auto& [key, value] : args.as_object())
            arguments.push_back(key + "=" + (value.type() == j::Type::String ? value.as_string() : std::to_string(value.as_double())));
        const auto before = scene_files(root);
        const auto mark = s.undo_mark();
        const auto send = [&](const char* kind, float px) {
            auto* c = canvas();
            c->on_pointer(*c, jage::ui::PointerEventRef{kind, r.x + px, r.y + y0, 1, 0, 0, false, false, false});
        };
        send("move", x0);
        send("down", x0);
        send("move", (x0 + x) * 0.5f);
        send("move", x);
        send("up", x);
        const auto* value = s.active()->doc->find(id)->components.at("GuardPatrol").find(field);
        JAGE_CHECK(value && (flat ? value->as_array()[0].as_double() == 3 : value->as_double() == 4));
        JAGE_CHECK(s.undo_mark() == mark + 1 && s.save_all(error));
        expected = scene_files(root);
        JAGE_CHECK(expected != before);
        const auto undo = [&] {
            JAGE_CHECK(s.run("edit.undo").ok && s.undo_mark() == mark && s.save_all(error));
            JAGE_CHECK(scene_files(root) == before);
        };
        undo();
        ed::McpServer mcp(s);
        const auto call = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"gizmo.drag","arguments":)" + j::write(args) + "}}";
        const auto reply = mcp.handle(call);
        if (!reply.contains(field)) std::printf("    MCP %s\n", reply.c_str());
        JAGE_CHECK(reply.contains(field) && s.save_all(error) && scene_files(root) == expected);
        undo();
        JAGE_CHECK(s.save_preferences(error));
    }
    p::ProcessResult run;
    std::vector<std::string_view> edit{"edit", "gizmo.drag", "--project", root, "--trust-extensions", "--scene", "main"};
    for (const auto& arg : arguments) edit.push_back(arg);
    const bool success = jage::test::run_process(JAGE_CLI_BINARY, edit, run, 0);
    if (!success || scene_files(root) != expected) std::printf("    CLI %s %s\n", run.stdout_text.c_str(), run.stderr_text.c_str());
    JAGE_CHECK(success && scene_files(root) == expected);
}
}  // namespace

JAGE_TEST(scene_gizmos, bound_field_drags_save_the_same_scene_from_canvas_cli_and_mcp) {
    patrol_drag(false);
    patrol_drag(true);
}

JAGE_TEST(gizmo_extensions, a_patrol_remains_visible_on_every_frame_of_a_project_reload) {
    const jage::test::TempDir dir("guard-reload", false);
    const auto& root = dir.path();
    std::string error;
    if (!patrol_project(root, error)) return;
    ed::Session s;
    s.install_console_sink();
    s.jage_program = JAGE_CLI_BINARY;
    s.frame_loop = s.auto_compile_schemas = s.open_world_in_background = true;
    s.trust_on_open = true;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error));
    const auto loads = [&] {
        const auto report = s.run("extension.list");
        const auto& units = report.value.find("units")->as_array();
        return units.empty() ? std::int64_t{} : units.front().find("loads")->as_int();
    };
    const auto until = [&](std::int64_t count) {
        const jage::test::HangDeadline wait(90);
        int frames = 0, missing = 0;
        while (loads() < count && wait.open()) {
            s.tick(0.016f);
            if (count > 1 && !j::write(s.run("gizmo.list").value).contains("Guard.Path")) ++missing;
            ++frames;
            p::sleep_ns(5'000'000);
        }
        std::printf("    load %lld: %d frames, %d missing\n", static_cast<long long>(count), frames, missing);
        return frames > 1 && missing == 0 && loads() == count;
    };
    JAGE_CHECK(until(1));
    if (loads() != 1 || !s.active()) return;
    auto& e = s.active()->doc->create("Lookout", {});
    e.components["GuardPatrol"] = obj({{"range", j::Value(3)}, {"next", j::Value(j::Array{j::Value(2), j::Value(1), j::Value(0)})}});
    s.select({e.id}, e.id);
    JAGE_CHECK(j::write(s.run("gizmo.list").value).contains("Guard.Path"));
    JAGE_CHECK(p::write_text(p::join(root, "editor/New.cs"), "public static class Another { public const int Value = 9; }"));
    JAGE_CHECK(until(2));
    s.wait_script_types();
}
