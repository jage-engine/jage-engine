// The scenes of a Play: level changes by the running game, the persistent scenes, and the same project in jage play (manual 14, "The scenes of a Play").
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace jage::audio {  // engine/audio/src/internal.hpp
void post_clip_job(std::function<void()> job);
void hold_clip_worker_for_test(bool hold);
}  // namespace jage::audio

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scripting;

constexpr double kOne = 100, kTwo = 200, kKept = 300;  // where the objects of main, level2 and kept stand

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

struct Level { const char* name; double x; int objects; bool persistent; };

bool add_level(jage::scene::Project& project, const Level& level, std::string& error) {
    jage::scene::Document doc;
    doc.set_name(level.name);
    for (int i = 0; i < level.objects; ++i)
        doc.create("Object " + std::to_string(i), {}).components["Transform"] = obj({{"position", j::Value(j::Array{j::Value(level.x), j::Value(0.0), j::Value(2.0 * i)})}});
    std::vector<jage::scene::Issue> issues;
    const bool known = project.document(level.name) != nullptr;
    return (known || project.add_document(level.name, "scene", false, level.persistent, &error)) && project.save_document(level.name, doc, issues, error, false);
}

// main with three objects, level2 with two, and the persistent scenes a case asks for.
bool levels_project(const std::string& root, std::initializer_list<Level> more, std::string& error) {
    jage::scene::Project project;
    bool made = jage::scene::Project::create(root, "PlayScenes", error) && project.open(root, error) && add_level(project, {"main", kOne, 3, false}, error) &&
                add_level(project, {"level2", kTwo, 2, false}, error);
    for (const Level& level : more) made = made && add_level(project, level, error);
    made = made && project.save(error);
    if (!made) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made);
    return made;
}

// How many objects of the running world stand at `x`.
int standing(ed::Session& s, double x) {
    int n = 0;
    if (s.world() == nullptr) return n;
    jage::ecs::Query q(*s.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, true});
    for (jage::ecs::ChunkView& v : q.chunks())
        for (const jage::scene::Transform& t : v.get_read<jage::scene::Transform>()) n += std::abs(static_cast<double>(t.position.x) - x) < 0.5 ? 1 : 0;
    return n;
}

std::string active(ed::Session& s) {
    char text[64] = {};
    JageWorld* const w = sc::handle(*s.world());
    const std::uint32_t id = sc::api().scene_active(w), n = id != 0 ? sc::api().scene_name(w, id, text, sizeof(text)) : 0;
    return std::string(text, n < sizeof(text) ? n : sizeof(text));
}

std::uint32_t load(ed::Session& s, std::string_view name, bool async = false) {
    return sc::api().scene_load(sc::handle(*s.world()), name.data(), static_cast<std::uint32_t>(name.size()), 1, async ? 1 : 0);
}

// Says what stands and what is active; true for what a player of this project has there.
bool holds(ed::Session& s, const char* when, int one, int two, int kept, std::string_view name) {
    if (s.world() == nullptr) return false;
    const int has[] = {standing(s, kOne), standing(s, kTwo), standing(s, kKept)};
    const std::string now = active(s);
    std::printf("    %s: main %d, level2 %d, kept %d, active \"%s\"\n", when, has[0], has[1], has[2], now.c_str());
    return has[0] == one && has[1] == two && has[2] == kept && now == name;
}

bool opens(ed::Session& s, const std::string& root, const char* scene) {
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    s.install_console_sink();
    return s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value(scene)}})).ok;
}
ed::CommandResult play(ed::Session& s) {
    ed::CommandResult r = s.run("play.start", obj({{"compile", j::Value(false)}}));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    return r;
}
std::size_t console_count(const ed::Session& s, std::string_view text, std::optional<jage::core::Severity> of = {}) {
    std::size_t n = 0;
    for (const ed::ConsoleEntry& e : s.console()) n += e.message.find(text) != std::string::npos && (!of || e.severity == *of) ? e.count : 0;
    return n;
}

struct UserData {  // the user's data folder below a test's own
    jage::test::TempDir dir;
    std::string before;
    bool had = false;
    explicit UserData(const char* tag) : dir(tag, false) { had = p::get_env("JAGE_USER_DATA_DIR", before); JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", dir.path())); }
    ~UserData() { JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", before) : p::unset_env("JAGE_USER_DATA_DIR")); }
    UserData(const UserData&) = delete;
    UserData& operator=(const UserData&) = delete;
};

// The lines the game below logs, in order.
std::vector<std::string> told(std::string_view text) {
    std::vector<std::string> out;
    constexpr std::string_view kMark = "scenes after ";
    for (std::size_t at = text.find(kMark); at != std::string_view::npos; at = text.find(kMark, at + 1)) {
        const std::size_t end = text.find("end", at);
        if (end == std::string_view::npos) break;
        out.emplace_back(text.substr(at, end - at));
    }
    return out;
}
}  // namespace

// Bug: the scene flow did not know the played scene, so a level the game loaded came beside it and "load this level again" gave it twice.
JAGE_TEST(play_scenes, a_level_the_running_game_loads_takes_the_place_of_the_played_scene) {
    const jage::test::TempDir dir("play-scenes-level", false);
    std::string error;
    if (!levels_project(dir.path(), {}, error)) return;
    const jage::jobs::ScopedStart pool(2);
    ed::Session s;
    JAGE_CHECK(opens(s, dir.path(), "main"));
    for (int plays = 0; plays < 2; ++plays) {
        JAGE_CHECK(play(s).ok && holds(s, "the start", 3, 0, 0, "main"));
        JAGE_CHECK(load(s, "main") != 0 && holds(s, "the same level again", 3, 0, 0, "main"));
        JAGE_CHECK(load(s, "level2") != 0 && holds(s, "level2", 0, 2, 0, "level2"));
        JAGE_CHECK(load(s, "level2") != 0 && holds(s, "level2 again", 0, 2, 0, "level2"));
        const std::uint32_t back = load(s, "main", true);
        const jage::test::HangDeadline wait(60);
        while (back != 0 && active(s) != "main" && wait.open()) { s.tick(1.0f / 60); p::sleep_ns(1'000'000); }
        JAGE_CHECK(back != 0 && holds(s, "main, loaded beside the frames", 3, 0, 0, "main"));
        JAGE_CHECK(s.run("play.stop").ok && s.world() == nullptr && s.active() != nullptr && s.active()->doc->all().size() == 3 && !s.active()->dirty);
    }
    s.shutdown();
}

// A level loaded again is the one that plays: with the changes of its tab nobody saved.
JAGE_TEST(play_scenes, a_level_loaded_again_has_the_unsaved_changes_of_its_tab) {
    const jage::test::TempDir dir("play-scenes-unsaved", false);
    std::string error;
    if (!levels_project(dir.path(), {}, error)) return;
    ed::Session s;
    JAGE_CHECK(opens(s, dir.path(), "level2") && s.run("entity.create", obj({{"name", j::Value("Late")}, {"transform", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok && s.run("entity.create", obj({{"name", j::Value("New")}, {"transform", j::Value(true)}})).ok);
    const auto unsaved = [&](std::string_view name) { const ed::OpenDocument* const d = s.document(name); return d != nullptr && d->dirty; };
    JAGE_CHECK(unsaved("main") && unsaved("level2") && s.active() != nullptr && s.active()->name == "main");
    JAGE_CHECK(play(s).ok && holds(s, "the start", 3, 0, 0, "main") && standing(s, 0) == 1);
    JAGE_CHECK(load(s, "main") != 0 && holds(s, "the same level again", 3, 0, 0, "main") && standing(s, 0) == 1);
    JAGE_CHECK(load(s, "level2") != 0 && holds(s, "level2", 0, 2, 0, "level2") && standing(s, 0) == 1);
    JAGE_CHECK(s.run("play.stop").ok && unsaved("main") && unsaved("level2"));
    s.shutdown();
}

// Bug: the editor's Play held the open scene alone, where a player loads every persistent scene before the first one.
JAGE_TEST(play_scenes, the_persistent_scenes_are_in_the_play_and_stay_through_a_level_change) {
    const jage::test::TempDir dir("play-scenes-kept", false);
    std::string error;
    if (!levels_project(dir.path(), {{"kept", kKept, 1, true}}, error)) return;
    ed::Session s;
    JAGE_CHECK(opens(s, dir.path(), "main") && play(s).ok && holds(s, "the start", 3, 0, 1, "main"));
    {  // of two cameras of one priority the later one shows, so the order of a player counts
        std::uint32_t kept = 0, first = ~0u;
        jage::ecs::Query q(*s.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, true});
        for (jage::ecs::ChunkView& v : q.chunks()) {
            const auto placed = v.get_read<jage::scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const std::uint32_t at = v.entities()[i].index;
                if (std::abs(static_cast<double>(placed[i].position.x) - kKept) < 0.5) kept = at;
                else if (at < first) first = at;
            }
        }
        JAGE_CHECK(kept < first);
    }
    JAGE_CHECK(load(s, "level2") != 0 && holds(s, "level2", 0, 2, 1, "level2"));
    JAGE_CHECK(load(s, "main") != 0 && holds(s, "back in main", 3, 0, 1, "main"));
    JAGE_CHECK(s.run("play.stop").ok && s.active() != nullptr && s.active()->doc->all().size() == 3);
    // the open scene is itself one of them: it stands once, and no scene is active before the game loads one
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("kept")}})).ok && play(s).ok && holds(s, "kept alone", 0, 0, 1, ""));
    JAGE_CHECK(load(s, "main") != 0 && holds(s, "main beside it", 3, 0, 1, "main") && s.run("play.stop").ok);
    s.shutdown();
}

JAGE_TEST(play_scenes, a_persistent_scene_that_does_not_load_is_named_and_the_play_runs_without_it) {
    const jage::test::TempDir dir("play-scenes-broken", false);
    std::string error;
    if (!levels_project(dir.path(), {{"kept", kKept, 1, true}, {"torn", 400, 1, true}}, error)) return;
    JAGE_CHECK(p::write_text(p::join(dir.path(), "scenes/torn/scene.json"), "{ torn"));
    ed::Session s;
    JAGE_CHECK(opens(s, dir.path(), "main") && play(s).ok && holds(s, "the start", 3, 0, 1, "main") && standing(s, 400) == 0);
    JAGE_CHECK(console_count(s, "persistent scene torn is not in this play", jage::core::Severity::Error) == 1);
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// The mesh colliders of a persistent scene have their shape in the play, and those of a level the game loads.
JAGE_TEST(play_scenes, mesh_colliders_of_a_persistent_scene_and_of_a_loaded_level_have_their_shape) {
    for (const bool persistent : {true, false}) {
        std::printf("    the second scene is %s\n", persistent ? "persistent" : "a level");
        const jage::test::TempDir dir("play-scenes-colliders", false);
        const std::string& root = dir.path();
        for (const char* f : {"project.json", "assets.manifest.json", "assets/colliders/pair.gltf", "assets/colliders/late.gltf", "scenes/Main/scene.json", "scenes/Main/objects/aaaaab.json",
                              "scenes/Main/objects/aaaaac.json", "scenes/Late/scene.json", "scenes/Late/objects/aaaaad.json"}) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, f), bytes) && p::create_directories(p::parent_path(p::join(root, f))) && p::write_file(p::join(root, f), bytes));
        }
        if (persistent) {
            std::string text;
            constexpr std::string_view kFlag = "\"persistent\": false";
            JAGE_CHECK(p::read_text(p::join(root, "project.json"), text));
            const std::size_t at = text.find(kFlag, text.find("\"scenes/Late\""));
            JAGE_CHECK(at != std::string::npos && p::write_text(p::join(root, "project.json"), text.replace(at, kFlag.size(), "\"persistent\": true")));
        }
        ed::Session s;
        JAGE_CHECK(opens(s, root, "Main") && s.assets() != nullptr);
        if (s.assets() == nullptr) return;
        s.assets()->scan();
        JAGE_CHECK(play(s).ok && (persistent || load(s, "Late") != 0) && s.run("sim.step", obj({{"count", j::Value(2.0)}})).ok && s.world() != nullptr);
        if (s.world() == nullptr) return;
        const auto floor = [&](float z) { jage::physics::Hit h; return jage::physics::raycast(*s.world(), {1.5f, 5, z}, {0, -1, 0}, 10, h) ? static_cast<double>(h.distance) : -1.0; };
        std::printf("    the ray on Main's floor %.2f m, on Late's %.2f m\n", floor(30), floor(50));
        JAGE_CHECK(std::abs(floor(50) - 4) < 0.01 && (persistent ? std::abs(floor(30) - 4) < 0.01 : floor(30) < 0));
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}

// A window reads the persistent scenes on a job: no frame of the start waits for a file, and the start's row names the step.
JAGE_TEST(play_scenes, a_window_reads_the_persistent_scenes_beside_its_frames) {
    const jage::test::TempDir dir("play-scenes-window", false);
    std::string error;
    if (!levels_project(dir.path(), {{"kept", kKept, 1, true}}, error)) return;
    const jage::jobs::ScopedStart pool(2);
    const jage::test::HangDeadline wait(120);
    ed::Session s;
    s.autosave_enabled = false;
    s.install_console_sink();
    ed::EditorApp app(s, true);
    s.open_world_in_background = true;
    JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
    jage::core::reset_frame_load_waits();
    JAGE_CHECK(play(s).ok);
    while (!s.playing() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
    JAGE_CHECK(s.playing() && holds(s, "the start", 3, 0, 1, "main"));
    if (!s.playing()) return;
    JAGE_CHECK(load(s, "level2", true) != 0);
    while (active(s) != "level2" && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(holds(s, "level2, loaded beside the frames", 0, 2, 1, "level2"));
    for (const std::string& cause : jage::core::frame_load_waits().causes) {
        std::printf("    a frame waited: %s\n", cause.c_str());
        JAGE_CHECK(cause.find("scene") == std::string::npos);
    }
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

// Bug: a Play asked for no clip of its scenes, so a sound that starts with the game met a clip still loading in the first step and was left out.
JAGE_TEST(play_scenes, a_sound_that_starts_with_the_game_plays_from_the_first_step_on) {
    const jage::test::TempDir dir("play-scenes-sounds", false);
    std::string error;
    if (!levels_project(dir.path(), {{"kept", kKept, 1, true}}, error)) return;
    jage::assets::AudioClip tone;
    tone.sample_rate = 48000;
    tone.channels = 1;
    for (int i = 0; i < 3 * 48000; ++i) tone.samples.push_back(static_cast<float>(i % 96) / 192.0f - 0.25f);
    JAGE_CHECK(p::create_directories(dir.child("assets")) && p::write_file(dir.child("assets/one.wav"), jage::assets::encode_wav(tone)));
    tone.samples.resize(2 * 48000);
    JAGE_CHECK(p::write_file(dir.child("assets/two.wav"), jage::assets::encode_wav(tone)));
    JAGE_CHECK(p::write_text(dir.child("assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "00000000000000a1", "path": "one.wav", "licence": "proprietary", "settings": {}},
        {"id": "00000000000000a2", "path": "two.wav", "licence": "proprietary", "settings": {}}]})"));
    for (const auto& [level, clip] : {std::pair{"main", "00000000000000a1"}, std::pair{"kept", "00000000000000a2"}}) {
        jage::scene::Project project;
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(project.open(dir.path(), error) && project.load_document(level, doc, issues, error));
        doc.create("Sound", {}).components["AudioSource"] = obj({{"clip", j::Value(clip)}, {"loop", j::Value(false)}, {"play_on_awake", j::Value(true)}});
        JAGE_CHECK(project.save_document(level, doc, issues, error, false));
    }
    ed::Session s;
    JAGE_CHECK(opens(s, dir.path(), "main"));
    for (int round = 1; round <= 2; ++round) {  // a stop lets the clips go
        JAGE_CHECK(play(s).ok && s.playing());
        if (!s.playing()) return;
        std::atomic<bool> through{false};  // what the start asked the clip worker for is done
        jage::audio::post_clip_job([&through] { through = true; });
        for (const jage::test::HangDeadline wait(120); !through && wait.open();) p::sleep_ns(1'000'000);
        JAGE_CHECK(through);
        jage::audio::hold_clip_worker_for_test(true);  // a clip the first step asks for comes too late
        s.tick(0.3f);
        const int real = jage::audio::engine().stats().real;
        jage::audio::hold_clip_worker_for_test(false);
        std::printf("    play %d: %d of 2 sounds play after the first step, %zu left out\n", round, real, console_count(s, "one-shot limit"));
        JAGE_CHECK(real == 2 && console_count(s, "one-shot limit") == 0);
        JAGE_CHECK(jage::audio::clip_encoder_thread() != p::current_thread_id());
        JAGE_CHECK(s.run("play.stop").ok);
    }
    s.shutdown();
}

// The same game code in the editor's Play and in jage play: the same objects, and the same names for the active scene.
JAGE_TEST(play_scenes, a_game_that_changes_its_level_finds_in_the_editors_play_what_jage_play_has) {
    sc::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    const UserData user("play-scenes-user");
    const jage::test::TempDir dir("play-scenes-code", false);
    const std::string& root = dir.path();
    std::string error;
    if (!levels_project(root, {{"kept", kKept, 1, true}}, error)) return;
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(p::join(root, "source/Game.cs"),
        "using Jage;\nusing Jage.Components;\n[assembly: Jage.Game(typeof(PlayScenes.Game))]\nnamespace PlayScenes {\n"
        "public sealed class Game : IGame { public void Setup(GameSetup game) => game.Add(new Walk()); }\n"
        "public sealed class Walk : ISystem {\n    private Query _all; private int _step;\n"
        "    public void Declare(SystemBuilder b) => b.Name(\"PlayScenes.walk\").Doc(\"walks through the levels\");\n"
        "    public void OnCreate(World world) => _all = world.Query<Transform>();\n    public void OnDestroy() => _all.Dispose();\n"
        "    public void OnUpdate(ref SystemContext ctx) {\n        World w = ctx.World;\n        switch (_step++) {\n"
        "            case 0: Say(w, \"the start\"); Scenes.Load(w, \"main\"); Say(w, \"the same level\"); break;\n"
        "            case 1: Scenes.Load(w, \"level2\"); Say(w, \"level2\"); break;\n"
        "            case 2: Scenes.Load(w, \"level2\"); Say(w, \"level2 again\"); break;\n        }\n    }\n"
        "    private void Say(World w, string when) {\n        int one = 0, two = 0, kept = 0;\n"
        "        using (var all = _all.CollectEntities(Jage.Collections.Allocator.Temp)) foreach (var e in all.AsSpan()) {\n"
        "            float x = w.Get<Transform>(e).position.x;\n            if (x > 299) ++kept; else if (x > 199) ++two; else if (x > 99) ++one;\n        }\n"
        "        Log.Info(\"playscenes\", $\"scenes after {when}: {one} {two} {kept} in {Scenes.Active(w).Name} end\");\n    }\n}\n}\n"));
    ed::Session s;
    JAGE_CHECK(opens(s, root, "main"));
    const ed::CommandResult r = s.run("play.start");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(r.ok && s.run("sim.step", obj({{"count", j::Value(4.0)}})).ok);
    std::string all;
    for (const ed::ConsoleEntry& e : s.console()) all += e.message + "\n";
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
    p::ProcessResult played;
    const std::string_view args[] = {"play", root, "--headless", "--frames", "20", "--fixed-hz", "60"};  // on the wall clock a few quick frames hold no step
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, played) && played.exit_code == 0);
    std::string log;
    JAGE_CHECK(p::read_text(p::join(p::normalize(user.dir.path()), "PlayScenes/client/player.log"), log));
    const std::vector<std::string> here = told(all), there = told(log);
    for (const std::string& line : here) std::printf("    the editor: %s\n", line.c_str());
    for (const std::string& line : there) std::printf("    jage play:  %s\n", line.c_str());
    if (there.size() != 4) std::printf("    jage play said:\n%s\n%s\n", played.stdout_text.c_str(), log.c_str());
    JAGE_CHECK(there.size() == 4 && here == there);
}
