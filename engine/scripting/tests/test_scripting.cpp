// Regression tests of review findings (manual chapter 22): one scenario each.
#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/host.hpp"
#include "jage/sim/sim.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/csharp.hpp"
#include "pretended_debugger.hpp"
#include "testing.hpp"
#include <atomic>
#include <span>
#include <thread>
#include <mutex>
#include <memory>
#if !defined(_WIN32)
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/un.h>
#endif

namespace sc = jage::scripting;

namespace {

bool register_layout(std::uint32_t size, std::uint32_t fields) {
    JageFieldDesc f[2]{};
    f[0] = JageFieldDesc{"a", nullptr, static_cast<std::uint32_t>(jage::schema::Kind::F32), 0, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    f[1] = JageFieldDesc{"b", nullptr, static_cast<std::uint32_t>(jage::schema::Kind::F32), 4, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    const JageTypeDesc t{"TstRelayout", "", 1, size, 4, JAGE_TYPE_COMPONENT, f, nullptr, fields, 0, nullptr, nullptr, 0, 0, nullptr};
    std::string error;
    return sc::register_types(std::span<const JageTypeDesc>(&t, 1), error);
}

}  // namespace

// Bug: a port's profile with a heap limit as text or below zero ran with no limit at all
JAGE_TEST(gc_profiles, a_port_profile_with_a_malformed_field_is_refused_and_names_it) {
    using jage::core::json::Object;
    using jage::core::json::Value;
    jage::platform::add_platform_data(Value(Object{{"gc_profiles", Value(Object{
        {"text-limit", Value(Object{{"heap_hard_limit", Value("536870912")}})},
        {"negative-limit", Value(Object{{"heap_hard_limit", Value(std::int64_t{-1})}})},
        {"fraction-region", Value(Object{{"region_bytes", Value(1.5)}})},
        {"conserve-ten", Value(Object{{"conserve_memory", Value(std::int64_t{10})}})},
        {"text-flag", Value(Object{{"server", Value("true")}})},
        {"misspelt", Value(Object{{"heap_hard_limt", Value(std::int64_t{536870912})}})},
        {"well-formed", Value(Object{{"heap_hard_limit", Value(std::int64_t{536870912})}, {"server", Value(false)}})}})}}));
    for (const char* name : {"text-limit", "negative-limit", "fraction-region", "conserve-ten", "text-flag", "misspelt"}) {
        const std::string why = sc::gc_profile_error(name);
        if (sc::find_gc_profile(name) != nullptr || why.empty()) std::printf("    %s: accepted (%s)\n", name, why.c_str());
        JAGE_CHECK(sc::find_gc_profile(name) == nullptr && why.find(std::string("gc_profiles.") + name + ".") != std::string::npos && sc::gc_profile_missing(name) == why);
    }
    JAGE_CHECK(sc::gc_profile_error("absent").empty() && sc::gc_profile_missing("absent") == "no GC profile absent");
    const sc::GcProfile* ok = sc::find_gc_profile("well-formed");
    JAGE_CHECK(ok != nullptr && ok->heap_hard_limit == 536870912u && sc::gc_profile_error("well-formed").empty());
    bool limit = false;
    if (ok != nullptr) for (const auto& [k, v] : sc::gc_runtime_properties(*ok)) limit = limit || (k == "System.GC.HeapHardLimit" && v == "536870912");
    JAGE_CHECK(limit);
}

// The server and host profiles start the runtime closed without a set_clr_diagnostics call; the editor, game and bake profiles open
JAGE_TEST(clr_diagnostics, the_server_and_host_profiles_close_the_runtime_unless_the_start_asks) {
    for (const char* closed : {"server", "host"}) JAGE_CHECK(!sc::clr_diagnostics_default(closed));
    for (const char* open : {"editor", "game", "bake"}) JAGE_CHECK(sc::clr_diagnostics_default(open));
    std::printf("    profile %s: diagnostics %s by default\n", std::string(jage::core::profile_name()).c_str(), sc::clr_diagnostics() ? "on" : "off");
    JAGE_CHECK(sc::clr_diagnostics() == sc::clr_diagnostics_default(jage::core::profile_name()));
    sc::set_clr_diagnostics(true);
    JAGE_CHECK(sc::clr_diagnostics());
    sc::set_clr_diagnostics(false);
    JAGE_CHECK(!sc::clr_diagnostics());
}

// Bug: every runtime start in a build without tweens logged an error for installing the tween dispatchers
JAGE_TEST(types, a_runtime_start_without_tweens_logs_no_error) {
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), "tween_set_dispatch") != unprovided.end());
    JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), "tween_stage_set_dispatch") != unprovided.end());
    if (!jage::test::require_csharp()) return;
    struct SinkState { int errors = 0; std::string last; } st;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        auto* p = static_cast<SinkState*>(user);
        if (d.severity != jage::core::Severity::Error) return;
        ++p->errors;
        p->last = std::string(d.message);
    }, &st);
    std::string error;
    const bool started = sc::clr_start(sc::default_gc_profile(), error);
    jage::test::install_sink();
    if (st.errors > 0) std::printf("    runtime start error: %s\n", st.last.c_str());
    JAGE_CHECK(started && st.errors == 0);
}

// Bug: a build without audio answered 0 (success, a parameter at 0) where the contract's failures are -1 and NaN
JAGE_TEST(types, a_build_without_audio_refuses_parameters) {
    const JageApi& api = sc::api();
    JAGE_CHECK(api.audio_parameter_define("game.speed", 10, 0, 1, 0) == -1);
    JAGE_CHECK(std::isnan(api.audio_parameter_get("game.speed", 10, JAGE_AUDIO_PARAM_VALUE)));
}

// A build without audio (the server profile's) carries none of the surface events: their rows answer 0, no system or component of them.
JAGE_TEST(types, a_build_without_audio_carries_none_of_the_surface_events) {
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    for (const std::string_view row : {"audio_surface_load", "audio_surface_play", "audio_surface_play_hit", "audio_surface_contact_at", "audio_surface_list", "audio_surface_list_snapshot",
                                       "audio_surface_moisture_set", "audio_surface_moisture_get"})
        JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), row) != unprovided.end());
    const JageApi& api = sc::api();
    const float at[3] = {0, 0, 0};
    JAGE_CHECK(api.audio_surface_play(nullptr, 0, "stone", 5, at, 1, 0) == 0);
    JAGE_CHECK(api.audio_surface_load(0) == 0);
    JAGE_CHECK(api.audio_surface_moisture_get() == 0.0f);
    JAGE_CHECK(jage::schema::find_type("SurfaceFootsteps") == nullptr);
    JAGE_CHECK(jage::schema::find_system("audio.surfaces") == nullptr);
    JAGE_CHECK(jage::schema::find_system("player.foot_events") == nullptr && jage::schema::find_system("player.foot_contacts") == nullptr);
}

// A build without audio answers the effect chain and impulse response rows with their failure values.
JAGE_TEST(types, a_build_without_audio_refuses_the_effect_chain_rows) {
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    for (const std::string_view row : {"audio_effect_set", "audio_effect_get", "audio_bus_effects_set", "audio_ir_load", "audio_ir_info", "audio_ir_release"})
        JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), row) != unprovided.end());
    const JageApi& api = sc::api();
    JAGE_CHECK(api.audio_effect_set(0, "comp", 4, "ratio", 5, 2, 0.1) == 0);
    float value = 7;
    JAGE_CHECK(api.audio_effect_get(0, "comp", 4, "ratio", 5, &value) == 0 && value == 7);
    JAGE_CHECK(api.audio_bus_effects_set(0, "[]", 2) == 0);
    JAGE_CHECK(api.audio_ir_load(1) == 0);
    float facts[2] = {3, 3};
    JAGE_CHECK(api.audio_ir_info(1, facts) == 0 && facts[0] == 3);
    api.audio_ir_release(1);
}

JAGE_TEST(types, a_build_without_audio_refuses_audio_clip_load_file) {
    const JageApi& api = sc::api();
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), "audio_clip_load_file") != unprovided.end());
    const std::uint64_t live_before = sc::script_memory_live_bytes();
    char sentinel = 'x';
    char* err = &sentinel;
    std::uint32_t err_len = 99;
    JAGE_CHECK(api.audio_clip_load_file("voice.ogg", 9, &err, &err_len) == 0);
    JAGE_CHECK(err != nullptr && err != &sentinel && err_len > 0 && std::string_view(err, err_len) == "this build carries no audio");
    api.memory_free(err);
    JAGE_CHECK(sc::script_memory_live_bytes() == live_before);

    err = &sentinel;
    JAGE_CHECK(api.audio_clip_load_file("voice.ogg", 9, &err, nullptr) == 0 && err == nullptr);
    err_len = 77;
    JAGE_CHECK(api.audio_clip_load_file("voice.ogg", 9, nullptr, &err_len) == 0 && err_len == 0);
    JAGE_CHECK(api.audio_clip_load_file("voice.ogg", 9, nullptr, nullptr) == 0);
    JAGE_CHECK(sc::script_memory_live_bytes() == live_before);
}

JAGE_TEST(types, missing_snapshots_clear_the_owned_pointer) {
    const JageApi& api = sc::api();
    char sentinel = 'x';
    char* text = &sentinel;
    JAGE_CHECK(api.audio_stats_snapshot(&text) == 0 && text == nullptr);
    text = &sentinel;
    JAGE_CHECK(api.audio_parameters_snapshot(&text) == 0 && text == nullptr);
    void* data = &sentinel;
    JAGE_CHECK(api.asset_read_snapshot(1, &data) == 0 && data == nullptr);
}

// a ghost prefab is a disabled entity with the component: the singleton is the one enabled instance, not the template
JAGE_TEST(types, a_singleton_skips_disabled_entities) {
    JAGE_CHECK(register_layout(4, 1));
    jage::ecs::World w;
    const std::uint64_t type = jage::core::fnv1a64("TstRelayout");
    const jage::ecs::TypeId types[] = {type};
    const jage::ecs::Entity prefab = w.create(types);
    w.set_enabled(prefab, false);
    const JageApi& api = sc::api();
    JageWorld* h = sc::handle(w);
    JAGE_CHECK(api.singleton(h, type) == 0);
    const jage::ecs::Entity instance = w.create(types);
    JAGE_CHECK(api.singleton(h, type) == instance.id());
    (void)w.create(types);
    JAGE_CHECK(api.singleton(h, type) == 0);
}

// chunk_enabled answers 0 for a row past the chunk's count, as its component and entity twins do
JAGE_TEST(types, chunk_enabled_refuses_rows_past_the_count) {
    JAGE_CHECK(register_layout(4, 1));
    jage::ecs::World w;
    const std::uint64_t type = jage::core::fnv1a64("TstRelayout");
    const jage::ecs::TypeId types[] = {type};
    (void)w.create(types);
    const JageApi& api = sc::api();
    const JageQueryDesc d{&type, nullptr, nullptr, 1, 0, 0, 0};
    JageQuery* q = api.query_create(sc::handle(w), &d);
    JAGE_CHECK(api.query_chunk_count(q) == 1);
    JageChunk* c = api.query_chunk(q, 0);
    JAGE_CHECK(api.chunk_count(c) == 1 && api.chunk_enabled(c, 0) == 1);
    JAGE_CHECK(api.chunk_enabled(c, 1) == 0 && api.chunk_enabled(c, 64) == 0 && api.chunk_enabled(c, 0xFFFFFFFFu) == 0);
    api.query_destroy(q);
}

JAGE_TEST(relayout, pending_commands_in_a_later_world_refuse_before_the_first_changes) {
    jage::ecs::World w1, w2;
    sc::track_world(w1);
    sc::track_world(w2);
    JAGE_CHECK(register_layout(4, 1));
    const std::uint64_t type = jage::core::fnv1a64("TstRelayout");
    const jage::ecs::TypeId types[] = {type};
    const jage::ecs::Entity e = w1.create(types);
    *static_cast<float*>(w1.get(e, type)) = 5.0f;
    (void)w2.commands().create();
    {
        const sc::RelayoutScope relayout;
        JAGE_CHECK(!register_layout(8, 2));
    }
    JAGE_CHECK(w1.has(e, type) && *static_cast<const float*>(w1.get_read(e, type)) == 5.0f);
    w2.playback();
    sc::untrack_world(w1);
    sc::untrack_world(w2);
}

JAGE_TEST(clr_failure, a_setup_that_throws_leaves_no_system_scheduled) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "throw");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    JAGE_CHECK(!h.load_assembly(sc::find_script_file("TestGame.dll"), error));
    JAGE_CHECK(s.systems().empty());
    (void)s.run(5);
}

JAGE_TEST(clr_module, a_module_that_refuses_stops_the_game_before_its_setup) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "module-refuses");
    sc::clear_running_code();
    std::string said;
    static bool code_known;
    code_known = false;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        static_cast<std::string*>(user)->append(d.message).append("\n");
        if (d.message.find("the tide tables are of another year") != d.message.npos) code_known = sc::running_code().kind != sc::CodeKind::None;
    }, &said);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    JAGE_CHECK(!h.load_assembly(sc::find_script_file("TestGame.dll"), error) && s.systems().empty());
    jage::test::install_sink();
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "");
    JAGE_CHECK(said.find("its module TestGame.Imports.PluginImports+TidesModule says: the tide tables are of another year") != said.npos);
    JAGE_CHECK(code_known && sc::running_code().kind == sc::CodeKind::None);  // known while the game's own code runs, gone with a failed load
}

// Bug: the tool runner wrote its result outside its try, so a result file it could not write ended the host process.
JAGE_TEST(clr_failure, a_tool_result_the_runner_cannot_write_returns_nothing_ran) {
    if (!jage::test::require_csharp()) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir dir("tool-result");
    const std::string missing = jage::platform::join(dir.path(), "no-such-folder/deeper");
    std::string argument;
    for (const std::string& part : {std::string("--assembly"), jage::platform::join(missing, "Game.dll"), std::string("--result"), jage::platform::join(missing, "result.json")}) {
        argument += part;
        argument += '\0';
    }
    std::int32_t code = 0;
    JAGE_CHECK(sc::clr_call(sc::clr_status().runtime_assembly, "Jage.Hosting.ToolRunner, Jage.Runtime", "Run", argument, code, error));
    JAGE_CHECK(code == 2);
    JAGE_CHECK(!jage::platform::exists(missing));
}

JAGE_TEST(shutdown, every_unit_leaves_when_a_context_survives) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "leak");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    {
        sc::ScriptHost h(w, s);
        std::string error;
        JAGE_CHECK(h.load_module(sc::find_script_file(jage::platform::shared_library_name("jage_testgame")), error));
        JAGE_CHECK(h.load_assembly(sc::find_script_file("TestGame.dll"), error));
    }
    JAGE_CHECK(s.systems().empty());
}

JAGE_TEST(clr_lifetime, a_game_reached_only_through_function_pointers_lives_until_its_unload) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "static-only");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const std::uint32_t unit = h.units()[0].id;
    const jage::ecs::TypeId health = jage::core::fnv1a64("TgHealth");
    jage::ecs::Query counter(w, jage::ecs::QueryDesc{{health}, {}, {}, {}, false});
    std::uint32_t alive_steps = 0;
    for (int i = 0; i < 10; ++i) {
        (void)s.run(1);
        // the collector runs between the frames, where no frame of the game's code is on a stack
        for (int c = 0; c < 2; ++c) (void)sc::managed_control(JAGE_CONTROL_COLLECT);
        if (!h.context_alive(unit)) break;  // the next step would call into freed code
        ++alive_steps;
    }
    const auto chunks = counter.chunks();
    const float runs = chunks.size() == 1 && chunks[0].count == 1 ? *static_cast<const float*>(chunks[0].column_read(health)) : -1.0f;
    std::printf("static-only game: alive after %u of 10 collected steps, its system ran %.0f times\n", alive_steps, static_cast<double>(runs));
    JAGE_CHECK(alive_steps == 10 && runs == 10.0f);
    if (alive_steps != 10) return;
    JAGE_CHECK(h.unload(unit, error) && !h.context_alive(unit));
}

// Bug: what the runtime threw while it let go of a stopped game left C# into the engine and ended the process.
JAGE_TEST(clr_lifetime, a_release_of_a_game_that_throws_is_reported_and_the_game_unloads) {
    if (!jage::test::require_csharp()) return;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    std::thread([] { (void)sc::managed_control(JAGE_CONTROL_RENDER_ADOPT); }).join();  // the render tables refuse this thread from here on
    std::string said;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error) static_cast<std::string*>(user)->append(d.message).append("\n");
    }, &said);
    const bool gone = h.unload(h.units()[0].id, error);
    jage::test::install_sink();
    (void)sc::managed_control(JAGE_CONTROL_RENDER_ADOPT);
    sc::reset_script_faults();
    std::printf("    %s\n", said.substr(0, said.find('\n')).c_str());
    JAGE_CHECK(gone && h.units().empty() && said.find("the release of a game threw") != std::string::npos && said.find("was not collected") == std::string::npos);
}

// Bug: the frame arena kept its 1 MiB of engine memory until exit, which LeakSanitizer reported as lost (a hosted game's server, linux-asan).
JAGE_TEST(clr_lifetime, the_frame_arena_gives_its_engine_memory_back_when_the_last_game_unloads) {
    if (!jage::test::require_csharp()) return;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    (void)s.run(2);
    std::int32_t taken = 0;
    JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "TempArenaTake", "", taken, error) && taken == 1);
    const std::uint64_t held = sc::script_memory_live_bytes();
    JAGE_CHECK(h.unload(h.units()[0].id, error));
    const std::uint64_t after = sc::script_memory_live_bytes();
    std::printf("    engine memory of scripts: %llu bytes with the game and a Temp allocation, %llu after its unload\n", static_cast<unsigned long long>(held),
                static_cast<unsigned long long>(after));
    JAGE_CHECK(held >= after + (1u << 20));
    // the next Temp allocation takes a new block
    taken = 0;
    JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "TempArenaTake", "", taken, error) && taken == 1);
    JAGE_CHECK(sc::script_memory_live_bytes() >= after + (1u << 20));
}

// Bug: a job thread ended whenever jobs had overlapped, so chained jobs in every frame started a thread each time and left what it held behind.
JAGE_TEST(clr_lifetime, jobs_that_overlap_in_every_round_keep_their_threads_and_the_memory) {
    if (!jage::test::require_csharp()) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const auto run = [&](const char* rounds) {
        std::int32_t threads = 0;
        JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "OverlappingJobs", rounds, threads, error));
        return threads;
    };
    (void)run("100");
    const std::size_t rings = jage::core::profiler_ring_bytes();
    const std::uint64_t heap = jage::core::memory_report().heap_in_use;
    const std::int64_t start = jage::platform::monotonic_ns();
    const std::int32_t threads = run("2000");
    const double ms = static_cast<double>(jage::platform::monotonic_ns() - start) / 2e9;
    const std::uint64_t heap_after = jage::core::memory_report().heap_in_use;
    std::printf("    2000 rounds of three chained jobs: %d threads, %.3f ms a round, rings %zu and %zu KB, heap %.1f and %.1f MB\n", threads, ms, rings / 1024, jage::core::profiler_ring_bytes() / 1024,
                static_cast<double>(heap) / 1e6, static_cast<double>(heap_after) / 1e6);
    // three jobs at once and one thread that stays free; one of them may first be needed in the long run, a thread a round never is
    JAGE_CHECK(threads >= 2 && threads <= 4);
    JAGE_CHECK(jage::core::profiler_ring_bytes() < rings + 4 * sizeof(jage::core::Zone) * jage::core::kZonesPerThread && heap_after < heap + 8'000'000);
}

// Bug: a task that still waited when its game left stayed in the runner's list, which only a later frame cleared, so the game's context stayed with it.
JAGE_TEST(clr_await, a_game_whose_async_loop_still_waits_is_collected_without_another_frame) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "await-loop");  // before the runtime starts: .NET reads the environment once
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    (void)s.run(2);
    const std::uint32_t id = h.units()[0].id;
    JAGE_CHECK(h.reload(id, error) && h.units().size() == 1 && h.units()[0].loads == 2);
    const bool reloaded = h.units()[0].last_unload_collected;
    (void)s.run(2);
    const bool unloaded = h.unload(id, error);
    std::printf("    reload: %s, unload: %s\n", reloaded ? "collected" : "not collected", unloaded ? "collected" : error.c_str());
    JAGE_CHECK(reloaded && unloaded);
}

// Bug: Capture's static events held a game's handlers after its unload, so its context stayed and its engine memory with it (player.play_waits).
JAGE_TEST(clr_capture, a_game_holding_capture_handlers_is_collected_at_its_unload) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "async-capture-in-play");  // before the runtime starts: .NET reads the environment once
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    (void)s.run(2);
    // an unload whose context stays alive returns false: "the unit's collectible context was not collected"
    const bool collected = h.unload(h.units()[0].id, error);
    std::printf("    unload: %s\n", collected ? "collected" : error.c_str());
    JAGE_CHECK(collected);
}

// Every static event and game-set callback of the runtime lets go of a game when the last game leaves (manual 22, "Runtime statics").
JAGE_TEST(clr_statics, a_game_holding_a_handler_in_every_runtime_static_is_collected_at_its_unload) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "every-static-handler");  // before the runtime starts: .NET reads the environment once
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    (void)s.run(2);
    // an unload whose context stays alive returns false: "the unit's collectible context was not collected"
    const bool collected = h.unload(h.units()[0].id, error);
    std::printf("    unload: %s\n", collected ? "collected" : error.c_str());
    JAGE_CHECK(collected);
}

// The guard for a static event added later: the fixture finds every public static event and singleton event by reflection.
JAGE_TEST(clr_statics, no_public_static_event_keeps_a_handler_after_the_last_game_left) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "every-static-handler");
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir dir("clr-statics");
    const std::string report = jage::platform::join(dir.path(), "statics.txt");
    std::int32_t failures = -1;
    JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "StaticHandlersKeptAfterExit", report, failures, error));
    std::string text;
    JAGE_CHECK(jage::platform::read_text(report, text));
    std::printf("%s", text.c_str());
    const int subscribed = text.rfind("subscribed ", 0) == 0 ? std::atoi(text.c_str() + 11) : 0;
    JAGE_CHECK(failures == 0 && subscribed >= 33);
}

// The default world follows the host (manual 22, "The default world"): held by every unit entered with the world, so it stays while one
// of them runs; the last one's release leaves no entry; a binding over it gives it back.
namespace {
std::vector<std::string> g_probe_log;
void probe_sink(const jage::core::Diagnostic& d, void*) {
    if (d.subsystem == "depgame-probe") g_probe_log.emplace_back(d.message);
}
}  // namespace

JAGE_TEST(default_world, the_default_world_follows_the_host) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "default-world");  // before the runtime starts: .NET reads the environment once
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::ecs::TypeId tag = jage::core::fnv1a64("TgTag");
    // both worlds live through the test, so the second never takes the first one's address
    jage::ecs::World first, second;
    jage::sim::Simulation first_sim(first, 60), second_sim(second, 60);
    jage::ecs::World* worlds[] = {&first, &second};
    jage::sim::Simulation* sims[] = {&first_sim, &second_sim};
    std::string answers[2];
    for (int i = 0; i < 2; ++i) {
        jage::ecs::World& w = *worlds[i];
        sc::ScriptHost h(w, *sims[i]);
        const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
        JAGE_CHECK(loaded);
        if (!loaded) break;
        jage::ecs::Query tags(w, jage::ecs::QueryDesc{{tag}, {}, {}, {}, false});
        const auto chunks = tags.chunks();
        if (chunks.size() == 1 && chunks[0].count == 1) answers[i] = jage::core::json::write(jage::schema::to_json(*jage::schema::find_type("TgTag"), chunks[0].column_read(tag)));
        if (i == 1) {
            JAGE_CHECK(h.unload(h.units()[0].id, error));
            break;
        }
        // a second unit in the first world: the unit that bound the world leaves first, the default stays with the one that runs on
        JAGE_CHECK(h.load_assembly(sc::find_script_file("depgame/DepGame.dll"), error) && h.units().size() == 2);
        JAGE_CHECK(h.unload(h.units()[0].id, error));
        g_probe_log.clear();
        jage::core::set_diagnostic_sink(&probe_sink, nullptr);
        (void)sims[i]->run(1);
        jage::test::install_sink();
        JAGE_CHECK(g_probe_log == std::vector<std::string>{"default is this world, worlds 1"});
        JAGE_CHECK(h.units().size() == 1 && h.unload(h.units()[0].id, error));
    }
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "");
    std::printf("default world in the first load: %s, the second unit after the first left: %s, in the second load: %s\n", answers[0].c_str(),
                g_probe_log.empty() ? "nothing" : g_probe_log[0].c_str(), answers[1].c_str());
    for (const std::string& answer : answers) JAGE_CHECK(answer.find("\"flags\": 31") != std::string::npos && answer.find("\"wave\": 1") != std::string::npos);
}

// A fault through the appended row is one event: its line once per system, its Error each time, marked as the fault's own;
// the shipped row script_fault records its line as before and emits nothing.
namespace {
struct FaultSeen {
    int errors = 0, marked = 0;
    std::string subsystem, message;
};
void fault_sink(const jage::core::Diagnostic& d, void* user) {
    auto& seen = *static_cast<FaultSeen*>(user);
    if (d.severity != jage::core::Severity::Error) return;
    ++seen.errors;
    seen.marked += sc::emitting_fault() ? 1 : 0;
    seen.subsystem = std::string(d.subsystem);
    seen.message = std::string(d.message);
}
}  // namespace

JAGE_TEST(faults, a_fault_is_one_event_and_the_shipped_row_keeps_its_behaviour) {
    const JageApi& api = sc::api();
    sc::reset_script_faults();
    FaultSeen seen;
    jage::core::set_diagnostic_sink(&fault_sink, &seen);
    api.script_fault(nullptr, 0xFFFFFFFFu, "old: InvalidOperationException: x", 33);
    JAGE_CHECK(seen.errors == 0 && sc::script_faults().count == 1);
    const std::string_view line = "tg-throw threw and is stopped: InvalidOperationException: boom";
    const std::string_view detail = "tg-throw threw and is stopped: System.InvalidOperationException: boom\r\n   at TestGame.Thrower.OnUpdate()";
    auto* sim = reinterpret_cast<JageSim*>(&seen);  // a key only: the row never reads it
    for (int i = 0; i < 2; ++i)
        api.script_fault_emit(sim, 3, "script", line.data(), static_cast<std::uint32_t>(line.size()), detail.data(), static_cast<std::uint32_t>(detail.size()));
    jage::test::install_sink();
    const sc::ScriptFaults faults = sc::script_faults();
    JAGE_CHECK(faults.count == 2 && faults.first.size() == 2 && faults.first[0] == "old: InvalidOperationException: x" && faults.first[1] == line);
    JAGE_CHECK(seen.errors == 2 && seen.marked == 2 && seen.subsystem == "script" && seen.message == detail && !sc::emitting_fault());
    sc::reset_script_faults();
}

// what a game writes is its own, under whichever subsystem's name: a crash report counts it and holds none of it (manual 04, "Crash reports")
JAGE_TEST(faults, a_line_and_a_fault_of_game_code_never_reach_the_lines_of_a_crash_report) {
    const JageApi& api = sc::api();
    sc::reset_script_faults();
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic&, void*) {}, nullptr);
    jage::core::keep_recent_lines({});
    const std::uint64_t kept = jage::core::recent_line_count(), left_out = jage::core::game_lines_left_out();
    const std::string_view text = "the seventh gate is open";
    api.diag_emit(3, "renderer", text.data(), static_cast<std::uint32_t>(text.size()));
    api.script_fault_emit(nullptr, 0xFFFFFFFFu, "renderer", text.data(), static_cast<std::uint32_t>(text.size()), text.data(), static_cast<std::uint32_t>(text.size()));
    JAGE_CHECK(jage::core::recent_line_count() == kept && jage::core::game_lines_left_out() == left_out + 2);
    jage::core::emit(jage::core::Severity::Info, "renderer", "the engine's own");
    JAGE_CHECK(jage::core::recent_line_count() == kept + 1);
    jage::core::stop_recent_lines();
    jage::test::install_sink();
    sc::reset_script_faults();
}

static JageFieldDesc field(const char* name, jage::schema::Kind kind, std::uint32_t offset, std::uint32_t size) {
    JageFieldDesc f{};
    f.name = name;
    f.kind = static_cast<std::uint32_t>(kind);
    f.offset = offset;
    f.size = size;
    f.count = 1;
    return f;
}

JAGE_TEST(types, a_script_buffer_declares_its_key_in_the_field_metadata) {
    using jage::schema::Kind;
    auto id = field("id", Kind::I32, 0, 4);
    auto list = field("items", Kind::Buffer, 0, static_cast<std::uint32_t>(sizeof(JageBuffer)));
    list.element_size = 4;
    list.element = static_cast<std::uint32_t>(Kind::Struct);
    list.type = jage::core::fnv1a64("TstKeyCell");
    list.inspector = "keyed=id";
    JageTypeDesc types[2]{};
    types[0].name = "TstKeyCell";
    types[0].size = types[0].align = 4;
    types[0].fields = &id;
    types[0].field_count = 1;
    types[1].name = "TstKeyList";
    types[1].size = static_cast<std::uint32_t>(sizeof(JageBuffer));
    types[1].align = static_cast<std::uint32_t>(alignof(JageBuffer));
    types[1].flags = JAGE_TYPE_COMPONENT;
    types[1].fields = &list;
    types[1].field_count = 1;
    std::string error;
    JAGE_CHECK(sc::register_types(types, error));
    const auto* type = jage::schema::find_type("TstKeyList");
    jage::schema::KeyedPath path;
    JAGE_CHECK(type != nullptr && jage::schema::keyed_path(*type, "items[-4]", path) && path.key.as_int() == -4);
}

JAGE_TEST(types, a_script_event_carries_hints_term_keys_route_and_doc_through_the_abi) {
    JageFieldDesc f[3]{};
    f[0] = field("pos", jage::schema::Kind::Vec3, 0, 12);
    f[0].flags = JAGE_FIELD_REPLICATED;
    f[0].quant_bits = 14;
    f[0].quant_min = -100;
    f[0].quant_max = 100;
    f[1] = field("title", jage::schema::Kind::LocalizedString, 16, 8);
    f[2] = field("icon", jage::schema::Kind::LocalizedAsset, 24, 8);
    f[2].type = jage::core::fnv1a64("texture");
    JageTypeDesc t{};
    t.name = "TstEvent";
    t.version = 3;
    t.size = 32;
    t.align = 8;
    t.flags = JAGE_TYPE_EVENT;
    t.fields = f;
    t.field_count = 3;
    t.doc = "a test event";
    t.route = static_cast<std::uint32_t>(jage::schema::EventRoute::ClientToServer);
    std::string error;
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(&t, 1), error));
    const jage::schema::Type* r = jage::schema::find_type("TstEvent");
    JAGE_CHECK(r != nullptr && r->is_event && !r->is_component && r->version == 3 && r->route == jage::schema::EventRoute::ClientToServer && r->doc == "a test event");
    JAGE_CHECK(r->fields[0].quant.bits == 14 && r->fields[0].quant.min == -100 && r->fields[0].quant.precision > 0.0122 && r->fields[0].quant.precision < 0.0123);  // 200 / 16383
    JAGE_CHECK(r->fields[1].kind == jage::schema::Kind::LocalizedString && r->fields[2].kind == jage::schema::Kind::LocalizedAsset && r->fields[2].type == jage::core::fnv1a64("texture"));
}

JAGE_TEST(types, an_event_that_is_a_component_or_has_an_unknown_route_is_refused) {
    JageFieldDesc f[1]{};
    f[0] = field("a", jage::schema::Kind::F32, 0, 4);
    JageTypeDesc t{};
    t.name = "TstBadEvent";
    t.size = 4;
    t.align = 4;
    t.fields = f;
    t.field_count = 1;
    t.flags = JAGE_TYPE_EVENT | JAGE_TYPE_COMPONENT;
    std::string error;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("not a component") != std::string::npos);
    t.flags = JAGE_TYPE_EVENT;
    t.route = 9;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("unknown event route") != std::string::npos);
    f[0].kind = 26;  // one past LocalizedAsset
    t.route = 0;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("unknown kind") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("TstBadEvent") == nullptr);
}

JAGE_TEST(types, an_admission_mark_off_a_client_to_server_event_is_refused) {
    JageFieldDesc f[1]{};
    f[0] = field("a", jage::schema::Kind::F32, 0, 4);
    JageTypeDesc t{};
    t.name = "TstMisplacedAdmission";
    t.size = 4;
    t.align = 4;
    t.fields = f;
    t.field_count = 1;
    t.flags = JAGE_TYPE_COMPONENT | JAGE_TYPE_ADMISSION;
    std::string error;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("TstMisplacedAdmission: only a client-to-server event passes an open admission") != std::string::npos);
    t.flags = JAGE_TYPE_EVENT | JAGE_TYPE_ADMISSION;
    t.route = static_cast<std::uint32_t>(jage::schema::EventRoute::ServerToClients);
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("only a client-to-server event") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("TstMisplacedAdmission") == nullptr);
    t.route = static_cast<std::uint32_t>(jage::schema::EventRoute::ClientToServer);
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(&t, 1), error));
    const jage::schema::Type* r = jage::schema::find_type("TstMisplacedAdmission");
    JAGE_CHECK(r != nullptr && r->is_event && r->admission);
}

// Bug: a C# union (LayoutKind.Explicit) registered, and only the load of a chunk that held it was refused.
JAGE_TEST(types, a_batch_with_a_union_is_refused_whole_and_names_its_two_fields) {
    JageFieldDesc f[3]{};
    f[0] = field("tag", jage::schema::Kind::I32, 0, 4);
    f[1] = field("metres", jage::schema::Kind::F32, 4, 4);
    f[2] = field("cells", jage::schema::Kind::U16, 4, 2);
    f[2].count = 2;
    JageTypeDesc d[2]{};
    for (std::uint32_t i = 0; i < 2; ++i) {
        d[i].name = i == 0 ? "TstBesideUnion" : "TstUnion";
        d[i].size = 8;
        d[i].align = 4;
        d[i].flags = JAGE_TYPE_COMPONENT;
        d[i].fields = f;
        d[i].field_count = 2 + i;
    }
    std::string error;
    JAGE_CHECK(!sc::register_types(d, error) && error.find("TstUnion: its fields metres and cells share bytes") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("TstUnion") == nullptr && jage::schema::find_type("TstBesideUnion") == nullptr);
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(d, 1), error));
}

JAGE_TEST(types, telemetry_flags_use_bits_128_and_256_leaving_bit_64_free) {
    JAGE_CHECK(JAGE_TYPE_TELEMETRY == 128u && JAGE_TYPE_TELEMETRY_CRASH == 256u);
    JAGE_CHECK((JAGE_TYPE_TELEMETRY & 64u) == 0u && (JAGE_TYPE_TELEMETRY_CRASH & 64u) == 0u);
    JageFieldDesc f[1]{};
    f[0] = field("count", jage::schema::Kind::I32, 0, 4);
    JageTypeDesc t{};
    t.name = "TstTelemetryFlags";
    t.size = 4;
    t.align = 4;
    t.fields = f;
    t.field_count = 1;
    std::string error;
    t.flags = JAGE_TYPE_COMPONENT | JAGE_TYPE_TELEMETRY;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("neither a component nor a gameplay event") != std::string::npos);
    t.flags = JAGE_TYPE_TELEMETRY_CRASH;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("only a telemetry event sets the crash category") != std::string::npos);
    t.flags = JAGE_TYPE_TELEMETRY | JAGE_TYPE_TELEMETRY_CRASH;
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(&t, 1), error));
    const jage::schema::Type* r = jage::schema::find_type("TstTelemetryFlags");
    JAGE_CHECK(r != nullptr && r->is_telemetry && r->telemetry_category == jage::schema::TelemetryCategory::Crash);
}

JAGE_TEST(types, a_nested_struct_buffer_is_emptied_in_defaults_and_deep_copied_on_copy_and_destroy) {
    struct Inner {
        std::int32_t tag = 0;
        std::int32_t pad = 0;
        JageBuffer items{};
    };
    struct Outer {
        std::int32_t id = 0;
        std::int32_t pad = 0;
        Inner one{};
        Inner pair[2]{};
    };
    JageFieldDesc inner_fields[2]{};
    inner_fields[0] = field("tag", jage::schema::Kind::I32, static_cast<std::uint32_t>(offsetof(Inner, tag)), 4);
    inner_fields[1] = field("items", jage::schema::Kind::Buffer, static_cast<std::uint32_t>(offsetof(Inner, items)), static_cast<std::uint32_t>(sizeof(JageBuffer)));
    inner_fields[1].element = static_cast<std::uint32_t>(jage::schema::Kind::I32);
    inner_fields[1].element_size = 4;

    JageFieldDesc outer_fields[3]{};
    outer_fields[0] = field("id", jage::schema::Kind::I32, static_cast<std::uint32_t>(offsetof(Outer, id)), 4);
    outer_fields[1] = field("one", jage::schema::Kind::Struct, static_cast<std::uint32_t>(offsetof(Outer, one)), static_cast<std::uint32_t>(sizeof(Inner)));
    outer_fields[1].type = jage::core::fnv1a64("TstNestedBufInner");
    outer_fields[2] = field("pair", jage::schema::Kind::Struct, static_cast<std::uint32_t>(offsetof(Outer, pair)), static_cast<std::uint32_t>(sizeof(Inner)));
    outer_fields[2].count = 2;
    outer_fields[2].type = jage::core::fnv1a64("TstNestedBufInner");

    Outer raw_defaults{};
    raw_defaults.id = 7;
    raw_defaults.one.tag = 11;
    raw_defaults.one.items.data = reinterpret_cast<void*>(std::uintptr_t{0x1234});
    raw_defaults.one.items.count = 9;
    raw_defaults.one.items.capacity = 9;
    raw_defaults.pair[0].tag = 22;
    raw_defaults.pair[0].items.data = reinterpret_cast<void*>(std::uintptr_t{0x5678});
    raw_defaults.pair[0].items.count = 4;
    raw_defaults.pair[1].tag = 33;
    raw_defaults.pair[1].items.data = reinterpret_cast<void*>(std::uintptr_t{0x9ABC});
    raw_defaults.pair[1].items.count = 2;

    JageTypeDesc descs[2]{};
    // Outer listed before Inner in one batch: registration resolves siblings within the batch.
    descs[0].name = "TstNestedBufOuter";
    descs[0].size = static_cast<std::uint32_t>(sizeof(Outer));
    descs[0].align = static_cast<std::uint32_t>(alignof(Outer));
    descs[0].flags = JAGE_TYPE_COMPONENT;
    descs[0].fields = outer_fields;
    descs[0].field_count = 3;
    descs[0].defaults = &raw_defaults;

    descs[1].name = "TstNestedBufInner";
    descs[1].size = static_cast<std::uint32_t>(sizeof(Inner));
    descs[1].align = static_cast<std::uint32_t>(alignof(Inner));
    descs[1].fields = inner_fields;
    descs[1].field_count = 2;

    std::string error;
    JAGE_CHECK(sc::register_types(descs, error));
    const jage::schema::Type* r = jage::schema::find_type("TstNestedBufOuter");
    JAGE_CHECK(r != nullptr && !r->trivial && !r->relocatable && r->copy != nullptr && r->destroy != nullptr && r->defaults != nullptr);
    if (r == nullptr || r->copy == nullptr || r->destroy == nullptr || r->defaults == nullptr) return;

    const auto* def = static_cast<const Outer*>(r->defaults);
    JAGE_CHECK(def->id == 7 && def->one.tag == 11 && def->pair[0].tag == 22 && def->pair[1].tag == 33);
    JAGE_CHECK(def->one.items.data == nullptr && def->one.items.count == 0 && def->one.items.capacity == 0 && def->one.items.element_size == 4);
    JAGE_CHECK(def->pair[0].items.data == nullptr && def->pair[0].items.count == 0 && def->pair[0].items.element_size == 4);
    JAGE_CHECK(def->pair[1].items.data == nullptr && def->pair[1].items.count == 0 && def->pair[1].items.element_size == 4);

    Outer a{};
    Outer b{};
    r->copy(&a, r->defaults);
    sc::resize_script_buffer(a.one.items, 4);
    for (std::uint32_t i = 0; i < 4; ++i) static_cast<std::int32_t*>(a.one.items.data)[i] = static_cast<std::int32_t>(100 + i);
    sc::resize_script_buffer(a.pair[1].items, 3);
    for (std::uint32_t i = 0; i < 3; ++i) static_cast<std::int32_t*>(a.pair[1].items.data)[i] = static_cast<std::int32_t>(200 + i);

    r->copy(&b, &a);
    JAGE_CHECK(b.one.items.data != nullptr && b.one.items.data != a.one.items.data && b.one.items.count == 4);
    JAGE_CHECK(b.pair[1].items.data != nullptr && b.pair[1].items.data != a.pair[1].items.data && b.pair[1].items.count == 3);
    const auto* version = sc::script_buffer_version(&a.pair[0].items);
    b.pair[0].items = a.pair[0].items;
    a.pair[0].items = {};
    JAGE_CHECK(version != nullptr && sc::script_buffer_version(&b.pair[0].items) == version);
    sc::resize_script_buffer(b.pair[0].items, 1);
    JAGE_CHECK(sc::script_buffer_version(&b.pair[0].items) == version);
    static_cast<std::int32_t*>(a.one.items.data)[0] = 999;
    r->destroy(&a);
    JAGE_CHECK(static_cast<const std::int32_t*>(b.one.items.data)[0] == 100 && static_cast<const std::int32_t*>(b.one.items.data)[3] == 103);
    JAGE_CHECK(static_cast<const std::int32_t*>(b.pair[1].items.data)[2] == 202);
    r->destroy(&b);

    // A Buffer whose element struct holds a Buffer is refused and names the field.
    JageFieldDesc bad_field = field("nested_list", jage::schema::Kind::Buffer, 0, static_cast<std::uint32_t>(sizeof(JageBuffer)));
    bad_field.element = static_cast<std::uint32_t>(jage::schema::Kind::Struct);
    bad_field.element_size = static_cast<std::uint32_t>(sizeof(Inner));
    bad_field.type = jage::core::fnv1a64("TstNestedBufInner");
    JageTypeDesc bad{};
    bad.name = "TstBadBufOfBuf";
    bad.size = static_cast<std::uint32_t>(sizeof(JageBuffer));
    bad.align = static_cast<std::uint32_t>(alignof(JageBuffer));
    bad.flags = JAGE_TYPE_COMPONENT;
    bad.fields = &bad_field;
    bad.field_count = 1;
    error.clear();
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&bad, 1), error) && error.find("TstBadBufOfBuf.nested_list") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("TstBadBufOfBuf") == nullptr);
}

namespace jage::scripting::test_detail {
bool catch_runtime_error_as_exception(std::string& caught);
}

JAGE_TEST(types, runtime_error_is_caught_as_std_exception_when_linking_scripting) {
    std::string caught;
    const bool ok = sc::test_detail::catch_runtime_error_as_exception(caught);
    std::printf("    caught=%s ok=%d\n", caught.c_str(), ok ? 1 : 0);
    JAGE_CHECK(ok && caught == "jage-runtime-error-probe");
}

JAGE_TEST(types, only_components_can_travel_between_zones) {
    JageFieldDesc ticks = field("remaining", jage::schema::Kind::U32, 0, 4);
    JageTypeDesc t{};
    t.name = "JageScriptFight";
    t.size = t.align = 4;
    t.version = 1;
    t.fields = &ticks;
    t.field_count = 1;
    t.flags = JAGE_TYPE_CARRY_ON_HANDOVER;
    std::string error;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error));
    t.flags |= JAGE_TYPE_COMPONENT;
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(&t, 1), error));
    const auto* fight = jage::schema::find_type(t.name);
    JAGE_CHECK(fight && fight->carry_on_handover && fight->not_saved);
}

JAGE_TEST(types, a_flag_bit_this_engine_does_not_know_is_refused) {
    JageFieldDesc f[1]{};
    f[0] = field("a", jage::schema::Kind::F32, 0, 4);
    JageTypeDesc t{};
    t.name = "TstFutureBits";
    t.size = 4;
    t.align = 4;
    t.fields = f;
    t.field_count = 1;
    t.flags = JAGE_TYPE_COMPONENT | 0x400u;
    std::string error;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("TstFutureBits: type flag bits 0x400 are unknown") != std::string::npos);
    t.flags = JAGE_TYPE_ENUM | 0x400u;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("TstFutureBits: type flag bits 0x400 are unknown") != std::string::npos);
    t.flags = JAGE_TYPE_COMPONENT;
    f[0].flags = JAGE_FIELD_REPLICATED | 0x100000u;
    JAGE_CHECK(!sc::register_types(std::span<const JageTypeDesc>(&t, 1), error) && error.find("TstFutureBits.a: field flag bits 0x100000 are unknown") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("TstFutureBits") == nullptr);
}

JAGE_TEST(types, a_module_declares_its_systems_in_the_registry_until_it_reloads_or_leaves) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(h.load_module(sc::find_script_file(jage::platform::shared_library_name("jage_testgame")), error));
    const jage::schema::SystemType* move = jage::schema::find_system("tg-move");
    const std::uint64_t pos = jage::core::fnv1a64("TgPosition"), vel = jage::core::fnv1a64("TgVelocity");
    JAGE_CHECK(move != nullptr && move->script && !move->internal && move->module.find("jage_testgame") != std::string_view::npos && move->subsystem == "script" && move->order == 1);
    JAGE_CHECK(move->doc == "integrates the velocity into the position" && move->writes == std::vector<std::uint64_t>{pos} && move->reads == (std::vector<std::uint64_t>{pos, vel}));
    JAGE_CHECK(jage::schema::find_system("tg-trail")->hz == 10 && jage::schema::find_system("tg-spawn") != nullptr);
    const std::uint32_t unit = h.units()[0].id;
    JAGE_CHECK(h.reload(unit, error) && jage::schema::find_system("tg-move") != nullptr);
    JAGE_CHECK(h.unload(unit, error) && jage::schema::find_system("tg-move") == nullptr && jage::schema::find_system("tg-spawn") == nullptr);
    std::string md;
    jage::schema::docs_systems(md);
    JAGE_CHECK(md.find("tg-move") == std::string::npos);  // the generated docs list the engine's systems
}

// Acceptance: the build's checks, the start's list and the resolver name native libraries by one rule, case folded where the file system folds it.
JAGE_TEST(types, native_libraries_are_named_by_one_rule) {
    JAGE_CHECK(sc::native_library_extension("libsteam_api.dylib") == ".dylib" && sc::native_library_extension("steam_api64.DLL") == ".DLL");
    JAGE_CHECK(sc::native_library_extension("libvendor.so") == ".so" && sc::native_library_extension("libvendor.so.1.2") == ".so.1.2");
    JAGE_CHECK(sc::native_library_extension("libvendor.so.").empty() && sc::native_library_extension("libvendor.so.x").empty() && sc::native_library_extension("steam_api64").empty());
    JAGE_CHECK(sc::native_import_stem("libvendor.so.1") == "vendor" && sc::native_import_stem("vendor") == "vendor");
#if defined(_WIN32) || defined(__APPLE__)
    JAGE_CHECK(sc::native_import_stem("Steam_API64.DLL") == "steam_api64" && sc::same_library_file("Steam_API64.dll", "steam_api64.DLL"));
#else
    JAGE_CHECK(sc::native_import_stem("Steam_API64.DLL") == "Steam_API64" && !sc::same_library_file("Steam_API64.dll", "steam_api64.DLL"));
#endif
}

// Acceptance: a native library of the game loads through the table by path or name, once per file, answers its symbols, and one that
// does not load is 0 with the file it tried and the reason.
JAGE_TEST(types, a_native_library_loads_once_by_name_or_path_and_a_missing_one_names_why) {
    const JageApi& api = sc::api();
    const std::string path = sc::find_script_file(jage::platform::shared_library_name("jage_testgame"));
    char why[512] = {};
    const std::uint64_t a = api.native_library_open(path.data(), static_cast<std::uint32_t>(path.size()), why, sizeof why);
    JAGE_CHECK(a != 0 && api.native_library_open(path.data(), static_cast<std::uint32_t>(path.size()), why, sizeof why) == a);
    JAGE_CHECK(api.native_library_symbol(a, "jage_module_entry", 17) != nullptr && api.native_library_symbol(a, "no_such_symbol", 14) == nullptr);
    const std::string missing = jage::platform::shared_library_name("jage_no_such_plugin");
    JAGE_CHECK(api.native_library_open("jage_no_such_plugin", 19, why, sizeof why) == 0 && std::string_view(why).starts_with(missing + " does not load: "));
    JAGE_CHECK(api.native_library_open("", 0, why, sizeof why) == 0 && api.native_library_symbol(0, "x", 1) == nullptr && api.native_library_symbol(a + 1, "x", 1) == nullptr);
    JAGE_CHECK(api.native_library_symbol(a, "jage_module_entry\0x", 19) == nullptr);
    // another spelling of the same file is the same library
    const std::string file = jage::platform::shared_library_name("jage_testgame");
    const std::string dotted = std::string(jage::platform::parent_path(path)) + "/./" + file;
    JAGE_CHECK(api.native_library_open(dotted.data(), static_cast<std::uint32_t>(dotted.size()), why, sizeof why) == a);
    // a shipped player's rule: the build's libraries by name, no path, no other name; a development build keeps paths
    sc::set_native_library_rule({true, {{file, path}}});
    JAGE_CHECK(api.native_library_open("jage_testgame", 13, why, sizeof why) == a);
    // a P/Invoke's name in every spelling is the listed image, any other name or a path is none
    jage::platform::Library same;
    std::string opened;
    JAGE_CHECK(same.open(path, opened) && same.native_handle() != nullptr);
    for (const std::string_view spelling : {std::string_view("jage_testgame"), std::string_view("libjage_testgame"), std::string_view(file), std::string_view("jage_testgame.so"), std::string_view("jage_testgame.dylib"), std::string_view("jage_testgame.dll")})
        JAGE_CHECK(api.native_library_listed(spelling.data(), static_cast<std::uint32_t>(spelling.size())) == same.native_handle());
    JAGE_CHECK(api.native_library_listed("jage_no_such_plugin", 19) == nullptr && api.native_library_listed(path.data(), static_cast<std::uint32_t>(path.size())) == nullptr && api.native_library_listed("", 0) == nullptr);
    JAGE_CHECK(api.native_library_open(path.data(), static_cast<std::uint32_t>(path.size()), why, sizeof why) == 0 && std::string_view(why).find("by name only") != std::string_view::npos);
    JAGE_CHECK(api.native_library_open("jage_no_such_plugin", 19, why, sizeof why) == 0 && std::string_view(why) == missing + " is no native library of this build");
    sc::set_native_library_rule({false, {{file, path}}});
    JAGE_CHECK(api.native_library_open(dotted.data(), static_cast<std::uint32_t>(dotted.size()), why, sizeof why) == a && api.native_library_open("jage_testgame", 13, why, sizeof why) == a);
    sc::set_native_library_rule({});
    JAGE_CHECK(api.native_library_listed("jage_testgame", 13) == nullptr);
}

JAGE_TEST(csharp_types, a_c_sharp_game_registers_its_systems_hints_term_keys_events_and_writes_keys_that_serialise) {
    if (!jage::test::require_csharp()) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "label");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    JAGE_CHECK(h.load_assembly(sc::find_script_file("TestGame.dll"), error));
    const jage::schema::SystemType* move = jage::schema::find_system("tg-move");
    JAGE_CHECK(move != nullptr && move->script && move->module == "TestGame" && move->doc == "integrates the velocity into the position" && move->writes.size() == 1);
    JAGE_CHECK(jage::schema::find_system("tg-trail")->hz == 10);
    const jage::ecs::TypeId label_type = jage::core::fnv1a64("TgLabel");
    jage::ecs::Query labels(w, jage::ecs::QueryDesc{{label_type}, {}, {}, {}, false});
    const auto chunks = labels.chunks();
    JAGE_CHECK(chunks.size() == 1 && chunks[0].count == 1);
    const std::string json = jage::core::json::write(jage::schema::to_json(*jage::schema::find_type("TgLabel"), chunks[0].column_read(label_type)));
    JAGE_CHECK(json.find("\"title\": \"menu.start\"") != std::string::npos && json.find("\"icon\": \"icons.logo\"") != std::string::npos);
    JAGE_CHECK(h.unload(h.units()[0].id, error) && jage::schema::find_system("tg-move") == nullptr);
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "");
    const jage::schema::Type* label = jage::schema::find_type("TgLabel");
    JAGE_CHECK(label != nullptr && label->is_component && label->fields.size() == 3);
    JAGE_CHECK(label->fields[0].replicated && label->fields[0].quant.bits == 12 && label->fields[0].quant.min == -50 && label->fields[0].quant.max == 50);
    JAGE_CHECK(label->fields[1].kind == jage::schema::Kind::LocalizedString && label->fields[2].kind == jage::schema::Kind::LocalizedAsset);
    JAGE_CHECK(label->fields[2].type == jage::core::fnv1a64("texture"));  // [AssetType] carries the tag a C++ LocalizedAsset<Tag> has
    const jage::schema::Type* hit = jage::schema::find_type("TgHit");
    JAGE_CHECK(hit != nullptr && hit->is_event && !hit->is_component && hit->version == 2 && hit->route == jage::schema::EventRoute::ServerToClients);
    JAGE_CHECK(hit->fields.size() == 3 && hit->fields[2].kind == jage::schema::Kind::LocalizedString);
}

// Two game units in one world (and across two worlds) share the runtime scene, capture and annotation pumps once per sim with zero errors.
JAGE_TEST(csharp_types, two_game_units_in_one_world_share_runtime_systems_without_errors) {
    if (!jage::test::require_csharp()) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const std::string dep_dll = sc::find_script_file("depgame/DepGame.dll");
    const std::string runner_dll = sc::find_script_file("RunnerFixture.dll");
    constexpr std::string_view kRuntimeSystems[] = {"Jage.Scenes.Step", "Jage.Scenes.Frame", "Jage.Capture.Frame", "Jage.Annotations.Frame"};
    const auto count_system = [](const jage::sim::Simulation& sim, std::string_view name) {
        std::size_t n = 0;
        for (const jage::sim::SystemInfo& info : sim.systems()) if (info.name == name) ++n;
        return n;
    };

    int errors = 0;
    std::vector<std::string> error_lines;
    struct SinkState { int* errors; std::vector<std::string>* lines; } st{&errors, &error_lines};
    auto sink = [](const jage::core::Diagnostic& d, void* user) {
        auto* p = static_cast<SinkState*>(user);
        if (d.severity == jage::core::Severity::Error) {
            ++(*p->errors);
            p->lines->emplace_back(d.message);
        }
    };
    jage::core::set_diagnostic_sink(sink, &st);
    {
        jage::ecs::World w1, w2;
        jage::sim::Simulation s1(w1, 60), s2(w2, 60);
        sc::ScriptHost h1(w1, s1);
        JAGE_CHECK(h1.load_assembly(dep_dll, error));
        JAGE_CHECK(h1.load_assembly(runner_dll, error));
        JAGE_CHECK(h1.units().size() == 2);
        for (const std::string_view name : kRuntimeSystems) {
            JAGE_CHECK(count_system(s1, name) == 1);
            const jage::schema::SystemType* decl = jage::schema::find_system(name);
            JAGE_CHECK(decl != nullptr && decl->module == "Jage.Runtime");
        }
        // Unload the first unit while the second stays: runtime pumps stay scheduled and declared for the remaining unit.
        const std::uint32_t unit_a = h1.units()[0].id;
        JAGE_CHECK(h1.unload(unit_a, error) && h1.units().size() == 1);
        for (const std::string_view name : kRuntimeSystems) {
            JAGE_CHECK(count_system(s1, name) == 1);
            const jage::schema::SystemType* decl = jage::schema::find_system(name);
            JAGE_CHECK(decl != nullptr && decl->module == "Jage.Runtime");
        }
        (void)s1.run(1);
        // Load another game unit in a second world simultaneously: both sims hold one copy each and share the schema declaration.
        {
            sc::ScriptHost h2(w2, s2);
            JAGE_CHECK(h2.load_assembly(dep_dll, error));
            for (const std::string_view name : kRuntimeSystems) {
                JAGE_CHECK(count_system(s1, name) == 1 && count_system(s2, name) == 1);
                const jage::schema::SystemType* decl = jage::schema::find_system(name);
                JAGE_CHECK(decl != nullptr && decl->module == "Jage.Runtime");
            }
            JAGE_CHECK(h2.unload(h2.units()[0].id, error));
            for (const std::string_view name : kRuntimeSystems) {
                JAGE_CHECK(count_system(s2, name) == 0 && count_system(s1, name) == 1);
                JAGE_CHECK(jage::schema::find_system(name) != nullptr);
            }
        }
        // Unload the last unit on s1: runtime pumps leave s1 and undeclare cleanly, then reinstall on a fresh load.
        JAGE_CHECK(h1.unload(h1.units()[0].id, error));
        for (const std::string_view name : kRuntimeSystems) {
            JAGE_CHECK(count_system(s1, name) == 0);
            JAGE_CHECK(jage::schema::find_system(name) == nullptr);
        }
        JAGE_CHECK(h1.load_assembly(dep_dll, error));
        for (const std::string_view name : kRuntimeSystems) {
            JAGE_CHECK(count_system(s1, name) == 1);
            JAGE_CHECK(jage::schema::find_system(name) != nullptr);
        }
        JAGE_CHECK(h1.unload(h1.units()[0].id, error));
    }
    jage::test::install_sink();
    for (const std::string& line : error_lines) std::printf("    error: %s\n", line.c_str());
    std::printf("    two units in one world + two worlds: %d engine errors\n", errors);
    JAGE_CHECK(errors == 0);
}

JAGE_TEST(csharp_types, unit_release_without_input_service_emits_no_error) {
    if (!jage::test::require_csharp()) return;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::ScriptHost h(w, s);
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    int errors = 0;
    std::string last_error;
    struct SinkState { int* errors; std::string* last; } st{&errors, &last_error};
    auto sink = [](const jage::core::Diagnostic& d, void* user) {
        auto* p = static_cast<SinkState*>(user);
        if (d.severity == jage::core::Severity::Error) {
            ++(*p->errors);
            *p->last = std::string(d.message);
        }
    };
    jage::core::set_diagnostic_sink(sink, &st);
    JAGE_CHECK(h.unload(h.units()[0].id, error));
    jage::test::install_sink();
    if (errors > 0) std::printf("    unit_release error: %s\n", last_error.c_str());
    JAGE_CHECK(errors == 0);
}

JAGE_TEST(csharp_types, missing_input_device_state_and_gamepad_read_info_without_input_service) {
    JAGE_CHECK(sc::api().input_device_state(JAGE_DEVICE_ACTIVE_GAMEPAD) == 0xFFFFFFFFu);
    JAGE_CHECK(sc::api().input_device_state(JAGE_DEVICE_ACTIVE_CLASS) == 0);
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    JAGE_CHECK(std::find(unprovided.begin(), unprovided.end(), "input_device_state") != unprovided.end());
    if (!jage::test::require_csharp()) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    int errors = 0;
    std::string last_error;
    struct SinkState { int* errors; std::string* last; } st{&errors, &last_error};
    auto sink = [](const jage::core::Diagnostic& d, void* user) {
        auto* p = static_cast<SinkState*>(user);
        if (d.severity == jage::core::Severity::Error) {
            ++(*p->errors);
            *p->last = std::string(d.message);
        }
    };
    jage::core::set_diagnostic_sink(sink, &st);
    std::int32_t ok = 0;
    JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture",
                            "GamepadReadInfoWithoutInputService", "", ok, error) && ok == 1);
    jage::test::install_sink();
    if (errors > 0) std::printf("    gamepad_read_info error: %s\n", last_error.c_str());
    JAGE_CHECK(errors == 0);
}

// The rows without the bindings, as a build without localisation has them.
JAGE_TEST(scripting, number_and_date_rows_answer_without_localisation) {
    const JageApi& a = sc::api();
    char out[64];
    const auto text = [&](std::uint32_t n) { return n <= sizeof out ? std::string(out, n) : std::to_string(n); };
    JAGE_CHECK(a.text_format_language(out, sizeof out) == 0);
    JAGE_CHECK(text(a.text_format_integer(nullptr, 0, -1234567, "N0", 2, out, sizeof out)) == "-1,234,567" && text(a.text_format_single(nullptr, 0, 2.675f, "0.00", 4, out, sizeof out)) == "2.68");
    JAGE_CHECK(text(a.text_format_unsigned("de", 2, 18446744073709551615u, "N0", 2, out, sizeof out)) == "18.446.744.073.709.551.615" && text(a.text_format_double("de", 2, 1.5, "", 0, out, sizeof out)) == "1,5");
    JAGE_CHECK(text(a.text_format_date(nullptr, 0, 1650, 3, 1, 8, 54, 0, "g", 1, out, sizeof out)) == "03/01/1650 08:54");
    JAGE_CHECK(a.text_format_date(nullptr, 0, 2025, 2, 29, 0, 0, 0, "g", 1, out, sizeof out) == 0xFFFFFFFEu && a.text_format_double(nullptr, 0, 1.5, "C", 1, out, sizeof out) == 0xFFFFFFFFu);
    out[0] = 'x';
    JAGE_CHECK(a.text_format_integer(nullptr, 0, 1234567, "N0", 2, out, 3) == 9 && out[0] == 'x');
}

// Real time in a fixed-rate run is the host's frame clock from the run's first frame, so code that times with it
// (Time.RealtimeSinceStartup) replays the same.
JAGE_TEST(scripting, real_time_follows_a_fixed_rate_hosts_frame_clock) {
    const JageApi& api = sc::api();
    sc::set_host_clock(-1);
    sc::set_host_clock(7'000'000'000LL);
    JAGE_CHECK(api.realtime_ns() == 0);  // since the run's first frame
    sc::set_host_clock(7'500'000'000LL);
    JAGE_CHECK(api.realtime_ns() == 500'000'000LL);
    sc::set_host_clock(-1);
    JAGE_CHECK(api.realtime_ns() > 0 && api.realtime_ns() < 3'600'000'000'000LL);  // since the process started
}

// Entropy in a fixed-rate run is a fixed stream from the run's start: secrets and salts (.NET's RandomNumberGenerator) replay.
JAGE_TEST(scripting, entropy_replays_in_a_fixed_rate_run) {
    const JageApi& api = sc::api();
    std::uint8_t a[24] = {}, b[24] = {}, c[24] = {};
    sc::set_host_clock(-1);
    sc::set_host_clock(1);
    api.entropy_fill(a, sizeof a);
    sc::set_host_clock(-1);
    sc::set_host_clock(1);
    api.entropy_fill(b, sizeof b);
    sc::set_host_clock(-1);
    api.entropy_fill(c, sizeof c);
    JAGE_CHECK(std::memcmp(a, b, sizeof a) == 0 && std::memcmp(a, c, sizeof a) != 0);
}

// Bug: a C# component names no module, so what names no version was read as version 1 of it.
JAGE_TEST(csharp_types, a_game_component_past_version_1_is_read_in_its_own_version_where_none_is_named) {
    if (!jage::test::require_csharp()) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    JAGE_CHECK(h.load_assembly(sc::find_script_file("RunnerFixture.dll"), error));
    const jage::schema::Type* counter = jage::schema::find_type("RfMigratedCounter");
    JAGE_CHECK(counter != nullptr && counter->version == 2 && counter->module.empty());
    if (counter == nullptr) return;
    std::printf("    %s: version %u, without a named one %u\n", std::string(counter->name).c_str(), counter->version, jage::scene::unnamed_version(*counter));
    JAGE_CHECK(jage::scene::unnamed_version(*counter) == 2);
}

JAGE_TEST(csharp_types, non_job_threads_keep_independent_in_chunk_system_depth) {
    if (!jage::test::require_csharp()) return;
    JAGE_CHECK(!jage::jobs::started());
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    JAGE_CHECK(h.load_assembly(sc::find_script_file("RunnerFixture.dll"), error));
    const std::uint64_t hold_hash = jage::core::fnv1a64("TweenChunkHoldTarget");
    JageWorld* hw = sc::handle(w);
    const std::uint64_t entity = sc::api().entity_create(hw, &hold_hash, 1);
    JAGE_CHECK(entity != 0);
    std::uint8_t* active = static_cast<std::uint8_t*>(sc::api().component_get(hw, entity, hold_hash));
    JAGE_CHECK(active != nullptr);
    if (active != nullptr) *active = 1;
    (void)s.step_once();
    const std::uint8_t* after = static_cast<const std::uint8_t*>(sc::api().component_read(hw, entity, hold_hash));
    const int state = after != nullptr ? static_cast<int>(*after) : 0;
    std::printf("    non-job thread B InChunkSystem while non-job thread A inside chunk system: state=%d (2=isolated, 3=leaked)\n", state);
    JAGE_CHECK(state == 2);
}

namespace {
std::vector<std::string> g_depgame_log;
void depgame_sink(const jage::core::Diagnostic& d, void*) {
    if (d.subsystem == "depgame") g_depgame_log.emplace_back(d.message);
}
bool copy_into(const std::string& from, const std::string& dir) {
    std::vector<std::uint8_t> bytes;
    return jage::platform::read_file(from, bytes) && jage::platform::write_file(jage::platform::join(dir, std::string(jage::platform::file_name(from))), bytes);
}
}  // namespace

// a game whose gameplay lives in a dependency beside its entry stub reloads when only the dependency is rebuilt
JAGE_TEST(clr_reload, a_rebuilt_dependency_assembly_reloads_the_game) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll"), lib = sc::find_script_file("depgame/DepLib.dll"), edited = sc::find_script_file("depgame-v2/DepLib.dll");
    JAGE_CHECK(!game.empty() && !lib.empty() && !edited.empty());
    const jage::test::TempDir dir_tmp_1("depgame", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(jage::platform::create_directories(dir) && copy_into(game, dir) && copy_into(lib, dir));
    jage::core::set_diagnostic_sink(&depgame_sink, nullptr);
    {
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
        JAGE_CHECK(h.load_assembly(jage::platform::join(dir, "DepGame.dll"), error));
        JAGE_CHECK(h.poll(&error) == 0 && h.poll(&error) == 0 && g_depgame_log == std::vector<std::string>{"speed 1"});
        // the build rewrites DepLib.dll and leaves the entry stub alone
        JAGE_CHECK(copy_into(edited, dir) && h.poll(&error) == 1 && h.units().size() == 1 && h.units()[0].loads == 2);
        JAGE_CHECK(g_depgame_log == (std::vector<std::string>{"speed 1", "speed 2"}) && h.poll(&error) == 0);
    }
    // written again after the game was read ahead: the load reads the game anew
    g_depgame_log.clear();
    {
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        const std::string read_ahead = jage::platform::join(dir, "DepGame.dll");
        JAGE_CHECK(sc::prepare_assembly(read_ahead, sc::AssemblyStep::Read) && copy_into(lib, dir) && h.load_assembly(read_ahead, error));
        JAGE_CHECK(h.poll(&error) == 0 && g_depgame_log == std::vector<std::string>{"speed 1"});
    }
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    (void)jage::platform::remove_directory(dir);
}

// Bug: a game's module initialisers ran when a method first reached their assembly, in another order than an ahead-of-time build's. A game
// prepared on another thread runs them on the thread that plays, in the same order as one that is only loaded, and loads once.
JAGE_TEST(clr_reload, module_initialisers_run_references_first_and_a_prepared_game_is_taken) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll");
    JAGE_CHECK(!game.empty());
    static std::vector<std::string> order;
    order.clear();
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { if (d.subsystem == "depgame-order") order.emplace_back(d.message); }, nullptr);
    const auto beside = [&](sc::AssemblyStep step) {
        struct Call { const std::string& path; sc::AssemblyStep step; bool ok = false; } call{game, step};
        JAGE_CHECK(jage::platform::run_on_thread_with_stack(jage::platform::kJobWorkerStackBytes, [](void* c) { auto& v = *static_cast<Call*>(c); v.ok = sc::prepare_assembly(v.path, v.step); }, &call));
        return call.ok;
    };
    for (const bool prepared : {false, true}) {
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        if (prepared) {
            JAGE_CHECK(beside(sc::AssemblyStep::Read) && !beside(sc::AssemblyStep::Compile) && !beside(sc::AssemblyStep::CompileBeside));  // no compile before the initialisers
            JAGE_CHECK(sc::prepare_assembly(game, sc::AssemblyStep::EnterModules) && beside(sc::AssemblyStep::Compile) && beside(sc::AssemblyStep::CompileBeside));
        }
        JAGE_CHECK(h.load_assembly(game, error));
        // taken: nothing is left that a compile could find
        JAGE_CHECK(!prepared || !sc::prepare_assembly(game, sc::AssemblyStep::Compile));
    }
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    for (const std::string& line : order) std::printf("    %s\n", line.c_str());
    JAGE_CHECK(order == (std::vector<std::string>{"entered lib game ", "entered lib game "}));
    // one that no load takes goes, and the next load reads its own
    JAGE_CHECK(beside(sc::AssemblyStep::Read));
    sc::forget_prepared_assemblies();
    JAGE_CHECK(!sc::prepare_assembly(game, sc::AssemblyStep::EnterModules));
}

// Bug: a reference whose module initialiser throws kept the game from starting, also one that uses nothing of it.
JAGE_TEST(clr_reload, a_reference_whose_module_initialiser_throws_is_named_and_the_game_is_entered) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll"), lib = sc::find_script_file("depgame-throws/DepLib.dll");
    JAGE_CHECK(!game.empty() && !lib.empty());
    const jage::test::TempDir dir("depgame-module-throws", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()) && copy_into(game, dir.path()) && copy_into(lib, dir.path()));
    static std::vector<std::string> said;
    said.clear();
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { if (d.subsystem == "depgame-order" || d.message.find("DepLib threw") != std::string_view::npos) said.emplace_back(d.message); }, nullptr);
    {
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        JAGE_CHECK(!h.load_assembly(jage::platform::join(dir.path(), "DepGame.dll"), error));  // its Setup, entered now, does use the library
    }
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    for (const std::string& line : said) std::printf("    %s\n", line.c_str());
    JAGE_CHECK(said.size() == 2 && said[0].find("the module initialiser of DepLib threw: System.InvalidOperationException: deplib module boom") != std::string::npos && said[1] == "entered game ");
}

// A build without a subsystem fills every entry: a call reports the absent service, a keyed lookup answers its absent value.
JAGE_TEST(types, every_abi_entry_answers_in_a_build_without_its_service) {
    const JageApi& api = sc::api();
    std::size_t null = 0;
#define JAGE_COUNT_NULL(ret, name, params, doc) null += api.name == nullptr ? 1 : 0;
    JAGE_ABI_FUNCTIONS(JAGE_COUNT_NULL)
#undef JAGE_COUNT_NULL
    JAGE_CHECK(null == 0);
    std::size_t errors = 0;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Error) ++*static_cast<std::size_t*>(user); }, &errors);
    char* text = reinterpret_cast<char*>(&errors);
    JAGE_CHECK(api.prefs_get_snapshot("k", 1, &text) == 0xFFFFFFFFu && text == nullptr);
    JAGE_CHECK(api.loc_localize_snapshot("k", 1, &text) == 0xFFFFFFFFu && api.kv_get_snapshot(1, "k", 1, &text) == -1);
    JAGE_CHECK(api.prefs_get("k", 1, nullptr, 0) == 0xFFFFFFFFu && api.kv_get(1, "k", 1, nullptr, 0) == -1);
    std::uint32_t state = 7;
    JAGE_CHECK(api.capture_state(&state) == 0 && errors == 6);
    JAGE_CHECK(api.input_add_gamepad() == 0xFFFFFFFFu && api.audio_bus_find("master", 6) == 0xFFFFFFFFu);
    JAGE_CHECK(api.anim_parameter(nullptr, 0, "p", 1, 0) == -1 && api.anim_layer(nullptr, 0, "l", 1) == -1 && api.app_loading_progress() == -1.0f);
    JAGE_CHECK(errors == 11);
    jage::core::set_diagnostic_sink(host, host_user);
    // every row whose documentation names -1 or 0xFFFFFFFF as its none-value answers it without its service, the core's own rows aside
    constexpr std::string_view core_rows[] = {"sim_add_system", "sim_add_system_filtered", "profile_value", "audio_parameter_define"};
    const std::span<const std::string_view> absent = sc::absent_value_rows();
    std::vector<std::string> missing;
    for (const sc::AbiFunction& f : sc::abi_functions()) {
        if (f.doc.find("-1 when") == std::string_view::npos && f.doc.find("0xFFFFFFFF when") == std::string_view::npos) continue;
        if (std::find(std::begin(core_rows), std::end(core_rows), f.name) != std::end(core_rows)) continue;
        if (std::find(absent.begin(), absent.end(), f.name) == absent.end()) missing.emplace_back(f.name);
    }
    for (const std::string& name : missing) std::printf("documented none-value without its stub: %s\n", name.c_str());
    JAGE_CHECK(missing.empty());
}

// Bug: a build without the engine services answered every application value with 0, so a headless server read batch mode as off and issued no ticket.
JAGE_TEST(types, a_build_without_the_engine_services_answers_for_its_own_process) {
    const JageApi& api = sc::api();
    std::vector<std::string> errors;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &errors);
    const auto text = [&api](std::uint32_t which) {
        char* owned = nullptr;
        const std::uint32_t n = api.app_text_snapshot(which, &owned);
        std::string out = owned != nullptr ? std::string(owned, n) : std::string();
        if (owned != nullptr) api.memory_free(owned);
        return out;
    };
    const bool batch = jage::platform::batch_mode();
    jage::platform::set_batch_mode(true);
    const std::int64_t headless = api.app_get(JAGE_APP_BATCH_MODE);
    jage::platform::set_batch_mode(false);
    JAGE_CHECK(headless == 1 && api.app_get(JAGE_APP_BATCH_MODE) == 0);
    const jage::platform::ProcessRole role = jage::platform::process_role();
    jage::platform::set_process_role(jage::platform::ProcessRole::Server);
    const std::int64_t serves = api.app_get(JAGE_APP_SERVER);
    jage::platform::set_process_role(jage::platform::ProcessRole::Client);
    JAGE_CHECK(serves == 1 && api.app_get(JAGE_APP_SERVER) == 0 && api.app_get(JAGE_APP_WAITS_FOR_GROUND) == 0);
    jage::platform::set_process_role(role);
#if defined(NDEBUG)
    JAGE_CHECK(api.app_get(JAGE_APP_DEBUG_BUILD) == 0);
#else
    JAGE_CHECK(api.app_get(JAGE_APP_DEBUG_BUILD) == 1);
#endif
    JAGE_CHECK(api.app_get(JAGE_APP_HEADLESS) == 1 && api.app_get(JAGE_APP_OFFSCREEN) == 0 && api.app_get(JAGE_APP_IN_START_GATE) == 0 && api.app_get(JAGE_APP_HOSTED) == 0);
    JAGE_CHECK(api.app_get(JAGE_APP_EDITOR) == 0 && api.app_get(JAGE_APP_QUIT_STATE) == 0 && api.app_get(JAGE_APP_START_POSE) == 0 && api.app_get(JAGE_APP_SCREEN_WIDTH) == 0);
    JAGE_CHECK(api.app_get(JAGE_APP_PROCESSOR_COUNT) == static_cast<std::int64_t>(jage::platform::hardware_threads()) && api.app_get(JAGE_APP_KEEP_SCREEN_ON) == -1);
    JAGE_CHECK(api.app_get(JAGE_APP_FRAME_NS) == -1 && api.app_get(JAGE_APP_WORLD_LOAD_PERMILLE) == 1000 && api.app_get(JAGE_APP_STARTUP_REPLAY_DONE) == 1);
    const std::int64_t consumers = api.app_get(JAGE_APP_PROFILER_ATTACH);
    JAGE_CHECK(api.app_set(JAGE_APP_PROFILER_ATTACH, 1) == 1 && api.app_get(JAGE_APP_PROFILER_ATTACH) == consumers + 1);
    JAGE_CHECK(api.app_set(JAGE_APP_PROFILER_ATTACH, 0) == 1 && api.app_set(JAGE_APP_PROFILER_ATTACH, 0) == 1 && api.app_get(JAGE_APP_PROFILER_ATTACH) == consumers);
    const int rate = jage::platform::target_frame_rate();
    const auto late = api.app_get(JAGE_APP_LATE_INPUT);
    JAGE_CHECK(api.app_set(JAGE_APP_LATE_INPUT, 1) == 1 && api.app_get(JAGE_APP_LATE_INPUT) == 1 && jage::platform::late_input());
    JAGE_CHECK(api.app_set(JAGE_APP_LATE_INPUT, 2) == 0 && api.app_set(JAGE_APP_LATE_INPUT, 0) == 1 && api.app_get(JAGE_APP_LATE_INPUT) == 0);
    JAGE_CHECK(api.app_set(JAGE_APP_LATE_INPUT, late) == 1);
    JAGE_CHECK(api.app_set(JAGE_APP_TARGET_FRAME_RATE, 20) == 1 && api.app_get(JAGE_APP_TARGET_FRAME_RATE) == 20 && jage::platform::target_frame_rate() == 20);
    jage::platform::set_target_frame_rate(rate);
    JAGE_CHECK(text(JAGE_APP_PLATFORM) == jage::platform::platform_name(jage::platform::adapter().platform) && text(JAGE_APP_ENGINE_VERSION) == jage::core::version_string());
    JAGE_CHECK(jage::platform::is_absolute(text(JAGE_APP_DATA_PATH)) && text(JAGE_APP_NAME) == jage::platform::application_name());
    char* words = nullptr;
    const std::uint32_t length = api.app_arguments_snapshot(&words);
    JAGE_CHECK(words != nullptr && std::string_view(words, length).starts_with(jage::platform::process_arguments().front() + '\0'));
    if (words != nullptr) api.memory_free(words);
    for (const std::string& e : errors) std::printf("    error: %s\n", e.c_str());
    JAGE_CHECK(errors.empty());
    // the facts the gate of the process's token key rests on: no script sets one
    for (const std::uint32_t fact : {JAGE_APP_BATCH_MODE, JAGE_APP_SERVER, JAGE_APP_DEBUG_BUILD, JAGE_APP_EDITOR}) {
        const std::int64_t before = api.app_get(fact);
        JAGE_CHECK(api.app_set(fact, 1) == 0 && api.app_get(fact) == before);
    }
    // what takes a window, a renderer or a player is refused by its name, once
    errors.clear();
    for (int i = 0; i < 2; ++i) JAGE_CHECK(api.app_get(JAGE_APP_PLAYING) == 0 && text(JAGE_APP_VERSION).empty() && api.app_set(JAGE_APP_WINDOW_MODE, 2) == 0);
    JAGE_CHECK(errors.size() == 3 && errors[0].find("Application.IsPlaying") != std::string::npos && errors[1].find("Application.Version") != std::string::npos &&
               errors[2].find("Screen.FullScreenMode") != std::string::npos);
    jage::platform::set_batch_mode(batch);
    jage::core::set_diagnostic_sink(host, host_user);
    // the service itself stays absent, and a player's link still has to provide the rows
    JAGE_CHECK(api.service_available(JAGE_SERVICE_APP) == 0);
    const std::vector<std::string_view> unprovided = sc::unprovided_rows();
    for (const std::string_view row : {"app_get", "app_set", "app_text", "app_text_snapshot", "app_arguments", "app_arguments_snapshot", "app_loose_data_path_snapshot", "app_quit"})
        JAGE_CHECK(std::count(unprovided.begin(), unprovided.end(), row) == 1);
}

// The loaded-assembly line names the assembly's content hash and the inputs hash its build left beside it, so a log shows which code ran.
JAGE_TEST(clr_lifetime, the_loaded_assembly_line_names_its_content_and_its_inputs) {
    if (!jage::test::require_csharp()) return;
    const std::string dll = sc::find_script_file("TestGame.dll");
    const std::string inputs = std::string(64, 'a'), sources = std::string(64, 'b');
    JAGE_CHECK(jage::platform::write_text(dll + ".inputs", "inputs " + inputs + "\nsources " + sources + "\n"));
    struct Lines { std::vector<std::string> info; } seen;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.subsystem == "scripting") static_cast<Lines*>(user)->info.emplace_back(d.message);
    }, &seen);
    bool loaded = false;
    {
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        loaded = sc::clr_start(sc::default_gc_profile(), error) && h.load_assembly(dll, error);
    }
    jage::core::set_diagnostic_sink(before, before_user);
    (void)jage::platform::remove_file(dll + ".inputs");
    const std::string want = "loaded assembly TestGame (content " + sc::assembly_content_hash(dll) + ", inputs " + inputs + ", sources " + sources + ")";
    JAGE_CHECK(loaded && sc::assembly_content_hash(dll).size() == 16);
    JAGE_CHECK(std::find(seen.info.begin(), seen.info.end(), want) != seen.info.end());
}

// Two live runtimes in one folder long enough to cut a socket name: the one that forgets its files before an _Exit removes only names
// that carry its own process id, and the other's cut socket stays.
JAGE_TEST(clr_lifetime, a_runtime_forgetting_its_files_leaves_another_runtimes_cut_socket) {
#if !defined(_WIN32)
    if (!jage::test::require_csharp()) return;
    std::string error, peer_mode;
    if (jage::platform::get_env("JAGE_CLR_PEER", peer_mode) && peer_mode == "1") {
        // the second runtime: up, then alive until its stdin closes
        if (!sc::clr_start(sc::default_gc_profile(), error)) return;
        std::printf("peer up\n");
        (void)std::fflush(stdout);
        char c = 0;
        while (std::fread(&c, 1, 1, stdin) == 1) {}
        return;
    }
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir t("clr-peer");
    constexpr std::size_t kCut = sizeof(sockaddr_un::sun_path) - 1 - 1 - std::string_view("dotnet-diagnost").size();
    std::string folder = t.path() + "/";
    while (folder.size() < kCut) folder += "p";
    JAGE_CHECK(folder.size() == kCut && jage::platform::create_directories(folder));
    if (folder.size() != kCut) return;
    std::string tmpdir;
    const bool had = jage::platform::get_env("TMPDIR", tmpdir);
    (void)jage::platform::set_env("TMPDIR", folder + "/");
    (void)jage::platform::set_env("JAGE_CLR_PEER", "1");
    jage::platform::Process peer;
    const std::string self = jage::platform::executable_path();
    const std::string_view args[] = {"clr_lifetime.a_runtime_forgetting_its_files_leaves_another_runtimes_cut_socket"};
    const bool started = peer.start(jage::platform::ProgramClass::Engine, self, args);
    (void)jage::platform::unset_env("JAGE_CLR_PEER");
    std::string out;
    const bool up = started && peer.read_until(out, "peer up\n", 120000);
    // this process's own files there, as its runtime would have made them
    const std::string pid = std::to_string(jage::platform::current_process_id());
    const std::string own[] = {"clr-debug-pipe-" + pid + "-1-in", "clr-debug-pipe-" + pid + "-1-out", "dotnet-diagnostic-" + pid + "-1-socket"};
    for (const std::string& name : own) (void)jage::platform::write_file(folder + "/" + name, std::span<const std::uint8_t>{});
    sc::clr_forget_runtime_files();
    if (had) (void)jage::platform::set_env("TMPDIR", tmpdir);
    else (void)jage::platform::unset_env("TMPDIR");
    struct stat st {};
    const bool cut_socket = ::lstat((folder + "/dotnet-diagnost").c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
    std::size_t own_left = 0, peer_pipes = 0;
    std::vector<jage::platform::FileInfo> entries;
    (void)jage::platform::list_directory(folder, entries);
    const std::string peer_pipe = "clr-debug-pipe-" + std::to_string(peer.pid()) + "-";
    for (const jage::platform::FileInfo& e : entries) {
        own_left += static_cast<std::size_t>(std::count(std::begin(own), std::end(own), e.name));
        peer_pipes += e.name.starts_with(peer_pipe) ? 1 : 0;
    }
    peer.close_stdin();
    const int code = started ? peer.wait(60000) : -1;
    entries.clear();
    (void)jage::platform::list_directory(folder, entries);
    std::printf("    a live runtime in a %zu-character folder: its cut socket stays %s, its pipes %zu, this process's files left %zu; after its exit %d: %zu entries\n",
                folder.size(), cut_socket ? "yes" : "no", peer_pipes, own_left, code, entries.size());
    JAGE_CHECK(up && cut_socket && peer_pipes == 2 && own_left == 0 && code == 0 && entries.empty());
#endif
}

JAGE_TEST(types, reregistering_a_script_type_keeps_storage_and_retires_replaced_defaults) {
    const auto reg = [](double max_v, float def_v) {
        JageFieldDesc f{};
        f.name = "val";
        f.kind = static_cast<std::uint32_t>(jage::schema::Kind::F32);
        f.offset = 0;
        f.size = 4;
        f.count = 1;
        f.min = 0.0;
        f.max = max_v;
        f.flags = JAGE_FIELD_HAS_MIN | JAGE_FIELD_HAS_MAX | JAGE_FIELD_REPLICATED;
        JageTypeDesc t{};
        t.name = "TstReregScript";
        t.module = "";
        t.version = 1;
        t.size = 4;
        t.align = 4;
        t.flags = JAGE_TYPE_COMPONENT;
        t.fields = &f;
        t.field_count = 1;
        t.defaults = &def_v;
        std::string error;
        return sc::register_types(std::span<const JageTypeDesc>(&t, 1), error);
    };
    JAGE_CHECK(reg(100.0, 5.0f));
    const jage::schema::Type* t1 = jage::schema::find_type("TstReregScript");
    JAGE_CHECK(t1 != nullptr && t1->fields.size() == 1 && t1->defaults != nullptr);
    const jage::schema::Field* f1 = t1->fields.data();
    const void* d1 = t1->defaults;
    const std::uint64_t rev1 = t1->revision;

    // unchanged script re-registration keeps both fields and defaults storage alive
    JAGE_CHECK(reg(100.0, 5.0f));
    const jage::schema::Type* t2 = jage::schema::find_type("TstReregScript");
    JAGE_CHECK(t2 == t1 && t2->fields.data() == f1 && t2->defaults == d1 && t2->revision == rev1);
    float def_check = 0.0f;
    std::memcpy(&def_check, d1, sizeof(float));
    JAGE_CHECK(def_check == 5.0f);

    // changed script re-registration bumps revision and retires previous defaults and field storage safely
    JAGE_CHECK(reg(50.0, 9.0f));
    const jage::schema::Type* t3 = jage::schema::find_type("TstReregScript");
    JAGE_CHECK(t3 == t1 && t3->fields.data() != f1 && t3->defaults != d1 && t3->revision > rev1);
    float old_def = 0.0f, new_def = 0.0f;
    std::memcpy(&old_def, d1, sizeof(float));
    std::memcpy(&new_def, t3->defaults, sizeof(float));
    JAGE_CHECK(old_def == 5.0f && new_def == 9.0f && f1->max == 100.0 && t3->fields[0].max == 50.0);
}

JAGE_TEST(types, in_frame_registration_defers_a_changed_type_and_spawns_a_new_one_at_once) {
    const auto reg_one = [](const char* name, double max_v, float def_v) {
        JageFieldDesc f{};
        f.name = "val";
        f.kind = static_cast<std::uint32_t>(jage::schema::Kind::F32);
        f.offset = 0;
        f.size = 4;
        f.count = 1;
        f.min = 0.0;
        f.max = max_v;
        f.flags = JAGE_FIELD_HAS_MIN | JAGE_FIELD_HAS_MAX | JAGE_FIELD_REPLICATED;
        JageTypeDesc t{};
        t.name = name;
        t.module = "";
        t.version = 1;
        t.size = 4;
        t.align = 4;
        t.flags = JAGE_TYPE_COMPONENT;
        t.fields = &f;
        t.field_count = 1;
        t.defaults = &def_v;
        return sc::api().type_register(&t, 1) == 1;
    };

    // register an existing script type outside a frame
    JAGE_CHECK(reg_one("TstFrameChanged", 10.0, 1.0f));
    const jage::schema::Type* changed_t = jage::schema::find_type("TstFrameChanged");
    JAGE_CHECK(changed_t != nullptr);
    const std::uint64_t changed_hash = changed_t->hash;
    const std::uint64_t new_hash = jage::core::fnv1a64("TstFrameBrandNew");
    JAGE_CHECK(jage::schema::find_type(new_hash) == nullptr);

    jage::ecs::World w;
    JageWorld* hw = sc::handle(w);
    {
        const jage::schema::FrameScope scope;
        // case 1: changed type registered inside a frame -> spawning in the same frame gets the OLD type
        JAGE_CHECK(reg_one("TstFrameChanged", 99.0, 7.0f));
        JAGE_CHECK(jage::schema::has_pending_registration(changed_hash));
        const std::uint64_t e_old = sc::api().entity_create(hw, &changed_hash, 1);
        JAGE_CHECK(e_old != 0 && changed_t->fields[0].max == 10.0);
        const auto* ptr_old = static_cast<const float*>(sc::api().component_read(hw, e_old, changed_hash));
        JAGE_CHECK(ptr_old != nullptr && *ptr_old == 1.0f);

        // case 2: brand-new type registered inside a frame -> found at once and spawns with its defaults
        JAGE_CHECK(reg_one("TstFrameBrandNew", 20.0, 3.0f));
        JAGE_CHECK(!jage::schema::has_pending_registration(new_hash) && jage::schema::find_type(new_hash) != nullptr);
        const std::uint64_t e_in_frame = sc::api().entity_create(hw, &new_hash, 1);
        const auto* ptr_in_frame = static_cast<const float*>(sc::api().component_read(hw, e_in_frame, new_hash));
        JAGE_CHECK(e_in_frame != 0 && ptr_in_frame != nullptr && *ptr_in_frame == 3.0f);
    }

    // at the safe point the changed type applies with its new defaults and max
    JAGE_CHECK(jage::schema::apply_pending_registrations() == 1);
    JAGE_CHECK(changed_t->fields[0].max == 99.0);
    const std::uint64_t e_new_changed = sc::api().entity_create(hw, &changed_hash, 1);
    const auto* ptr_new_changed = static_cast<const float*>(sc::api().component_read(hw, e_new_changed, changed_hash));
    JAGE_CHECK(e_new_changed != 0 && ptr_new_changed != nullptr && *ptr_new_changed == 7.0f);
    JAGE_CHECK(jage::schema::find_type(new_hash) != nullptr);
    const std::uint64_t e_brand_new = sc::api().entity_create(hw, &new_hash, 1);
    const auto* ptr_brand_new = static_cast<const float*>(sc::api().component_read(hw, e_brand_new, new_hash));
    JAGE_CHECK(e_brand_new != 0 && ptr_brand_new != nullptr && *ptr_brand_new == 3.0f);
}

JAGE_TEST(types, a_type_the_game_registers_is_known_to_its_next_statement_while_another_thread_waits_on_jobs) {
    JageFieldDesc f{};
    f.name = "ships";
    f.kind = static_cast<std::uint32_t>(jage::schema::Kind::I32);
    f.size = 4;
    f.count = 1;
    const std::int32_t ships = 4;
    JageTypeDesc d{};
    d.name = "TstBootFleet";
    d.module = "";
    d.version = 1;
    d.size = 4;
    d.align = 4;
    d.flags = JAGE_TYPE_COMPONENT;
    d.fields = &f;
    d.field_count = 1;
    d.defaults = &ships;
    const std::uint64_t hash = jage::core::fnv1a64("TstBootFleet");
    JAGE_CHECK(jage::schema::find_type(hash) == nullptr);
    jage::jobs::start(2);
    jage::schema::set_owner_thread();
    // a splash or loader thread inside a job wait (a glyph or font job at boot) while the game registers its types
    std::atomic<bool> job_running{false}, waiting{false}, release{false};
    std::thread waiter([&] {
        jage::jobs::Counter done;
        jage::jobs::JobDesc job;
        job.name = "boot-glyphs";
        job.subsystem = "scripting";
        job.signal = &done;
        job.fn = [&] {
            job_running.store(true, std::memory_order_release);
            for (const jage::test::HangDeadline deadline; !release.load(std::memory_order_acquire) && deadline.open();) std::this_thread::yield();
        };
        jage::jobs::run(std::move(job));
        waiting.store(true, std::memory_order_release);
        jage::jobs::wait(done);
    });
    // the frame of that wait is the waiter's own now: this thread sees none
    for (const jage::test::HangDeadline deadline; !(job_running.load(std::memory_order_acquire) && waiting.load(std::memory_order_acquire)) && deadline.open();) std::this_thread::yield();
    JAGE_CHECK(job_running.load(std::memory_order_acquire) && waiting.load(std::memory_order_acquire) && !jage::schema::in_frame());
    struct Capture { std::string text; } cap;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& diag, void* u) {
        if (diag.severity == jage::core::Severity::Error) static_cast<Capture*>(u)->text += std::string(diag.subsystem) + ": " + std::string(diag.message) + "\n";
    }, &cap);
    // the game's registration and its next statements, before any safe point
    const bool registered = sc::api().type_register(&d, 1) == 1;
    jage::ecs::World w;
    JageWorld* hw = sc::handle(w);
    const std::uint64_t fleet = sc::api().entity_create(hw, &hash, 1);
    const auto* read = static_cast<const std::int32_t*>(sc::api().component_read(hw, fleet, hash));
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    std::printf("registered while another thread waits on a job: %s, %zu queued, entity %llu, TstBootFleet %s; errors: %s\n", registered ? "accepted" : "refused",
                jage::schema::pending_registration_count(), static_cast<unsigned long long>(fleet), read != nullptr ? std::to_string(*read).c_str() : "absent",
                cap.text.empty() ? "none\n" : ("\n" + cap.text).c_str());
    JAGE_CHECK(registered && jage::schema::find_type(hash) != nullptr && jage::schema::pending_registration_count() == 0);
    JAGE_CHECK(fleet != 0 && read != nullptr && *read == 4 && cap.text.empty());
    release.store(true, std::memory_order_release);
    waiter.join();
    JAGE_CHECK(!jage::schema::in_frame());
    (void)jage::schema::apply_pending_registrations();
    jage::jobs::stop();
}

JAGE_TEST(types, a_full_registry_fails_the_registration_call) {
    const auto desc = [](const char* name, const std::int32_t* def) {
        static JageFieldDesc f{};
        f.name = "n";
        f.kind = static_cast<std::uint32_t>(jage::schema::Kind::I32);
        f.size = 4;
        f.count = 1;
        JageTypeDesc d{};
        d.name = name;
        d.module = "";
        d.version = 1;
        d.size = 4;
        d.align = 4;
        d.flags = JAGE_TYPE_COMPONENT;
        d.fields = &f;
        d.field_count = 1;
        d.defaults = def;
        return d;
    };
    const std::int32_t zero = 0;
    jage::schema::set_owner_thread();
    JageTypeDesc kept = desc("TstFullKept", &zero);
    JAGE_CHECK(sc::api().type_register(&kept, 1) == 1);
    jage::schema::set_type_capacity_for_tests(jage::schema::types().size());
    struct Capture { std::string text; } cap;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& diag, void* u) {
        if (diag.severity == jage::core::Severity::Error) static_cast<Capture*>(u)->text += std::string(diag.subsystem) + ": " + std::string(diag.message) + "\n";
    }, &cap);
    JageTypeDesc full = desc("TstFullRefused", &zero);
    const std::int32_t refused = sc::api().type_register(&full, 1);
    const std::int32_t again = sc::api().type_register(&kept, 1);
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    jage::schema::set_type_capacity_for_tests(~std::size_t{0});
    std::printf("a new type at a full registry: type_register %d, the registered one again %d; errors:\n%s", refused, again, cap.text.c_str());
    JAGE_CHECK(refused == 0 && jage::schema::find_type("TstFullRefused") == nullptr && again == 1);
    JAGE_CHECK(cap.text.find("schema: scripting: the schema registry is full") != std::string::npos &&
               cap.text.find("scripting: type registration refused: scripting: the schema registry is full") != std::string::npos);
    JageTypeDesc later = desc("TstFullRefused", &zero);
    JAGE_CHECK(sc::api().type_register(&later, 1) == 1 && jage::schema::find_type("TstFullRefused") != nullptr);
}

namespace {

template <typename Cond> bool settle(const Cond& cond) {
    for (const jage::test::HangDeadline deadline; !cond() && deadline.open();) std::this_thread::yield();
    return cond();
}
// A thread that holds a schema read scope until released.
class ScopeHolder {
public:
    explicit ScopeHolder(const char* label) : thread_([this, label] {
        const jage::schema::ReadScope scope(label);
        open_.store(true, std::memory_order_release);
        (void)settle([this] { return release_.load(std::memory_order_acquire); });
    }) { (void)settle([this] { return open_.load(std::memory_order_acquire); }); }
    ~ScopeHolder() { release(); }
    ScopeHolder(const ScopeHolder&) = delete;
    ScopeHolder& operator=(const ScopeHolder&) = delete;
    void release() {
        release_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    std::atomic<bool> open_{false}, release_{false};
    std::thread thread_;
};
struct ShortDrain {
    ShortDrain() { jage::schema::set_drain_bound_for_tests(20'000'000); }
    ~ShortDrain() { jage::schema::set_drain_bound_for_tests(0); }
    ShortDrain(const ShortDrain&) = delete;
    ShortDrain& operator=(const ShortDrain&) = delete;
};
// A private copy of the C++ test game, which a test overwrites with the build whose TgHealth and TgTag changed.
struct GameCopy {
    jage::test::TempDir dir;
    std::string path;
    explicit GameCopy(const char* tag) : dir(tag) {
        path = dir.child("game" + std::string(jage::platform::extension(sc::find_script_file(jage::platform::shared_library_name("jage_testgame")))));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(jage::platform::read_file(sc::find_script_file(jage::platform::shared_library_name("jage_testgame")), bytes) && jage::platform::write_file(path, bytes));
    }
    GameCopy(const GameCopy&) = delete;
    GameCopy& operator=(const GameCopy&) = delete;
    void become_v2() const {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(jage::platform::read_file(sc::find_script_file(jage::platform::shared_library_name("jage_testgame_v2")), bytes) && jage::platform::write_file(path, bytes));
    }
};
// The two types the rebuilt test game changes in one batch: TgHealth gains a field, TgTag's wave gains a range.
bool on_v1() { return jage::schema::find_type("TgHealth")->fields.size() == 2 && !jage::schema::find_type("TgTag")->fields[2].has_max; }
bool on_v2() { return jage::schema::find_type("TgHealth")->fields.size() == 3 && jage::schema::find_type("TgTag")->fields[2].has_max; }
std::uint64_t steps(jage::sim::Simulation& s, jage::ecs::World& w, int n) {
    for (int i = 0; i < n; ++i) (void)s.step_once();
    return jage::ecs::world_hash(w);
}

}  // namespace

// A reader holds a changed definition back when the reload starts: the old module keeps running, the reload waits out its back-off.
JAGE_TEST(reload, a_reload_a_reader_holds_back_keeps_the_old_module_running_and_retries) {
    const ShortDrain bound;
    const GameCopy game("reload-held");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_module(game.path, error));
    const std::uint32_t unit = h.units()[0].id;
    JAGE_CHECK(on_v1());
    const std::uint64_t before = steps(s, w, 5);
    game.become_v2();
    {
        ScopeHolder holder("test-holder");
        JAGE_CHECK(!h.reload(unit, error));
        std::printf("held: %s\n", error.c_str());
        JAGE_CHECK(error.find("refused; retry in 1 s") != std::string::npos && error.find("test-holder") != std::string::npos && error.find("after leaving") == std::string::npos);
        JAGE_CHECK(on_v1() && jage::schema::find_system("tg-move") != nullptr && steps(s, w, 5) != before);
        // inside the back-off a reload and a poll stay quiet: the refusal was logged once
        struct Quiet { std::mutex m; int loud = 0; } quiet;
        void* prev_user = nullptr;
        auto prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity != jage::core::Severity::Error && d.severity != jage::core::Severity::Warning) return;
            auto* q = static_cast<Quiet*>(u);
            const std::lock_guard lock(q->m);
            ++q->loud;
        }, &quiet);
        bool all_quiet = !h.reload(unit, error) && error.empty();
        for (int i = 0; i < 20; ++i) {
            std::string polled;
            all_quiet = all_quiet && h.poll(&polled) == 0 && polled.empty();
        }
        jage::core::replace_diagnostic_sink(prev_sink, prev_user);
        std::printf("inside the back-off: a reload and 20 polls, %d errors or warnings\n", quiet.loud);
        JAGE_CHECK(all_quiet && quiet.loud == 0 && on_v1());
    }
    h.retry_reload_now(unit);
    JAGE_CHECK(h.reload(unit, error) && on_v2());
    JAGE_CHECK(h.unload(unit, error));
}

namespace {
struct UnitStepProbe { float v = 0; };
bool unit_step(jage::core::json::Value& object, void*) {
    object.set("v", jage::core::json::Value(1.0));
    return true;
}
std::size_t unit_steps() { return jage::schema::find_type("UnitStepProbe")->migrations.size(); }
}  // namespace

// The steps a unit registered under its owner key go before its old code leaves on a reload and before an unload; a held unload keeps the unit.
JAGE_TEST(reload, a_units_migration_steps_leave_with_its_reload_and_its_unload) {
    const ShortDrain bound;
    const GameCopy game("reload-steps");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    jage::schema::register_declared<UnitStepProbe>("UnitStepProbe", 2, true, [](jage::schema::Builder<UnitStepProbe>& b) { b.internal(); JAGE_FIELD(v); });
    std::string error;
    JAGE_CHECK(h.load_module(game.path, error));
    const std::uint32_t unit = h.units()[0].id;
    const std::uint64_t owner = h.migration_owner(unit);
    JAGE_CHECK(owner != 0 && h.migration_owner(unit + 1000) == 0);
    jage::schema::register_migration_step("UnitStepProbe", 1, &unit_step, nullptr, owner);
    JAGE_CHECK(unit_steps() == 1);
    std::vector<std::uint8_t> whole;
    JAGE_CHECK(jage::platform::read_file(game.path, whole));
    JAGE_CHECK(jage::platform::write_file(game.path, std::span<const std::uint8_t>(whole.data(), 64)));
    JAGE_CHECK(!h.reload(unit, error));
    std::printf("reload of a file caught mid-write: refused, steps %zu\n", unit_steps());
    JAGE_CHECK(unit_steps() == 1 && jage::schema::find_system("tg-move") != nullptr);
    JAGE_CHECK(jage::platform::write_file(game.path, whole));
    JAGE_CHECK(h.reload(unit, error) && unit_steps() == 0 && h.migration_owner(unit) == owner);
    jage::schema::register_migration_step("UnitStepProbe", 1, &unit_step, nullptr, owner);
    JAGE_CHECK(unit_steps() == 1);
    {
        ScopeHolder holder("test-holder");
        JAGE_CHECK(!h.unload(unit, error));
        std::printf("held unload: %s\n", error.c_str());
        JAGE_CHECK(error.find("stays loaded") != std::string::npos && error.find("test-holder") != std::string::npos);
        JAGE_CHECK(h.units().size() == 1 && unit_steps() == 1);
    }
    JAGE_CHECK(h.unload(unit, error) && h.units().empty() && unit_steps() == 0);
}

namespace {
std::vector<std::string> module_copies() {
    const std::string dir = jage::scripting::module_copy_directory();
    std::vector<jage::platform::FileInfo> listed;
    std::vector<std::string> copies;
    if (jage::platform::list_directory(dir, listed))
        for (const auto& f : listed)
            if (f.name.starts_with("game-")) copies.push_back(jage::platform::join(dir, f.name));
    return copies;
}
bool image_mapped(const std::string& path) {
#if defined(_WIN32)
    return jage::platform::exists(path);  // a loaded DLL cannot be removed
#else
    void* h = ::dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    if (h != nullptr) ::dlclose(h);
    return h != nullptr && jage::platform::exists(path);
#endif
}
}  // namespace

// A host destroyed while a reader holds its unit's step removal past the ten bounds keeps the unit's code mapped and its step callable.
JAGE_TEST(reload, a_host_destroyed_under_a_held_step_removal_keeps_the_units_code) {
    const ShortDrain bound;
    const GameCopy game("reload-steps-shutdown");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    auto h = std::make_unique<sc::ScriptHost>(w, s);
    jage::schema::set_owner_thread();
    jage::schema::register_declared<UnitStepProbe>("UnitStepProbe", 2, true, [](jage::schema::Builder<UnitStepProbe>& b) { b.internal(); JAGE_FIELD(v); });
    std::string error;
    JAGE_CHECK(h->load_module(game.path, error));
    const std::uint64_t owner = h->migration_owner(h->units()[0].id);
    jage::schema::register_migration_step("UnitStepProbe", 1, &unit_step, nullptr, owner);
    std::vector<std::string> copies = module_copies();
    std::erase_if(copies, [](const std::string& c) { return !image_mapped(c); });
    JAGE_CHECK(copies.size() == 1 && unit_steps() == 1);
    {
        ScopeHolder holder("test-holder");
        h.reset();
    }
    const bool mapped = copies.size() == 1 && image_mapped(copies[0]);
    std::printf("host destroyed under a held removal: code mapped %d, steps %zu\n", mapped ? 1 : 0, unit_steps());
    JAGE_CHECK(mapped && unit_steps() == 1);
    const jage::schema::Migration& m = jage::schema::find_type("UnitStepProbe")->migrations[0];
    jage::core::json::Value object = jage::core::json::Object{};
    JAGE_CHECK(m.step(object, m.context));
    JAGE_CHECK(object.find("v") != nullptr);
    JAGE_CHECK(jage::schema::remove_migrations(owner, error) && unit_steps() == 0);
}

// The unit's batch is refused after the old module left: the old module enters again on its own definitions, neither type changes.
JAGE_TEST(reload, a_batch_refused_after_leaving_enters_the_old_module_again_and_changes_neither_type) {
    const GameCopy game("reload-inner");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_module(game.path, error));
    const std::uint32_t unit = h.units()[0].id;
    const std::uint64_t before = steps(s, w, 5);
    game.become_v2();
    jage::schema::refuse_drains_for_tests(1, 1);  // the probe passes, the unit's batch is refused
    JAGE_CHECK(!h.reload(unit, error));
    std::printf("inner refusal: %s\n", error.c_str());
    JAGE_CHECK(error.find("after leaving; the previous code was entered again") != std::string::npos);
    JAGE_CHECK(on_v1() && jage::schema::find_system("tg-move") != nullptr && steps(s, w, 5) != before);
    h.retry_reload_now(unit);
    JAGE_CHECK(h.reload(unit, error) && on_v2());
    JAGE_CHECK(h.unload(unit, error));
}

namespace {
// The systems the schema lists for the unit and those the simulation runs for it, by name.
bool schema_and_sim_agree(const sc::ScriptHost& h, std::uint32_t unit, std::size_t& listed) {
    std::vector<std::string> in_schema, in_sim;
    const std::string module = h.unit(unit)->name;
    for (const jage::schema::SystemType* t : jage::schema::systems())
        if (t->module == module) in_schema.emplace_back(t->name);
    for (const sc::SystemReport& r : sc::system_reports(h.sim()))
        if (r.unit == unit) in_sim.emplace_back(r.name);
    std::sort(in_schema.begin(), in_schema.end());
    std::sort(in_sim.begin(), in_sim.end());
    listed = in_schema.size();
    return in_schema == in_sim;
}
}  // namespace

// A reader opens between a reload's type batch and its system batch: the reload completes on the new code with its new layout, no
// relayout runs back, and the listing of the unit's systems catches up at the next safe point.
JAGE_TEST(reload, a_reload_whose_system_changes_a_reader_holds_completes_and_lists_them_at_the_safe_point) {
    const GameCopy game("reload-systems");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_module(game.path, error));
    const std::uint32_t unit = h.units()[0].id;
    std::size_t listed = 0;
    JAGE_CHECK(schema_and_sim_agree(h, unit, listed) && listed > 0);
    const std::size_t systems = listed;
    game.become_v2();
    jage::schema::refuse_system_drains_for_tests(1, 1);  // the leave's drain runs, the entry's is held after its type batch applied
    JAGE_CHECK(h.reload(unit, error));
    const std::uint64_t revision = jage::schema::find_type("TgHealth")->revision;
    std::size_t waiting = 0;
    const bool agreed_before = schema_and_sim_agree(h, unit, waiting);
    std::printf("held at the entry: reloaded on v2 %d, %zu of %zu systems listed before the safe point\n", on_v2() ? 1 : 0, waiting, systems);
    JAGE_CHECK(on_v2() && !agreed_before && waiting == 0);
    (void)steps(s, w, 1);  // a frame's safe point
    JAGE_CHECK(on_v2() && jage::schema::find_type("TgHealth")->revision == revision && schema_and_sim_agree(h, unit, listed) && listed == systems);
    JAGE_CHECK(h.unload(unit, error));
    (void)steps(s, w, 1);
    JAGE_CHECK(jage::schema::find_system("tg-move") == nullptr);
}

namespace {
// Every TgHealth in the world, read through the registered layout: hp, decay and, when the type has it, armor.
std::vector<std::array<float, 3>> health_values(jage::ecs::World& w) {
    const jage::ecs::TypeId health = jage::core::fnv1a64("TgHealth");
    const jage::schema::Type* t = jage::schema::find_type(health);
    std::vector<std::array<float, 3>> out;
    if (t == nullptr) return out;
    const auto offset = [t](std::string_view name) -> std::int64_t {
        for (const jage::schema::Field& f : t->fields)
            if (f.name == name) return f.offset;
        return -1;
    };
    const std::int64_t hp = offset("hp"), decay = offset("decay"), armor = offset("armor");
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{health}, {}, {}, {}, false});
    for (const auto& chunk : q.chunks()) {
        const auto* base = static_cast<const std::uint8_t*>(chunk.column_read(health));
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const std::uint8_t* row = base + static_cast<std::size_t>(i) * t->size;
            std::array<float, 3> v{-1.0f, -1.0f, -1.0f};
            if (hp >= 0) std::memcpy(&v[0], row + hp, sizeof(float));
            if (decay >= 0) std::memcpy(&v[1], row + decay, sizeof(float));
            if (armor >= 0) std::memcpy(&v[2], row + armor, sizeof(float));
            out.push_back(v);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
}  // namespace

// A C++ module whose component gains a field on a hot reload: the live entities keep their values and the new field its default.
JAGE_TEST(reload, a_cpp_module_whose_component_gains_a_field_keeps_the_live_values_and_fills_the_default) {
    const GameCopy game("reload-layout");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_module(game.path, error));
    const std::uint32_t unit = h.units()[0].id;
    (void)steps(s, w, 12);  // two waves spawned, decayed a little
    const std::vector<std::array<float, 3>> before = health_values(w);
    const std::uint32_t size_before = jage::schema::find_type("TgHealth")->size;
    game.become_v2();
    JAGE_CHECK(h.reload(unit, error) && on_v2());
    const std::vector<std::array<float, 3>> after = health_values(w);
    bool kept = before.size() == after.size() && !before.empty();
    for (std::size_t i = 0; kept && i < before.size(); ++i) kept = before[i][0] == after[i][0] && before[i][1] == after[i][1] && after[i][2] == 1.0f;
    std::printf("TgHealth %u to %u bytes: %zu entities before, %zu after, values kept with armor 1: %s\n", size_before, jage::schema::find_type("TgHealth")->size, before.size(),
                after.size(), kept ? "yes" : "no");
    JAGE_CHECK(kept);
    JAGE_CHECK(h.unload(unit, error));
}

// The managed game: a refused batch enters the kept context again; the next reload collects it.
JAGE_TEST(reload, a_refused_csharp_reload_enters_the_kept_context_again) {
    if (!jage::test::require_csharp()) return;
    const std::string assembly = sc::find_script_file("TestGame.dll");
    JAGE_CHECK(!assembly.empty());
    if (assembly.empty()) return;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    const bool loaded = h.load_assembly(assembly, error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const std::uint32_t unit = h.units()[0].id;
    const std::uint64_t before = steps(s, w, 5);
    jage::schema::refuse_drains_for_tests(1, 1);
    JAGE_CHECK(!h.reload(unit, error));
    std::printf("managed inner refusal: %s\n", error.c_str());
    JAGE_CHECK(error.find("after leaving; the previous code was entered again") != std::string::npos && h.context_alive(unit) && steps(s, w, 5) != before);
    h.retry_reload_now(unit);
    JAGE_CHECK(h.reload(unit, error) && h.unit(unit)->last_unload_collected);
    JAGE_CHECK(h.unload(unit, error));
}

namespace {
struct HeldFailureHook {
    std::atomic<bool> ready{false};
    std::atomic<bool> holding{false};
};
HeldFailureHook* g_held_failure = nullptr;
std::int32_t failing_step_cb(void*, const char*, std::uint32_t, char** out_text, std::uint32_t* out_length) {
    constexpr std::string_view kResult = "{\"v\":42}";
    auto* mem = static_cast<char*>(sc::api().memory_alloc(kResult.size(), 1));
    if (mem == nullptr) return 0;
    std::memcpy(mem, kResult.data(), kResult.size());
    *out_text = mem;
    *out_length = static_cast<std::uint32_t>(kResult.size());
    return 1;
}
std::int32_t failing_migration_entry(const JageApi* api, JageSim*, std::uint32_t) {
    (void)api->migration_register("FailedLoadStepProbe", 1, &failing_step_cb, nullptr);
    if (g_held_failure != nullptr) {
        g_held_failure->ready.store(true, std::memory_order_release);
        for (const jage::test::HangDeadline d; !g_held_failure->holding.load(std::memory_order_acquire) && d.open();) std::this_thread::yield();
    }
    return 0;
}
std::int32_t succeeding_step_cb(void*, const char*, std::uint32_t, char** out_text, std::uint32_t* out_length) {
    constexpr std::string_view kResult = "{\"v\":99}";
    auto* mem = static_cast<char*>(sc::api().memory_alloc(kResult.size(), 1));
    if (mem == nullptr) return 0;
    std::memcpy(mem, kResult.data(), kResult.size());
    *out_text = mem;
    *out_length = static_cast<std::uint32_t>(kResult.size());
    return 1;
}
std::int32_t succeeding_migration_entry(const JageApi* api, JageSim*, std::uint32_t) {
    return api->migration_register("FailedLoadStepProbe", 1, &succeeding_step_cb, nullptr);
}
bool read_dep_migrated(std::int32_t old_amount, std::int32_t& amount, std::int32_t& scale, std::string& issue) {
    const jage::schema::Type* t = jage::schema::find_type("DepMigrated");
    if (t == nullptr) return false;
    std::array<std::int32_t, 2> data{};
    std::vector<jage::schema::Issue> issues;
    const jage::core::json::Value obj(jage::core::json::Object{{"$v", jage::core::json::Value(1)}, {"old_amount", jage::core::json::Value(old_amount)}});
    const bool ok = jage::schema::from_json(*t, obj, data.data(), issues);
    issue = issues.empty() ? std::string() : issues.front().message;
    amount = data[0];
    scale = data[1];
    return ok;
}
}  // namespace

// A failed first load removes any migration steps its entry registered, or abandons them when a reader holds removal.
JAGE_TEST(reload, a_failed_first_load_removes_its_migration_steps_or_abandons_them_when_held) {
    const ShortDrain bound;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    jage::schema::register_declared<UnitStepProbe>("FailedLoadStepProbe", 2, true, [](jage::schema::Builder<UnitStepProbe>& b) {
        b.internal();
        JAGE_FIELD(v);
    });
    std::string error;
    JAGE_CHECK(!h.load_static("fail-clean", &failing_migration_entry, nullptr, error));
    JAGE_CHECK(jage::schema::find_type("FailedLoadStepProbe")->migrations.empty());
    {
        HeldFailureHook hook;
        g_held_failure = &hook;
        std::atomic<bool> release{false};
        std::thread reader([&] {
            for (const jage::test::HangDeadline d; !hook.ready.load(std::memory_order_acquire) && d.open();) std::this_thread::yield();
            const jage::schema::ReadScope scope("fail-load-holder");
            hook.holding.store(true, std::memory_order_release);
            for (const jage::test::HangDeadline d; !release.load(std::memory_order_acquire) && d.open();) std::this_thread::yield();
        });
        JAGE_CHECK(!h.load_static("fail-held", &failing_migration_entry, nullptr, error));
        g_held_failure = nullptr;
        release.store(true, std::memory_order_release);
        reader.join();
        JAGE_CHECK(jage::schema::find_type("FailedLoadStepProbe")->migrations.size() == 1);
    }
    UnitStepProbe read{};
    std::vector<jage::schema::Issue> issues;
    const jage::core::json::Value v1(jage::core::json::Object{{"$v", jage::core::json::Value(1)}});
    JAGE_CHECK(jage::schema::from_json(*jage::schema::find_type("FailedLoadStepProbe"), v1, &read, issues) && read.v == 42);
    JAGE_CHECK(h.load_static("replace-abandoned", &succeeding_migration_entry, nullptr, error));
    JAGE_CHECK(jage::schema::find_type("FailedLoadStepProbe")->migrations.size() == 1);
    JAGE_CHECK(jage::schema::from_json(*jage::schema::find_type("FailedLoadStepProbe"), v1, &read, issues) && read.v == 99);
    JAGE_CHECK(h.unload(h.units()[0].id, error) && jage::schema::find_type("FailedLoadStepProbe")->migrations.empty());
}

// A document of an older version runs the project's [Migration] step in an editor that has the code loaded: not for a caller without it.
JAGE_TEST(reload, a_caller_without_project_code_runs_no_migration_step_and_no_inspector_method) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll");
    JAGE_CHECK(!game.empty());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error, issue;
    JAGE_CHECK(h.load_assembly(game, error));
    static int asked;
    asked = 0;
    constexpr std::uint64_t kOwner = 0x33730001;
    sc::register_inspector_method("DepMigrated", "Probe", +[](void*) -> std::int32_t { return ++asked; }, kOwner);
    std::int32_t amount = 0, scale = 0, value[8] = {};
    {
        jage::platform::Confinement given;
        given.no_code = true;
        const jage::platform::ConfinementScope held(given);
        JAGE_CHECK(!read_dep_migrated(7, amount, scale, issue) && issue == "migration from version 1 to 2 failed");
        JAGE_CHECK(sc::call_inspector_method("DepMigrated", "Probe", value) == sc::kInspectorMethodRefused && asked == 0);
    }
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 7 && scale == 1);
    JAGE_CHECK(sc::call_inspector_method("DepMigrated", "Probe", value) == 1 && asked == 1);
    JAGE_CHECK(sc::release_inspector_methods(kOwner) && h.unload(h.units()[0].id, error));
}

// A C# hot reload replaces the unit's [Migration] step and collects the previous assembly load context.
JAGE_TEST(reload, a_csharp_reload_replaces_its_migration_step) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll"), lib = sc::find_script_file("depgame/DepLib.dll"), edited = sc::find_script_file("depgame-v2/DepLib.dll");
    JAGE_CHECK(!game.empty() && !lib.empty() && !edited.empty());
    const jage::test::TempDir dir("depgame-mig-reload", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()) && copy_into(game, dir.path()) && copy_into(lib, dir.path()));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_assembly(jage::platform::join(dir.path(), "DepGame.dll"), error));
    const std::uint32_t unit = h.units()[0].id;
    std::int32_t amount = 0, scale = 0;
    std::string issue;
    JAGE_CHECK(jage::schema::find_type("DepMigrated") != nullptr && jage::schema::find_type("DepMigrated")->migrations.size() == 1);
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 7 && scale == 1);
    JAGE_CHECK(copy_into(edited, dir.path()));
    JAGE_CHECK(h.reload(unit, error) && h.unit(unit)->last_unload_collected);
    JAGE_CHECK(jage::schema::find_type("DepMigrated")->migrations.size() == 1);
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 14 && scale == 2);
    JAGE_CHECK(h.unload(unit, error) && jage::schema::find_type("DepMigrated")->migrations.empty());
    JAGE_CHECK(!read_dep_migrated(7, amount, scale, issue) && issue == "no migration from version 1 to 2");
}

// A debugger stops in no second load of the code: a reload waits for its detach, says so once, and comes by itself.
JAGE_TEST(reload, a_csharp_reload_waits_until_the_debugger_is_detached) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll"), lib = sc::find_script_file("depgame/DepLib.dll"), edited = sc::find_script_file("depgame-v2/DepLib.dll");
    JAGE_CHECK(!game.empty() && !lib.empty() && !edited.empty());
    const jage::test::TempDir dir("depgame-debugger", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()) && copy_into(game, dir.path()) && copy_into(lib, dir.path()));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_assembly(jage::platform::join(dir.path(), "DepGame.dll"), error) && h.units().size() == 1);
    if (h.units().empty()) return;
    const std::uint32_t unit = h.units()[0].id;
    std::int32_t amount = 0, scale = 0;
    std::string issue;
    const auto runs = [&](std::int32_t read) { return read_dep_migrated(7, amount, scale, issue) && amount == read; };
    struct Capture { int waits = 0; } cap;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.message.find("detach it in your code editor") != std::string_view::npos) ++static_cast<Capture*>(u)->waits;
    }, &cap);
    JAGE_CHECK(h.poll(&error) == 0 && runs(7));
    {
        const jage::test::PretendedDebugger debugger;
        JAGE_CHECK(copy_into(edited, dir.path()));
        for (int i = 0; i < 20; ++i) JAGE_CHECK(h.poll(&error) == 0 && error.empty());
        JAGE_CHECK(runs(7) && cap.waits == 1);
        JAGE_CHECK(!h.reload(unit, error) && error == "DepGame keeps the code it runs while a debugger is attached: detach it in your code editor, and the new code loads by itself");
        error.clear();
        JAGE_CHECK(h.poll(&error) == 0 && runs(7) && cap.waits == 1);
    }
    JAGE_CHECK(h.poll(&error) == 1 && error.empty() && runs(14) && h.unit(unit)->last_unload_collected && sc::kept_code() == 0);
    JAGE_CHECK(h.poll(&error) == 0);
    // one asked for by hand waits as well, though no file changed
    {
        const jage::test::PretendedDebugger debugger;
        JAGE_CHECK(!h.reload(unit, error) && h.poll() == 0 && cap.waits == 1);
    }
    JAGE_CHECK(h.poll() == 1 && h.unit(unit)->loads == 3 && h.poll() == 0);
    jage::test::install_sink();
    JAGE_CHECK(h.unload(unit, error));
}

// Code whose breakpoints still stand froze the process after the detach: what leaves under a debugger stays loaded until then, a game and its types.
JAGE_TEST(reload, code_that_leaves_under_a_debugger_is_unloaded_after_the_detach) {
    if (!jage::test::require_csharp()) return;
    std::string error;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    struct Capture { int unloads = 0, held = 0; } cap;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.message.find("its context unloads") != std::string_view::npos) ++static_cast<Capture*>(u)->unloads;
        if (d.message.find("was not collected") != std::string_view::npos) ++static_cast<Capture*>(u)->held;
    }, &cap);
    sc::LeavingCode beside;
    JAGE_CHECK(sc::kept_code() == 0);
    {
        auto h = std::make_unique<sc::ScriptHost>(w, s);
        sc::SchemaUnit types;
        JAGE_CHECK(h->load_assembly(sc::find_script_file("TestGame.dll"), error) && sc::load_assembly_schemas(sc::find_script_file("depgame/DepGame.dll"), types, error));
        (void)s.run(2);
        h->leave_code_to(&beside);
        const jage::test::PretendedDebugger debugger;
        h.reset();
        JAGE_CHECK(beside.contexts.empty() && sc::kept_code() == 1);
        sc::unload_assembly_schemas(types, &beside);
        JAGE_CHECK(beside.contexts.empty() && sc::kept_code() == 2 && cap.unloads == 0);
    }
    sc::LeavingCode code = sc::let_kept_code_go();
    JAGE_CHECK(code.contexts.size() == 2 && !code.contexts[0].schemas && code.contexts[1].schemas && sc::kept_code() == 0 && cap.unloads == 1);
    std::thread([&code] { sc::collect_code(code); }).join();
    sc::end_code(code);
    jage::test::install_sink();
    JAGE_CHECK(code.contexts.empty() && cap.held == 0);
}

// A C# host destroyed under a held step removal keeps its collectible context alive and its step callable; a new host replaces it.
// Bug: the end of a play collected the game's code on the window's thread. A host leaves its contexts to another thread, and the end says what stays.
JAGE_TEST(reload, a_hosts_code_is_collected_on_another_thread_and_ended_on_its_own) {
    if (!jage::test::require_csharp()) return;
    sc::LeavingCode code;
    std::string error;
    std::int32_t handle = 0;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    {
        sc::ScriptHost h(w, s);
        JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
        const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
        JAGE_CHECK(loaded);
        if (!loaded) return;
        (void)s.run(2);
        handle = h.clr_handle(h.units()[0].id);
        JAGE_CHECK(handle > 0 && sc::clr_context_alive(handle) == 1);
        h.leave_code_to(&code);
    }
    JAGE_CHECK(code.contexts.size() == 1 && code.contexts[0].clr == handle && !code.contexts[0].schemas);
    std::thread([&code] { sc::collect_code(code); }).join();
    struct Capture { int kept = 0; } cap;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.message.find("was not collected") != std::string_view::npos) ++static_cast<Capture*>(u)->kept;
    }, &cap);
    sc::end_code(code);
    jage::test::install_sink();
    JAGE_CHECK(code.contexts.empty() && cap.kept == 0);
}

JAGE_TEST(reload, a_csharp_host_destroyed_under_a_held_step_removal_keeps_its_context_and_replaces_on_next_load) {
    if (!jage::test::require_csharp()) return;
    const ShortDrain bound;
    const std::string game = sc::find_script_file("depgame/DepGame.dll"), lib = sc::find_script_file("depgame/DepLib.dll"), edited = sc::find_script_file("depgame-v2/DepLib.dll");
    JAGE_CHECK(!game.empty() && !lib.empty() && !edited.empty());
    const jage::test::TempDir dir("depgame-mig-shutdown", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()) && copy_into(game, dir.path()) && copy_into(lib, dir.path()));
    jage::schema::set_owner_thread();
    const std::size_t abandoned_before = jage::schema::abandoned_migration_owners_count();
    const std::size_t steps_before = sc::script_migration_steps_count();
    std::string error;
    std::int32_t handle = 0;
    {
        jage::ecs::World w1;
        jage::sim::Simulation s1(w1, 60);
        auto h1 = std::make_unique<sc::ScriptHost>(w1, s1);
        JAGE_CHECK(h1->load_assembly(jage::platform::join(dir.path(), "DepGame.dll"), error));
        handle = h1->clr_handle(h1->units()[0].id);
        JAGE_CHECK(handle > 0 && sc::clr_context_alive(handle) == 1);
        {
            ScopeHolder holder("cs-shutdown-holder");
            h1.reset();
        }
    }
    JAGE_CHECK(sc::clr_context_alive(handle) == 1);
    JAGE_CHECK(jage::schema::find_type("DepMigrated") != nullptr && jage::schema::find_type("DepMigrated")->migrations.size() == 1);
    std::int32_t amount = 0, scale = 0;
    std::string issue;
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 7 && scale == 1);
    // Load v2 in a second host: the abandoned step is replaced with a Warning naming the type and version.
    JAGE_CHECK(copy_into(edited, dir.path()));
    struct Capture {
        std::string warnings;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Warning) static_cast<Capture*>(u)->warnings += std::string(d.message) + "\n";
        }
    } cap;
    void* prev_user = nullptr;
    const auto prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink(&Capture::sink, &cap);
    jage::ecs::World w2;
    jage::sim::Simulation s2(w2, 60);
    sc::ScriptHost h2(w2, s2);
    const bool loaded2 = h2.load_assembly(jage::platform::join(dir.path(), "DepGame.dll"), error);
    jage::core::replace_diagnostic_sink(prev, prev_user);
    JAGE_CHECK(loaded2 && cap.warnings.find("DepMigrated") != std::string::npos && cap.warnings.find("version 1") != std::string::npos);
    JAGE_CHECK(jage::schema::find_type("DepMigrated")->migrations.size() == 1);
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 14 && scale == 2);
    JAGE_CHECK(h2.unload(h2.units()[0].id, error) && jage::schema::find_type("DepMigrated")->migrations.empty());
    const std::size_t abandoned_after = jage::schema::abandoned_migration_owners_count();
    const std::size_t steps_after = sc::script_migration_steps_count();
    std::printf("    abandoned owners: before=%zu after=%zu; script migration steps: before=%zu after=%zu\n",
                abandoned_before, abandoned_after, steps_before, steps_after);
    JAGE_CHECK(abandoned_after == abandoned_before && steps_after == steps_before);
}

// A C# [Migration] step that throws fails schema::from_json naming the type and version instead of returning defaults.
JAGE_TEST(reload, a_throwing_csharp_migration_step_fails_the_read_naming_the_version) {
    if (!jage::test::require_csharp()) return;
    const std::string game = sc::find_script_file("depgame/DepGame.dll");
    JAGE_CHECK(!game.empty());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    jage::schema::set_owner_thread();
    std::string error;
    JAGE_CHECK(h.load_assembly(game, error));
    const jage::schema::Type* t = jage::schema::find_type("DepThrowing");
    JAGE_CHECK(t != nullptr && t->migrations.size() == 1);
    std::int32_t value = 123;
    std::vector<jage::schema::Issue> issues;
    const jage::core::json::Value v1(jage::core::json::Object{{"$v", jage::core::json::Value(1)}, {"old_value", jage::core::json::Value(77)}});
    const bool ok = jage::schema::from_json(*t, v1, &value, issues);
    std::printf("throwing step read: ok=%d issues=%zu first=%s:%s\n", ok ? 1 : 0, issues.size(), issues.empty() ? "" : issues[0].type.c_str(), issues.empty() ? "" : issues[0].message.c_str());
    JAGE_CHECK(!ok);
    JAGE_CHECK(!issues.empty() && issues[0].error && issues[0].type == "DepThrowing" && issues[0].message == "migration from version 1 to 2 failed");
    JAGE_CHECK(h.unload(h.units()[0].id, error) && t->migrations.empty());
}

// A C# entry that throws outside Setup (caught by Host.LoadCore) after Types.Register() registered steps either removes those steps
// and unloads its context cleanly or keeps the context loaded when held; a Setup throw after WorldSims.Register cleans up too.
JAGE_TEST(reload, a_csharp_setup_exception_after_registration_removes_steps_or_keeps_context_when_held) {
    if (!jage::test::require_csharp()) return;
    const ShortDrain bound;
    const std::string game = sc::find_script_file("depgame/DepGame.dll");
    const std::string carrier = sc::find_script_file("TestGame.dll");
    JAGE_CHECK(!game.empty() && !carrier.empty());
    jage::schema::set_owner_thread();
    const std::uint64_t trigger_hash = jage::core::fnv1a64("DepThrowing");
    if (jage::schema::find_type(trigger_hash) == nullptr) {
        jage::ecs::World w0;
        jage::sim::Simulation s0(w0, 60);
        sc::ScriptHost h0(w0, s0);
        std::string e0;
        JAGE_CHECK(h0.load_assembly(game, e0) && h0.unload(h0.units()[0].id, e0));
    }
    const auto set_trigger = [trigger_hash](jage::ecs::World& w, std::int32_t mode) {
        JageWorld* hw = sc::handle(w);
        const std::uint64_t e = sc::api().entity_create(hw, &trigger_hash, 1);
        JAGE_CHECK(e != 0);
        auto* v = static_cast<std::int32_t*>(sc::api().component_get(hw, e, trigger_hash));
        JAGE_CHECK(v != nullptr);
        if (v != nullptr) *v = mode;
    };
    // 1. Setup throw (mode 1) exercises the moved WorldSims.Register inside GameRunner.Enter's try block and removes steps cleanly.
    {
        jage::ecs::World w;
        set_trigger(w, 1);
        jage::sim::Simulation s(w, 60);
        sc::ScriptHost h(w, s);
        std::string error;
        JAGE_CHECK(!h.load_assembly(game, error));
        JAGE_CHECK(jage::schema::find_type("DepMigrated") != nullptr && jage::schema::find_type("DepMigrated")->migrations.empty());
    }
    // 2. Throw outside Setup (in DepGame.Game constructor, mode 2) exercises Host.LoadCore's catch and -handle return.
    {
        // Carrier host establishes World.Default with DepThrowing=2 without registering DepMigrated steps.
        jage::ecs::World wc;
        jage::sim::Simulation sc_sim(wc, 60);
        sc::ScriptHost hc(wc, sc_sim);
        std::string errc;
        JAGE_CHECK(hc.load_assembly(carrier, errc));
        set_trigger(wc, 2);
        {
            struct Cap { bool caught_in_loadcore = false, context_unloaded = false; } cap;
            void* prev_user = nullptr;
            const auto prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
                auto* c = static_cast<Cap*>(u);
                if (d.message.find("entering DepGame threw:") != std::string_view::npos) c->caught_in_loadcore = true;
                if (d.message.find("DepGame: its context unloads, the host unloads the game") != std::string_view::npos) c->context_unloaded = true;
            }, &cap);
            jage::ecs::World w;
            jage::sim::Simulation s(w, 60);
            sc::ScriptHost h(w, s);
            std::string error;
            JAGE_CHECK(!h.load_assembly(game, error));
            jage::core::replace_diagnostic_sink(prev, prev_user);
            JAGE_CHECK(cap.caught_in_loadcore && cap.context_unloaded);
            JAGE_CHECK(jage::schema::find_type("DepMigrated") != nullptr && jage::schema::find_type("DepMigrated")->migrations.empty());
        }
        {
            struct HeldCap { HeldFailureHook hook; bool caught_in_loadcore = false; } cap;
            std::atomic<bool> release{false};
            std::thread reader([&] {
                for (const jage::test::HangDeadline d; !cap.hook.ready.load(std::memory_order_acquire) && d.open();) std::this_thread::yield();
                const jage::schema::ReadScope scope("cs-ctor-throw-holder");
                cap.hook.holding.store(true, std::memory_order_release);
                for (const jage::test::HangDeadline d; !release.load(std::memory_order_acquire) && d.open();) std::this_thread::yield();
            });
            void* prev_user = nullptr;
            const auto prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
                auto* c = static_cast<HeldCap*>(u);
                if (d.message.find("entering DepGame threw:") != std::string_view::npos) c->caught_in_loadcore = true;
                if (d.subsystem != "depgame") return;
                c->hook.ready.store(true, std::memory_order_release);
                for (const jage::test::HangDeadline dl; !c->hook.holding.load(std::memory_order_acquire) && dl.open();) std::this_thread::yield();
            }, &cap);
            jage::ecs::World w;
            jage::sim::Simulation s(w, 60);
            sc::ScriptHost h(w, s);
            std::string error;
            JAGE_CHECK(!h.load_assembly(game, error));
            jage::core::replace_diagnostic_sink(prev, prev_user);
            release.store(true, std::memory_order_release);
            reader.join();
            JAGE_CHECK(cap.caught_in_loadcore);
        }
        JAGE_CHECK(hc.unload(hc.units()[0].id, errc));
    }
    JAGE_CHECK(jage::schema::find_type("DepMigrated")->migrations.size() == 1);
    std::int32_t amount = 0, scale = 0;
    std::string issue;
    JAGE_CHECK(read_dep_migrated(7, amount, scale, issue) && amount == 7 && scale == 1);
    // Clean load replaces the abandoned step and unloads back to 0.
    jage::ecs::World w2;
    jage::sim::Simulation s2(w2, 60);
    sc::ScriptHost h2(w2, s2);
    std::string error;
    JAGE_CHECK(h2.load_assembly(game, error));
    JAGE_CHECK(h2.unload(h2.units()[0].id, error) && jage::schema::find_type("DepMigrated")->migrations.empty());
}

// The ABI's type queries from another thread race no change the owner applies (macos-tsan), and the read check stays silent.
JAGE_TEST(reload, type_queries_from_another_thread_race_no_applied_change) {
    jage::schema::set_owner_thread();
    struct Churn { float v = 0.0f; };
    const auto make = [](double max) {
        jage::schema::Type t = jage::schema::declare<Churn>("TstAbiChurn", 1, true, false, [](jage::schema::Builder<Churn>& b) {
            b.internal();
            JAGE_FIELD(v).range(0, 1);
        }, {});
        t.fields[0].max = max;
        return t;
    };
    JAGE_CHECK(jage::schema::register_type(make(1.0)));
    const std::uint64_t hash = jage::core::fnv1a64("TstAbiChurn");
    constexpr int kChanges = 64;
    std::atomic<int> changes{0}, queries{0}, wrong{0};
    struct Capture { std::mutex m; std::string text; } cap;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity != jage::core::Severity::Error) return;
        const std::lock_guard lock(c->m);
        c->text += std::string(d.subsystem) + ": " + std::string(d.message) + "\n";
    }, &cap);
    std::thread managed([&] {
        for (const jage::test::HangDeadline deadline; changes.load(std::memory_order_relaxed) < kChanges && deadline.open();) {
            if (sc::api().type_size(hash) != 4 || sc::api().type_align(hash) != 4 || sc::api().type_layout(hash) == 0) wrong.fetch_add(1, std::memory_order_relaxed);
            queries.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int i = 1; i <= kChanges; ++i) {
        const int seen = queries.load(std::memory_order_relaxed);
        (void)settle([&] { return queries.load(std::memory_order_relaxed) != seen; });
        JAGE_CHECK(jage::schema::register_type(make(1.0 + i)));
        changes.store(i, std::memory_order_relaxed);
    }
    managed.join();
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    std::printf("type queries from another thread: %d across %d changes, %d wrong; errors: %s\n", queries.load(), changes.load(), wrong.load(), cap.text.empty() ? "none" : cap.text.c_str());
    JAGE_CHECK(wrong.load() == 0 && cap.text.empty() && jage::schema::find_type(hash)->fields[0].max == 1.0 + kChanges);
}

// Assets.Bind's readers are presentation state: refused in a step with one Error each and the answers 0 pending, 0 failed, bound;
// the table without a renderer (a server) answers a bind done at once and every asset bound.
JAGE_TEST(types, the_assets_bind_readers_are_refused_in_a_step_and_the_server_table_answers_done) {
    jage::ecs::World w;
    struct Capture {
        std::vector<std::string> errors;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error) static_cast<Capture*>(user)->errors.emplace_back(d.message);
        }
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&Capture::sink, &cap);
    const std::uint64_t ids[2] = {0x5e1ea5e0000015d0ull, 0x5e1ea5e0000015d1ull};
    const std::uint64_t group = sc::api().assets_bind(ids, 2);
    std::uint32_t failed = 7;
    const std::uint32_t pending = sc::api().assets_bind_state(group, &failed);
    std::printf("    the server table: group %llu, pending %u, failed %u, bound %d, errors %zu\n", static_cast<unsigned long long>(group), pending, failed, sc::api().asset_bound(ids[0]), cap.errors.size());
    JAGE_CHECK(group != 0 && pending == 0 && failed == 0 && sc::api().asset_bound(ids[0]) == 1 && cap.errors.empty());
    struct Probe { std::uint64_t group; const std::uint64_t* ids; int ran = 0; std::uint32_t pending = 9, failed = 9; std::int32_t bound = 0; } probe{group, ids};
    jage::sim::Simulation sim(w);
    jage::sim::System sd;
    sd.name = "test.sim.assets_bind_probe";
    sd.group = jage::sim::Group::Simulation;
    sd.user = &probe;
    sd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* u) {
        auto* p = static_cast<Probe*>(u);
        ++p->ran;
        for (int i = 0; i < 2; ++i) {
            p->pending = sc::api().assets_bind_state(p->group, &p->failed);
            p->bound = sc::api().asset_bound(p->ids[1]);
        }
    };
    (void)sim.add(sd);
    (void)sim.step_once();
    sc::api().assets_bind_release(group);
    jage::core::set_diagnostic_sink(prev, prev_user);
    for (const std::string& e : cap.errors) std::printf("    %s\n", e.c_str());
    JAGE_CHECK(probe.ran == 1 && probe.pending == 0 && probe.failed == 0 && probe.bound == 1 && cap.errors.size() == 2);
    JAGE_CHECK(cap.errors.size() == 2 && cap.errors[0].find("AssetBind.Pending, Failed and IsDone is presentation-only") != std::string::npos &&
               cap.errors[1].find("Assets.IsBound is presentation-only") != std::string::npos);
}

JAGE_TEST(types, entity_visual_ready_is_refused_during_a_simulation_step_and_allowed_in_presentation) {
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create();
    JageWorld* hw = sc::handle(w);
    struct Capture {
        int errors = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error && d.message.find("IsVisualReady") != std::string_view::npos) {
                ++static_cast<Capture*>(user)->errors;
            }
        }
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&Capture::sink, &cap);
    // Outside a simulation step (presentation): allowed with zero errors.
    JAGE_CHECK(sc::api().entity_visual_ready(hw, e.id()) == 1 && cap.errors == 0);
    // Inside a simulation step: refused with an Error diagnostic and returns 1.
    struct Probe { JageWorld* hw; std::uint64_t eid; int sim_ran = 0; int pres_ran = 0; } probe{hw, e.id()};
    jage::sim::Simulation sim(w);
    jage::sim::System sd;
    sd.name = "test.sim.visual_ready_probe";
    sd.group = jage::sim::Group::Simulation;
    sd.user = &probe;
    sd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* u) {
        auto* p = static_cast<Probe*>(u);
        ++p->sim_ran;
        JAGE_CHECK(jage::core::thread_step_depth() != 0);
        JAGE_CHECK(sc::api().entity_visual_ready(p->hw, p->eid) == 1);
        JAGE_CHECK(sc::api().entity_visual_ready(p->hw, p->eid) == 1);
    };
    (void)sim.add(sd);
    jage::sim::System pd;
    pd.name = "test.pres.visual_ready_probe";
    pd.group = jage::sim::Group::Presentation;
    pd.user = &probe;
    pd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* u) {
        auto* p = static_cast<Probe*>(u);
        ++p->pres_ran;
        JAGE_CHECK(jage::core::thread_step_depth() == 0);
        JAGE_CHECK(sc::api().entity_visual_ready(p->hw, p->eid) == 1);
    };
    (void)sim.add(pd);
    (void)sim.step_once();
    sim.present(16'000'000);
    jage::core::set_diagnostic_sink(prev, prev_user);
    JAGE_CHECK(probe.sim_ran == 1 && probe.pres_ran == 1 && cap.errors == 1);
}

namespace {
struct FrameStartProbe {
    static inline std::int64_t next_end = 0;
    static inline int ends = 0;
    static inline int starts = 0;
    static std::int64_t control(std::uint32_t op, std::int64_t) {
        if (op == JAGE_CONTROL_FRAME_END) { ++ends; return next_end; }
        if (op == JAGE_CONTROL_SUSPEND_FRAME) return next_end;
        if (op == JAGE_CONTROL_FRAME_START) { ++starts; return 0; }
        return 0;
    }
};
}  // namespace

JAGE_TEST(types, frame_start_control_runs_only_when_frame_end_asks) {
    FrameStartProbe::next_end = 0;
    FrameStartProbe::ends = 0;
    FrameStartProbe::starts = 0;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    JageSim* bound = sc::bind(sim);
    sc::api().managed_attach(&FrameStartProbe::control);
    for (int i = 0; i < 100; ++i) {
        sc::begin_frame();
        sc::end_frame(bound, 1.0f / 60.0f);
    }
    JAGE_CHECK(FrameStartProbe::ends == 100 && FrameStartProbe::starts == 0);
    FrameStartProbe::next_end = 1;
    sc::end_frame(bound, 1.0f / 60.0f);
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 1);
    FrameStartProbe::next_end = 0;
    sc::end_frame(bound, 1.0f / 60.0f);
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 1);
    FrameStartProbe::next_end = 1;
    JAGE_CHECK(sc::managed_control(JAGE_CONTROL_SUSPEND_FRAME, 0) == 1);
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 2);
    FrameStartProbe::next_end = 0;
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 2);
    // Device-epoch change triggers JAGE_CONTROL_FRAME_START without a rebind waiting.
    const std::uint32_t pad = jage::platform::add_virtual_gamepad(jage::platform::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != jage::platform::kNoGamepad);
    jage::platform::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(jage::platform::GamepadButton::A)] = true;
    JAGE_CHECK(jage::platform::inject_gamepad_state(pad, gs));
    std::vector<jage::platform::Event> evs;
    (void)jage::platform::poll_events(evs);
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 3);
    sc::end_frame(bound, 1.0f / 60.0f);
    (void)jage::platform::poll_events(evs);
    sc::begin_frame();
    JAGE_CHECK(FrameStartProbe::starts == 3);
    jage::platform::reset_injected_input();
    (void)jage::platform::poll_events(evs);
    sc::api().managed_attach(nullptr);
    sc::unbind(bound);
}

// GC env-only knobs (DOTNET_GCgen0size, DOTNET_gcServer, DOTNET_EnableDiagnostics) are set before jobs start and never mutated after.
JAGE_TEST(clr_gc_env, clr_start_delivers_gc_knobs_through_runtime_properties_without_setenv) {
    struct EnvGuard {
        struct Saved { const char* k; bool had; std::string v; };
        std::vector<Saved> saved;
        EnvGuard() {
            for (const char* k : {"DOTNET_GCgen0size", "DOTNET_gcServer", "DOTNET_GCSegmentSize", "DOTNET_EnableDiagnostics"}) {
                std::string v;
                const bool had = jage::platform::get_env(k, v);
                saved.push_back({k, had, v});
                (void)jage::platform::unset_env(k);
            }
        }
        ~EnvGuard() {
            for (const Saved& s : saved) {
                if (s.had) (void)jage::platform::set_env(s.k, s.v);
                else (void)jage::platform::unset_env(s.k);
            }
        }
    } env_guard;

    const sc::GcProfile* desktop = sc::find_gc_profile("desktop");
    const sc::GcProfile* console_p = sc::find_gc_profile("console");
    const sc::GcProfile* server = sc::find_gc_profile("server");
    JAGE_CHECK(desktop != nullptr && console_p != nullptr && server != nullptr);
    // the first segment's size apart: Apple systems alone set it, under every profile without a hard limit
    std::uint64_t first_segment = 0;
    const auto knobs = [&first_segment](const sc::GcProfile& p) {
        auto env = sc::gc_environment(p);
        first_segment = 0;
        for (const auto& [k, v] : env)
            if (k == "DOTNET_GCSegmentSize") first_segment = std::strtoull(v.c_str(), nullptr, 16);
        std::erase_if(env, [](const auto& e) { return e.first == "DOTNET_GCSegmentSize"; });
        return env;
    };
#if defined(__APPLE__)
    const std::uint64_t memory = jage::platform::physical_memory_bytes();
#else
    const std::uint64_t memory = 0;
#endif
    if (desktop != nullptr) {
        for (const auto& [k, v] : sc::gc_runtime_properties(*desktop)) JAGE_CHECK(k != "System.GC.Gen0MaxBudget");
        const auto env = knobs(*desktop);
        JAGE_CHECK(first_segment >= memory && (memory != 0 || first_segment == 0));
        JAGE_CHECK(env.size() == 1 && env[0].first == "DOTNET_GCgen0size" && env[0].second == "4000000");
    }
    if (console_p != nullptr) {
        const auto env = knobs(*console_p);
        JAGE_CHECK(first_segment == 0);
        JAGE_CHECK(env.size() == 1 && env[0].first == "DOTNET_GCgen0size" && env[0].second == "2000000");
    }
    if (server != nullptr) {
        const auto env = knobs(*server);
        JAGE_CHECK(first_segment >= memory && (memory != 0 || first_segment == 0));
        JAGE_CHECK(env.size() == 1 && env[0].first == "DOTNET_gcServer" && env[0].second == "1");
    }

    const bool had_jobs = jage::jobs::started();
    if (!had_jobs && desktop != nullptr) JAGE_CHECK(sc::apply_gc_environment(*desktop));
    if (!had_jobs) jage::jobs::start();

    struct WarnCapture {
        std::mutex mutex;
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink before = nullptr;
        void* before_user = nullptr;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* self = static_cast<WarnCapture*>(u);
            if (d.severity == jage::core::Severity::Warning) {
                std::lock_guard lock(self->mutex);
                self->warnings.emplace_back(d.message);
            }
            if (self->before != nullptr) self->before(d, self->before_user);
        }
    } cap;
    cap.before = jage::core::diagnostic_sink(&cap.before_user);
    jage::core::set_diagnostic_sink(&WarnCapture::sink, &cap);

    // Matching desktop profile is silent after jobs start; differing console/server profiles warn without mutating env.
    if (desktop != nullptr) JAGE_CHECK(sc::apply_gc_environment(*desktop) && cap.warnings.empty());
    bool console_warned = false, server_warned = false;
    if (console_p != nullptr) {
        JAGE_CHECK(!sc::apply_gc_environment(*console_p));
        for (const std::string& w : cap.warnings) if (w.find("DOTNET_GCgen0size=2000000") != std::string::npos) console_warned = true;
    }
    if (server != nullptr) {
        JAGE_CHECK(!sc::apply_gc_environment(*server));
        for (const std::string& w : cap.warnings) if (w.find("DOTNET_gcServer=1") != std::string::npos) server_warned = true;
    }
    jage::core::set_diagnostic_sink(cap.before, cap.before_user);
    JAGE_CHECK(console_warned && server_warned);

    const bool prev_diag = sc::clr_diagnostics();
    sc::set_clr_diagnostics(false);
    std::string diag_err;
    const bool diag_blocked = !sc::prepare_clr_diagnostics(diag_err);
    sc::set_clr_diagnostics(prev_diag);
    JAGE_CHECK(diag_blocked && diag_err.find("before the job system starts") != std::string::npos);

    if (desktop == nullptr || !jage::test::require_csharp()) {
        if (!had_jobs) jage::jobs::stop();
        return;
    }
    std::atomic<bool> done{false}, env_changed{false};
    std::thread reader([&] {
        std::string v;
        while (!done.load(std::memory_order_acquire)) {
            if (!jage::platform::get_env("DOTNET_GCgen0size", v) || v != "4000000" || jage::platform::get_env("DOTNET_gcServer", v))
                env_changed.store(true, std::memory_order_release);
            std::this_thread::yield();
        }
    });
    std::string error;
    const bool started = sc::clr_start(*desktop, error);
    done.store(true, std::memory_order_release);
    reader.join();
    if (!had_jobs) jage::jobs::stop();
    std::string after_gen0, after_server;
    const bool has_gen0 = jage::platform::get_env("DOTNET_GCgen0size", after_gen0);
    const bool has_server = jage::platform::get_env("DOTNET_gcServer", after_server);
    std::printf("    clr_start=%s env_changed=%s gen0=%s server=%s console_warned=%s server_warned=%s error=%s\n",
                started ? "yes" : "no", env_changed.load() ? "yes" : "no",
                has_gen0 ? after_gen0.c_str() : "", has_server ? after_server.c_str() : "",
                console_warned ? "yes" : "no", server_warned ? "yes" : "no", error.c_str());
    JAGE_CHECK(started);
    JAGE_CHECK(!env_changed.load());
    JAGE_CHECK(has_gen0 && after_gen0 == "4000000");
    JAGE_CHECK(!has_server);
}

// Destroyed JageWorld*, JageQuery* and JageCommands* handles refuse every ABI entry with 0/null and an Error naming the entry, never dereferencing freed memory.
JAGE_TEST(scripting, destroyed_world_and_query_handles_refuse_without_dereference) {
    const JageApi& api = sc::api();

    JageFieldDesc field{"v", nullptr, static_cast<std::uint32_t>(jage::schema::Kind::F32), 0, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    const JageTypeDesc desc{"TstDeadWorldTag", "", 1, 4, 4, JAGE_TYPE_COMPONENT, &field, nullptr, 1, 0, nullptr, nullptr, 0, 0, nullptr};
    std::string reg_error;
    JAGE_CHECK(sc::register_types(std::span<const JageTypeDesc>(&desc, 1), reg_error));
    const std::uint64_t tag = jage::core::fnv1a64("TstDeadWorldTag");

    JageWorld* w = api.world_create();
    JAGE_CHECK(w != nullptr);
    std::uint64_t id = 0;
    const std::uint64_t* slot = api.world_live_slot(w, &id);
    JAGE_CHECK(slot != nullptr && id != 0 && *slot == id);
    const std::uint64_t e = api.entity_create(w, &tag, 1);
    JAGE_CHECK(e != 0 && api.component_has(w, e, tag) == 1 && api.entity_alive(w, e) == 1);
    JageQueryDesc qd{};
    qd.all = &tag;
    qd.all_count = 1;
    JageQuery* q = api.query_create(w, &qd);
    JAGE_CHECK(q != nullptr && api.query_entity_count(q) == 1 && api.query_any(q) == 1);
    JageCommands* cmd = api.world_commands(w);
    JAGE_CHECK(cmd != nullptr);

    api.world_destroy(w);
    JAGE_CHECK(*slot == 0);
    std::uint64_t dead_id = 99;
    JAGE_CHECK(api.world_live_slot(w, &dead_id) == nullptr && dead_id == 0);

    std::vector<std::string> errors;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(
        [](const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "scripting")
                static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
        },
        &errors);

    auto expect_refused = [&](std::string_view entry, bool refused) {
        JAGE_CHECK(refused);
        JAGE_CHECK(!errors.empty() && errors.back().find(entry) != std::string::npos);
    };

    expect_refused("component_has", api.component_has(w, e, tag) == 0);
    expect_refused("component_read", api.component_read(w, e, tag) == nullptr);
    expect_refused("entity_alive", api.entity_alive(w, e) == 0);
    expect_refused("entity_create", api.entity_create(w, &tag, 1) == 0);
    expect_refused("query_create", api.query_create(w, &qd) == nullptr);
    expect_refused("world_entity_count", api.world_entity_count(w) == 0);
    expect_refused("sim_create", api.sim_create(w, 60, 0) == nullptr);
    const std::size_t before_double = errors.size();
    api.world_destroy(w);
    expect_refused("world_destroy", errors.size() == before_double + 1);

    expect_refused("query_entity_count", api.query_entity_count(q) == 0);
    expect_refused("query_chunk_count", api.query_chunk_count(q) == 0);
    expect_refused("query_chunk", api.query_chunk(q, 0) == nullptr);
    expect_refused("query_any", api.query_any(q) == 0);
    expect_refused("cmd_create", api.cmd_create(cmd, &tag, 1) == 0);
    expect_refused("tween_control_all_commands", sc::live_commands(cmd, "tween_control_all_commands") == nullptr);

    // Disposing an orphaned query frees its shell without error; a second destroy refuses cleanly.
    const std::size_t before_q_destroy = errors.size();
    api.query_destroy(q);
    JAGE_CHECK(errors.size() == before_q_destroy);
    api.query_destroy(q);
    expect_refused("query_destroy", errors.size() == before_q_destroy + 1);

    // A world destroyed outside world_destroy (stack scope exit) is also refused without dereferencing it.
    JageWorld* gone = nullptr;
    {
        jage::ecs::World local;
        gone = sc::handle(local);
        JAGE_CHECK(api.world_entity_count(gone) == 0);
    }
    expect_refused("component_has", api.component_has(gone, e, tag) == 0);

    jage::core::set_diagnostic_sink(before, before_user);
    std::printf("  refused %zu destroyed-handle ABI calls cleanly\n", errors.size());
}

JAGE_TEST(scripting, undisposed_queries_leave_no_kept_handles_after_world_ends) {
    const JageApi& api = sc::api();
    const std::uint64_t tag = jage::core::fnv1a64("TstDeadWorldTag");
    JageQueryDesc qd{};
    qd.all = &tag;
    qd.all_count = 1;

    constexpr int kPerWorld = 200;
    constexpr int kRounds = 40;
    std::vector<JageQuery*> round0_handles;
    round0_handles.reserve(kPerWorld);
    {
        JageWorld* w0 = api.world_create();
        JAGE_CHECK(w0 != nullptr);
        for (int i = 0; i < kPerWorld; ++i) {
            JageQuery* q = api.query_create(w0, &qd);
            JAGE_CHECK(q != nullptr);
            round0_handles.push_back(q);
        }
        api.world_destroy(w0);
    }
    const std::size_t slots_after_round0 = sc::query_registry_slots();
    JAGE_CHECK(sc::query_registry_live() == 0);

    std::vector<std::string> errors;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(
        [](const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "scripting")
                static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
        },
        &errors);

    for (int r = 0; r < kRounds; ++r) {
        JageWorld* w = api.world_create();
        JAGE_CHECK(w != nullptr);
        const std::uint64_t e = api.entity_create(w, &tag, 1);
        JAGE_CHECK(e != 0);
        JageQuery* first_live = nullptr;
        for (int i = 0; i < kPerWorld; ++i) {
            JageQuery* q = api.query_create(w, &qd);
            JAGE_CHECK(q != nullptr);
            if (i == 0) first_live = q;
        }
        // A stale handle from round 0 never reaches a live query occupying the reused slot.
        const std::size_t err_before = errors.size();
        JAGE_CHECK(api.query_entity_count(round0_handles[0]) == 0);
        JAGE_CHECK(errors.size() == err_before + 1 && errors.back().find("query or its world was destroyed") != std::string::npos);
        JAGE_CHECK(api.query_entity_count(first_live) == 1);
        api.world_destroy(w);
    }

    // Disposing orphaned queries after another world has taken their slots is silent and keeps the new world's queries live.
    JageWorld* w_reuse = api.world_create();
    JAGE_CHECK(w_reuse != nullptr);
    JAGE_CHECK(api.entity_create(w_reuse, &tag, 1) != 0);
    std::vector<JageQuery*> reuse_queries;
    reuse_queries.reserve(kPerWorld);
    for (int i = 0; i < kPerWorld; ++i) {
        JageQuery* q = api.query_create(w_reuse, &qd);
        JAGE_CHECK(q != nullptr);
        reuse_queries.push_back(q);
    }
    const std::size_t err_before_dispose = errors.size();
    for (JageQuery* old_q : round0_handles) api.query_destroy(old_q);
    JAGE_CHECK(errors.size() == err_before_dispose);
    for (JageQuery* live_q : reuse_queries) JAGE_CHECK(api.query_entity_count(live_q) == 1);
    api.world_destroy(w_reuse);

    jage::core::set_diagnostic_sink(before, before_user);
    JAGE_CHECK(sc::query_registry_live() == 0);
    JAGE_CHECK(sc::query_registry_slots() == slots_after_round0);
}
