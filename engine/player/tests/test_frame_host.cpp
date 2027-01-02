#include <algorithm>
#include <atomic>
#include <optional>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <source_location>
#include <string>
#include <tuple>
#include <thread>
#include <utility>
#include <vector>

#include "../../scripting/bindings/src/internal.hpp"
#include "../src/client_streaming.hpp"
#include "../src/options.hpp"
#include "../src/startup.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/publish.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/world.hpp"
#include "jage/terrain/render.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/capture.hpp"
#include "jage/player/lifecycle.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/weather/weather.hpp"
#include "jage/vfx/test_effects.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/replication/session.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/world.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/vfx.hpp"

#include "../../rhi/tests/pausable_device.hpp"

#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#endif
#if defined(_WIN32)
#include "../../rhi/src/d3d12/d3d12_faults.hpp"
#endif
#if defined(JAGE_RHI_VULKAN)
#include "../../rhi/src/vulkan/vulkan_faults.hpp"

#endif

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace {
namespace pl = jage::player;

// A wait for a run's state ends here only on a hang, below the suite's ctest TIMEOUT
constexpr double kRunHangSeconds = 150.0;

// Seen once the frame loop is inside hold_in_background, where a Resumed ends the hold's park
struct HoldEntered {
    std::atomic<bool> seen{false};
    static void fn(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.subsystem == "player" && d.message.starts_with("the frame loop holds in the background"))
            static_cast<HoldEntered*>(user)->seen.store(true, std::memory_order_release);
    }
};

// A wall-clock start makes ahead the glyphs an earlier run's list names; a list outside the tests' own cache stays.
void forget_drawn_glyphs() {
    static const bool forgotten = [] {
        namespace p = jage::platform;
        std::string own;
        if (!p::get_env("JAGE_USER_CACHE_DIR", own) || own.empty()) return false;
        const std::string folder = p::join(p::engine_cache_directory(), "loading");
        std::vector<p::FileInfo> files;
        bool all = p::list_if_there(folder, files);
        for (const p::FileInfo& f : files)
            if (!f.directory && f.name.ends_with(".glyphs")) all = p::remove_file(p::join(folder, f.name)) && all;
        if (!all) std::printf("    a glyph list of an earlier run stays in %s\n", folder.c_str());
        return all;
    }();
    (void)forgotten;
}

// Each test leaves the UI's glyph clock and the host clock as it found them.
struct ClockGuard {
    bool wall = jage::scripting::bindings::ui_glyph_clock_wall();
    std::int64_t host = jage::scripting::host_clock();
    ClockGuard() { forget_drawn_glyphs(); }
    ClockGuard(const ClockGuard&) = delete;
    ClockGuard& operator=(const ClockGuard&) = delete;
    ~ClockGuard() {
        if (jage::scripting::bindings::ui_glyph_clock_wall() != wall) jage::scripting::bindings::set_ui_glyph_clock(wall);
        jage::scripting::set_host_clock(host);
    }
};

struct CallbackHost {
    std::atomic<bool> entered{false}, released{false};
    std::uint64_t callbacks = 0, pending_callbacks = 0;

    bool frame(pl::Host& game) {
        ++callbacks;
        if (entered.load() && ++pending_callbacks == 10) {
            released.store(true);
            released.notify_one();
        }
        return game.frame();
    }
};
}  // namespace

JAGE_TEST(frame_host, splash_and_prewarm_loader_leaves_schema_ownership_on_the_main_thread) {
    struct SplashMidPlayProbe { float value = 1.0f; };
    struct SplashDuringPlayProbe { std::int32_t count = 2; };
    struct SplashAfterRunProbe { std::int32_t tag = 3; };
    bool have_device = false;
    {
        jage::rhi::DeviceDesc dd;
        dd.name = "jage-splash-check";
        auto dev = jage::rhi::create_device(dd);
        have_device = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    }
    std::atomic<bool> loader_waited{false};
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.window = false;
    options.width = 64;
    options.height = 64;
    options.fixed_hz = 60;
    options.frames = 12;
    options.prewarm = true;
    options.headless = !have_device;
    options.splash = have_device ? pl::SplashMode::On : pl::SplashMode::Off;
    options.before_code = [&](pl::Options&, std::string&) {
        jage::jobs::Counter done;
        jage::jobs::ParallelForDesc pf;
        pf.name = "loader-wait-check";
        pf.subsystem = "player";
        pf.count = 8;
        pf.batch = 1;
        pf.signal = &done;
        pf.fn = [](std::size_t, std::size_t) {};
        jage::jobs::parallel_for(std::move(pf));
        jage::jobs::wait(done);
        loader_waited.store(true, std::memory_order_release);
        return true;
    };
    struct ErrorCapture { std::atomic<int> errors{0}; } cap;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        bool queued_mid_play = false;
        bool applied_after_frame = false;
        bool during_play_registered = false;
        const jage::schema::Type* mid_play = nullptr;
        void* prev_user = nullptr;
        auto prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "schema")
                static_cast<ErrorCapture*>(u)->errors.fetch_add(1, std::memory_order_relaxed);
        }, &cap);
        while (game.frame() && deadline.open()) {
            if (game.report().frames == 1 && !queued_mid_play) {
                jage::schema::register_declared<SplashMidPlayProbe>("SplashMidPlayProbe", 1, true, [](jage::schema::Builder<SplashMidPlayProbe>& b) {
                    b.internal();
                    JAGE_FIELD(value).range(0, 10);
                });
                mid_play = jage::schema::find_type("SplashMidPlayProbe");
                JAGE_CHECK(mid_play != nullptr && jage::schema::pending_registration_count() == 0);
                {
                    // a changed definition inside a frame waits for the main thread's safe point
                    const jage::schema::FrameScope in_play;
                    jage::schema::register_declared<SplashMidPlayProbe>("SplashMidPlayProbe", 1, true, [](jage::schema::Builder<SplashMidPlayProbe>& b) {
                        b.internal();
                        JAGE_FIELD(value).range(0, 20);
                    });
                    JAGE_CHECK(mid_play != nullptr && mid_play->fields[0].max == 10.0 && jage::schema::pending_registration_count() == 1);
                }
                queued_mid_play = true;
            } else if (queued_mid_play && !applied_after_frame) {
                applied_after_frame = mid_play != nullptr && mid_play->fields[0].max == 20.0 && jage::schema::pending_registration_count() == 0;
                jage::schema::register_declared<SplashDuringPlayProbe>("SplashDuringPlayProbe", 1, true, [](jage::schema::Builder<SplashDuringPlayProbe>& b) {
                    b.internal();
                    JAGE_FIELD(count);
                });
                during_play_registered = true;
            }
        }
        jage::core::replace_diagnostic_sink(prev_sink, prev_user);
        JAGE_CHECK(loader_waited.load(std::memory_order_acquire));
        JAGE_CHECK(!have_device || game.report().splash);
        JAGE_CHECK(game.report().failure.empty() && game.report().exit_code == 0);
        JAGE_CHECK(queued_mid_play && applied_after_frame && during_play_registered);
        JAGE_CHECK(jage::schema::find_type("SplashDuringPlayProbe") != nullptr && jage::schema::pending_registration_count() == 0);
        JAGE_CHECK(cap.errors.load(std::memory_order_relaxed) == 0);
    }
    jage::schema::register_declared<SplashAfterRunProbe>("SplashAfterRunProbe", 1, true, [](jage::schema::Builder<SplashAfterRunProbe>& b) {
        b.internal();
        JAGE_FIELD(tag);
    });
    JAGE_CHECK(jage::schema::find_type("SplashAfterRunProbe") != nullptr && jage::schema::pending_registration_count() == 0);
    pl::startup::end_run();
    jage::jobs::stop();
}

JAGE_TEST(frame_host, deck_keeps_the_low_particle_budget_outside_the_mobile_family) {
    namespace v = jage::vfx;
    JAGE_CHECK(v::budget_for_tier("deck", "desktop") == v::budget_for("low"));
    JAGE_CHECK(v::budget_for_tier("deck", "mobile") == v::budget_for("mobile"));
    JAGE_CHECK(v::budget_for("deck") == v::budget_for("low"));
}

JAGE_TEST(frame_host, deck_and_its_project_tiers_keep_the_low_memory_budget) {
    const auto low = pl::memory_budget("low", 1280, 720, true);
    const auto deck = pl::memory_budget("deck", 1280, 720, true);
    JAGE_CHECK(deck.total == low.total && deck.fixed == low.fixed && deck.per_pixel == low.per_pixel);
    JAGE_CHECK(deck.clipmap_adder == low.clipmap_adder && pl::clipmap_budget_bytes("deck") == low.clipmap_adder);

    const jage::test::TempDir dir("deck-budget", false);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "DeckBudget", error) && project.open(dir.path(), error));
    jage::core::json::Value quality;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(R"({"tiers":{"handheld":{"base":"deck"}}})", quality, parse_error));
    project.settings().set("quality", std::move(quality));
    JAGE_CHECK(project.save(error));
    for (const char* tier : {"deck", "handheld"}) {
        pl::Options options;
        options.project = dir.path();
        options.headless = true;
        options.window = false;
        options.frames = 1;
        options.tier = tier;
        pl::Report report;
        JAGE_CHECK(pl::run(options, &report) == 0);
        JAGE_CHECK(report.quality_tier == tier && report.quality_tier_base == "low");
    }
}

JAGE_TEST(frame_host, a_run_writes_its_log_beside_the_thread_that_plays) {
    struct Disk {
        std::thread::id plays = std::this_thread::get_id();
        std::atomic<int> beside{0}, on_it{0};
        static void late(void* self, std::string_view) {
            auto& d = *static_cast<Disk*>(self);
            ++(std::this_thread::get_id() == d.plays ? d.on_it : d.beside);
            jage::platform::sleep_ns(20'000'000);
        }
    } disk;
    const jage::test::TempDir dir("late-log");
    const std::string log = dir.child("player.log");
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 10;
    options.log_file = log;
    options.before_code = [](pl::Options&, std::string&) {
        for (int i = 0; i < 200; ++i) jage::core::emit(jage::core::Severity::Info, "test", "start line " + std::to_string(i));
        return true;
    };
    jage::platform::detail::set_append_pause(&Disk::late, &disk);
    pl::Report report;
    const int code = pl::run(options, &report);
    jage::platform::detail::set_append_pause(nullptr, nullptr);
    std::string text;
    JAGE_CHECK(code == 0 && jage::platform::read_text(log, text));
    std::size_t at = 0;
    bool ordered = true;
    for (int i = 0; i < 200 && ordered; ++i) {
        at = text.find("[info] test: start line " + std::to_string(i) + "\n", at);
        ordered = at != std::string::npos;
    }
    std::printf("    %d writes beside the run's thread, %d on it\n", disk.beside.load(), disk.on_it.load());
    JAGE_CHECK(ordered && disk.on_it == 0 && disk.beside > 0);
}

JAGE_TEST(frame_host, callbacks_drive_startup_and_ten_game_frames_without_pacing) {
    const ClockGuard clocks;
    CallbackHost caller;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 10;
    options.before_code = [&](pl::Options&, std::string&) {
        caller.entered.store(true);
        caller.released.wait(false);
        return true;
    };
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        bool more = true;
        while (more && deadline.open()) more = caller.frame(game);
        caller.released.store(true);
        caller.released.notify_one();
        JAGE_CHECK(!more);
        JAGE_CHECK(caller.pending_callbacks >= 10);
        JAGE_CHECK(game.report().frames == 10 && !game.report().units.empty());
        JAGE_CHECK(game.report().failure.empty() && game.report().exit_code == 0);
        JAGE_CHECK(jage::jobs::current_worker() == 0);
        const auto marks = pl::startup::events();
        const std::string_view expected[] = {"audio_ready", "game_code_loaded", "scenes_booted", "assets_bound", "first_game_frame", "run_ended"};
        std::size_t next = 0;
        for (const auto& mark : marks) if (next < std::size(expected) && mark.name == expected[next]) ++next;
        JAGE_CHECK(next == std::size(expected));
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

namespace {
// A system audio device that opens only when the test lets it (at most 30 s, a hang deadline), or refuses then
std::atomic<bool> g_device_gate{false}, g_device_refuses{false};
std::unique_ptr<jage::audio::Device> make_slow_device(const jage::audio::DeviceDesc& d, jage::audio::RenderFn render, void* user, std::string& error) {
    const std::int64_t until = jage::platform::monotonic_ns() + 30'000'000'000;
    while (!g_device_gate.load() && jage::platform::monotonic_ns() < until) jage::platform::sleep_ns(1'000'000);
    if (g_device_refuses.load()) { error = "the stand-in refuses"; return nullptr; }
    jage::audio::DeviceDesc null = d;
    null.backend = "null";
    return jage::audio::open_device(null, render, user, error);
}

double mark_ms(const std::vector<pl::StartupEvent>& marks, std::string_view name) {
    for (const pl::StartupEvent& m : marks) if (m.name == name) return static_cast<double>(m.ns) / 1e6;
    return -1;
}
}  // namespace

// A slow audio device holds neither the load nor the frames; the code compiles beside the asset database, which it waits for here.
JAGE_TEST(frame_host, a_slow_audio_device_and_the_code_compile_run_beside_the_load) {
    const ClockGuard clocks;
    jage::audio::register_device_backend("frame-host-slow", &make_slow_device, false);
    for (const bool refuses : {false, true}) {
        g_device_gate.store(false);
        g_device_refuses.store(refuses);
        pl::Options options;
        options.project = JAGE_FRAME_PROJECT;
        options.modules = {JAGE_FRAME_MODULE};
        options.headless = true;
        options.window = false;
        options.frames = 6;
        options.audio_device = "frame-host-slow";
        std::atomic<bool> assets_seen{false};
        options.code_beside = [&](std::vector<std::string>&, std::string& error) {
            const std::int64_t until = jage::platform::monotonic_ns() + 30'000'000'000;
            while (!assets_seen.load() && jage::platform::monotonic_ns() < until) jage::platform::sleep_ns(1'000'000);
            if (!assets_seen.load()) error = "the asset database did not open while the code compiled";
            return assets_seen.load();
        };
        jage::jobs::start();
        pl::startup::begin_run();
        pl::startup::on_mark("assets_opened", [&] { assets_seen.store(true); });
        std::string audio;
        bool played_without_device = false;
        {
            pl::Host game(options);
            const jage::test::HangDeadline deadline(kRunHangSeconds);
            while (game.frame() && deadline.open()) {
                if (game.report().frames != 2 || g_device_gate.load()) continue;
                played_without_device = !jage::audio::engine().running() && jage::audio::engine().opening();
                g_device_gate.store(true);
                // the open ends before the run does: a stop would cancel it
                const jage::test::HangDeadline opened(kRunHangSeconds);
                while (!pl::startup::marked("device_open") && !pl::startup::marked("device_failed") && opened.open()) jage::platform::sleep_ns(1'000'000);
            }
            JAGE_CHECK(game.report().failure.empty() && game.report().exit_code == 0 && game.report().frames == 6);
            audio = game.report().audio;
            const auto& issues = game.report().issues;
            const bool said = std::any_of(issues.begin(), issues.end(), [](const std::string& i) { return i.starts_with("audio: ") && i.find("the stand-in refuses") != std::string::npos; });
            JAGE_CHECK(said == refuses);
        }
        const std::vector<pl::StartupEvent> marks = pl::startup::events();
        pl::startup::end_run();
        jage::jobs::stop();
        const double compiled = mark_ms(marks, "code_compiled"), code = mark_ms(marks, "game_code_loaded"), decoded = mark_ms(marks, "decode_ready");
        const double ready = mark_ms(marks, "audio_ready"), first = mark_ms(marks, "first_game_frame");
        const double opened = mark_ms(marks, refuses ? "device_failed" : "device_open");
        std::printf("%s device: code compiled %.1f, decode ready %.1f, audio ready %.1f, game code %.1f, first game frame %.1f, device %s %.1f ms; report audio '%s'\n",
                    refuses ? "refusing" : "slow", compiled, decoded, ready, code, first, refuses ? "failed" : "open", opened, audio.c_str());
        JAGE_CHECK(played_without_device && compiled > 0 && code > compiled && decoded > 0 && decoded <= ready && first > 0 && opened > first);
        JAGE_CHECK(audio == (refuses ? "none" : "null"));
        jage::audio::set_run_without_audio(false);
    }
}

// A compile beside the load that fails ends the start with the compiler's lines, marked as the compiler's.
JAGE_TEST(frame_host, a_failed_compile_beside_the_load_is_the_starts_failure) {
    const ClockGuard clocks;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.headless = true;
    options.window = false;
    options.frames = 2;
    options.code_beside = [](std::vector<std::string>&, std::string& error) {
        error = "source/Game.cs(3,1): error CS1002: ; expected";
        return false;
    };
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.frame() && deadline.open()) {}
        JAGE_CHECK(game.report().code_failed && game.report().failure == "source/Game.cs(3,1): error CS1002: ; expected" && game.report().frames == 0);
    }
    const std::vector<pl::StartupEvent> marks = pl::startup::events();
    pl::startup::end_run();
    jage::jobs::stop();
    JAGE_CHECK(mark_ms(marks, "code_compiled") < 0);
}

JAGE_TEST(frame_host, a_run_owns_the_process_audio_and_leaves_none_of_its_state) {
    const ClockGuard clocks;
    namespace au = jage::audio;
    std::string error;
    au::EngineDesc earlier;
    earlier.device = "null";
    JAGE_CHECK(au::engine().start(earlier, error));
    au::SoundGroupDesc g;
    g.id = "frame-host/earlier";
    JAGE_CHECK(au::engine().define_group(g) != 0);
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 4;
    std::string backend;
    bool earlier_gone = false, defined = false;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.frame() && deadline.open()) {
            if (game.report().frames != 1 || defined) continue;
            // the game's frames run: what it does to the audio
            backend = au::engine().device_info().backend;
            earlier_gone = au::engine().find_group("frame-host/earlier") == 0;
            g.id = "frame-host/game";
            defined = au::engine().define_group(g) != 0;
            au::engine().set_user_volume("master", 0.5f);
            au::engine().set_paused(true);
        }
    }
    pl::startup::end_run();
    jage::jobs::stop();
    std::printf("a headless run after a null device: the run mixed on %s, the earlier group gone %d; after it the engine %s, game group %u, master %.2f, paused %d\n", backend.c_str(), earlier_gone ? 1 : 0,
                au::engine().running() ? "runs" : "stopped", static_cast<unsigned>(au::engine().find_group("frame-host/game")), static_cast<double>(au::engine().user_volume("master")), au::engine().paused() ? 1 : 0);
    JAGE_CHECK(backend == "offline" && earlier_gone && defined);
    JAGE_CHECK(!au::engine().running() && au::engine().find_group("frame-host/game") == 0 && au::engine().user_volume("master") == 1.0f && !au::engine().paused());
}

JAGE_TEST(frame_host, a_console_close_is_held_until_the_hosts_end_also_without_run) {
    const ClockGuard clocks;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 2;
    jage::jobs::start();
    pl::startup::begin_run();
    bool held_after_frames = false;
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.frame() && deadline.open()) {}
        held_after_frames = !jage::platform::termination_finished();
    }
    const bool released_at_end = jage::platform::termination_finished();
    pl::startup::end_run();
    jage::jobs::stop();
    jage::platform::install_termination_handler();
    jage::platform::finish_termination();
    jage::platform::install_termination_handler();
    const bool nested_holds = !jage::platform::termination_finished();
    jage::platform::restore_termination_handler();
    jage::platform::restore_termination_handler();
    std::printf("console close hold: after the frames %d, after the host's end released %d, a nested install holds again %d\n", held_after_frames ? 1 : 0, released_at_end ? 1 : 0, nested_holds ? 1 : 0);
    JAGE_CHECK(held_after_frames && released_at_end && nested_holds);
}

// A play inside `jage mcp` or a Python session: the command after it has the process's own grace, host flags and console wait again.
JAGE_TEST(frame_host, a_run_gives_the_process_its_grace_and_host_flags_back) {
    const ClockGuard clocks;
    namespace sb = jage::scripting::bindings;
    const jage::test::TempDir dir("player-run-settings", false);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "RunSettings", error) && project.open(dir.path(), error));
    jage::core::json::Value player;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(R"({"quit_grace_seconds": 3, "suspend_save_seconds": 1})", player, parse_error));
    project.settings().set("player", std::move(player));
    JAGE_CHECK(project.save(error));
    const sb::RunSettings before = sb::run_settings();
    const int wait_before = jage::platform::termination_wait_ms();
    pl::Options options;
    options.project = dir.path();
    options.headless = true;
    options.window = false;
    options.frames = 3;
    sb::RunSettings during;
    int wait_during = 0;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.frame() && deadline.open()) {
            if (game.report().frames != 1) continue;
            during = sb::run_settings();
            wait_during = jage::platform::termination_wait_ms();
        }
    }
    pl::startup::end_run();
    jage::jobs::stop();
    std::printf("quit grace in the run %d ms, after it %d ms, console wait %d and %d ms\n", during.quit_grace_ms, sb::run_settings().quit_grace_ms, wait_during, jage::platform::termination_wait_ms());
    JAGE_CHECK(during.playing && !during.editor && during.quit_grace_ms == 3000 && during.suspend_save_ms == 1000 && wait_during == 3500);
    JAGE_CHECK(sb::run_settings() == before && jage::platform::termination_wait_ms() == wait_before);
    // the next command's game has a handler due and no bound over it
    const JageApi& a = jage::scripting::api();
    JAGE_CHECK(before.quit_grace_ms == 0 && a.app_get(JAGE_APP_QUIT_GRACE_MS) == 0 && a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    a.app_quit(0);
    JAGE_CHECK(!sb::quit_watchdog_running());
    sb::reset();
}

JAGE_TEST(frame_host, a_loader_failure_ends_callbacks_with_its_reason) {
    const ClockGuard clocks;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.headless = true;
    options.before_code = [](pl::Options&, std::string& error) { error = "file verification refused"; return false; };
    pl::Host game(options);
    std::string error;
    JAGE_CHECK(game.start(error));
    const jage::test::HangDeadline deadline(kRunHangSeconds);
    bool more = true;
    while (more && deadline.open()) more = game.frame();
    JAGE_CHECK(!more && game.report().frames == 0);
    JAGE_CHECK(game.report().failure == "file verification refused" && game.report().exit_code == 3);
}

JAGE_TEST(frame_host, closing_during_a_load_returns_until_the_cancelled_loader_finishes) {
    const ClockGuard clocks;
    CallbackHost caller;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.headless = true;
    options.before_code = [&](pl::Options&, std::string&) {
        caller.entered.store(true);
        caller.released.wait(false);
        return true;
    };
    jage::jobs::start();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        bool more = true;
        while (more && deadline.open()) {
            if (caller.entered.load()) {
                jage::platform::Event event;
                event.type = jage::platform::EventType::WindowClose;
                game.handle_event(event);
            }
            more = caller.frame(game);
        }
        caller.released.store(true);
        caller.released.notify_one();
        JAGE_CHECK(!more && caller.pending_callbacks >= 10);
        JAGE_CHECK(game.closed() && game.report().frames == 0 && game.report().units.empty());
        JAGE_CHECK(game.report().failure.empty() && jage::jobs::current_worker() == 0);
    }
    jage::jobs::stop();
}

// The startup report's window_state carries the window system's safe area and orientation.
JAGE_TEST(frame_host, the_startup_report_names_the_windows_safe_area_and_orientation) {
    const ClockGuard clocks;
    jage::player::Report report;
    report.window_known = true;
    report.window.safe_area = jage::platform::SafeArea{0, 32, 0, 20};
    report.window.orientation = jage::platform::ScreenOrientation::LandscapeRight;
    const jage::core::json::Value json = jage::player::startup::report_json(report);
    const jage::core::json::Value* state = json.find("window_state");
    JAGE_CHECK(state != nullptr);
    if (state == nullptr) return;
    const jage::core::json::Value* safe = state->find("safe_area");
    const jage::core::json::Value* orientation = state->find("orientation");
    JAGE_CHECK(safe != nullptr && safe->as_array().size() == 4 && safe->as_array()[1].as_double() == 32.0 && safe->as_array()[3].as_double() == 20.0);
    JAGE_CHECK(orientation != nullptr && orientation->as_int() == 4);
}

namespace {
std::atomic<std::int64_t> g_continuous{0}, g_awake{0};
std::int64_t fake_continuous() noexcept { return g_continuous.load(); }
std::int64_t fake_awake() noexcept { return g_awake.load(); }

pl::Options suspend_options() {
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 0;  // the tests close the run: unpaced headless frames pass a million in two seconds
    return options;
}

// Frames until `ns` of the monotonic clock passed; false when the run ended.
bool frames_for(pl::Host& game, std::int64_t ns) {
    const std::int64_t until = jage::platform::monotonic_ns() + ns;
    while (jage::platform::monotonic_ns() < until) if (!game.frame()) return false;
    return true;
}

// Frames until the game ran `n` frames of its own, so a suspension or hold a test begins meets the game and not its load.
bool game_frames(pl::Host& game, std::uint64_t n) {
    const jage::test::HangDeadline until(kRunHangSeconds);
    while (game.report().frames < n)
        if (!game.frame() || !until.open()) return false;
    return true;
}

void close_run(pl::Host& game) {
    jage::platform::Event close;
    close.type = jage::platform::EventType::WindowClose;
    game.handle_event(close);
    (void)game.frame();
}

// The test game's project in `dir` with player.run_in_background set to `value` ("false"), or without the key when `value` is empty.
bool project_with_background(const std::string& dir, std::string_view value) {
    namespace p = jage::platform;
    std::string text;
    if (!p::create_directories(dir) || !p::read_text(p::join(JAGE_FRAME_PROJECT, "project.json"), text)) return false;
    constexpr std::string_view runs_in_background = "\"run_in_background\": true";
    const std::size_t flag = text.find(runs_in_background);
    if (flag == std::string::npos) return false;
    if (value.empty()) {
        const std::size_t comma = text.rfind(',', flag);
        if (comma == std::string::npos) return false;
        text.erase(comma, flag + runs_in_background.size() - comma);
    } else {
        text.replace(flag, runs_in_background.size(), "\"run_in_background\": " + std::string(value));
    }
    std::string copy_error;
    const bool copied = p::write_text(p::join(dir, "project.json"), text) && jage::test::copy_project(p::join(JAGE_FRAME_PROJECT, "scenes"), p::join(dir, "scenes"), copy_error);
    if (!copy_error.empty()) std::printf("    %s\n", copy_error.c_str());
    return copied;
}
}  // namespace

// The time away leaves the frame clock: announced (audio held while parked), and unannounced with monotonic_counts_sleep both ways:
// counted (a stall the clocks call sleep) and not counted (sleep the clocks report, no stall). No frame is clamped.
JAGE_TEST(frame_host, no_step_covers_the_time_away_whichever_way_the_clock_counts_sleep) {
    const ClockGuard clocks;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(suspend_options());
        JAGE_CHECK(game_frames(game, 10));
        const std::int64_t begin = jage::platform::monotonic_ns();
        const std::uint64_t steps_before = game.report().steps;
        JAGE_CHECK(frames_for(game, 300'000'000));
        std::atomic<std::int64_t> away{0};
        std::atomic<int> held_while_parked{-1};
        std::thread system([&] {
            const std::int64_t t0 = jage::platform::monotonic_ns();
            jage::platform::backend::notify_suspending(jage::platform::SuspendCause::SystemSleep, 2'000'000'000LL);
            // the handler is through when the notifier returns: its audio hold is in
            held_while_parked = jage::audio::engine().held(jage::audio::HoldReason::Suspended) ? 1 : 0;
            jage::platform::sleep_ns(1'000'000'000LL);
            // read before the notice: a loaded machine may run this thread late after it, which the frame clock never took out
            away = jage::platform::monotonic_ns() - t0;
            jage::platform::backend::notify_resumed();
        });
        JAGE_CHECK(frames_for(game, 1'600'000'000LL));
        system.join();
        const bool held_after = jage::audio::engine().held(jage::audio::HoldReason::Suspended);
        g_continuous = g_awake = 1'000'000'000'000LL;
        jage::platform::backend::set_sleep_clocks(&fake_continuous, &fake_awake);
        jage::platform::backend::set_monotonic_counts_sleep(1);
        JAGE_CHECK(frames_for(game, 50'000'000));
        g_continuous += 1'000'000'000LL;
        jage::platform::sleep_ns(1'000'000'000LL);
        JAGE_CHECK(frames_for(game, 300'000'000));
        jage::platform::backend::set_monotonic_counts_sleep(0);
        g_continuous += 30'000'000'000LL;
        JAGE_CHECK(frames_for(game, 300'000'000));
        jage::platform::backend::set_monotonic_counts_sleep(-1);
        jage::platform::backend::set_sleep_clocks(nullptr, nullptr);
        close_run(game);
        const std::int64_t run_ns = jage::platform::monotonic_ns() - begin - away.load() - 1'000'000'000LL;
        const pl::Report& r = game.report();
        const double expected = static_cast<double>(run_ns) * 60.0 / 1e9;
        const std::uint64_t steps = r.steps - steps_before;
        std::printf("time away: %llu suspends, %llu unannounced, %.3f s reported, %.3f s removed from frame clock; %llu steps over %.3f s of run time (%.1f expected at 60 Hz), %llu clamped frames, "
                    "shortest frame %lld ns, audio held while parked %d and after %d\n", static_cast<unsigned long long>(r.suspends), static_cast<unsigned long long>(r.unannounced_resumes),
                    static_cast<double>(r.slept_ns) / 1e9, static_cast<double>(r.away_ns) / 1e9, static_cast<unsigned long long>(steps), static_cast<double>(run_ns) / 1e9, expected,
                    static_cast<unsigned long long>(r.clamped_frames), static_cast<long long>(r.shortest_frame_ns), held_while_parked.load(), held_after ? 1 : 0);
        JAGE_CHECK(r.suspends == 1 && r.unannounced_resumes == 2 && r.slept_ns >= 31'000'000'000LL);
        // the two counted sleeps left the simulation's frame clock exact to the nanosecond; machine-paced clamps do not fail this
        JAGE_CHECK(r.away_ns >= 1'800'000'000LL && r.frame_span_ns - r.frame_real_ns == r.away_ns + r.background_held_ns);
        JAGE_CHECK(static_cast<double>(steps) <= expected + 4.0 && r.shortest_frame_ns >= 0);
        JAGE_CHECK(held_while_parked == 1 && !held_after);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

// The system's budget passes before the polling thread drains (the system sleeps at once): the handler runs after the wake and the time
// away still counts from the notice, so the sleep is no clamped frame.
JAGE_TEST(frame_host, a_handler_that_runs_after_the_systems_budget_still_takes_the_sleep_out) {
    const ClockGuard clocks;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(suspend_options());
        JAGE_CHECK(game_frames(game, 10) && frames_for(game, 200'000'000));
        const std::int64_t begin = jage::platform::monotonic_ns();
        std::thread system([] { jage::platform::backend::notify_suspending(jage::platform::SuspendCause::SystemSleep, 50'000'000); });
        jage::platform::sleep_ns(1'000'000'000LL);
        system.join();
        jage::platform::backend::notify_resumed();
        JAGE_CHECK(frames_for(game, 300'000'000));
        close_run(game);
        const pl::Report& r = game.report();
        std::printf("late handler: %llu suspends, %.3f s removed from frame clock, %llu clamped frames, %llu steps after %.3f s\n", static_cast<unsigned long long>(r.suspends),
                    static_cast<double>(r.away_ns) / 1e9, static_cast<unsigned long long>(r.clamped_frames), static_cast<unsigned long long>(r.steps),
                    static_cast<double>(jage::platform::monotonic_ns() - begin) / 1e9);
        JAGE_CHECK(r.suspends == 1 && r.away_ns >= 900'000'000LL && r.frame_span_ns - r.frame_real_ns == r.away_ns + r.background_held_ns && r.shortest_frame_ns >= 0);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

// A quit the game holds open while suspended lets frames run before the Resumed; the time away then takes no frame below zero.
JAGE_TEST(frame_host, a_quit_refused_while_suspended_gives_no_frame_a_negative_time) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    const JageApi& a = jage::scripting::api();
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(suspend_options());
        JAGE_CHECK(game_frames(game, 10) && frames_for(game, 200'000'000));
        // a CloseRequested watcher that has not answered keeps the quit asked
        JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 1) == 1);
        p::backend::notify_suspending(p::SuspendCause::SystemSleep, 0);
        p::Event quit;
        quit.type = p::EventType::Quit;
        p::backend::queue_event(quit);
        const std::uint64_t frames_before = game.report().frames;
        JAGE_CHECK(frames_for(game, 300'000'000));
        const std::uint64_t frames_while_asked = game.report().frames - frames_before;
        JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 0) == 1);
        JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 0) == 1);
        p::backend::notify_resumed();
        JAGE_CHECK(frames_for(game, 100'000'000));
        close_run(game);
        const pl::Report& r = game.report();
        std::printf("quit refused while suspended: %llu frames ran while asked, shortest frame %lld ns, %llu clamped\n", static_cast<unsigned long long>(frames_while_asked),
                    static_cast<long long>(r.shortest_frame_ns), static_cast<unsigned long long>(r.clamped_frames));
        JAGE_CHECK(frames_while_asked > 0 && r.suspends == 1 && r.shortest_frame_ns >= 0);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

namespace {
jage::platform::Modifiers g_mods_now;
bool g_a_now = false;
jage::platform::Modifiers mods_now() { return g_mods_now; }
bool key_now(jage::platform::Key k) { return k == jage::platform::Key::A && g_a_now; }
}  // namespace

// Cmd+Shift+4 while A moves the player's game: the crosshair takes the ups of Command, Shift and A, and the game reads none of them held.
JAGE_TEST(frame_host, a_screenshot_shortcut_leaves_the_game_no_key_held_that_the_keyboard_let_go) {
    namespace p = jage::platform;
    const JageApi& a = jage::scripting::api();
    const auto down = [&](p::Key k) { return a.input_key(static_cast<std::uint32_t>(k), JAGE_INPUT_DOWN) == 1; };
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(suspend_options());
        JAGE_CHECK(game_frames(game, 10));
        const p::backend::KeyboardProbe before = p::backend::set_keyboard_probe({&mods_now, &key_now});
        g_mods_now = p::Modifiers{};
        g_mods_now.shift = g_mods_now.super = true;
        g_a_now = true;
        for (const p::Key k : {p::Key::A, p::Key::LeftSuper, p::Key::LeftShift}) {
            p::Event e;
            e.type = p::EventType::KeyDown;
            e.key = k;
            p::backend::queue_event(e);
        }
        JAGE_CHECK(game.frame());
        const bool held = down(p::Key::A) && down(p::Key::LeftShift) && down(p::Key::LeftSuper);
        g_mods_now = p::Modifiers{};
        // the probe lets a modifier go once it denied it for 50 ms
        const std::int64_t give_up = p::monotonic_ns() + 2'000'000'000;
        while ((down(p::Key::LeftShift) || down(p::Key::LeftSuper)) && p::monotonic_ns() < give_up) {
            p::sleep_ns(10'000'000);
            JAGE_CHECK(game.frame());
        }
        const bool modifiers_after = down(p::Key::LeftShift) || down(p::Key::LeftSuper), a_still = down(p::Key::A);
        g_a_now = false;
        JAGE_CHECK(game.frame());
        const bool a_after = down(p::Key::A);
        std::printf("screenshot shortcut in the player: held %d; Command and Shift let go: modifiers %d, A %d; A let go: A %d\n", held, modifiers_after, a_still, a_after);
        JAGE_CHECK(held && !modifiers_after && a_still && !a_after);
        (void)p::backend::set_keyboard_probe(before);
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

// player.suspend_save_seconds is read with the application settings; another field that does not read leaves a valid bound, a bound
// outside its range gives 2 s, each with one Warning.
JAGE_TEST(frame_host, application_settings_that_do_not_read_keep_a_valid_bound_and_a_bad_one_gives_two_seconds) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    struct Warnings {
        int settings = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("application settings do not read") != std::string_view::npos) ++static_cast<Warnings*>(user)->settings;
        }
    };
    void* user_before = nullptr;
    const jage::core::DiagnosticSink sink_before = jage::core::diagnostic_sink(&user_before);
    jage::jobs::start();
    for (const auto& [player, expected_ns] : {std::pair<const char*, std::int64_t>{"{\"bundle_identifier\": \"not an id\", \"suspend_save_seconds\": 0.5}", 500'000'000},
                                              std::pair<const char*, std::int64_t>{"{\"suspend_save_seconds\": 99}", 2'000'000'000LL}}) {
        const jage::test::TempDir dir_tmp_1("frame-host-settings", false);
        const std::string& dir = dir_tmp_1.path();
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(dir, "SettingsProbe", error));
        std::string text;
        jage::core::json::Value doc;
        jage::core::json::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(dir, "project.json"), text) && jage::core::json::parse(text, doc, perr));
        jage::core::json::Value value;
        JAGE_CHECK(jage::core::json::parse(player, value, perr));
        jage::core::json::Value* settings = doc.find("settings");
        if (settings == nullptr) { doc.set("settings", jage::core::json::Value(jage::core::json::Object{})); settings = doc.find("settings"); }
        settings->set("player", value);
        JAGE_CHECK(p::write_text(p::join(dir, "project.json"), jage::core::json::write(doc)));
        Warnings warnings;
        jage::core::set_diagnostic_sink(&Warnings::sink, &warnings);
        pl::startup::begin_run();
        std::int64_t bound = 0;  // the run gives the bound back at its end
        {
            pl::Options options;
            options.project = dir;
            options.headless = true;
            options.window = false;
            options.frames = 2;
            pl::Host game(options);
            const jage::test::HangDeadline deadline(kRunHangSeconds);
            while (game.frame() && deadline.open()) {}
            JAGE_CHECK(game.report().failure.empty());
            bound = jage::scripting::bindings::suspend_save_ns();
        }
        pl::startup::end_run();
        jage::core::set_diagnostic_sink(sink_before, user_before);
        std::printf("settings %s: bound %lld ns, %d warnings\n", player, static_cast<long long>(bound), warnings.settings);
        JAGE_CHECK(bound == expected_ns && warnings.settings == 1);
        (void)p::remove_directory(dir);
    }
    jage::scripting::bindings::set_suspend_save(2.0f);
    jage::jobs::stop();
}

namespace {
const jage::ecs::World* g_ending_world = nullptr;
float g_gravity_at_the_end = 0;
void note_gravity_at_the_end(jage::ecs::World& w) { if (&w == g_ending_world) g_gravity_at_the_end = jage::physics::project_gravity().y; }
[[maybe_unused]] const bool g_gravity_hook = (jage::ecs::on_world_destroy(&note_gravity_at_the_end), true);
}  // namespace

// Bug: only the editor's play handed a world the project's gravity, the ground under feet and the walls between a sound and its listener,
// so a game in jage play or built fell at 9.81, its feet stood on a plane through the character and it heard through every wall.
JAGE_TEST(frame_host, a_standalone_run_has_the_projects_gravity_and_the_worlds_ground_and_sound_rays) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    namespace ph = jage::physics;
    const jage::test::TempDir dir("frame-host-physics", false);
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "PhysicsProbe", error));
    jage::core::json::Value doc, settings;
    jage::core::json::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(dir.path(), "project.json"), text) && jage::core::json::parse(text, doc, perr));
    JAGE_CHECK(jage::core::json::parse(R"({"physics": {"gravity": [0, -3.5, 0]}, "time": {"base_rate_hz": 50}})", settings, perr));
    doc.set("settings", settings);
    JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), jage::core::json::write(doc)));
    bool heard = false, stood = false;
    float fallen = 0, wall = 0;
    ph::Vec3 foot{}, normal{};
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Options options;
        options.project = dir.path();
        options.headless = true;
        options.window = false;
        options.fixed_hz = 50;
        options.frames = 40;
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        jage::ecs::Entity ball;
        while (game.frame() && deadline.open()) {
            if (game.report().frames == 0) continue;  // the loader still owns the world
            jage::ecs::World* world = game.presented_world();
            if (world == nullptr) continue;
            if (!ball.valid()) {
                const jage::ecs::Entity block = world->create<jage::scene::Transform, ph::Collider>();
                world->get<jage::scene::Transform>(block)->position = {3, 0, 0};
                world->get<ph::Collider>(block)->size = {0.5f, 6, 6};
                ball = world->create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
                world->get<jage::scene::Transform>(ball)->position = {0, 10, 20};
                g_ending_world = world;
            } else if (game.report().frames == 26) {
                fallen = 10 - world->get_read<jage::scene::Transform>(ball)->position.y;
                heard = jage::audio::engine().ray({0, 0, 0}, {1, 0, 0}, 10, ~0u, wall);
                stood = jage::animation::probe_ground(*world, {3.4f, 1, 0}, {2.4f, 1, 0}, foot, normal);
            }
        }
        JAGE_CHECK(game.report().failure.empty() && game.report().frames == 40);
    }
    pl::startup::end_run();
    jage::jobs::stop();
    std::printf("a standalone run with gravity -3.5 at 50 steps a second: fell %.3f m in 25 steps, a sound's ray %s at %.2f m, a foot's probe %s at x %.2f\n", static_cast<double>(fallen),
                heard ? "met the wall" : "met nothing", static_cast<double>(wall), stood ? "met it" : "met nothing", static_cast<double>(foot.x));
    JAGE_CHECK(fallen > 0.35f && fallen < 0.55f);  // 0.46 m; 1.27 m at 9.81
    JAGE_CHECK(heard && std::fabs(wall - 2.75f) < 1e-3f);
    JAGE_CHECK(stood && std::fabs(foot.x - 3.25f) < 1e-3f && normal.x > 0.99f);
    JAGE_CHECK(g_gravity_at_the_end == -3.5f);  // the game's teardown still reads its project's
    g_ending_world = nullptr;
    // the run gives the engine's own values back
    JAGE_CHECK(ph::project_gravity().y == ph::PhysicsSettings{}.gravity.y && jage::sim::project_base_hz() == jage::sim::kDefaultBaseHz);
}

// `ui.system_font_weights` of the project, and of the played profile over it, reaches the platform font of the script UI.
JAGE_TEST(frame_host, a_project_and_its_profile_choose_the_weights_of_the_platform_font) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    namespace ui = jage::ui;
    jage::jobs::start();
    for (const bool on : {true, false}) {
        const jage::test::TempDir dir("frame-host-weights", false);
        std::string error, text;
        JAGE_CHECK(jage::scene::Project::create(dir.path(), "WeightsProbe", error) && p::read_text(p::join(dir.path(), "project.json"), text));
        jage::core::json::Value doc;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(text, doc, perr));
        if (doc.find("settings") == nullptr) doc.set("settings", jage::core::json::Value(jage::core::json::Object{}));
        const auto weights = [](bool v) { return jage::core::json::Value(jage::core::json::Object{{"system_font_weights", v}}); };
        doc.find("settings")->set("ui", weights(true));
        jage::core::json::Object profile{{"name", "Plain"}, {"settings", jage::core::json::Object{}}};
        profile[1].second.set("ui", weights(on));
        doc.set("profiles", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(std::move(profile))}));
        JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), jage::core::json::write(doc)));
        pl::startup::begin_run();
        float drawn = 0;
        {
            pl::Options options;
            options.project = dir.path();
            options.profile = "Plain";
            options.headless = true;
            options.window = false;
            options.frames = 2;
            pl::Host game(options);
            const jage::test::HangDeadline deadline(kRunHangSeconds);
            while (game.frame() && deadline.open()) {}
            JAGE_CHECK(game.report().failure.empty());
            jage::scripting::bindings::set_ui_glyph_clock(false);
            const JageApi& a = jage::scripting::api();
            const std::uint64_t document = a.ui_document_create(400, 200);
            // the font's own bold widens a w by more than the synthesised one adds to every letter
            const std::string_view markup = R"(<UI><Label name="b" text="wwwww" style="font-family: system; -unity-font-style: bold; font-size: 40px"/></UI>)";
            std::uint64_t label = 0;
            float size[2] = {0, 0};
            JAGE_CHECK(a.ui_document_load(document, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
            JAGE_CHECK(a.ui_element_query(a.ui_document_root(document), "#b", 2, &label, 1) == 1);
            (void)a.ui_document_update(document, 0.0f);
            a.ui_element_measure_text(label, "wwwww", 5, 0, size);
            drawn = size[0];
            a.ui_document_destroy(document);
        }
        pl::startup::end_run();
        ui::TextStyle bold;
        bold.font_family = std::string(ui::kSystemFamily);
        bold.font_size = 40.0f;
        bold.font_weight = 700;
        bold.bold = true;
        float widths[2] = {0, 0};
        for (const bool real : {false, true}) {
            ui::FontSet set;
            if (!ui::add_system_font(set, {.real_weights = real})) break;
            widths[real ? 1 : 0] = ui::layout_text("wwwww", bold, set).width;
        }
        std::printf("    profile %s: %.2f wide; synthesised %.2f, the font's own weight %.2f\n", on ? "on" : "off", static_cast<double>(drawn), static_cast<double>(widths[0]), static_cast<double>(widths[1]));
        const float wanted = widths[on ? 1 : 0];  // the measure rounds up to the pixel grid
        JAGE_CHECK(wanted == 0.0f || (drawn > wanted - 0.01f && drawn < wanted + 1.01f));
#if defined(__APPLE__)
        JAGE_CHECK(std::fabs(widths[0] - widths[1]) > 2.0f);
#endif
    }
    jage::scripting::bindings::set_ui_system_font_weights(false);
    jage::jobs::stop();
}

// While suspended no frame runs: the loop waits, releases assets at a low memory warning, and a quit ends the park.
JAGE_TEST(frame_host, the_loop_parks_while_suspended_and_serves_low_memory_and_quit_there) {
    const ClockGuard clocks;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(suspend_options());
        struct Seen {
            pl::Host* game = nullptr;
            std::uint64_t frames_at_suspending = 0;
            int suspendings = 0, resumes = 0;
        } seen{&game};
        pl::add_lifecycle_listener(&seen, [](const jage::platform::SuspendNotice&, void* user) {
            Seen& s = *static_cast<Seen*>(user);
            s.frames_at_suspending = s.game->report().frames;
            ++s.suspendings;
        }, [](std::int64_t, void* user) { ++static_cast<Seen*>(user)->resumes; }, &seen);
        JAGE_CHECK(game_frames(game, 10) && frames_for(game, 200'000'000));
        std::thread system([] {
            jage::platform::backend::notify_suspending(jage::platform::SuspendCause::SystemSleep, 2'000'000'000LL);
            jage::platform::sleep_ns(200'000'000);
            jage::platform::Event low;
            low.type = jage::platform::EventType::LowMemory;
            jage::platform::backend::queue_event(low);
            jage::platform::wake_events();
            jage::platform::sleep_ns(200'000'000);
            jage::platform::Event quit;
            quit.type = jage::platform::EventType::Quit;
            jage::platform::backend::queue_event(quit);
            jage::platform::wake_events();
        });
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.frame() && deadline.open()) {}
        system.join();
        pl::remove_lifecycle_listener(&seen);
        const pl::Report& r = game.report();
        std::printf("parked: Suspending at frame %llu, the run ended at frame %llu, %llu low memory warnings, resumes %d\n", static_cast<unsigned long long>(seen.frames_at_suspending),
                    static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(r.low_memory), seen.resumes);
        JAGE_CHECK(seen.suspendings == 1 && seen.resumes == 0 && r.suspends == 1);
        JAGE_CHECK(r.frames == seen.frames_at_suspending && r.low_memory == 1 && r.game_quit);
        // the next run starts active: the suspension this one ended in is over with the process's state
        jage::platform::backend::notify_resumed();
        std::vector<jage::platform::Event> events;
        (void)jage::platform::poll_events(events);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

// A Resumed polled inside the background GPU hold, announced and from the clock floor: the hold's time leaves the frame clocks once, so no
// frame has a negative time and the frame across the hold is as short as the frames around it.
JAGE_TEST(frame_host, a_resume_inside_the_background_hold_takes_the_time_away_once) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    jage::jobs::start();
    for (const bool announced : {true, false}) {
        pl::startup::begin_run();
        const jage::test::TempDir csv_tmp_2(announced ? "frame-host-hold-announced.csv" : "frame-host-hold-floor.csv", false);
        const std::string& csv = csv_tmp_2.path();
        {
            pl::Options options = suspend_options();
            options.frame_times = csv;
            pl::Host game(options);
            // the hold begins in the game's frames: begun while the game loads, the run can end before its first timed frame
            JAGE_CHECK(game_frames(game, 10) && frames_for(game, 300'000'000));
            if (!announced) {
                g_continuous = g_awake = 1'000'000'000'000LL;
                p::backend::set_sleep_clocks(&fake_continuous, &fake_awake);
                p::backend::set_monotonic_counts_sleep(1);
            }
            std::atomic<std::int64_t> held_ns{0};
            std::atomic<bool> resumed{false};
            pl::add_lifecycle_listener(&resumed, nullptr, [](std::int64_t, void* user) { static_cast<std::atomic<bool>*>(user)->store(true); }, &resumed);
            HoldEntered hold;
            jage::core::set_diagnostic_listener(&HoldEntered::fn, &hold, nullptr);
            std::thread system([&held_ns, &resumed, &hold, announced] {
                p::sleep_ns(200'000'000);
                const std::int64_t t0 = p::monotonic_ns();
                p::backend::request_gpu_hold(true);
                // one hang bound for both waits; the suspension begins inside the hold: a frame running when it was asked ends first
                const jage::test::HangDeadline hang(kRunHangSeconds);
                while (!hold.seen.load(std::memory_order_acquire) && hang.open()) p::sleep_ns(1'000'000);
                p::sleep_ns(300'000'000);
                if (announced) p::backend::notify_suspending(p::SuspendCause::Background, 50'000'000);
                p::sleep_ns(400'000'000);
                if (announced) p::backend::notify_resumed();
                else g_continuous += 700'000'000;
                // wake the hold until the frame thread handled Resumed inside hold_in_background, regardless of load
                while (!resumed.load() && hang.open()) {
                    p::backend::wake_gpu_hold();
                    p::sleep_ns(10'000'000);
                }
                p::backend::request_gpu_hold(false);
                held_ns = p::monotonic_ns() - t0;
                p::sleep_ns(300'000'000);
                p::Event quit;
                quit.type = p::EventType::Quit;
                p::backend::queue_event(quit);
                p::wake_events();
            });
            const std::int64_t run_t0 = p::monotonic_ns();
            (void)game.run();
            const std::int64_t run_wall_ns = p::monotonic_ns() - run_t0;
            system.join();
            jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
            pl::remove_lifecycle_listener(&resumed);
            JAGE_CHECK(hold.seen.load() && resumed.load());
            if (!announced) {
                p::backend::set_monotonic_counts_sleep(-1);
                p::backend::set_sleep_clocks(nullptr, nullptr);
            }
            std::string text;
            JAGE_CHECK(p::read_text(csv, text));
            double longest_ms = 0, shortest_ms = 1e9, sum_ms = 0;
            int rows = 0;
            for (std::size_t at = text.find('\n'); at != std::string::npos && at + 1 < text.size(); at = text.find('\n', at + 1)) {
                const std::size_t comma = text.find(',', at + 1);
                if (comma == std::string::npos) break;
                const double ms = std::strtod(text.c_str() + comma + 1, nullptr);
                longest_ms = std::max(longest_ms, ms);
                shortest_ms = std::min(shortest_ms, ms);
                sum_ms += ms;
                ++rows;
            }
            const pl::Report& r = game.report();
            const double removed_csv_ms = static_cast<double>(run_wall_ns) / 1e6 - sum_ms;
            std::printf("resume inside the hold (%s): held %.3f s (clock removed %.3f s, away %.3f s, csv removed %.3f s), %d timed frames from %.3f to %.3f ms, shortest frame %lld ns, %llu suspends, %llu unannounced, %llu clamped\n",
                        announced ? "announced" : "clock floor", static_cast<double>(held_ns.load()) / 1e9, static_cast<double>(r.background_held_ns) / 1e9, static_cast<double>(r.away_ns) / 1e9,
                        removed_csv_ms / 1e3, rows, shortest_ms, longest_ms, static_cast<long long>(r.shortest_frame_ns),
                        static_cast<unsigned long long>(r.suspends), static_cast<unsigned long long>(r.unannounced_resumes), static_cast<unsigned long long>(r.clamped_frames));
            JAGE_CHECK(announced ? r.suspends == 1 : r.unannounced_resumes == 1);
            // Resumed inside the hold removes nothing of its own; the hold's time leaves the simulation clock once and no frame goes negative
            JAGE_CHECK(r.away_ns == 0 && r.background_held_ns > 0 && r.shortest_frame_ns >= 0);
            JAGE_CHECK(r.frame_span_ns - r.frame_real_ns == r.background_held_ns);
            // once taken out of the summary's start: the CSV sum excludes the hold and no row is negative
            JAGE_CHECK(rows > 0 && shortest_ms >= 0 && removed_csv_ms >= static_cast<double>(r.background_held_ns) / 1e6 - 1.0);
        }
        (void)p::remove_file(csv);
        pl::startup::end_run();
    }
    jage::jobs::stop();
}

// A time scale the game sets (the test game's hook "time-scale") holds the host's simulation: 0 stands it
// for 30 fixed-rate frames and 0.5 halves its steps; in a game that does not run in the background, 0 also outlasts the focus coming back.
JAGE_TEST(frame_host, a_time_scale_the_game_sets_holds_the_hosts_simulation_across_frames_and_focus) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    struct Steps {
        std::atomic<std::uint64_t> last{0};
        jage::core::DiagnosticSink next = nullptr;
        void* next_user = nullptr;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            Steps& self = *static_cast<Steps*>(user);
            const std::size_t at = d.message.find(" step ");
            if (d.message.starts_with("time-scale ") && at != std::string_view::npos)
                self.last.store(std::strtoull(std::string(d.message.substr(at + 6)).c_str(), nullptr, 10));
            else if (self.next != nullptr) self.next(d, self.next_user);
        }
    };
    Steps steps;
    void* user_before = nullptr;
    const jage::core::DiagnosticSink sink_before = jage::core::diagnostic_sink(&user_before);
    steps.next = sink_before;
    steps.next_user = user_before;
    jage::core::set_diagnostic_sink(&Steps::sink, &steps);
    JAGE_CHECK(p::set_env("JAGE_TESTGAME_HOOK", "time-scale") && p::set_env("JAGE_TESTGAME_TIME_SCALE", "1"));
    jage::jobs::start();
    // the game sets `scale` in the next frame; the steps of the `frames` frames after it
    const auto steps_in_frames = [&steps](pl::Host& game, const char* scale, int frames) {
        (void)p::set_env("JAGE_TESTGAME_TIME_SCALE", scale);
        (void)game.frame();
        const std::uint64_t before = steps.last.load();
        for (int i = 0; i < frames; ++i) (void)game.frame();
        return steps.last.load() - before;
    };
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.fixed_hz = 60;
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 10));
        const std::uint64_t frames_before = game.report().frames;
        const std::uint64_t at_one = steps_in_frames(game, "1", 30);
        const double audio_before = jage::audio::engine().time();
        const std::uint64_t at_zero = steps_in_frames(game, "0", 30);
        const double audio_at_zero = jage::audio::engine().time() - audio_before;
        const std::uint64_t at_half = steps_in_frames(game, "0.5", 30), again = steps_in_frames(game, "1", 30);
        std::printf("time scale at 60 Hz fixed frames, focused: steps in 30 frames at 1: %llu, at 0: %llu (audio time %.6f s), at 0.5: %llu, at 1 again: %llu (%llu frames)\n",
                    static_cast<unsigned long long>(at_one), static_cast<unsigned long long>(at_zero), audio_at_zero, static_cast<unsigned long long>(at_half),
                    static_cast<unsigned long long>(again), static_cast<unsigned long long>(game.report().frames - frames_before));
        JAGE_CHECK(game.report().frames - frames_before == 124);
        JAGE_CHECK(at_one == 30 && at_zero == 0 && at_half >= 14 && at_half <= 16 && again == 30 && std::fabs(audio_at_zero - 31.0 / 60.0) < 1e-6);
        close_run(game);
    }
    pl::startup::end_run();
    // the test game's project as one that does not run in the background
    const jage::test::TempDir dir_tmp_3("frame-host-time-scale", false);
    const std::string& dir = dir_tmp_3.path();
    std::string text;
    JAGE_CHECK(p::create_directories(dir) && p::read_text(p::join(JAGE_FRAME_PROJECT, "project.json"), text));
    constexpr std::string_view runs_in_background = "\"run_in_background\": true";
    const std::size_t flag = text.find(runs_in_background);
    JAGE_CHECK(flag != std::string::npos);
    if (flag != std::string::npos) text.replace(flag, runs_in_background.size(), "\"run_in_background\": false");
    // the scenes copied in: a link to a folder outside the project is refused by the scene layer (manual 11)
    std::string copy_error;
    JAGE_CHECK(p::write_text(p::join(dir, "project.json"), text) && jage::test::copy_project(p::join(JAGE_FRAME_PROJECT, "scenes"), p::join(dir, "scenes"), copy_error));
    if (!copy_error.empty()) std::printf("    %s\n", copy_error.c_str());
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = dir;
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 10) && frames_for(game, 100'000'000));
        const auto steps_for = [&steps, &game](std::int64_t ns) {
            const std::uint64_t before = steps.last.load();
            JAGE_CHECK(frames_for(game, ns));
            return steps.last.load() - before;
        };
        const std::uint64_t focused = steps_for(500'000'000);
        p::Event e;
        e.type = p::EventType::WindowBlur;
        game.handle_event(e);
        (void)game.frame();
        const std::uint64_t blurred = steps_for(500'000'000);
        (void)p::set_env("JAGE_TESTGAME_TIME_SCALE", "0");
        const std::uint64_t blurred_zero = steps_for(100'000'000);
        e.type = p::EventType::WindowFocus;
        game.handle_event(e);
        const std::uint64_t refocused_zero = steps_for(500'000'000);
        (void)p::set_env("JAGE_TESTGAME_TIME_SCALE", "1");
        (void)game.frame();
        const std::uint64_t refocused_one = steps_for(500'000'000);
        std::printf("time scale at the wall clock, steps in 0.5 s: focused %llu, unfocused %llu, unfocused at 0 (0.1 s) %llu, refocused at 0 %llu, refocused at 1 %llu\n",
                    static_cast<unsigned long long>(focused), static_cast<unsigned long long>(blurred), static_cast<unsigned long long>(blurred_zero),
                    static_cast<unsigned long long>(refocused_zero), static_cast<unsigned long long>(refocused_one));
        JAGE_CHECK(focused >= 1 && blurred == 0 && blurred_zero == 0 && refocused_zero == 0 && refocused_one >= 1);
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
    jage::core::set_diagnostic_sink(sink_before, user_before);
    (void)p::unset_env("JAGE_TESTGAME_TIME_SCALE");
    (void)p::unset_env("JAGE_TESTGAME_HOOK");
    (void)p::remove_directory(dir);
}

// A project without player.run_in_background runs in the background: a window without focus holds no step.
JAGE_TEST(frame_host, a_game_without_run_in_background_runs_on_while_its_window_has_no_focus) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    jage::jobs::start();
    const jage::test::TempDir dir_tmp("frame-host-background-default", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(project_with_background(dir, ""));
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = dir;
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 10));
        p::Event e;
        e.type = p::EventType::WindowBlur;
        game.handle_event(e);
        (void)game.frame();
        const std::uint64_t steps_before = game.report().steps;
        JAGE_CHECK(frames_for(game, 500'000'000));
        const std::uint64_t blurred = game.report().steps - steps_before;
        const bool audio_held = jage::audio::engine().held(jage::audio::HoldReason::Focus);
        std::printf("no run_in_background key, window blurred: %llu steps in 0.5 s, audio held %d\n", static_cast<unsigned long long>(blurred), audio_held ? 1 : 0);
        JAGE_CHECK(blurred > 0 && !audio_held);
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

// On a phone the hold stays the default: the notification shade, a call or the app switcher stands a game without the key and its sound.
JAGE_TEST(frame_host, a_phone_game_without_run_in_background_stands_while_its_window_has_no_focus) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    jage::jobs::start();
    const jage::test::TempDir dir_tmp("frame-host-background-phone", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(project_with_background(dir, ""));
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = dir;
        options.family = "mobile";
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 10));
        p::Event e;
        e.type = p::EventType::WindowBlur;
        game.handle_event(e);
        (void)game.frame();
        const std::uint64_t steps_before = game.report().steps;
        JAGE_CHECK(frames_for(game, 200'000'000));
        const std::uint64_t blurred = game.report().steps - steps_before;
        const bool audio_held = jage::audio::engine().held(jage::audio::HoldReason::Focus);
        std::printf("no run_in_background key, mobile family, window blurred: %llu steps in 0.2 s, audio held %d\n", static_cast<unsigned long long>(blurred), audio_held ? 1 : 0);
        JAGE_CHECK(blurred == 0 && audio_held);
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

// A game that sets run_in_background false holds its sound with its clock: a voice stands where it was when the focus went and goes on from there when it returns.
JAGE_TEST(frame_host, a_held_games_voices_stand_still_while_its_window_has_no_focus_and_go_on_after) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    namespace au = jage::audio;
    jage::jobs::start();
    const jage::test::TempDir dir_tmp("frame-host-background-audio", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(project_with_background(dir, "false"));
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = dir;
        options.audio_device = "offline";
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 10));
        au::Engine& sound = au::engine();
        JAGE_CHECK(sound.running());
        if (sound.running()) {
            jage::assets::AudioClip clip;
            clip.sample_rate = 48000;
            clip.channels = 1;
            clip.samples.assign(48000 * 20, 0.1f);
            std::string error;
            const au::ClipRef tone = au::make_clip(clip, au::ClipFormat::Float32, "focus-hold-tone", error);
            au::PlaybackParams params;
            params.spatial = au::SpatialMode::TwoD;
            const au::VoiceHandle voice = sound.play(tone, params, {});
            JAGE_CHECK(frames_for(game, 200'000'000));
            const double playing = sound.voice(voice).time;
            p::Event e;
            e.type = p::EventType::WindowBlur;
            game.handle_event(e);
            (void)game.frame();
            JAGE_CHECK(frames_for(game, 100'000'000));
            const bool held = sound.held(au::HoldReason::Focus) && !sound.paused();
            const double at_hold = sound.voice(voice).time;
            JAGE_CHECK(frames_for(game, 400'000'000));
            const double still = sound.voice(voice).time;
            e.type = p::EventType::WindowFocus;
            game.handle_event(e);
            (void)game.frame();
            JAGE_CHECK(frames_for(game, 400'000'000));
            const double after = sound.voice(voice).time;
            const bool released = !sound.held(au::HoldReason::Focus);
            std::printf("held game's voice: %.4f s while focused, %.4f s at the hold, %.4f s after 0.4 s held, %.4f s after 0.4 s refocused\n", playing, at_hold, still, after);
            JAGE_CHECK(held && released && playing > 0.05 && still == at_hold && after > still + 0.1);
        }
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

JAGE_TEST(frame_host, headless_focus_gating_mutes_rumble_and_clears_blur_on_teardown) {
    namespace p = jage::platform;
    struct RumbleCapture { float low = -1.0f, high = -1.0f; std::uint32_t stops = 0; } rc;
    const auto observer = [](std::uint32_t index, float low, float high, void* user) noexcept {
        if (index != 0) return;
        auto* cap = static_cast<RumbleCapture*>(user);
        cap->low = low;
        cap->high = high;
        if (low == 0.0f && high == 0.0f) ++cap->stops;
    };
    p::backend::set_rumble_observer(observer, &rc);
    jage::jobs::start(2);

    // Run 1: headless host with run_in_background: true blurs window 0 via queue_event and tears down without refocusing.
    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = JAGE_FRAME_PROJECT;
        pl::Host game(options);
        JAGE_CHECK(game_frames(game, 3));
        p::set_gamepad_rumble(0, 0.6f, 0.4f);
        JAGE_CHECK(rc.low == 0.6f && rc.high == 0.4f);
        const std::uint32_t stops_before = rc.stops;
        p::Event blur_ev;
        blur_ev.type = p::EventType::WindowBlur;
        blur_ev.window = 0;
        p::backend::queue_event(blur_ev);
        (void)game.frame();
        JAGE_CHECK(rc.stops > stops_before && rc.low == 0.0f && rc.high == 0.0f);
        p::set_gamepad_rumble(0, 0.8f, 0.2f);
        JAGE_CHECK(rc.low == 0.0f && rc.high == 0.0f);
        close_run(game);
    }
    pl::startup::end_run();
    JAGE_CHECK(p::ignore_unfocused_gamepads());

    // Run 2: second focused headless host in the same process with run_in_background: false sees pad input and non-zero rumble.
    const jage::test::TempDir dir_tmp("frame-host-headless-focus", false);
    const std::string& dir = dir_tmp.path();
    std::string text;
    JAGE_CHECK(p::create_directories(dir) && p::read_text(p::join(JAGE_FRAME_PROJECT, "project.json"), text));
    constexpr std::string_view runs_in_bg = "\"run_in_background\": true";
    const std::size_t flag = text.find(runs_in_bg);
    JAGE_CHECK(flag != std::string::npos);
    if (flag != std::string::npos) text.replace(flag, runs_in_bg.size(), "\"run_in_background\": false");
    std::string copy_error;
    JAGE_CHECK(p::write_text(p::join(dir, "project.json"), text) &&
               jage::test::copy_project(p::join(JAGE_FRAME_PROJECT, "scenes"), p::join(dir, "scenes"), copy_error));

    pl::startup::begin_run();
    {
        pl::Options options = suspend_options();
        options.project = dir;
        pl::Host game(options);
        p::GamepadState hw;
        hw.connected = true;
        hw.buttons[static_cast<int>(p::GamepadButton::A)] = true;
        p::backend::set_gamepad(0, hw);
        JAGE_CHECK(game_frames(game, 3));
        JAGE_CHECK(p::gamepad(0).connected && p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::A)]);
        p::set_gamepad_rumble(0, 0.75f, 0.25f);
        JAGE_CHECK(rc.low == 0.75f && rc.high == 0.25f);
        close_run(game);
    }
    pl::startup::end_run();

    p::backend::set_gamepad(0, p::GamepadState{});
    std::vector<p::Event> drain;
    (void)p::poll_events(drain);
    p::backend::set_rumble_observer(nullptr, nullptr);
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

// A server and a client in this process beside the host's own world: the client's picture has the client's step, the host's its own
JAGE_TEST(frame_host, the_picture_uses_the_last_two_states_and_leaves_the_step_alone) {
    const jage::jobs::ScopedStart jobs;
    jage::ecs::World world;
    (void)world.create<jage::scene::Transform>();
    jage::sim::Simulation sim(world, 30);
    jage::renderer::RenderSettings rs;
    const auto frame = sim.frame(50'000'000);
    const auto hash = jage::ecs::world_hash(world);
    const auto state = jage::sim::encode_time_state(sim.state());
    pl::detail::set_picture_clock(rs, sim, sim, false);
    JAGE_CHECK(rs.sim_step == 1 && rs.sim_base_hz == 30 && rs.sim_alpha == frame.alpha);
    JAGE_CHECK(std::llround(rs.time_seconds * 1e9) == 16'666'667);
    JAGE_CHECK(jage::ecs::world_hash(world) == hash && jage::sim::encode_time_state(sim.state()) == state);
    const auto whole = [&](bool owner = false) {
        pl::detail::set_picture_clock(rs, sim, sim, owner);
        JAGE_CHECK(rs.sim_step == sim.step() && rs.sim_alpha == 1 && rs.time_seconds == sim.elapsed_seconds());
    };
    whole(true);
    rs.fixed_frames = true;
    whole();
    rs.fixed_frames = false;
    sim.set_capture_framerate(60);
    whole();
    sim.set_capture_framerate(0);
    sim.set_hold(true);
    whole();
    sim.set_hold(false);
    sim.pause(true);
    whole();
    (void)sim.frame(20'000'000);
    whole();
    (void)sim.step_once();
    sim.present(0, 1);
    whole();
}

JAGE_TEST(frame_host, an_explicit_picture_uses_the_delivered_share_without_pausing) {
    const jage::jobs::ScopedStart jobs;
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    jage::renderer::RenderSettings rs;
    JAGE_CHECK(sim.run(2) == 2 && !sim.paused());
    for (double share : {1.0, 0.75}) {
        sim.present(0, share);
        pl::detail::set_picture_clock(rs, sim, sim, false);
        JAGE_CHECK(rs.sim_step == 2 && rs.sim_alpha == share && sim.alpha() == 0);
        JAGE_CHECK(rs.time_seconds == (33'333'333.0 + share * 33'333'333.0) / 1e9);
        pl::detail::set_picture_clock(rs, sim, sim, true);
        JAGE_CHECK(!sim.paused() && rs.sim_alpha == 1 && rs.time_seconds == sim.elapsed_seconds());
    }
}

JAGE_TEST(frame_host, a_drawn_client_world_is_rendered_at_its_own_step) {
    namespace replication = jage::replication;
    const ClockGuard clocks;
    pl::Options options;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.high_dpi = false;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.audio_device = "none";
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const auto camera_in = [](jage::ecs::World& w) {
            const jage::ecs::Entity cam = w.create();
            const jage::scene::Transform t{};
            w.set<jage::scene::Transform>(cam, t);
            w.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            w.set<jage::renderer::Camera>(cam, c);
        };
        camera_in(world);
        pl::Host host(options);
        std::string error;
        if (!host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            std::printf("    offscreen host attach skipped: %s\n", error.c_str());
            jage::jobs::stop();
            return;
        }
        jage::net::LoopbackHub hub(1u << 16);
        std::int64_t now = 1'000'000'000;
        const auto make = [&](replication::NetRole role, const char* name) {
            replication::SessionOptions o;
            o.role = role;
            o.name = name;
            o.hz = 30;
            o.clock = [&now] { return now; };
            return replication::register_session(std::make_unique<replication::Session>(std::move(o)));
        };
        const std::uint64_t ids[2] = {make(replication::NetRole::Server, "server"), make(replication::NetRole::Client, "player")};
        replication::Session &server = *replication::find_session(ids[0]), &client = *replication::find_session(ids[1]);
        jage::sim::TimeState ten_minutes = server.simulation().state();
        ten_minutes.step = 18000;
        JAGE_CHECK(server.simulation().restore(ten_minutes, error) && server.listen_loopback(hub, 41));
        const auto frame = [&] {
            (void)sim.run(1);
            now += 1'000'000'000 / 60;
            server.update(now);
            client.update(now);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
        };
        for (int i = 0; i < 4; ++i) frame();
        JAGE_CHECK(host.report().presented_world == "host" && host.report().presented_step == sim.step());
        const jage::net::Address at = jage::net::Address::local(41);
        JAGE_CHECK(client.connect(replication::local_token(7, std::span<const jage::net::Address>(&at, 1)), std::make_unique<jage::net::LoopbackLink>(hub, 42)));
        client.world().add(client.client()->connection(), jage::ecs::type_id<replication::NetInGame>());
        camera_in(client.world());
        bool between = false;
        for (int i = 0; i < 40; ++i) {
            frame();
            const double part = client.client()->drawn_part();
            if (!(part > 0 && part < 1)) continue;
            between = true;
            jage::renderer::RenderSettings rs;
            pl::detail::set_picture_clock(rs, client.simulation(), sim, false);
            JAGE_CHECK(rs.sim_alpha == part && rs.sim_base_hz == 30 && rs.sim_step == client.steps());
            const auto& clock = client.simulation().clock();
            const auto start = clock.elapsed_ns(clock.step - 1);
            const double position = static_cast<double>(start) + part * static_cast<double>(clock.elapsed_ns(clock.step) - start);
            JAGE_CHECK(std::llround(rs.time_seconds * 1e9) == std::llround(position));
            pl::detail::set_picture_clock(rs, client.simulation(), sim, true);
            JAGE_CHECK(rs.sim_alpha == 1 && rs.time_seconds == sim.elapsed_seconds());
        }
        JAGE_CHECK(between);
        std::printf("    the picture of %s at step %llu; the client stands at %llu, the server at %llu, the process at %llu\n", host.report().presented_world.c_str(),
                    static_cast<unsigned long long>(host.report().presented_step), static_cast<unsigned long long>(client.steps()), static_cast<unsigned long long>(server.steps()),
                    static_cast<unsigned long long>(sim.step()));
        JAGE_CHECK(host.report().presented_world == "player" && host.report().presented_step == client.steps());
        JAGE_CHECK(client.steps() > server.steps() && client.steps() < server.steps() + 30);
        for (const std::uint64_t id : ids) JAGE_CHECK(replication::destroy_session(id));
    }
    jage::jobs::stop();
}

// A title over a world pauses the game: the light set under it is still metered, over the frames' own time.
JAGE_TEST(frame_host, the_exposure_adapts_while_the_game_pauses_itself_and_stands_without_the_focus) {
    const ClockGuard clocks;
    pl::Options options;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.high_dpi = false;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.audio_device = "none";
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const jage::ecs::Entity cam = world.create();
        const jage::scene::Transform t{};
        world.set<jage::scene::Transform>(cam, t);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
        jage::renderer::Camera c{};
        c.main = true;
        c.exposure_mode = jage::renderer::ExposureMode::Auto;
        c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        const auto background = [&](float grey) {
            c.clear_color = {grey, grey, grey, 1};
            world.set<jage::renderer::Camera>(cam, c);
            world.advance_tick();
        };
        background(0.72f);
        pl::Host host(options);
        std::string error;
        if (!host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            std::printf("    offscreen host attach skipped: %s\n", error.c_str());
            jage::jobs::stop();
            return;
        }
        // six seconds at 60 frames a second
        const auto play = [&] {
            for (int i = 0; i < 360; ++i) {
                (void)sim.frame(16'666'667);
                jage::scripting::bindings::frame(1.0f / 60.0f);
                host.present(1.0f / 60.0f);
            }
            return static_cast<double>(host.report().exposure_ev100);
        };
        const double bright = play();
        JAGE_CHECK(host.report().exposure_auto);
        sim.pause(true);
        const auto stood = sim.step();
        background(0.09f);
        const double dark = play();
        sim.set_hold(true);
        background(0.72f);
        const double held = play();
        sim.set_hold(false);
        const double back = play();
        std::printf("    EV100 %.3f, three stops darker under the pause %.3f, brighter again without the focus %.3f, with it %.3f\n", bright, dark, held, back);
        JAGE_CHECK(sim.step() == stood && std::fabs(bright - 3 - dark) < 0.2);
        JAGE_CHECK(std::fabs(held - dark) < 0.01 && std::fabs(back - bright) < 0.2);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, screen_capture_returns_presented_frame_with_ui_and_queued_draw_once) {
    const ClockGuard clocks;
    pl::Options options;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.high_dpi = false;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.audio_device = "none";
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const jage::ecs::Entity cam = world.create();
        jage::scene::Transform t{};
        t.position = {0.0f, 0.0f, 5.0f};
        world.set<jage::scene::Transform>(cam, t);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
        jage::renderer::Camera c{};
        c.main = true;
        c.fov = 60.0f;
        c.near_plane = 0.1f;
        c.far_plane = 50.0f;
        c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c.clear_color = {0.05f, 0.1f, 0.7f, 1.0f};
        world.set<jage::renderer::Camera>(cam, c);

        pl::Host host(options);
        std::string error;
        if (!host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            std::printf("    offscreen host attach skipped: %s\n", error.c_str());
            jage::jobs::stop();
            return;
        }
        const JageApi& api = jage::scripting::api();
        // Screen UI panel covering the top-left quadrant in bright green
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        const char* markup = R"(<UI><VisualElement style="position: absolute; left: 0; top: 0; width: 32px; height: 32px; background-color: rgb(0, 255, 0);"/></UI>)";
        JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup, static_cast<std::uint32_t>(std::strlen(markup))) == 1);
        JAGE_CHECK(api.ui_document_update(doc, 0.0f) >= 0);

        // Queued script draw: bright red unlit quad placed in the bottom-right quadrant in front of the camera
        const std::uint64_t mesh = api.mesh_create("cap-quad", 8);
        const float pos[] = {0.0f, -3.0f, 0.0f, 3.0f, -3.0f, 0.0f, 3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        const float nrm[] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
        const float uv[] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const std::uint32_t idx[] = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
        JAGE_CHECK(mesh != 0 && api.mesh_set(mesh, 0u, pos, 4, 0, 0) == 1 && api.mesh_set(mesh, 1u, nrm, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_UV0, uv, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 12, 0, 0) == 1 && api.mesh_recalculate(mesh, JAGE_MESH_BOUNDS) == 1);
        const std::uint64_t mat = api.material_create("Unlit", 5, 0);
        const float red[4] = {1.0f, 0.05f, 0.05f, 1.0f};
        JAGE_CHECK(mat != 0 && api.material_set(mat, JAGE_MATERIAL_COLOR, "_BaseColor", 10, red) == 1);
        JageDrawParams dp{};
        dp.mesh = mesh;
        dp.material = mat;
        dp.layers = 1u;
        dp.has_bounds = 1;
        dp.min_x = 0.0f; dp.min_y = -3.0f; dp.min_z = -0.5f;
        dp.max_x = 3.0f; dp.max_y = 0.0f; dp.max_z = 0.5f;
        const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        api.draw_mesh(&dp, identity, 1, nullptr);

        // Request both script capture and host capture on the same single frame
        const std::uint64_t req = api.screen_capture_request();
        JAGE_CHECK(req != 0);
        std::uint64_t tex = 0;
        JAGE_CHECK(api.screen_capture_poll(req, &tex) == 0);
        host.capture_next_frame();
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);

        // Capture is fulfilled by that single presented frame with both UI and script draw intact
        JAGE_CHECK(host.report().frames == 1);
        JAGE_CHECK(api.screen_capture_poll(req, &tex) == 1 && tex != 0);
        JageTextureInfo info{};
        JAGE_CHECK(api.texture_info(tex, &info) == 1 && info.width == 64 && info.height == 64);
        std::vector<std::uint8_t> shot(64u * 64u * 4u, 0u);
        JAGE_CHECK(api.texture_pixels(tex, 0, 0, 0, 64, 64, shot.data(), JAGE_PIXELS_COLOR32) == 1);
        std::vector<std::uint8_t> shown;
        std::uint32_t sw = 0, sh = 0;
        JAGE_CHECK(host.captured(shown, sw, sh) && sw == 64 && sh == 64 && shown.size() == shot.size());
        auto check_frame = [](const std::vector<std::uint8_t>& rgba) {
            auto at = [&](std::uint32_t x, std::uint32_t y) { return rgba.data() + (static_cast<std::size_t>(y) * 64u + x) * 4u; };
            const std::uint8_t* ui = at(10, 10);
            const std::uint8_t* draw = at(48, 48);
            const std::uint8_t* bg = at(48, 10);
            JAGE_CHECK(ui[1] > 200 && ui[0] < 40 && ui[2] < 40);
            JAGE_CHECK(draw[0] > 180 && draw[1] < 70 && draw[2] < 70);
            JAGE_CHECK(bg[2] > bg[0] + 60 && bg[2] > bg[1] + 60);
        };
        check_frame(shot);
        check_frame(shown);
        JAGE_CHECK(shot == shown);

        // Asynchronous play-frame captures (C++ callback + ABI bytes snapshot) complete across frames without host.capture_next_frame()
        const std::uint64_t rb_before = host.report().play_readback_waits;
        std::uint32_t cb_w = 0, cb_h = 0;
        std::vector<std::uint8_t> cb_rgba;
        const std::uint64_t async_cb = jage::scripting::bindings::request_screen_capture_async(
            [&](std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t> rgba) {
                cb_w = w;
                cb_h = h;
                cb_rgba = std::move(rgba);
            });
        const std::uint64_t async_req = api.screen_capture_request();
        JAGE_CHECK(async_cb != 0 && async_req != 0);
        std::uint32_t bw = 0, bh = 0;
        void* bdata = nullptr;
        std::uint64_t bcount = 0;
        int polled = 0;
        for (int f = 0; f < 16 && (polled == 0 || cb_w == 0); ++f) {
            api.draw_mesh(&dp, identity, 1, nullptr);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
            if (polled == 0) polled = api.screen_capture_poll_bytes_snapshot(async_req, &bw, &bh, &bdata, &bcount);
        }
        JAGE_CHECK(polled == 1 && bw == 64 && bh == 64 && bdata != nullptr && bcount == 64u * 64u * 4u);
        if (bdata != nullptr) {
            std::vector<std::uint8_t> bytes(static_cast<const std::uint8_t*>(bdata), static_cast<const std::uint8_t*>(bdata) + bcount);
            api.memory_free(bdata);
            check_frame(bytes);
        }
        JAGE_CHECK(cb_w == 64 && cb_h == 64 && cb_rgba.size() == 64u * 64u * 4u);
        if (cb_rgba.size() == 64u * 64u * 4u) check_frame(cb_rgba);
        JAGE_CHECK(host.report().play_gpu_waits == 0 && host.report().play_readback_waits == rb_before);

        api.texture_destroy(tex);
        api.material_destroy(mat);
        api.mesh_destroy(mesh);
        api.ui_document_destroy(doc);
    }
    jage::jobs::stop();
}

namespace {
// A label of 100 Han characters from `first`, none of them in a page set: 100 new glyphs in one frame.
std::string hundred_new_glyphs(char32_t first) {
    std::string text;
    for (char32_t c = first; c < first + 100; ++c) jage::text::utf8_append(text, c);
    return R"(<UI><Label text=")" + text + R"(" style="font-size: 12px; white-space: normal;"/></UI>)";
}

std::uint64_t glyphs_made() {
    const jage::ui::GlyphStats s = jage::scripting::bindings::ui_glyph_stats();
    return s.rasterised_inline + s.rasterised_for_pictures + s.rasterised_on_jobs;
}

bool attach_offscreen(pl::Host& host, jage::ecs::World& world, jage::sim::Simulation& sim) {
    jage::scripting::set_host_clock(-1);  // the editor's: no fixed host clock, whatever a run before in this process left
    std::string error;
    if (host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) return true;
    std::printf("    offscreen host attach skipped: %s\n", error.c_str());
    return false;
}

pl::Options offscreen_options() {
    pl::Options options;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.high_dpi = false;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.audio_device = "none";
    return options;
}

bool hold_next_graphics_submit(const jage::rhi::Device& d) {
    switch (d.capabilities().backend) {
#if defined(__APPLE__)
        case jage::rhi::Backend::Metal: jage::rhi::metal_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(_WIN32)
        case jage::rhi::Backend::D3D12: jage::rhi::d3d12_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(JAGE_RHI_VULKAN)
        case jage::rhi::Backend::Vulkan: jage::rhi::vulkan_faults::hold_next_graphics_submit(); return true;
#endif
        default: return false;
    }
}

void release_held_queue(jage::rhi::Backend backend) {
    switch (backend) {
#if defined(__APPLE__)
        case jage::rhi::Backend::Metal: jage::rhi::metal_faults::release_held_queue(); break;
#endif
#if defined(_WIN32)
        case jage::rhi::Backend::D3D12: jage::rhi::d3d12_faults::release_held_queue(); break;
#endif
#if defined(JAGE_RHI_VULKAN)
        case jage::rhi::Backend::Vulkan: jage::rhi::vulkan_faults::release_held_queue(); break;
#endif
        default: break;
    }
}

// Holds the next graphics submit; a guard lets it go after a hang's deadline, for a frame that waits for it and a machine that stands.
class HeldGraphicsQueue {
public:
    explicit HeldGraphicsQueue(const jage::rhi::Device& d) : backend_(d.capabilities().backend), held_(hold_next_graphics_submit(d)) {
        if (held_) watcher_ = std::thread([this] { watch(); });
    }
    ~HeldGraphicsQueue() { release(); }
    HeldGraphicsQueue(const HeldGraphicsQueue&) = delete;
    HeldGraphicsQueue& operator=(const HeldGraphicsQueue&) = delete;
    [[nodiscard]] bool held() const noexcept { return held_; }
    // True when the guard let the queue go before release().
    [[nodiscard]] bool let_go_early() const noexcept { return expired_.load(); }
    void release() {
        if (!held_) return;
        done_.store(true);
        if (watcher_.joinable()) watcher_.join();
        release_held_queue(backend_);
        held_ = false;
    }

private:
    static constexpr double kHangSeconds = 3.0;
    void watch() {
        jage::test::HangDeadline deadline(kHangSeconds);
        while (!done_.load() && deadline.open()) jage::platform::sleep_ns(10'000'000);
        if (done_.load()) return;
        expired_.store(true);
        std::printf("    the graphics queue was held for %.0f s: the guard let it go\n", kHangSeconds);
        release_held_queue(backend_);
    }

    jage::rhi::Backend backend_;
    bool held_ = false;
    std::atomic<bool> done_{false};
    std::atomic<bool> expired_{false};
    std::thread watcher_;
};

std::uint32_t live_async_capture_buffers(const jage::rhi::Device* d) {
    if (d == nullptr) return 0;
    std::uint32_t count = 0;
    for (const jage::rhi::MemoryUse& u : d->memory_by_name())
        if (!u.deferred && u.name == "player-async-capture") count += u.count;
    return count;
}

void drain_capture_events(std::vector<pl::capture::Event>& out) {
    for (pl::capture::Event e; pl::capture::take_event(e);) out.push_back(std::move(e));
}

namespace cap = pl::capture;

struct PictureTimes final : cap::Encoder {
    std::vector<std::int64_t>& times;
    explicit PictureTimes(std::vector<std::int64_t>& out) : times(out) {}
    cap::Status open(const std::string&, const cap::RecordingDesc& desc, const cap::AudioFormat&, std::int64_t, cap::RecordingDesc& taken, std::string&) override {
        taken = desc;
        return cap::Status::Ok;
    }
    jage::platform::NativeSurface surface() const noexcept override { return {}; }
    void frame(std::int64_t pts, std::int64_t, bool) override { times.push_back(pts); }
    void audio(std::span<const float>, std::uint32_t, std::uint32_t, std::int64_t) override {}
    cap::Status poll(std::string&) override { return cap::Status::Ok; }
    cap::Status finish(std::string&) override { return cap::Status::Ok; }
};

void record_offscreen(const char* device, const auto& test) {
    if (!jage::test::require_native_backend("the recording clock")) return;
    const ClockGuard clocks;
    const jage::test::TempDir tmp("recording-clock");
    static JageSim* driver = nullptr;
    pl::Options options = offscreen_options();
    options.project = JAGE_FRAME_PROJECT;
    options.static_name = "recording_clock";
    options.static_entry = [](const JageApi*, JageSim* sim, std::uint32_t) -> std::int32_t { driver = sim; return 1; };
    options.audio_device = device;
    options.record_audio = options.audio_device != "none";
    std::vector<std::int64_t> times;
    cap::set_encoder_factory([&] { return std::make_unique<PictureTimes>(times); });
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const bool ready = game_frames(game, 2) && driver;
        JAGE_CHECK(ready);
        if (ready) {
            cap::RecordingDesc desc;
            desc.name = tmp.child("frames.mp4");
            desc.audio = options.record_audio;
            test(game, driver, desc, times);
            close_run(game);
        }
    }
    driver = nullptr;
    pl::startup::end_run();
    jage::jobs::stop();
    cap::set_encoder_factory({});
    for (cap::Event e; cap::take_event(e);) {}
}
}  // namespace

// Bug: the player baked its first light at once in the first frame and waited there for the ambient probe
JAGE_TEST(frame_host, a_start_shows_its_frames_while_the_card_holds_the_first_light) {
    if (!jage::test::require_native_backend("a start's first light")) return;
    const ClockGuard clocks;
    static std::optional<HeldGraphicsQueue> held;
    const auto shown = [] {
        const auto* renderer = jage::scripting::bindings::detail::host().renderer;
        return renderer != nullptr && renderer->environment_shown() != 0;
    };
    const jage::test::TempDir dir("framehost-first-light", false);
    const std::string root = dir.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "FirstLight", error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(jage::platform::join(root, "scenes/main"), issues));
    doc.create("Camera", {}).components["Camera"] = jage::core::json::Value(jage::core::json::Object{{"main", jage::core::json::Value(true)}});
    JAGE_CHECK(doc.save(jage::platform::join(root, "scenes/main"), issues));
    pl::Options options = offscreen_options();
    options.project = root;
    options.static_name = "first_light";
    options.static_entry = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        JageSystemDesc sd{};
        sd.name = "test.hold_the_card";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.main = [](JageWorld*, const JageTick*, void*) {
            auto* renderer = jage::scripting::bindings::detail::host().renderer;
            if (renderer != nullptr && renderer->environment_shown() == 0) held.emplace(renderer->device());
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const pl::Report& rep = game.report();
        // `kept`: frames whose light was to come and that the card was held to the end of; a machine that stands gets its light early
        int holds = 0, kept = 0;
        std::uint64_t waits = 0;
        bool more = true;
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (more && deadline.open() && (rep.frames == 0 || !shown())) {
            more = game.frame();
            if (held && held->held()) {
                auto* renderer = jage::scripting::bindings::detail::host().renderer;
                ++holds;
                waits += renderer->device().frame_stats().gpu_waits;
                kept += !held->let_go_early() && renderer->first_environment_comes() ? 1 : 0;
            }
            held.reset();
        }
        std::printf("    %llu frames, the card held in %d of them, to the end of %d whose light was to come, %llu waits for it; the first shown is frame %llu, %llu shown without the first light\n",
                    static_cast<unsigned long long>(rep.frames), holds, kept, static_cast<unsigned long long>(waits), static_cast<unsigned long long>(rep.first_shown_frame),
                    static_cast<unsigned long long>(rep.frames_without_light));
        JAGE_CHECK(rep.failure.empty() && rep.frames != 0 && holds != 0 && shown());
        JAGE_CHECK(waits == 0 && rep.first_shown_frame == 1 && (kept == 0 || rep.frames_without_light >= 1));
        close_run(game);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

JAGE_TEST(frame_host, recording_uses_the_games_capture_rate_on_the_wall_clock) {
    record_offscreen("none", [](pl::Host& game, JageSim* sim, cap::RecordingDesc desc, const auto& times) {
        desc.fps = 50;
        jage::scripting::api().sim_set_capture_framerate(sim, 50);
        JAGE_CHECK(cap::start_recording(desc) == cap::Status::Ok);
        JAGE_CHECK(game.frame());
        jage::platform::sleep_ns(60'000'000);  // at least three wall slots pass before the second picture
        for (int i = 0; i < 5; ++i) JAGE_CHECK(game.frame());
        JAGE_CHECK(times.size() == 6 && cap::recording_stats().missed == 0);
        for (std::size_t i = 0; i < times.size(); ++i) JAGE_CHECK(times[i] == static_cast<std::int64_t>(i) * 20'000'000);
    });
}

JAGE_TEST(frame_host, changing_and_clearing_the_capture_rate_keeps_recording_time) {
    record_offscreen("offline", [](pl::Host& game, JageSim* sim, cap::RecordingDesc desc, const auto& times) {
        desc.fps = 60;
        const auto frame = [&](std::uint32_t hz) {
            jage::scripting::api().sim_set_capture_framerate(sim, hz);
            JAGE_CHECK(game.frame());
        };
        JAGE_CHECK(cap::start_recording(desc) == cap::Status::Ok);
        frame(60);
        const double start = jage::audio::engine().time();
        for (int i = 0; i < 6; ++i) frame(60);
        frame(30);
        JAGE_CHECK(times.size() == 8 && times.back() == 133'333'333);
        JAGE_CHECK(std::abs(jage::audio::engine().time() - start - 8.0 / 60) < 1e-6);
        const auto before = jage::platform::monotonic_ns();
        frame(1);
        JAGE_CHECK(!times.empty() && times.back() == 1'133'333'333);
        jage::platform::sleep_ns(20'000'000);
        frame(0);
        const auto elapsed = jage::platform::monotonic_ns() - before;
        JAGE_CHECK(times.size() == 10 && times.back() >= 1'150'000'000 && times.back() <= 1'133'333'334 + elapsed);
        frame(60);
        JAGE_CHECK(times.size() == 11 && times[10] > times[9]);
        jage::platform::Event e;
        e.type = jage::platform::EventType::WindowMinimize;
        game.handle_event(e);
        frame(30);
        frame(50);
        JAGE_CHECK(cap::recording_state() == cap::State::Paused && times.size() == 11);
        e.type = jage::platform::EventType::WindowRestore;
        game.handle_event(e);
        frame(60);
        JAGE_CHECK(times.size() == 12 && times[11] > times[10] && times[11] - times[10] <= 16'666'667);
    });
}

JAGE_TEST(frame_host, recording_with_a_capture_rate_refuses_real_time_sound) {
    record_offscreen("null", [](pl::Host& game, JageSim* sim, const cap::RecordingDesc& desc, const auto& times) {
        jage::scripting::api().sim_set_capture_framerate(sim, 50);
        JAGE_CHECK(cap::start_recording(desc) == cap::Status::Ok && game.frame());
        std::vector<cap::Event> events;
        drain_capture_events(events);
        JAGE_CHECK(!cap::recording() && times.empty());
        JAGE_CHECK(std::any_of(events.begin(), events.end(), [&](const cap::Event& e) {
            return e.kind == cap::EventKind::RecordingFailed && e.path == cap::resolve(desc.name) && e.detail.contains("offline") &&
                   e.detail.contains("audio: false") && e.detail.contains("without a capture rate");
        }));
        jage::scripting::api().sim_set_capture_framerate(sim, 0);
        JAGE_CHECK(cap::start_recording(desc) == cap::Status::Ok && game.frame() && game.frame());
        JAGE_CHECK(cap::recording() && times.size() == 1 && times.front() == 0);
        jage::scripting::api().sim_set_capture_framerate(sim, 50);
        JAGE_CHECK(game.frame() && !cap::recording() && times.size() == 1);
    });
}

JAGE_TEST(world_panel, a_world_panel_claims_contacts_after_the_hud_and_cancels_when_it_goes) {
    using namespace jage;
    namespace b = scripting::bindings;
    namespace p = platform;
    using E = platform::EventType;
    const ClockGuard clocks;
    jobs::ScopedStart jobs;
    ecs::World world;
    sim::Simulation sim(world, 60);
    auto options = offscreen_options();
    options.width = 320; options.height = 180;
    pl::Host host(options);
    if (!attach_offscreen(host, world, sim)) return;
    b::bind_window(0, 320, 180, 1);
    p::suspend_input(false);
    b::set_input_closed(false);
    const auto camera = world.create<scene::Transform, renderer::Camera>();
    world.get<renderer::Camera>(camera)->orthographic = true;
    world.get<renderer::Camera>(camera)->ortho_size = 0.9f;
    const auto panel = world.create<scene::Transform, ui::WorldPanel>();
    world.get<scene::Transform>(panel)->position = {0, 0, -2};
    auto& surface = *world.get<ui::WorldPanel>(panel);
    surface.size = {2, 1};
    surface.pixels_per_metre = 100;
    (void)scene::compose_scheduled(world);
    const auto id = b::ui_document_of(world, panel);
    const auto& api = scripting::api();
    const std::string markup = R"(<UI>
        <Button name="go" text="Go" style="position: absolute; left: 0; top: 0; width: 96px; height: 44px"/>
        <Slider name="drag" low="0" high="10" style="position: absolute; left: 0; top: 56px; width: 98px; height: 32px"/>
        <ScrollView name="list" style="position: absolute; left: 100px; top: 0; width: 100px; height: 100px">
            <Label text="Station" style="height: 300px; flex-shrink: 0"/>
        </ScrollView>
    </UI>)";
    JAGE_CHECK(id != 0 && api.ui_document_load(id, markup.data(), static_cast<std::uint32_t>(markup.size())));
    auto* doc = b::ui_document(id);
    if (!doc || !doc->find("go") || !doc->find("drag") || !doc->find("list")) { JAGE_CHECK(false); return; }
    int clicks = 0;
    doc->find("go")->on_click = [&](ui::Element&) { ++clicks; };
    const auto send = [&](E type, float x, float y) {
        p::Event event;
        event.type = type; event.x = x; event.y = y;
        event.touch = 2;
        event.button = p::MouseButton::Left;
        p::backend::queue_event(event);
    };
    const auto step = [&] {
        std::vector<p::Event> events;
        (void)p::poll_events(events);
        b::frame(1.0f / 60);
    };
    step();
    JAGE_CHECK(doc->width() == 200 && doc->height() == 100 && b::ui_targets_submitted() != 0);
    for (int i = 0; i < 600; ++i) {
        b::frame(1.0f / 60);
        if (b::ui_targets_submitted()) { JAGE_CHECK(false); break; }
    }
    const float ray[] = {-0.7f, 0.3f, 0, 0, 0, -1};
    float hit[7]{};
    const auto picked = api.ui_panel_raycast(scripting::handle(world), ray, 5, hit);
    JAGE_CHECK(picked == panel.id() && hit[0] == 2);
    send(E::MouseDown, 90, 60);
    step();
    JAGE_CHECK(b::detail::ui_holds_contact(p::kMousePointer));
    send(E::MouseUp, 90, 60);
    step();
    JAGE_CHECK(clicks == 1 && doc->focused() == doc->find("go"));
    send(E::TouchBegan, 90, 60);
    step();
    JAGE_CHECK(b::detail::ui_holds_contact(2));
    send(E::TouchEnded, 90, 60);
    step();
    JAGE_CHECK(clicks == 2 && b::detail::ui_holds_contact(2));
    send(E::TouchBegan, 90, 60);
    send(E::TouchCancelled, 90, 60);
    step();
    JAGE_CHECK(clicks == 2);
    send(E::TouchBegan, 73, 112);
    send(E::TouchMoved, 304, 112);
    send(E::TouchEnded, 304, 112);
    step();
    JAGE_CHECK(doc->find("drag")->value() > 9);
    send(E::MouseMove, 195, 91);
    send(E::MouseScroll, 0, -1);
    step();
    JAGE_CHECK(doc->find("list")->box().scroll_y > 0);
    const auto hud = api.ui_document_create(320, 180);
    const std::string button = R"(<UI><Button name="top" style="width: 320px; height: 180px"/></UI>)";
    JAGE_CHECK(api.ui_document_load(hud, button.data(), static_cast<std::uint32_t>(button.size())));
    int front = 0;
    b::ui_document(hud)->find("top")->on_click = [&](ui::Element&) { ++front; };
    step();
    send(E::MouseDown, 90, 60);
    send(E::MouseUp, 90, 60);
    step();
    JAGE_CHECK(front == 1 && clicks == 2 && !doc->focused());
    api.ui_document_destroy(hud);
    send(E::TouchBegan, 90, 60);
    step();
    world.get<ui::WorldPanel>(panel)->enabled = false;
    step();
    JAGE_CHECK(!doc->captured(3) && !doc->focused());
    world.get<ui::WorldPanel>(panel)->enabled = true;
    send(E::TouchEnded, 90, 60);
    step();
    JAGE_CHECK(clicks == 2);
    send(E::MouseDown, 90, 60);
    step();
    world.destroy(panel);
    send(E::MouseUp, 90, 60);
    step();
    JAGE_CHECK(!b::ui_document(id) && clicks == 2);
}

JAGE_TEST(frame_host, play_in_the_editor_copies_every_glyph_of_a_frame_before_its_text_draws) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        const std::string markup = hundred_new_glyphs(0x9A00);
        JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
        const std::uint64_t before = glyphs_made();
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        // an attached host runs the fixed glyph path: the text drew this frame, so each of its rectangles was recorded ahead of it
        const jage::scripting::bindings::UiTexts texts = jage::scripting::bindings::ui_texts();
        std::printf("    glyphs made %llu, texts %zu (waiting %zu), pending after the frame %zu\n", static_cast<unsigned long long>(glyphs_made() - before), texts.painted, texts.waiting, jage::scripting::bindings::ui_glyphs_pending());
        JAGE_CHECK(glyphs_made() - before >= 100);
        JAGE_CHECK(texts.painted >= 1 && texts.waiting == 0);
        JAGE_CHECK(jage::scripting::bindings::ui_glyphs_pending() == 0);
        api.ui_document_destroy(doc);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_render_texture_panel_copies_every_glyph_of_a_frame_before_it_draws_also_on_a_capture_frame) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t target = api.render_texture_create("panel", 5, 64, 64);
        JAGE_CHECK(target != 0);
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        JageUiPanel panel{};
        panel.target_texture = target;
        panel.clear = 1;
        panel.scale = 1.0f;
        api.ui_document_set_panel(doc, &panel);
        const auto one_frame = [&](char32_t first, bool capture) {
            const std::string markup = hundred_new_glyphs(first);
            JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
            const std::uint64_t before = glyphs_made();
            {
                // the wall-clock player's capture frame: its update and panels inside a picture scope, the picture flag of the frame before
                std::optional<jage::ui::PictureScope> picture;
                if (capture) picture.emplace();
                jage::scripting::bindings::frame(1.0f / 60.0f);
            }
            // the panel's list is submitted inside the frame: every rectangle its text drew is recorded by then
            std::printf("    glyphs made %llu, pending after the panel %zu\n", static_cast<unsigned long long>(glyphs_made() - before), jage::scripting::bindings::ui_glyphs_pending());
            JAGE_CHECK(glyphs_made() - before >= 100);
            JAGE_CHECK(jage::scripting::bindings::ui_glyphs_pending() == 0);
            host.present(1.0f / 60.0f);
        };
        one_frame(0x9B00, false);
        jage::scripting::bindings::set_ui_glyph_clock(true);
        one_frame(0x9C00, true);
        jage::scripting::bindings::set_ui_glyph_clock(false);
        api.ui_document_destroy(doc);
        api.texture_destroy(target);
    }
    jage::jobs::stop();
}

// A game that draws into a texture every frame of a pipelined run: each call is staged beside the recording of the frame before,
// the next frame's gate draws it, and ReadBack reads the last frame's draw.
JAGE_TEST(frame_host, a_game_drawing_every_frame_stages_its_texture_draws_for_the_next_gate) {
    if (!jage::test::require_native_backend("player.frame_host's pipelined texture draws")) return;
    const ClockGuard clocks;
    struct Painter {
        const JageApi* api = nullptr;
        std::uint64_t canvas = 0;
        int frames = 0, draws = 0, staged_at_call = 0, drawn_by_gate = 0, read = -1;
        float last[4] = {};
    };
    static Painter* g_painter = nullptr;
    Painter painter;
    g_painter = &painter;
    auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_painter->api = api;
        JageSystemDesc sd{};
        sd.name = "test.texture_draw_every_frame";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.user = g_painter;
        sd.main = [](JageWorld*, const JageTick*, void* u) {
            auto* st = static_cast<Painter*>(u);
            ++st->frames;
            if (st->canvas == 0) { st->canvas = st->api->texture_create("canvas", 6, 4, 4, JAGE_TEXTURE_RGBA_FLOAT, 1, 0); return; }
            if (st->draws > 0 && jage::scripting::bindings::staged_draws() == 0) ++st->drawn_by_gate;
            JageTextureDrawOp op{};
            op.kind = JAGE_TEXTURE_DRAW_CLEAR;
            op.blend = JAGE_TEXTURE_BLEND_REPLACE;
            op.r = static_cast<float>(st->draws + 1) / 8.0f;
            op.b = 1.0f;
            op.a = 1.0f;
            if (st->api->texture_draw(st->canvas, &op, 1) != 1) return;
            ++st->draws;
            if (jage::scripting::bindings::staged_draws() == 1) ++st->staged_at_call;
            if (st->draws == 6) {
                st->read = st->api->texture_readback(st->canvas) == 1 && st->api->texture_pixels(st->canvas, 0, 0, 0, 1, 1, st->last, JAGE_PIXELS_COLOR) == 1 ? 1 : 0;
                st->api->texture_destroy(st->canvas);
            }
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };
    pl::Options options = offscreen_options();
    options.project = JAGE_FRAME_PROJECT;
    options.static_name = "texture_draw_every_frame";
    options.static_entry = +entry_fn;
    options.pipelined = true;
    options.prewarm = false;
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (painter.read < 0 && deadline.open()) {
            if (!game.frame()) break;
        }
        close_run(game);
        const pl::Report& rep = game.report();
        std::printf("    draws %d, staged at the call %d, drawn by the next gate %d, readback %d: %.3f %.3f %.3f %.3f; overlapped %llu of %llu frames\n", painter.draws, painter.staged_at_call, painter.drawn_by_gate, painter.read,
                    static_cast<double>(painter.last[0]), static_cast<double>(painter.last[1]), static_cast<double>(painter.last[2]), static_cast<double>(painter.last[3]),
                    static_cast<unsigned long long>(rep.overlapped), static_cast<unsigned long long>(rep.frames));
        JAGE_CHECK(rep.failure.empty() && rep.exit_code == 0 && rep.overlapped > 0);
        JAGE_CHECK(painter.draws == 6 && painter.staged_at_call == 6 && painter.drawn_by_gate == 5 && painter.read == 1);
        JAGE_CHECK(std::abs(painter.last[0] - 0.75f) < 0.01f && painter.last[1] < 0.01f && std::abs(painter.last[2] - 1.0f) < 0.01f && std::abs(painter.last[3] - 1.0f) < 0.01f);
    }
    pl::startup::end_run();
    g_painter = nullptr;
    jage::jobs::stop();
}

namespace {
// The platform's device behind an external backend that notes, in order, every submit's queue value and every queue wait.
struct QueueEvent { bool wait = false; jage::rhi::QueueType queue = jage::rhi::QueueType::Graphics, signaling = jage::rhi::QueueType::Graphics; std::uint64_t value = 0; };
struct QueueLog { std::mutex mutex; std::vector<QueueEvent> events; jage::rhi::Backend platform = jage::rhi::Backend::Null; };
QueueLog& queue_log() { static QueueLog log; return log; }
class QueueRecordingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    QueueRecordingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "queue-recording"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> lists) override {
        const std::uint64_t v = ForwardingDevice::submit(q, lists);
        const std::lock_guard lock(queue_log().mutex);
        queue_log().events.push_back(QueueEvent{false, q, q, v});
        return v;
    }
    void queue_wait(jage::rhi::QueueType waiting, jage::rhi::QueueType signaling, std::uint64_t value) override {
        {
            const std::lock_guard lock(queue_log().mutex);
            queue_log().events.push_back(QueueEvent{true, waiting, signaling, value});
        }
        ForwardingDevice::queue_wait(waiting, signaling, value);
    }

private:
    jage::rhi::Capabilities caps_;
};
std::unique_ptr<jage::rhi::Device> create_queue_recording_device(const jage::rhi::DeviceDesc& desc) {
    jage::rhi::DeviceDesc inner = desc;
    inner.backend = queue_log().platform;
    inner.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> d = jage::rhi::create_device(inner);
    if (d == nullptr || d->capabilities().backend == jage::rhi::Backend::Null) return nullptr;
    const jage::rhi::Capabilities caps = d->capabilities();
    return std::make_unique<QueueRecordingDevice>(std::move(d), caps);
}
}  // namespace

// Without a camera no renderer graph runs: the host's player-ui pass itself waits on the GPU for the target panels' list of the frame.
JAGE_TEST(frame_host, without_a_camera_the_screen_panels_wait_for_the_target_panels_list_of_their_frame) {
    const ClockGuard clocks;
    queue_log().platform = jage::rhi::native_backend();
    jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"queue-recording", &create_queue_recording_device, true});
    struct Unregister { ~Unregister() { jage::rhi::unregister_external_backend(); } } unregister;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t target = api.render_texture_create("waited-panel", 12, 64, 64);
        const std::uint64_t panel_doc = api.ui_document_create(64.0f, 64.0f);
        JageUiPanel panel{};
        panel.target_texture = target;
        panel.clear = 1;
        panel.clear_r = panel.clear_a = 1.0f;
        panel.scale = 1.0f;
        api.ui_document_set_panel(panel_doc, &panel);
        const std::uint64_t screen_doc = api.ui_document_create(64.0f, 64.0f);
        const std::string markup = "<UI><Image name=\"view\" style=\"width: 64px; height: 64px\"/></UI>";
        JAGE_CHECK(target != 0 && api.ui_document_load(screen_doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
        std::uint64_t view = 0;
        JAGE_CHECK(api.ui_element_query(api.ui_document_root(screen_doc), "#view", 5, &view, 1) == 1 && view != 0);
        api.ui_element_set_image(view, target);
        bool waited_each = true;
        std::string seen;
        for (int f = 0; f < 3; ++f) {
            {
                const std::lock_guard lock(queue_log().mutex);
                queue_log().events.clear();
            }
            panel.clear_b = 0.1f * static_cast<float>(f);
            api.ui_document_set_panel(panel_doc, &panel);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            const std::uint64_t panels = jage::scripting::bindings::ui_targets_submitted();
            host.present(1.0f / 60.0f);
            host.present(1.0f / 60.0f);  // the frame before has reached the device on any pacing
            const std::lock_guard lock(queue_log().mutex);
            const std::vector<QueueEvent>& ev = queue_log().events;
            std::size_t after = ev.size();
            for (std::size_t i = 0; i < ev.size(); ++i) if (!ev[i].wait && ev[i].queue == jage::rhi::QueueType::Graphics && ev[i].value == panels) { after = i; break; }
            bool waited = false;
            for (std::size_t i = after + 1; i < ev.size() && !waited; ++i) {
                if (!ev[i].wait) continue;
                if (ev[i].queue != jage::rhi::QueueType::Graphics || ev[i].signaling != jage::rhi::QueueType::Graphics || ev[i].value < panels) continue;
                for (std::size_t j = i + 1; j < ev.size() && !waited; ++j) waited = !ev[j].wait && ev[j].queue == jage::rhi::QueueType::Graphics;
            }
            seen += "[panels " + std::to_string(panels) + (after < ev.size() ? ", submitted" : ", not seen") + (waited ? ", waited before a later graphics submit] " : ", not waited] ");
            waited_each = waited_each && panels != 0 && after < ev.size() && waited;
        }
        std::printf("    frames without a camera: %s\n", seen.c_str());
        JAGE_CHECK(waited_each);
        api.ui_document_destroy(screen_doc);
        api.ui_document_destroy(panel_doc);
        api.texture_destroy(target);
    }
    jage::jobs::stop();
}

// A script Camera.Render sampling a panel's render texture before draw_targets must complete on the GPU before draw_targets overwrites it.
JAGE_TEST(frame_host, target_panels_wait_for_a_prior_camera_render_in_the_same_frame) {
    const ClockGuard clocks;
    queue_log().platform = jage::rhi::native_backend();
    jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"queue-recording", &create_queue_recording_device, true});
    struct Unregister { ~Unregister() { jage::rhi::unregister_external_backend(); } } unregister;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t panel_rt = api.render_texture_create("war-panel", 9, 64, 64);
        const std::uint64_t cam_rt = api.render_texture_create("war-cam", 7, 64, 64);
        const std::uint64_t panel_doc = api.ui_document_create(64.0f, 64.0f);
        const std::uint64_t mat = api.material_create("Unlit", 5, 0);
        const std::uint64_t mesh = api.mesh_create("war-quad", 8);
        const std::uint64_t read_tex = api.texture_create("war-read", 8, 64, 64, JAGE_TEXTURE_RGBA8, 0, 0);
        JAGE_CHECK(panel_rt != 0 && cam_rt != 0 && panel_doc != 0 && mat != 0 && mesh != 0 && read_tex != 0);
        const float pos[12] = {-1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 0.0f, -1.0f, 1.0f, 0.0f};
        const float uvs[8] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        JAGE_CHECK(api.mesh_set(mesh, JAGE_MESH_POSITIONS, pos, 4, 0, 0) == 1);
        JAGE_CHECK(api.mesh_set(mesh, JAGE_MESH_UV0, uvs, 4, 0, 0) == 1);
        JAGE_CHECK(api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 6, 0, 0) == 1);
        JAGE_CHECK(api.mesh_recalculate(mesh, JAGE_MESH_BOUNDS) == 1);
        JAGE_CHECK(api.material_set_texture(mat, "_BaseMap", 8, panel_rt) == 1);

        const jage::ecs::Entity quad = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
        world.get<jage::scene::Transform>(quad)->position = {0.0, 0.0, 0.0};
        world.get<jage::scene::Transform>(quad)->scale = {4.0f, 4.0f, 1.0f};
        world.get<jage::scene::LocalToWorld>(quad)->value = jage::scene::local_matrix(*world.get<jage::scene::Transform>(quad));
        world.get<jage::renderer::MeshRenderer>(quad)->mesh.id = mesh;
        world.get<jage::renderer::MeshRenderer>(quad)->material.id = mat;

        const jage::ecs::Entity cam = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0, 0.0, 3.0};
        world.get<jage::scene::LocalToWorld>(cam)->value = jage::scene::local_matrix(*world.get<jage::scene::Transform>(cam));
        auto* c = world.get<jage::renderer::Camera>(cam);
        c->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c->post_processing = false;
        c->target_texture.id = cam_rt;

        const jage::ecs::Entity cam_unbound = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
        world.get<jage::scene::Transform>(cam_unbound)->position = {0.0, 0.0, 3.0};
        world.get<jage::scene::LocalToWorld>(cam_unbound)->value = jage::scene::local_matrix(*world.get<jage::scene::Transform>(cam_unbound));
        world.get<jage::renderer::Camera>(cam_unbound)->target_texture.id = 0xdeadbeefULL;

        const float colours[4][3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 0.0f}};
        auto set_panel_colour = [&](int ci) {
            JageUiPanel panel{};
            panel.target_texture = panel_rt;
            panel.clear = 1;
            panel.clear_r = colours[ci][0];
            panel.clear_g = colours[ci][1];
            panel.clear_b = colours[ci][2];
            panel.clear_a = 1.0f;
            panel.scale = 1.0f;
            api.ui_document_set_panel(panel_doc, &panel);
        };

        // Prime panel_rt with colours[0] on frame 0.
        set_panel_colour(0);
        jage::scripting::bindings::frame(1.0f / 60.0f);

        bool ordered_each = true;
        std::string seen;
        for (int f = 0; f < 3; ++f) {
            {
                const std::lock_guard lock(queue_log().mutex);
                queue_log().events.clear();
            }
            JAGE_CHECK(api.camera_render(reinterpret_cast<JageWorld*>(&world), cam.id()) == 1);
            std::uint64_t cam_submitted[3] = {};
            std::size_t cam_idx = 0;
            {
                const std::lock_guard lock(queue_log().mutex);
                const std::vector<QueueEvent>& ev = queue_log().events;
                for (std::size_t i = 0; i < ev.size(); ++i) {
                    if (!ev[i].wait) {
                        const int q = static_cast<int>(ev[i].queue);
                        cam_submitted[q] = std::max(cam_submitted[q], ev[i].value);
                        if (ev[i].queue == jage::rhi::QueueType::Graphics) cam_idx = i;
                    }
                }
            }
            // A second Camera.Render that skips must not wipe the first camera's recorded queue values before draw_targets.
            if (f == 2) JAGE_CHECK(api.camera_render(reinterpret_cast<JageWorld*>(&world), cam_unbound.id()) == 0);
            set_panel_colour(f + 1);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            const std::uint64_t panels = jage::scripting::bindings::ui_targets_submitted();

            bool waited_all = false;
            std::uint64_t max_gfx_wait = 0;
            {
                const std::lock_guard lock(queue_log().mutex);
                const std::vector<QueueEvent>& ev = queue_log().events;
                std::size_t panel_idx = ev.size();
                for (std::size_t i = cam_idx + 1; i < ev.size(); ++i)
                    if (!ev[i].wait && ev[i].queue == jage::rhi::QueueType::Graphics && ev[i].value == panels) { panel_idx = i; break; }
                waited_all = cam_submitted[0] != 0 && panel_idx < ev.size() && panels > cam_submitted[0];
                for (int q = 0; q < 3 && waited_all; ++q) {
                    if (cam_submitted[q] == 0) continue;
                    bool q_waited = false;
                    for (std::size_t i = cam_idx + 1; i < panel_idx; ++i) {
                        if (!ev[i].wait) continue;
                        if (ev[i].queue == jage::rhi::QueueType::Graphics && static_cast<int>(ev[i].signaling) == q && ev[i].value >= cam_submitted[q]) {
                            q_waited = true;
                            if (q == 0) max_gfx_wait = std::max(max_gfx_wait, ev[i].value);
                        }
                    }
                    waited_all = waited_all && q_waited;
                }
            }
            std::uint8_t px[4] = {};
            JAGE_CHECK(api.texture_read_render(cam_rt, 32, 32, 1, 1, read_tex, 0, 0) == 1);
            JAGE_CHECK(api.texture_pixels(read_tex, 0, 0, 0, 1, 1, px, 0) == 1);
            const bool pixel_ok = (colours[f][0] > 0.5f ? px[0] > 180 : px[0] < 40) &&
                                  (colours[f][1] > 0.5f ? px[1] > 180 : px[1] < 40) &&
                                  (colours[f][2] > 0.5f ? px[2] > 180 : px[2] < 40);
            seen += "[cam " + std::to_string(cam_submitted[0]) + ", wait " + std::to_string(max_gfx_wait) + ", panels " + std::to_string(panels) +
                    ", rgb=" + std::to_string(px[0]) + "/" + std::to_string(px[1]) + "/" + std::to_string(px[2]) + "] ";
            ordered_each = ordered_each && waited_all && pixel_ok;
        }
        std::printf("    Camera.Render before draw_targets: %s\n", seen.c_str());
        JAGE_CHECK(ordered_each);
        // Sample both producers with the same Unlit quad, including midtones where an extra sRGB conversion shows.
        const auto from_quad = [&](std::uint64_t texture) {
            JAGE_CHECK(api.material_set_texture(mat, "_BaseMap", 8, texture) == 1);
            world.advance_tick();
            JAGE_CHECK(api.camera_render(reinterpret_cast<JageWorld*>(&world), cam.id()) == 1);
            std::array<std::uint8_t, 4> centre{};
            JAGE_CHECK(api.texture_read_render(cam_rt, 32, 32, 1, 1, read_tex, 0, 0) == 1);
            JAGE_CHECK(api.texture_pixels(read_tex, 0, 0, 0, 1, 1, centre.data(), 0) == 1);
            return centre;
        };
        const auto colour_rt = api.render_texture_create("colour", 6, 64, 64);
        auto& source = *world.get<jage::renderer::Camera>(cam_unbound);
        source.target_texture.id = colour_rt;
        source.layers = 0;
        source.post_processing = false;
        source.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        source.clear_color = {0.050876f, 0.214041f, 0.522522f, 1};
        world.advance_tick();
        JAGE_CHECK(api.camera_render(reinterpret_cast<JageWorld*>(&world), cam_unbound.id()) == 1);
        const auto picture = from_quad(colour_rt);
        JageUiPanel midtones{};
        midtones.target_texture = panel_rt;
        midtones.clear = 1;
        midtones.clear_r = 0.25f;
        midtones.clear_g = 0.5f;
        midtones.clear_b = 0.75f;
        midtones.clear_a = midtones.scale = 1;
        api.ui_document_set_panel(panel_doc, &midtones);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        const auto painted = from_quad(panel_rt);
        std::printf("    same Unlit quad: camera %u/%u/%u, panel %u/%u/%u\n", picture[0], picture[1], picture[2], painted[0], painted[1], painted[2]);
        JAGE_CHECK(picture[0] > 40 && picture[1] > picture[0] && picture[2] > picture[1]);
        for (std::size_t channel = 0; channel < 3; ++channel) JAGE_CHECK(std::abs(painted[channel] - picture[channel]) <= 2);

        std::string stripes = "<UI>";
        for (int x = 0; x < 64; x += 2)
            stripes += "<VisualElement style=\"position: absolute; left: " + std::to_string(x) + "px; top: 0px; width: 1px; height: 64px; background-color: #ffffff\"/>";
        stripes += "</UI>";
        (void)api.ui_document_load(panel_doc, stripes.data(), static_cast<std::uint32_t>(stripes.size()));
        midtones.clear_r = midtones.clear_g = midtones.clear_b = 0;
        api.ui_document_set_panel(panel_doc, &midtones);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        int darkest = 255, brightest = 0;
        for (int step = 0; step < 12; ++step) {
            auto& eye = *world.get<jage::scene::Transform>(cam);
            eye.position.z = 17.0f + static_cast<float>(step) * 1.7f;
            world.get<jage::scene::LocalToWorld>(cam)->value = jage::scene::local_matrix(eye);
            const int red = from_quad(panel_rt)[0];
            darkest = std::min(darkest, red);
            brightest = std::max(brightest, red);
        }
        std::printf("    receding one-texel stripes, 12 distances: %d..%d\n", darkest, brightest);
        JAGE_CHECK(darkest >= 185 && brightest <= 190 && brightest - darkest <= 2);
        api.texture_destroy(colour_rt);
        api.ui_document_destroy(panel_doc);
        api.mesh_destroy(mesh);
        api.material_destroy(mat);
        api.texture_destroy(read_tex);
        api.texture_destroy(cam_rt);
        api.texture_destroy(panel_rt);
    }
    jage::jobs::stop();
}

namespace {
// The platform's device behind an external backend that notes the name of every texture and pipeline it creates.
struct CreateLog { std::mutex mutex; std::set<std::string> names; jage::rhi::Backend platform = jage::rhi::Backend::Null; };
CreateLog& create_log() { static CreateLog log; return log; }
class CreateRecordingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    CreateRecordingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "create-recording"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> i) override { note("texture ", d.name); return ForwardingDevice::create_texture(d, i); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override { note("pipeline ", d.name); return ForwardingDevice::create_graphics_pipeline(d); }
    jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& d) override { note("pipeline ", d.name); return ForwardingDevice::create_compute_pipeline(d); }

private:
    static void note(std::string_view kind, std::string_view name) {
        const std::lock_guard lock(create_log().mutex);
        create_log().names.insert(std::string(kind) + std::string(name));
    }
    jage::rhi::Capabilities caps_;
};
std::unique_ptr<jage::rhi::Device> create_create_recording_device(const jage::rhi::DeviceDesc& desc) {
    jage::rhi::DeviceDesc inner = desc;
    inner.backend = create_log().platform;
    inner.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> d = jage::rhi::create_device(inner);
    if (d == nullptr || d->capabilities().backend == jage::rhi::Backend::Null) return nullptr;
    const jage::rhi::Capabilities caps = d->capabilities();
    return std::make_unique<CreateRecordingDevice>(std::move(d), caps);
}
std::uint64_t green_corner_panel(const JageApi& api) {
    const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
    const char* markup = R"(<UI><VisualElement style="position: absolute; left: 0; top: 0; width: 32px; height: 32px; background-color: rgb(0, 255, 0);"/></UI>)";
    JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup, static_cast<std::uint32_t>(std::strlen(markup))) == 1);
    JAGE_CHECK(api.ui_document_update(doc, 0.0f) >= 0);
    return doc;
}
}  // namespace

// A screen camera with nothing to draw shows its clear colour under the panels with the device objects of a world without a camera;
// a renderer entering its layers takes the renderer's frame, around it the same clear colour, and leaving them goes back. HDR and LDR.
JAGE_TEST(frame_host, a_screen_camera_with_nothing_to_draw_shows_its_clear_colour_without_the_renderers_frame) {
    const ClockGuard clocks;
    create_log().platform = jage::rhi::native_backend();
    jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"create-recording", &create_create_recording_device, true});
    struct Unregister { ~Unregister() { jage::rhi::unregister_external_backend(); } } unregister;
    const JageApi& api = jage::scripting::api();
    jage::renderer::link_renderer_components();
    std::set<std::string> without_camera;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const std::uint64_t doc = green_corner_panel(api);
        for (int f = 0; f < 5; ++f) {
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
        }
        api.ui_document_destroy(doc);
    }
    jage::jobs::stop();
    {
        const std::lock_guard lock(create_log().mutex);
        without_camera.swap(create_log().names);
    }
    // the HDR scene target and the LDR forward form, whose clear goes through the display transform
    std::array<std::uint8_t, 3> hdr_clear{};
    const auto same_rgb = [](const std::uint8_t* a, const std::uint8_t* b) {
        for (int i = 0; i < 3; ++i) if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 4) return false;
        return true;
    };
    for (const bool hdr : {true, false}) {
        std::printf("    %s scene target\n", hdr ? "HDR" : "LDR");
        {
            const std::lock_guard lock(create_log().mutex);
            create_log().names.clear();
        }
        jage::jobs::start();
        {
            jage::ecs::World world;
            jage::sim::Simulation sim(world, 60);
            const jage::ecs::Entity cam = world.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, 5.0f};
            world.set<jage::scene::Transform>(cam, t);
            world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.far_plane = 50.0f;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {0.05f, 0.1f, 0.7f, 1.0f};
            world.set<jage::renderer::Camera>(cam, c);
            pl::Options options = offscreen_options();
            if (!hdr) options.render_settings.emplace_back("scene_hdr", jage::core::json::Value(false));
            pl::Host host(options);
            if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
            const std::uint64_t doc = green_corner_panel(api);
            using Shot = std::vector<std::uint8_t>;
            auto snap = [&] {
                host.capture_next_frame();
                jage::scripting::bindings::frame(1.0f / 60.0f);
                host.present(1.0f / 60.0f);
                Shot s;
                std::uint32_t w = 0, h = 0;
                JAGE_CHECK(host.captured(s, w, h) && w == 64 && h == 64);
                s.resize(64u * 64u * 4u);
                return s;
            };
            auto px = [](const Shot& s, std::uint32_t x, std::uint32_t y) { return s.data() + (static_cast<std::size_t>(y) * 64u + x) * 4u; };
            auto same = [&](const Shot& a, const Shot& b, std::uint32_t x, std::uint32_t y) {
                for (int i = 0; i < 3; ++i) if (std::abs(static_cast<int>(px(a, x, y)[i]) - static_cast<int>(px(b, x, y)[i])) > 1) return false;
                return true;
            };
            auto green = [&](const Shot& s) { return px(s, 10, 10)[1] > 200 && px(s, 10, 10)[0] < 40 && px(s, 10, 10)[2] < 40; };
            for (int f = 0; f < 5; ++f) {
                jage::scripting::bindings::frame(1.0f / 60.0f);
                host.present(1.0f / 60.0f);
            }
            std::string extra;
            {
                const std::lock_guard lock(create_log().mutex);
                for (const std::string& n : create_log().names) if (!without_camera.contains(n)) extra += " [" + n + "]";
            }
            const Shot empty = snap();
            std::printf("    camera with nothing to draw: scene %ux%u, objects beyond the camera-less run:%s, clear (%u,%u,%u)\n", host.report().render_width, host.report().render_height, extra.empty() ? " none" : extra.c_str(), px(empty, 48, 48)[0], px(empty, 48, 48)[1], px(empty, 48, 48)[2]);
            JAGE_CHECK(host.report().render_width == 0 && extra.empty());
            JAGE_CHECK(green(empty) && px(empty, 48, 48)[2] > px(empty, 48, 48)[0] + 60 && std::memcmp(px(empty, 48, 10), px(empty, 48, 48), 3) == 0);

            const std::uint64_t mesh = api.mesh_create("clear-only-quad", 15);
            const float pos[] = {0.0f, -3.0f, 0.0f, 3.0f, -3.0f, 0.0f, 3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            const float nrm[] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
            const float uv[] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
            const std::uint32_t idx[] = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
            JAGE_CHECK(mesh != 0 && api.mesh_set(mesh, 0u, pos, 4, 0, 0) == 1 && api.mesh_set(mesh, 1u, nrm, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_UV0, uv, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 12, 0, 0) == 1 && api.mesh_recalculate(mesh, JAGE_MESH_BOUNDS) == 1);
            const std::uint64_t mat = api.material_create("Unlit", 5, 0);
            const float red[4] = {1.0f, 0.05f, 0.05f, 1.0f};
            JAGE_CHECK(mat != 0 && api.material_set(mat, JAGE_MATERIAL_COLOR, "_BaseColor", 10, red) == 1);
            const jage::ecs::Entity quad = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
            world.set<jage::scene::LocalToWorld>(quad, jage::scene::LocalToWorld{jage::scene::local_matrix(jage::scene::Transform{})});
            jage::renderer::MeshRenderer mr{};
            mr.mesh.id = mesh;
            mr.material.id = mat;
            world.set<jage::renderer::MeshRenderer>(quad, mr);
            Shot drawn;
            int frames = 0;
            for (; frames < 60; ++frames) {
                drawn = snap();
                if (px(drawn, 48, 48)[0] > 180 && px(drawn, 48, 48)[1] < 70) break;
            }
            std::printf("    a renderer in the layers: drawn after %d frames, scene %ux%u, clear beside it (%u,%u,%u)\n", frames + 1, host.report().render_width, host.report().render_height, px(drawn, 48, 10)[0], px(drawn, 48, 10)[1], px(drawn, 48, 10)[2]);
            JAGE_CHECK(host.report().render_width == 64 && px(drawn, 48, 48)[0] > 180 && px(drawn, 48, 48)[1] < 70 && px(drawn, 48, 48)[2] < 70);
            JAGE_CHECK(green(drawn) && same(drawn, empty, 48, 10) && same(drawn, empty, 10, 48));
            // the LDR clear went through the display transform: not the HDR frame's plain sRGB
            if (hdr) std::memcpy(hdr_clear.data(), px(empty, 48, 48), 3);
            else JAGE_CHECK(!same_rgb(hdr_clear.data(), px(empty, 48, 48)));

            world.destroy(quad);
            for (int f = 0; f < 3; ++f) {
                jage::scripting::bindings::frame(1.0f / 60.0f);
                host.present(1.0f / 60.0f);
            }
            const Shot after = snap();
            std::printf("    the renderer removed: scene %ux%u\n", host.report().render_width, host.report().render_height);
            JAGE_CHECK(host.report().render_width == 0 && green(after) && same(after, empty, 48, 48) && same(after, empty, 48, 10));
            api.material_destroy(mat);
            api.mesh_destroy(mesh);
            api.ui_document_destroy(doc);
        }
        jage::jobs::stop();
    }
}

// Write-after-read: before a frame's target UI panels write their render texture again, their submit waits on the GPU for the previous frame's graphics, compute and copy work.
JAGE_TEST(frame_host, target_panels_wait_for_the_previous_frames_reads_before_writing) {
    const ClockGuard clocks;
    queue_log().platform = jage::rhi::native_backend();
    jage::rhi::register_external_backend(jage::rhi::ExternalBackendDesc{"queue-recording", &create_queue_recording_device, true});
    struct Unregister { ~Unregister() { jage::rhi::unregister_external_backend(); } } unregister;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        jage::rhi::Device* dev = jage::scripting::bindings::bound_device();
        JAGE_CHECK(dev != nullptr);
        const JageApi& api = jage::scripting::api();
        const std::uint64_t target = api.render_texture_create("war-panel", 9, 64, 64);
        const std::uint64_t panel_doc = api.ui_document_create(64.0f, 64.0f);
        JageUiPanel panel{};
        panel.target_texture = target;
        panel.clear = 1;
        panel.clear_g = panel.clear_a = 1.0f;
        panel.scale = 1.0f;
        api.ui_document_set_panel(panel_doc, &panel);
        const std::uint64_t screen_doc = api.ui_document_create(64.0f, 64.0f);
        const std::string markup = "<UI><Image name=\"view\" style=\"width: 64px; height: 64px\"/></UI>";
        JAGE_CHECK(target != 0 && api.ui_document_load(screen_doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
        std::uint64_t view = 0;
        JAGE_CHECK(api.ui_element_query(api.ui_document_root(screen_doc), "#view", 5, &view, 1) == 1 && view != 0);
        api.ui_element_set_image(view, target);

        auto submit_empty = [&](jage::rhi::QueueType q, const char* name) {
            jage::rhi::CommandList* cl = dev->create_command_list(q, name);
            cl->begin();
            cl->end();
            jage::rhi::CommandList* lists[] = {cl};
            const std::uint64_t v = dev->submit(q, lists);
            dev->destroy_command_list(cl);
            return v;
        };

        std::uint64_t prev[3] = {0, 0, 0};
        bool waited_all = true;
        std::string seen;
        for (int f = 0; f < 3; ++f) {
            {
                const std::lock_guard lock(queue_log().mutex);
                queue_log().events.clear();
            }
            panel.clear_b = 0.1f * static_cast<float>(f);
            api.ui_document_set_panel(panel_doc, &panel);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            const std::uint64_t panels = jage::scripting::bindings::ui_targets_submitted();
            if (prev[0] != 0) {
                const std::lock_guard lock(queue_log().mutex);
                const std::vector<QueueEvent>& ev = queue_log().events;
                std::size_t panel_submit = ev.size();
                for (std::size_t i = 0; i < ev.size(); ++i)
                    if (!ev[i].wait && ev[i].queue == jage::rhi::QueueType::Graphics && ev[i].value == panels) { panel_submit = i; break; }
                bool waited_q[3] = {false, false, false};
                for (int q = 0; q < 3; ++q) {
                    for (std::size_t i = 0; i < panel_submit; ++i)
                        if (ev[i].wait && ev[i].queue == jage::rhi::QueueType::Graphics && static_cast<int>(ev[i].signaling) == q && ev[i].value >= prev[q])
                            waited_q[q] = true;
                }
                const bool ok_f = panels != 0 && panel_submit < ev.size() && waited_q[0] && waited_q[1] && waited_q[2];
                seen += "[f" + std::to_string(f) + " gfx=" + std::to_string(prev[0]) + (waited_q[0] ? "(ok)" : "(NO)") +
                        " cmp=" + std::to_string(prev[1]) + (waited_q[1] ? "(ok)" : "(NO)") +
                        " cpy=" + std::to_string(prev[2]) + (waited_q[2] ? "(ok)" : "(NO)") +
                        " panels=" + std::to_string(panels) + "] ";
                waited_all = waited_all && ok_f;
            }
            host.present(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
            prev[1] = std::max(prev[1], submit_empty(jage::rhi::QueueType::Compute, "war-prior-compute"));
            prev[2] = std::max(prev[2], submit_empty(jage::rhi::QueueType::Copy, "war-prior-copy"));
            {
                const std::lock_guard lock(queue_log().mutex);
                for (const QueueEvent& e : queue_log().events)
                    if (!e.wait && e.queue == jage::rhi::QueueType::Graphics && e.value > prev[0]) prev[0] = e.value;
            }
        }
        std::printf("    target panels WAR wait: %s\n", seen.c_str());
        JAGE_CHECK(prev[0] != 0 && prev[1] != 0 && prev[2] != 0 && waited_all);
        api.ui_document_destroy(screen_doc);
        api.ui_document_destroy(panel_doc);
        api.texture_destroy(target);
    }
    jage::jobs::stop();
}

// On a picture frame of the wall clock a render-texture panel drawn in the update takes its text whole on the fixed path.
JAGE_TEST(frame_host, a_render_texture_panel_of_a_picture_frame_draws_its_text_whole_on_the_wall_clock) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t target = api.render_texture_create("picture-panel", 5, 64, 64);
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        JageUiPanel panel{};
        panel.target_texture = target;
        panel.clear = 1;
        panel.scale = 1.0f;
        api.ui_document_set_panel(doc, &panel);
        const std::string markup = hundred_new_glyphs(0x9D00);
        JAGE_CHECK(target != 0 && doc != 0 && api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
        jage::scripting::bindings::set_ui_glyph_clock(true);
        jage::scripting::bindings::set_ui_picture_frame(true);
        const std::uint64_t before = glyphs_made();
        jage::scripting::bindings::frame(1.0f / 60.0f);
        const std::uint64_t made = glyphs_made() - before;
        const std::size_t pending = jage::scripting::bindings::ui_glyphs_pending();
        jage::scripting::bindings::set_ui_picture_frame(false);
        jage::scripting::bindings::set_ui_glyph_clock(false);
        std::printf("    a picture frame's panel on the wall clock: glyphs made in the update %llu, pending after it %zu\n", static_cast<unsigned long long>(made), pending);
        JAGE_CHECK(made >= 100 && pending == 0);
        host.present(1.0f / 60.0f);
        api.ui_document_destroy(doc);
        api.texture_destroy(target);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, joined_client_world_with_camera_is_presented_with_its_ghost_mesh) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::renderer::link_renderer_components();
        jage::ecs::World host_world;
        jage::sim::Simulation host_sim(host_world, 60);
        const auto add_cam = [](jage::ecs::World& w, float r, float g, float b, float z, std::uint64_t target_tex = 0) {
            const jage::ecs::Entity cam = w.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, z};
            w.set<jage::scene::Transform>(cam, t);
            w.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.fov = 60.0f;
            c.near_plane = 0.1f;
            c.far_plane = 50.0f;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {r, g, b, 1.0f};
            c.post_processing = false;
            c.target_texture.id = target_tex;
            w.set<jage::renderer::Camera>(cam, c);
            return cam;
        };
        // Host world clears blue.
        (void)add_cam(host_world, 0.05f, 0.15f, 0.85f, 5.0f);

        pl::Host host(offscreen_options());
        std::string error;
        if (!host.attach(host_world, host_sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            (void)jage::test::require_graphics_device(false, "player.frame_host client presentation");
            jage::jobs::stop();
            return;
        }
        const JageApi& api = jage::scripting::api();
        const std::uint64_t mesh = api.mesh_create("ghost-quad", 10);
        const float pos[] = {-1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 0.0f, -1.0f, 1.0f, 0.0f};
        const float nrm[] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
        const float uv[] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const std::uint32_t idx[] = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
        JAGE_CHECK(mesh != 0 && api.mesh_set(mesh, 0u, pos, 4, 0, 0) == 1 && api.mesh_set(mesh, 1u, nrm, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_UV0, uv, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 12, 0, 0) == 1 && api.mesh_recalculate(mesh, JAGE_MESH_BOUNDS) == 1);
        const std::uint64_t mat = api.material_create("Unlit", 5, 0);
        const float orange[4] = {0.95f, 0.45f, 0.05f, 1.0f};
        JAGE_CHECK(mat != 0 && api.material_set(mat, JAGE_MATERIAL_COLOR, "_BaseColor", 10, orange) == 1);

        namespace r = jage::replication;
        jage::net::LoopbackHub hub(1u << 16);
        std::int64_t clock_ns = 1'000'000'000LL;
        auto make_session = [&](r::NetRole role, const char* name) {
            r::SessionOptions so;
            so.role = role;
            so.name = name;
            so.hz = 30;
            so.clock = [&] { return clock_ns; };
            return r::register_session(std::make_unique<r::Session>(std::move(so)));
        };
        const std::uint64_t server_id = make_session(r::NetRole::Server, "srv");
        const std::uint64_t client_id = make_session(r::NetRole::Client, "cli");
        r::Session* srv = r::find_session(server_id);
        r::Session* cli = r::find_session(client_id);
        JAGE_CHECK(srv != nullptr && cli != nullptr);
        JAGE_CHECK(srv->listen_loopback(hub, 41));
        const jage::ecs::Entity srv_prefab = srv->world().create<jage::scene::Transform, jage::scene::LocalToWorld>();
        const std::uint64_t ghost_type = jage::core::fnv1a64("beacon") & ~(std::uint64_t{1} << 63);
        JAGE_CHECK(srv->server()->register_prefab(srv_prefab, r::GhostConfig{.name = "beacon", .mode = r::NetGhostMode::Interpolated}));
        const jage::ecs::Entity cli_prefab = cli->world().create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
        jage::renderer::MeshRenderer mr{};
        mr.mesh.id = mesh;
        mr.material.id = mat;
        cli->world().set<jage::renderer::MeshRenderer>(cli_prefab, mr);
        JAGE_CHECK(cli->client()->register_prefab(cli_prefab, r::GhostConfig{.name = "beacon", .mode = r::NetGhostMode::Interpolated}));
        const jage::ecs::Entity spawned = srv->server()->spawn(ghost_type, 0);
        JAGE_CHECK(srv->world().alive(spawned));
        const jage::net::Address srv_addr = jage::net::Address::local(41);
        const auto token = r::local_token(7, std::span<const jage::net::Address>(&srv_addr, 1));
        JAGE_CHECK(cli->connect(token, std::make_unique<jage::net::LoopbackLink>(hub, 42)));
        for (int i = 0; i < 40; ++i) {
            clock_ns += 33'333'333LL;
            srv->update(clock_ns);
            cli->update(clock_ns);
            const jage::ecs::Entity conn = cli->client()->connection();
            if (cli->world().alive(conn) && !cli->world().has<r::NetInGame>(conn)) cli->world().add(conn, jage::ecs::type_id<r::NetInGame>());
        }
        JAGE_CHECK(cli->transport_client()->state() == jage::net::ClientState::Connected && cli->client()->stats().ghosts >= 1);

        auto snap = [&]() {
            host.capture_next_frame();
            host.present(1.0f / 60.0f);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(host.captured(rgba, w, h) && w == 64 && h == 64);
            return rgba;
        };
        auto px = [](const std::vector<std::uint8_t>& rgba, std::uint32_t x, std::uint32_t y) {
            return rgba.data() + (static_cast<std::size_t>(y) * 64u + x) * 4u;
        };

        // 1. Client joined with NO camera: host world (blue) is presented.
        JAGE_CHECK(host.presented_world() == &host_world && api.player_presented_world() == jage::scripting::handle(host_world));
        const std::vector<std::uint8_t> no_cam = snap();
        const std::uint8_t* nc_bg = px(no_cam, 32, 32);
        std::printf("    client without camera center=(%u,%u,%u)\n", nc_bg[0], nc_bg[1], nc_bg[2]);
        JAGE_CHECK(nc_bg[2] > 180 && nc_bg[0] < 80);

        // 1b. Client with only a disabled camera or render-texture camera still presents the host world.
        const std::uint64_t rt = api.render_texture_create("cli-rt", 6, 32, 32);
        const jage::ecs::Entity rt_cam = add_cam(cli->world(), 0.9f, 0.05f, 0.05f, 3.0f, rt);
        const jage::ecs::Entity dis_cam = add_cam(cli->world(), 0.9f, 0.05f, 0.05f, 3.0f, 0);
        cli->world().set_enabled(dis_cam, false);
        JAGE_CHECK(host.presented_world() == &host_world && api.player_presented_world() == jage::scripting::handle(host_world));
        const std::vector<std::uint8_t> inactive_cam = snap();
        JAGE_CHECK(px(inactive_cam, 32, 32)[2] > 180 && px(inactive_cam, 32, 32)[0] < 80);
        cli->world().destroy(rt_cam);
        cli->world().destroy(dis_cam);
        api.texture_destroy(rt);

        // 2. Active screen camera (green clear) on the joined client world: client world & orange ghost mesh are presented.
        const jage::ecs::Entity cli_cam = add_cam(cli->world(), 0.05f, 0.75f, 0.10f, 3.0f);
        JAGE_CHECK(host.presented_world() == &cli->world() && api.player_presented_world() == jage::scripting::handle(cli->world()));
        const std::vector<std::uint8_t> client_shot = snap();
        const std::uint8_t* cc = px(client_shot, 32, 32);
        const std::uint8_t* cb = px(client_shot, 4, 4);
        std::printf("    joined client with camera center=(%u,%u,%u) corner=(%u,%u,%u)\n", cc[0], cc[1], cc[2], cb[0], cb[1], cb[2]);
        JAGE_CHECK(cc[0] > 200 && cc[1] > 100 && cc[2] < 100);
        JAGE_CHECK(cb[1] > 180 && cb[0] < 80 && cb[2] < 100);

        // 3. Direct exposure and post parity: identical lit + post-processed scene on the real host path vs presented client path is byte-identical.
        const std::uint64_t lit_mat = api.material_create("Lit", 3, 0);
        JAGE_CHECK(lit_mat != 0 && api.material_set(lit_mat, JAGE_MATERIAL_COLOR, "_BaseColor", 10, orange) == 1);
        auto add_lit_scene = [&](jage::ecs::World& w) {
            const jage::ecs::Entity light = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Light>();
            jage::scene::Transform lt{};
            lt.position = {0.0f, 2.0f, 4.0f};
            lt.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
            w.set<jage::scene::Transform>(light, lt);
            w.set<jage::scene::LocalToWorld>(light, jage::scene::LocalToWorld{jage::scene::local_matrix(lt)});
            jage::renderer::Light l{};
            l.kind = jage::renderer::LightKind::Directional;
            l.color = {1.0f, 1.0f, 1.0f, 1.0f};
            l.intensity = 100000.0f;
            w.set<jage::renderer::Light>(light, l);
            return light;
        };
        if (jage::renderer::Camera* cam_c = cli->world().get<jage::renderer::Camera>(cli_cam)) cam_c->post_processing = true;
        const jage::ecs::Entity cli_light = add_lit_scene(cli->world());
        const jage::ecs::Entity cli_lit_box = cli->world().create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
        jage::scene::Transform box_t{};
        box_t.position = {0.0f, 0.0f, 0.1f};
        cli->world().set<jage::scene::Transform>(cli_lit_box, box_t);
        cli->world().set<jage::scene::LocalToWorld>(cli_lit_box, jage::scene::LocalToWorld{jage::scene::local_matrix(box_t)});
        jage::renderer::MeshRenderer lit_mr{};
        lit_mr.mesh.id = mesh;
        lit_mr.material.id = lit_mat;
        cli->world().set<jage::renderer::MeshRenderer>(cli_lit_box, lit_mr);
        const std::vector<std::uint8_t> cli_post = snap();

        // Put the exact same lit + post-processed scene on host_world itself (no override: disable client camera so default selects host_world).
        cli->world().set_enabled(cli_cam, false);
        const jage::ecs::Entity host_lit_cam = add_cam(host_world, 0.05f, 0.75f, 0.10f, 3.0f);
        if (jage::renderer::Camera* cam_h = host_world.get<jage::renderer::Camera>(host_lit_cam)) { cam_h->post_processing = true; cam_h->priority = 10; }
        const jage::ecs::Entity host_light = add_lit_scene(host_world);
        const jage::ecs::Entity host_box = host_world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
        host_world.set<jage::scene::Transform>(host_box, box_t);
        host_world.set<jage::scene::LocalToWorld>(host_box, jage::scene::LocalToWorld{jage::scene::local_matrix(box_t)});
        host_world.set<jage::renderer::MeshRenderer>(host_box, lit_mr);
        JAGE_CHECK(host.presented_world() == &host_world);
        const std::vector<std::uint8_t> host_post = snap();
        std::size_t diff_bytes = 0;
        for (std::size_t i = 0; i < cli_post.size() && i < host_post.size(); ++i) diff_bytes += cli_post[i] != host_post[i] ? 1u : 0u;
        std::printf("    exposure/post parity (client vs host path): diff_bytes=%zu center=(%u,%u,%u)\n",
                    diff_bytes, px(cli_post, 32, 32)[0], px(cli_post, 32, 32)[1], px(cli_post, 32, 32)[2]);
        JAGE_CHECK(diff_bytes == 0);
        host_world.destroy(host_box);
        host_world.destroy(host_light);
        host_world.destroy(host_lit_cam);
        cli->world().destroy(cli_lit_box);
        cli->world().destroy(cli_light);
        if (jage::renderer::Camera* cam_c = cli->world().get<jage::renderer::Camera>(cli_cam)) cam_c->post_processing = false;
        cli->world().set_enabled(cli_cam, true);
        api.material_destroy(lit_mat);

        // 4. Player.Present override: force host world (blue) while joined client still has an active camera.
        api.player_present_world(jage::scripting::handle(host_world));
        JAGE_CHECK(host.presented_world() == &host_world && api.player_presented_world() == jage::scripting::handle(host_world));
        const std::vector<std::uint8_t> forced_host = snap();
        JAGE_CHECK(px(forced_host, 32, 32)[2] > 180 && px(forced_host, 32, 32)[0] < 80);

        // 5. Override to a second custom world (yellow), then destroy it: override clears back to default (client world).
        {
            jage::ecs::World alt_world;
            (void)add_cam(alt_world, 0.90f, 0.85f, 0.05f, 3.0f);
            api.player_present_world(jage::scripting::handle(alt_world));
            JAGE_CHECK(host.presented_world() == &alt_world);
            const std::vector<std::uint8_t> alt_shot = snap();
            const std::uint8_t* ay = px(alt_shot, 32, 32);
            JAGE_CHECK(ay[0] > 200 && ay[1] > 200 && ay[2] < 80);
        }
        JAGE_CHECK(host.presented_world() == &cli->world() && api.player_presented_world() == jage::scripting::handle(cli->world()));

        // 6. Explicit nullptr clears override back to default.
        api.player_present_world(jage::scripting::handle(host_world));
        JAGE_CHECK(host.presented_world() == &host_world);
        api.player_present_world(nullptr);
        JAGE_CHECK(host.presented_world() == &cli->world());

        // 7. Disconnect while presented by default rule: falls back to host world (blue) on subsequent frames, no stale query.
        cli->disconnect();
        clock_ns += 33'333'333LL;
        cli->update(clock_ns);
        JAGE_CHECK(host.presented_world() == &host_world);
        const std::vector<std::uint8_t> after_disc = snap();
        const std::vector<std::uint8_t> after_disc2 = snap();
        JAGE_CHECK(px(after_disc, 32, 32)[2] > 180 && px(after_disc, 32, 32)[0] < 80);
        JAGE_CHECK(px(after_disc2, 32, 32)[2] > 180 && px(after_disc2, 32, 32)[0] < 80);
        (void)r::destroy_session(client_id);

        // 8. Destroy presented client session while actively presented: falls back to host world (blue) on subsequent frames, no crash.
        const std::uint64_t client2_id = make_session(r::NetRole::Client, "cli2");
        r::Session* cli2 = r::find_session(client2_id);
        JAGE_CHECK(cli2 != nullptr);
        const auto token2 = r::local_token(8, std::span<const jage::net::Address>(&srv_addr, 1));
        JAGE_CHECK(cli2->connect(token2, std::make_unique<jage::net::LoopbackLink>(hub, 43)));
        for (int i = 0; i < 40; ++i) {
            clock_ns += 33'333'333LL;
            srv->update(clock_ns);
            cli2->update(clock_ns);
        }
        JAGE_CHECK(cli2->transport_client()->state() == jage::net::ClientState::Connected);
        (void)add_cam(cli2->world(), 0.05f, 0.75f, 0.10f, 3.0f);
        JAGE_CHECK(host.presented_world() == &cli2->world());
        const std::vector<std::uint8_t> cli2_shot = snap();
        JAGE_CHECK(px(cli2_shot, 4, 4)[1] > 180 && px(cli2_shot, 4, 4)[0] < 80);
        (void)r::destroy_session(client2_id);
        JAGE_CHECK(host.presented_world() == &host_world);
        const std::vector<std::uint8_t> after_dest = snap();
        const std::vector<std::uint8_t> after_dest2 = snap();
        JAGE_CHECK(px(after_dest, 32, 32)[2] > 180 && px(after_dest, 32, 32)[0] < 80);
        JAGE_CHECK(px(after_dest2, 32, 32)[2] > 180 && px(after_dest2, 32, 32)[0] < 80);

        (void)r::destroy_session(server_id);
        api.material_destroy(mat);
        api.mesh_destroy(mesh);
    }
    jage::jobs::stop();
}

// Rebuilding a presented world at the exact same address renders the new world and falls back cleanly on destroy.
JAGE_TEST(frame_host, presentation_follows_rebuilt_world_at_same_address_and_falls_back_after_destroy) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::renderer::link_renderer_components();
        jage::ecs::World host_world;
        jage::sim::Simulation host_sim(host_world, 60);
        auto add_cam = [](jage::ecs::World& w, float r, float g, float b) {
            const jage::ecs::Entity cam = w.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, 4.0f};
            w.set<jage::scene::Transform>(cam, t);
            w.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {r, g, b, 1.0f};
            c.post_processing = false;
            w.set<jage::renderer::Camera>(cam, c);
        };
        add_cam(host_world, 0.05f, 0.15f, 0.85f);
        pl::Host host(offscreen_options());
        std::string error;
        if (!host.attach(host_world, host_sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            (void)jage::test::require_graphics_device(false, "player.frame_host same-address rejoin");
            jage::jobs::stop();
            return;
        }
        auto snap = [&]() {
            host.capture_next_frame();
            host.present(1.0f / 60.0f);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(host.captured(rgba, w, h) && w == 64 && h == 64);
            return rgba;
        };
        alignas(jage::ecs::World) std::byte slot[sizeof(jage::ecs::World)];
        jage::ecs::World* w1 = new (slot) jage::ecs::World();
        const std::uint64_t id1 = w1->id();
        const jage::ecs::Entity o1 = w1->create<jage::scene::SceneOrigin>();
        w1->set<jage::scene::SceneOrigin>(o1, jage::scene::SceneOrigin{{0.0, 0.0, 0.0}, {}, 1});
        add_cam(*w1, 0.05f, 0.75f, 0.10f);
        pl::present_world(w1);
        const std::vector<std::uint8_t> s1 = snap();
        JAGE_CHECK(s1[1] > 180 && s1[0] < 80);
        w1->~World();
        JAGE_CHECK(host.presented_world() == &host_world);

        // Immediately construct w2 at the exact same address with no intervening host frame.
        jage::ecs::World* w2 = new (slot) jage::ecs::World();
        JAGE_CHECK(w2 == w1 && w2->id() != id1);
        const jage::ecs::Entity o2 = w2->create<jage::scene::SceneOrigin>();
        w2->set<jage::scene::SceneOrigin>(o2, jage::scene::SceneOrigin{{0.0, 0.0, 0.0}, {}, 1});
        add_cam(*w2, 0.85f, 0.05f, 0.80f);
        pl::present_world(w2);
        const std::vector<std::uint8_t> s2 = snap();
        JAGE_CHECK(s2[0] > 180 && s2[2] > 180 && s2[1] < 80);
        w2->set<jage::scene::SceneOrigin>(o2, jage::scene::SceneOrigin{{500.0, 0.0, 0.0}, {}, 2});
        const std::vector<std::uint8_t> s3 = snap();
        JAGE_CHECK(s3[0] > 180 && s3[2] > 180 && s3[1] < 80);
        w2->~World();
        JAGE_CHECK(host.presented_world() == &host_world);
        const std::vector<std::uint8_t> after = snap();
        JAGE_CHECK(after[2] > 180 && after[0] < 80);
    }
    jage::jobs::stop();
}

// Destroying a presented world from another thread clears the override safely without racing host state.
JAGE_TEST(frame_host, destroying_presented_world_from_another_thread_falls_back_cleanly) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::renderer::link_renderer_components();
        jage::ecs::World host_world;
        jage::sim::Simulation host_sim(host_world, 60);
        auto add_cam = [](jage::ecs::World& w, float r, float g, float b) {
            const jage::ecs::Entity cam = w.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, 4.0f};
            w.set<jage::scene::Transform>(cam, t);
            w.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {r, g, b, 1.0f};
            c.post_processing = false;
            w.set<jage::renderer::Camera>(cam, c);
        };
        add_cam(host_world, 0.05f, 0.15f, 0.85f);
        pl::Host host(offscreen_options());
        std::string error;
        if (!host.attach(host_world, host_sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            (void)jage::test::require_graphics_device(false, "player.frame_host cross-thread destroy");
            jage::jobs::stop();
            return;
        }
        auto snap = [&]() {
            host.capture_next_frame();
            host.present(1.0f / 60.0f);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(host.captured(rgba, w, h) && w == 64 && h == 64);
            return rgba;
        };
        for (int iter = 0; iter < 4; ++iter) {
            // Destroy a world still tracked by the host (after present_world(host)) concurrently with host.present().
            auto tracked = std::make_unique<jage::ecs::World>();
            add_cam(*tracked, 0.85f, 0.80f, 0.05f);
            pl::present_world(tracked.get());
            JAGE_CHECK(host.presented_world() == tracked.get());
            (void)snap();
            pl::present_world(&host_world);
            JAGE_CHECK(host.presented_world() == &host_world);
            std::atomic<bool> go{false}, overlap_done{false};
            std::thread overlap_killer([w = std::move(tracked), &go, &overlap_done]() mutable {
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                w.reset();
                overlap_done.store(true, std::memory_order_release);
            });
            go.store(true, std::memory_order_release);
            jage::test::HangDeadline overlap(kRunHangSeconds);
            while (!overlap_done.load(std::memory_order_acquire) && overlap.open()) host.present(1.0f / 60.0f);
            const bool destroyed_while_presenting = overlap_done.load(std::memory_order_acquire);
            JAGE_CHECK(destroyed_while_presenting);
            if (!destroyed_while_presenting) {
                overlap_killer.join();
                break;
            }
            host.present(1.0f / 60.0f);
            overlap_killer.join();

            // Destroy the currently presented world on another thread without joining before the next frame.
            auto alt = std::make_unique<jage::ecs::World>();
            add_cam(*alt, 0.85f, 0.80f, 0.05f);
            pl::present_world(alt.get());
            JAGE_CHECK(host.presented_world() == alt.get());
            const std::vector<std::uint8_t> yellow = snap();
            JAGE_CHECK(yellow[0] > 180 && yellow[1] > 180 && yellow[2] < 80);
            std::atomic<bool> destroyed{false};
            std::thread killer([w = std::move(alt), &destroyed]() mutable {
                w.reset();
                destroyed.store(true, std::memory_order_release);
            });
            jage::test::HangDeadline destroy(kRunHangSeconds);
            while (!destroyed.load(std::memory_order_acquire) && destroy.open()) std::this_thread::yield();
            JAGE_CHECK(destroyed.load(std::memory_order_acquire));
            JAGE_CHECK(host.presented_world() == &host_world);
            const std::vector<std::uint8_t> blue = snap();
            JAGE_CHECK(blue[2] > 180 && blue[0] < 80);
            killer.join();
        }
    }
    jage::jobs::stop();
}

// A world destroyed on another thread while the main thread presents back to back: each release is let in before the next frame hold.
JAGE_TEST(frame_host, a_world_destroyed_on_another_thread_is_let_in_before_the_next_back_to_back_present) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::renderer::link_renderer_components();
        jage::ecs::World host_world;
        jage::sim::Simulation host_sim(host_world, 60);
        auto add_cam = [](jage::ecs::World& w, float r, float g, float b) {
            const jage::ecs::Entity cam = w.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, 4.0f};
            w.set<jage::scene::Transform>(cam, t);
            w.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {r, g, b, 1.0f};
            c.post_processing = false;
            w.set<jage::renderer::Camera>(cam, c);
        };
        add_cam(host_world, 0.05f, 0.15f, 0.85f);
        pl::Host host(offscreen_options());
        std::string error;
        if (!host.attach(host_world, host_sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            (void)jage::test::require_graphics_device(false, "player.frame_host back-to-back destroy");
            jage::jobs::stop();
            return;
        }
        // a waiter counted before a present has had the lock when that present returns: its frame hold let it in first
        namespace sb = jage::scripting::bindings;
        constexpr int kWorlds = 50;
        std::uint64_t presents = 0, begun_waiting = 0, passed_over = 0;
        int finished = 0;
        for (int i = 0; i < kWorlds; ++i) {
            auto doomed = std::make_unique<jage::ecs::World>();
            add_cam(*doomed, 0.85f, 0.80f, 0.05f);
            pl::present_world(doomed.get());
            host.present(1.0f / 60.0f);
            pl::present_world(&host_world);
            std::atomic<bool> go{false}, done{false};
            std::thread killer([w = std::move(doomed), &go, &done]() mutable {
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                w.reset();
                done.store(true, std::memory_order_release);
            });
            go.store(true, std::memory_order_release);
            const jage::test::HangDeadline deadline(kRunHangSeconds);
            while (!done.load(std::memory_order_acquire) && deadline.open()) {
                const sb::ServicesWaiterCounts before = sb::services_waiter_counts();
                host.present(1.0f / 60.0f);
                const sb::ServicesWaiterCounts after = sb::services_waiter_counts();
                ++presents;
                if (before.asked != before.served) ++begun_waiting;
                if (after.served < before.asked) ++passed_over;
            }
            const bool ended = done.load(std::memory_order_acquire);
            killer.join();
            JAGE_CHECK(ended);
            if (!ended) break;
            ++finished;
        }
        std::printf("    %d of %d worlds destroyed beside %llu back-to-back presents; %llu begun with a release waiting, %llu returned with it still waiting\n",
                    finished, kWorlds, static_cast<unsigned long long>(presents), static_cast<unsigned long long>(begun_waiting), static_cast<unsigned long long>(passed_over));
        JAGE_CHECK(finished == kWorlds);
        JAGE_CHECK(begun_waiting > 0 && passed_over == 0);
        JAGE_CHECK(jage::scripting::bindings::services_waiters() == 0);
    }
    jage::jobs::stop();
}

// Host audio follows the presented world (client camera on, present_world override, destroy fallback) without clicking.
JAGE_TEST(frame_host, presented_world_audio_follows_presentation_and_switches_without_click) {
    const ClockGuard clocks;
    namespace a = jage::audio;
    namespace r = jage::replication;
    a::link_components();
    jage::scene::link_builtin_components();
    jage::renderer::link_renderer_components();
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Options opts;
        opts.project = JAGE_FRAME_PROJECT;
        opts.headless = true;
        opts.window = false;
        opts.fixed_hz = 60;
        opts.audio_device = "offline";
        opts.frames = 0;
        pl::Host host(opts);
        JAGE_CHECK(game_frames(host, 1));
        jage::ecs::World* host_world = host.presented_world();
        JAGE_CHECK(host_world != nullptr && a::engine().running());
        if (host_world != nullptr && a::engine().running()) {
            std::vector<float> pcm;
            std::uint32_t tap_rate = 0, tap_ch = 0;
            std::string error;
            JAGE_CHECK(a::engine().start_tap([&](std::span<const float> s) { pcm.insert(pcm.end(), s.begin(), s.end()); }, tap_rate, tap_ch, error));
            const JageApi& api = jage::scripting::api();
            const std::uint64_t clip_a = api.audio_clip_create("host-dc", 7, 4800, 1, 48000, 0);
            const std::uint64_t clip_b = api.audio_clip_create("client-dc", 9, 4800, 1, 48000, 0);
            std::vector<float> pos_dc(4800, 0.5f), neg_dc(4800, -0.5f);
            JAGE_CHECK(clip_a != 0 && clip_b != 0);
            JAGE_CHECK(api.audio_clip_data(clip_a, 1, pos_dc.data(), 0, 4800) == 1);
            JAGE_CHECK(api.audio_clip_data(clip_b, 1, neg_dc.data(), 0, 4800) == 1);

            auto setup_audio = [&](jage::ecs::World& w, std::uint64_t asset_id) {
                const jage::ecs::Entity ears = w.create<jage::scene::Transform, jage::scene::LocalToWorld, a::AudioListener>();
                w.set<jage::scene::LocalToWorld>(ears, jage::scene::LocalToWorld{jage::scene::Mat4::identity()});
                const jage::ecs::Entity src = w.create<jage::scene::Transform, jage::scene::LocalToWorld, a::AudioSource>();
                w.set<jage::scene::LocalToWorld>(src, jage::scene::LocalToWorld{jage::scene::Mat4::identity()});
                a::AudioSource s{};
                s.clip.id = asset_id;
                s.loop = true;
                s.playing = true;
                s.play_on_awake = true;
                s.spatial_blend = 0.0f;
                s.volume = 1.0f;
                w.set<a::AudioSource>(src, s);
            };
            setup_audio(*host_world, api.audio_clip_asset(clip_a));
            for (int i = 0; i < 6; ++i) JAGE_CHECK(host.frame());
            JAGE_CHECK(host.presented_world() == host_world && a::listener_world() == host_world);

            jage::net::LoopbackHub hub(1u << 16);
            std::int64_t clock_ns = 1'000'000'000LL;
            auto make_session = [&](r::NetRole role, const char* name) {
                r::SessionOptions so;
                so.role = role;
                so.name = name;
                so.hz = 30;
                so.clock = [&] { return clock_ns; };
                return r::register_session(std::make_unique<r::Session>(std::move(so)));
            };
            const std::uint64_t server_id = make_session(r::NetRole::Server, "audio-srv");
            const std::uint64_t client_id = make_session(r::NetRole::Client, "audio-cli");
            r::Session* srv = r::find_session(server_id);
            r::Session* cli = r::find_session(client_id);
            JAGE_CHECK(srv != nullptr && cli != nullptr && srv->listen_loopback(hub, 61));
            const jage::net::Address srv_addr = jage::net::Address::local(61);
            const auto token = r::local_token(11, std::span<const jage::net::Address>(&srv_addr, 1));
            JAGE_CHECK(cli->connect(token, std::make_unique<jage::net::LoopbackLink>(hub, 62)));
            for (int i = 0; i < 40; ++i) {
                clock_ns += 33'333'333LL;
                srv->update(clock_ns);
                cli->update(clock_ns);
            }
            JAGE_CHECK(cli->transport_client()->state() == jage::net::ClientState::Connected);
            setup_audio(cli->world(), api.audio_clip_asset(clip_b));

            auto max_step_since = [&](std::size_t from) {
                float m = 0.0f;
                for (std::size_t i = from; i + tap_ch < pcm.size(); i += tap_ch) {
                    if (i < tap_ch) continue;
                    m = std::max(m, std::fabs(pcm[i] - pcm[i - tap_ch]));
                }
                return m;
            };

            const std::size_t before_cli = pcm.size();
            JAGE_CHECK(before_cli >= 256u * tap_ch);
            const float pre_sample = before_cli >= tap_ch ? pcm[before_cli - tap_ch] : 0.0f;
            JAGE_CHECK(pre_sample > 0.2f);

            // 1. Add an active screen camera to the connected client world: Host switches presentation and audio to client.
            const jage::ecs::Entity cam = cli->world().create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
            jage::renderer::Camera c{};
            c.main = true;
            cli->world().set<jage::renderer::Camera>(cam, c);
            for (int i = 0; i < 6; ++i) JAGE_CHECK(host.frame());
            JAGE_CHECK(host.presented_world() == &cli->world() && a::listener_world() == &cli->world());
            const float cli_sample = pcm[pcm.size() - tap_ch];
            const float step_to_cli = max_step_since(before_cli);
            JAGE_CHECK(cli_sample < -0.2f && step_to_cli < 0.05f);

            // 2. Explicit present_world(host_world): Host switches audio back to host without a click.
            const std::size_t before_host = pcm.size();
            pl::present_world(host_world);
            for (int i = 0; i < 6; ++i) JAGE_CHECK(host.frame());
            JAGE_CHECK(host.presented_world() == host_world && a::listener_world() == host_world);
            const float back_sample = pcm[pcm.size() - tap_ch];
            const float step_to_host = max_step_since(before_host);
            JAGE_CHECK(back_sample > 0.2f && step_to_host < 0.05f);

            // 3. Return to client, then destroy the client session: fallback to host still fades in without a click.
            pl::present_world(nullptr);
            for (int i = 0; i < 6; ++i) JAGE_CHECK(host.frame());
            JAGE_CHECK(host.presented_world() == &cli->world() && a::listener_world() == &cli->world());
            const std::size_t before_destroy = pcm.size();
            (void)r::destroy_session(client_id);
            for (int i = 0; i < 6; ++i) JAGE_CHECK(host.frame());
            JAGE_CHECK(host.presented_world() == host_world && a::listener_world() == host_world);
            const float after_destroy = pcm[pcm.size() - tap_ch];
            const float step_after_destroy = max_step_since(before_destroy);
            std::printf("    host audio switch: pre=%.3f cli=%.3f (step=%.4f) back=%.3f (step=%.4f) destroy=%.3f (step=%.4f)\n",
                        static_cast<double>(pre_sample), static_cast<double>(cli_sample), static_cast<double>(step_to_cli),
                        static_cast<double>(back_sample), static_cast<double>(step_to_host),
                        static_cast<double>(after_destroy), static_cast<double>(step_after_destroy));
            JAGE_CHECK(after_destroy > 0.2f && step_after_destroy < 0.05f);

            a::engine().stop_tap();
            api.audio_clip_release(clip_a);
            api.audio_clip_release(clip_b);
            (void)r::destroy_session(server_id);
        }
        close_run(host);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

JAGE_TEST(frame_host, deferred_screen_capture_and_photo_queues_are_bounded_and_fail_excess_at_once) {
    const pl::Options options = offscreen_options();
    const jage::test::TempDir photo_dir_tmp_4("jage-capture-bound-test", false);
    const std::string& photo_dir = photo_dir_tmp_4.path();
    (void)jage::platform::create_directories(photo_dir);
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const jage::ecs::Entity cam = world.create();
        jage::scene::Transform t{};
        t.position = {0.0f, 0.0f, 5.0f};
        world.set<jage::scene::Transform>(cam, t);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
        jage::renderer::Camera c{};
        c.main = true;
        c.fov = 60.0f;
        c.near_plane = 0.1f;
        c.far_plane = 50.0f;
        c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c.clear_color = {0.1f, 0.4f, 0.8f, 1.0f};
        world.set<jage::renderer::Camera>(cam, c);

        pl::Host host(options);
        std::string error;
        if (!host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            std::printf("    offscreen host attach skipped: %s\n", error.c_str());
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        jage::rhi::Device* dev = jage::scripting::bindings::bound_device();
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        // Warm up first-frame pipelines and environment textures before holding the graphics queue
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        dev->wait_idle();
        HeldGraphicsQueue held(*dev);
        if (!held.held()) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        std::vector<pl::capture::Event> stale;
        drain_capture_events(stale);
        const JageApi& api = jage::scripting::api();

        // Fill all 4 GPU readback slots across 2 held frames (HUD + scene slot each) without exceeding frames_in_flight (3)
        const std::uint64_t f1_sc = api.screen_capture_request();
        JAGE_CHECK(f1_sc != 0 && pl::capture::request_photo(jage::platform::join(photo_dir, "scene1.png"), false) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);

        const std::uint64_t f2_sc = api.screen_capture_request();
        JAGE_CHECK(f2_sc != 0 && pl::capture::request_photo(jage::platform::join(photo_dir, "scene2.png"), false) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);

        JAGE_CHECK(host.async_capture_buffer_count() == 4);
        if (!dev->memory_by_name().empty()) JAGE_CHECK(live_async_capture_buffers(dev) == 4);
        std::uint32_t w = 0, h = 0;
        void* data = nullptr;
        std::uint64_t bytes = 0;
        JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(f1_sc, &w, &h, &data, &bytes) == 0);
        JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(f2_sc, &w, &h, &data, &bytes) == 0);

        // Queue up to kMaxDeferredScreenCaptures (8); the 9th and C++ async excess fail immediately
        std::vector<std::uint64_t> deferred;
        for (std::size_t i = 0; i < jage::scripting::bindings::kMaxDeferredScreenCaptures; ++i) {
            const std::uint64_t id = api.screen_capture_request();
            JAGE_CHECK(id != 0);
            deferred.push_back(id);
        }
        const std::uint64_t excess_abi = api.screen_capture_request();
        const std::uint64_t excess_cpp = jage::scripting::bindings::request_screen_capture_async([](std::uint32_t, std::uint32_t, std::vector<std::uint8_t>) {});
        JAGE_CHECK(excess_abi == 0 && excess_cpp == 0);
        JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(excess_abi, &w, &h, &data, &bytes) == -1);
        std::uint64_t tex = 0;
        JAGE_CHECK(api.screen_capture_poll(excess_abi, &tex) == -1);

        // Intake photo queue also rejects excess with Busy while slots are full
        for (int i = 0; i < 8; ++i)
            JAGE_CHECK(pl::capture::request_photo(jage::platform::join(photo_dir, "def" + std::to_string(i) + ".png"), true) == pl::capture::Status::Ok);
        JAGE_CHECK(pl::capture::request_photo(jage::platform::join(photo_dir, "def-overflow.png"), true) == pl::capture::Status::Busy);
        // Frame 3 moves the 8 intake photos into host queued_photos while slots_left == 0 (frames_in_flight = 3)
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        // With queued_photos full (8) and slots still held, all deferred screen captures remain pending (not dropped)
        for (std::uint64_t id : deferred) JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(id, &w, &h, &data, &bytes) == 0);

        // Release held queue and verify in-flight + deferred captures drain cleanly with zero play GPU waits
        JAGE_CHECK(!held.let_go_early());
        held.release();
        std::vector<std::uint64_t> all_ids = {f1_sc, f2_sc};
        all_ids.insert(all_ids.end(), deferred.begin(), deferred.end());
        std::vector<int> states(all_ids.size(), 0);
        for (int f = 0; f < 24; ++f) {
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
            bool all_done = true;
            for (std::size_t i = 0; i < all_ids.size(); ++i) {
                if (states[i] != 0) continue;
                states[i] = api.screen_capture_poll_bytes_snapshot(all_ids[i], &w, &h, &data, &bytes);
                if (states[i] == 1) {
                    JAGE_CHECK(w == 64 && h == 64 && data != nullptr && bytes == 64u * 64u * 4u);
                    if (data != nullptr) api.memory_free(data);
                } else if (states[i] == 0) {
                    all_done = false;
                }
            }
            if (all_done) break;
        }
        for (int st : states) JAGE_CHECK(st == 1);
        JAGE_CHECK(host.report().play_gpu_waits == 0 && host.report().play_readback_waits == 0);
        pl::capture::wait_photos();
        drain_capture_events(stale);
    }
    jage::jobs::stop();
    (void)jage::platform::remove_directory(photo_dir);
}

// Four captures in flight park a photo in queued_photos; when a slot opens on the wall clock, picture_frame() sees it and draws its new glyphs whole.
JAGE_TEST(frame_host, a_deferred_photo_on_the_wall_clock_holds_new_glyphs) {
    const ClockGuard clocks;
    const pl::Options options = offscreen_options();
    const jage::test::TempDir photo_dir_tmp_5("jage-deferred-photo-glyphs", false);
    const std::string& photo_dir = photo_dir_tmp_5.path();
    (void)jage::platform::create_directories(photo_dir);
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const jage::ecs::Entity cam = world.create();
        jage::scene::Transform t{};
        t.position = {0.0f, 0.0f, 5.0f};
        world.set<jage::scene::Transform>(cam, t);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
        jage::renderer::Camera c{};
        c.main = true;
        c.fov = 60.0f;
        c.near_plane = 0.1f;
        c.far_plane = 50.0f;
        c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        world.set<jage::renderer::Camera>(cam, c);

        pl::Host host(options);
        if (!attach_offscreen(host, world, sim)) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        jage::rhi::Device* dev = jage::scripting::bindings::bound_device();
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        dev->wait_idle();
        HeldGraphicsQueue held(*dev);
        if (!held.held()) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        host.set_glyph_clock_wall(true);
        std::vector<pl::capture::Event> events;
        drain_capture_events(events);
        const JageApi& api = jage::scripting::api();

        // Fill all 4 GPU readback slots across 2 held frames
        const std::uint64_t f1_sc = api.screen_capture_request();
        JAGE_CHECK(f1_sc != 0 && pl::capture::request_photo(jage::platform::join(photo_dir, "s1.png"), false) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);

        const std::uint64_t f2_sc = api.screen_capture_request();
        JAGE_CHECK(f2_sc != 0 && pl::capture::request_photo(jage::platform::join(photo_dir, "s2.png"), false) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        JAGE_CHECK(host.async_capture_buffer_count() == 4);

        // Park one HUD photo in queued_photos while all 4 slots are busy so capture::photo_requested() becomes false
        const std::string target_photo = jage::platform::join(photo_dir, "deferred-text.png");
        JAGE_CHECK(pl::capture::request_photo(target_photo, true) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        JAGE_CHECK(!pl::capture::photo_requested());

        // Hold background glyph jobs so the new Han glyphs can only draw if picture_frame() sees the deferred photo in queued_photos
        jage::scripting::bindings::hold_ui_glyph_jobs(true);
        std::string chars;
        for (char32_t cp = 0x9E00; cp < 0x9E14; ++cp) jage::text::utf8_append(chars, cp);
        const std::string markup = R"(<UI><Label text=")" + chars + R"(" style="color: #ffffff; font-size: 16px; white-space: normal;"/></UI>)";
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);

        JAGE_CHECK(!held.let_go_early());
        held.release();
        dev->wait_idle();
        const std::uint64_t pics_before = jage::scripting::bindings::ui_glyph_stats().rasterised_for_pictures;
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        jage::scripting::bindings::hold_ui_glyph_jobs(false);
        const jage::scripting::bindings::UiTexts texts = jage::scripting::bindings::ui_texts();
        const std::uint64_t pics_after = jage::scripting::bindings::ui_glyph_stats().rasterised_for_pictures;
        const std::size_t pending_after = jage::scripting::bindings::ui_glyphs_pending();
        std::printf("    deferred photo on wall clock: for_pictures %llu, texts %zu (waiting %zu), pending %zu\n",
                    static_cast<unsigned long long>(pics_after - pics_before), texts.painted, texts.waiting, pending_after);
        JAGE_CHECK(pics_after - pics_before >= 20 && texts.painted >= 1 && texts.waiting == 0 && pending_after == 0);

        // Drain the deferred photo readback and verify the written PNG holds bright text pixels over the black clear
        for (int f = 0; f < 8; ++f) {
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
        }
        dev->wait_idle();
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        pl::capture::wait_photos();

        std::vector<std::uint8_t> png_bytes;
        JAGE_CHECK(jage::platform::read_file(target_photo, png_bytes));
        jage::assets::Image decoded;
        std::string decode_err;
        JAGE_CHECK(jage::assets::decode_png(png_bytes, decoded, decode_err));
        JAGE_CHECK(decoded.width == 64 && decoded.height == 64 && decoded.pixels.size() == 64u * 64u * 4u);
        std::size_t bright = 0;
        for (std::size_t i = 0; i + 3 < decoded.pixels.size(); i += 4)
            if (decoded.pixels[i] > 64 || decoded.pixels[i + 1] > 64 || decoded.pixels[i + 2] > 64) ++bright;
        std::printf("    deferred photo PNG bright text pixels: %zu\n", bright);
        JAGE_CHECK(bright > 0);

        host.set_glyph_clock_wall(false);
        api.ui_document_destroy(doc);
        drain_capture_events(events);
    }
    jage::jobs::stop();
    (void)jage::platform::remove_directory(photo_dir);
}

JAGE_TEST(frame_host, device_loss_or_refused_submit_fails_pending_captures_and_releases_readback_buffers) {
    const pl::Options options = offscreen_options();
    const jage::test::TempDir photo_dir_tmp_6("jage-capture-loss-test", false);
    const std::string& photo_dir = photo_dir_tmp_6.path();
    (void)jage::platform::create_directories(photo_dir);
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        jage::renderer::link_renderer_components();
        const jage::ecs::Entity cam = world.create();
        jage::scene::Transform t{};
        t.position = {0.0f, 0.0f, 5.0f};
        world.set<jage::scene::Transform>(cam, t);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
        jage::renderer::Camera c{};
        c.main = true;
        c.fov = 60.0f;
        c.near_plane = 0.1f;
        c.far_plane = 50.0f;
        c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c.clear_color = {0.2f, 0.3f, 0.6f, 1.0f};
        world.set<jage::renderer::Camera>(cam, c);

        pl::Host host(options);
        std::string error;
        if (!host.attach(world, sim, JAGE_FRAME_PROJECT, nullptr, error)) {
            std::printf("    offscreen host attach skipped: %s\n", error.c_str());
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        jage::rhi::Device* dev = jage::scripting::bindings::bound_device();
        JAGE_CHECK(dev != nullptr);
        [[maybe_unused]] const jage::rhi::Backend backend = dev != nullptr ? dev->capabilities().backend : jage::rhi::Backend::Null;
        const bool can_fault =
#if defined(__APPLE__)
            backend == jage::rhi::Backend::Metal ||
#endif
#if defined(_WIN32)
            backend == jage::rhi::Backend::D3D12 ||
#endif
            false;
        if (!can_fault) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        // Warm up first-frame pipelines and environment textures before holding the graphics queue
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        dev->wait_idle();
        HeldGraphicsQueue held(*dev);
        if (!held.held()) {
            jage::jobs::stop();
            (void)jage::platform::remove_directory(photo_dir);
            return;
        }
        std::vector<pl::capture::Event> events;
        drain_capture_events(events);
        events.clear();
        const JageApi& api = jage::scripting::api();

        // Frame 1: one in-flight screen capture, one C++ callback capture, and one HUD photo held on the GPU
        bool cb_called = false;
        std::uint32_t cb_w = 999, cb_h = 999;
        std::vector<std::uint8_t> cb_rgba;
        const std::uint64_t sc_flight = api.screen_capture_request();
        const std::uint64_t cb_flight = jage::scripting::bindings::request_screen_capture_async(
            [&](std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t> rgba) {
                cb_called = true;
                cb_w = w;
                cb_h = h;
                cb_rgba = std::move(rgba);
            });
        const std::string p_flight = jage::platform::join(photo_dir, "in-flight.png");
        JAGE_CHECK(sc_flight != 0 && cb_flight != 0 && pl::capture::request_photo(p_flight, true) == pl::capture::Status::Ok);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        JAGE_CHECK(host.async_capture_buffer_count() >= 1);
        if (!dev->memory_by_name().empty()) JAGE_CHECK(live_async_capture_buffers(dev) >= 1);

        // Queue a deferred screen capture and photo before triggering the lost-device / refused-submit fault
        const std::uint64_t sc_deferred = api.screen_capture_request();
        const std::string p_deferred = jage::platform::join(photo_dir, "deferred.png");
        JAGE_CHECK(sc_deferred != 0 && pl::capture::request_photo(p_deferred, true) == pl::capture::Status::Ok);

#if defined(__APPLE__)
        if (backend == jage::rhi::Backend::Metal) jage::rhi::metal_faults::refuse_submits(4);
#endif
#if defined(_WIN32)
        if (backend == jage::rhi::Backend::D3D12) jage::rhi::d3d12_faults::remove_at_submit(1);
#endif
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);
        jage::scripting::bindings::frame(1.0f / 60.0f);
        host.present(1.0f / 60.0f);

        JAGE_CHECK(!held.let_go_early());
        held.release();
#if defined(__APPLE__)
        if (backend == jage::rhi::Backend::Metal) jage::rhi::metal_faults::refuse_submits(0);
#endif
#if defined(_WIN32)
        if (backend == jage::rhi::Backend::D3D12) jage::rhi::d3d12_faults::remove_at_submit(0);
#endif

        // Every pending capture fails to the caller and all pooled readback buffers are released
        std::uint32_t w = 0, h = 0;
        void* data = nullptr;
        std::uint64_t bytes = 0;
        JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(sc_flight, &w, &h, &data, &bytes) == -1);
        JAGE_CHECK(api.screen_capture_poll_bytes_snapshot(sc_deferred, &w, &h, &data, &bytes) == -1);
        JAGE_CHECK(cb_called && cb_w == 0 && cb_h == 0 && cb_rgba.empty());
        JAGE_CHECK(host.async_capture_buffer_count() == 0);
        if (!dev->memory_by_name().empty()) JAGE_CHECK(live_async_capture_buffers(dev) == 0);
        JAGE_CHECK(api.screen_capture_request() == 0);
        drain_capture_events(events);
        int failed_photos = 0;
        for (const pl::capture::Event& e : events)
            if (e.kind == pl::capture::EventKind::PhotoFailed && (e.path == p_flight || e.path == p_deferred)) ++failed_photos;
        JAGE_CHECK(failed_photos == 2);
    }
    jage::jobs::stop();
    (void)jage::platform::remove_directory(photo_dir);
}

namespace {
// The errors of the schema's read check: a lookup on a thread that may race a change (manual 03, "Reading definitions").
struct ReadCheckCount {
    std::atomic<int> unscoped{0}, moved{0};
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    ReadCheckCount() {
        before = jage::core::diagnostic_sink(&before_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* self = static_cast<ReadCheckCount*>(u);
            if (d.message.find("ownership moved while the previous owner") != std::string::npos) self->moved.fetch_add(1);
            if (d.message.find("outside a read scope") != std::string::npos) {
                self->unscoped.fetch_add(1);
                std::printf("    read check: %.*s\n", static_cast<int>(d.message.size()), d.message.data());
            }
            if (self->before != nullptr) self->before(d, self->before_user);
        }, this);
    }
    ~ReadCheckCount() { jage::core::replace_diagnostic_sink(before, before_user); }
    ReadCheckCount(const ReadCheckCount&) = delete;
    ReadCheckCount& operator=(const ReadCheckCount&) = delete;
};
// A changed definition of `t`: its first number field's upper bound toggled, the layout as it was.
bool changed_definition(const jage::schema::Type& t, int round, jage::schema::Type& out) {
    for (std::size_t i = 0; i < t.fields.size(); ++i) {
        const jage::schema::Kind k = t.fields[i].kind;
        if (k != jage::schema::Kind::F32 && k != jage::schema::Kind::F64 && k != jage::schema::Kind::I32 && k != jage::schema::Kind::U32) continue;
        out = t;
        out.fields[i].has_max = round % 2 == 0;
        out.fields[i].max = 1.0e9 + round;
        return true;
    }
    return false;
}
}  // namespace

// The render thread records frame N of the renderer's test scene (every feature it draws) while the owner applies a changed
// definition of every engine component type between frames: no sanitizer report, and the read check names no unscoped lookup.
JAGE_TEST(render_churn, the_render_thread_reads_no_definition_the_owner_changes_between_frames) {
    // the pipelined frames draw: without a device they cannot run
    if (!jage::test::require_native_backend("player.render_churn's pipelined frames")) return;
    const ClockGuard clocks;
    jage::jobs::start();
    {
        pl::Options o = offscreen_options();
        o.project = JAGE_FRAME_PROJECT;
        o.pipelined = true;
        o.test_scene = true;
        o.width = 320;
        o.height = 180;
        pl::Host host(o);
        std::string error;
        if (!host.start(error)) {
            std::printf("    no offscreen start: %s\n", error.c_str());
            jage::jobs::stop();
            return;
        }
        const ReadCheckCount checks;
        // the loader owns the schema while it boots (host.cpp load()); the main thread takes it back when the load is in (loading_frame)
        int loading = 0;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); !jage::schema::is_owner_thread() && deadline.open(); ++loading) {
            (void)host.frame();
            jage::platform::sleep_ns(1'000'000);
        }
        JAGE_CHECK(jage::schema::is_owner_thread());
        std::vector<std::string> names;
        {
            const jage::schema::ReadScope read("render-churn");
            for (const jage::schema::Type* t : jage::schema::types())
                if (t->is_component && t->module.empty() && !t->internal && !t->fields.empty()) names.emplace_back(t->name);
        }
        int frames = 0, changes = 0;
        bool running = true, owner_kept = true;
        const auto revision_of = [](std::string_view n) {
            const jage::schema::ReadScope read("render-churn");
            const jage::schema::Type* t = jage::schema::find_type(n);
            return t != nullptr ? t->revision : 0;
        };
        const std::uint64_t mesh_before = revision_of("MeshRenderer");
        for (int round = 0; round < 30 && running; ++round) {
            running = host.frame();
            ++frames;
            owner_kept = owner_kept && jage::schema::is_owner_thread();  // play never hands the schema to the render thread
            for (const std::string& n : names) {
                jage::schema::Type next;
                {
                    const jage::schema::ReadScope read("render-churn");
                    const jage::schema::Type* t = jage::schema::find_type(n);
                    if (t == nullptr || !changed_definition(*t, round, next)) continue;
                }
                if (jage::schema::register_type(std::move(next))) ++changes;
            }
        }
        const std::uint64_t mesh_applied = revision_of("MeshRenderer") - mesh_before;
        std::printf("    after %d loading frames, the test scene over %d pipelined frames: the main thread kept the schema %s; %d changed definitions of %zu engine"
                    " component types registered between frames, MeshRenderer's applied %llu times; %d unscoped reads, %d ownership moves over a scope\n", loading, frames,
                    owner_kept ? "yes" : "no", changes, names.size(), static_cast<unsigned long long>(mesh_applied), checks.unscoped.load(), checks.moved.load());
        JAGE_CHECK(running && frames == 30 && owner_kept && changes > 0 && mesh_applied == 30 && checks.unscoped.load() == 0 && checks.moved.load() == 0);
    }
    jage::jobs::stop();
}

// The glyph sync in the player's own order (the sync after the gate opened the device frame, fonts loaded): a label of new glyphs completes
// on the wall glyph clock beside a 2921x1392 sheet repainted every frame, which is copied once a frame and never holds the glyphs back.
JAGE_TEST(frame_host, a_label_completes_beside_a_sheet_repainted_every_frame) {
    const ClockGuard clocks;
    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        pl::Host host(offscreen_options());
        if (!attach_offscreen(host, world, sim)) { jage::jobs::stop(); return; }
        const JageApi& api = jage::scripting::api();
        constexpr std::uint32_t kW = 2921, kH = 1392;
        std::string label = hundred_new_glyphs(0x9E00);
        label = R"(<UI><Image name="chart" style="width: 32px; height: 32px"/>)" + label.substr(4);
        const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
        JAGE_CHECK(doc != 0 && api.ui_document_load(doc, label.data(), static_cast<std::uint32_t>(label.size())) == 1);
        std::uint64_t chart = 0;
        (void)api.ui_element_query(api.ui_document_root(doc), "#chart", 6, &chart, 1);
        const std::uint64_t sheet = api.texture_create("chart", 5, kW, kH, JAGE_TEXTURE_RGBA8, 1, 0);
        api.ui_element_set_image(chart, sheet);
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kW) * kH * 4, 255);
        jage::scripting::bindings::set_ui_glyph_clock(true);
        const std::uint64_t copies_before = jage::scripting::bindings::ui_image_stats().image_copies, glyphs_before = glyphs_made();
        int frames = 0;
        std::size_t waiting = 1, pending = 1;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); (waiting != 0 || pending != 0 || frames < 10) && deadline.open(); ++frames) {
            pixels[0] = static_cast<std::uint8_t>(frames);  // a repaint every frame
            (void)api.texture_pixels(sheet, 1, 0, 0, kW, kH, pixels.data(), JAGE_PIXELS_COLOR32);
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
            waiting = jage::scripting::bindings::ui_texts().waiting;
            pending = jage::scripting::bindings::ui_glyphs_pending();
            if (waiting != 0 || pending != 0) jage::platform::sleep_ns(2'000'000);
        }
        const std::uint64_t copies = jage::scripting::bindings::ui_image_stats().image_copies - copies_before;
        jage::scripting::bindings::set_ui_glyph_clock(false);
        std::printf("    beside the sheet repainted every frame: %llu glyphs made, the label whole after %d frames (waiting %zu, pending %zu), %llu copies\n",
                    static_cast<unsigned long long>(glyphs_made() - glyphs_before), frames, waiting, pending, static_cast<unsigned long long>(copies));
        JAGE_CHECK(glyphs_made() - glyphs_before > 0 && waiting == 0 && pending == 0 && copies == static_cast<std::uint64_t>(frames));
        api.texture_destroy(sheet);
        api.ui_document_destroy(doc);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, async_prefab_render_thread_upload_and_concurrent_script_reads_are_race_free) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace rn = jage::renderer;
    namespace sc = jage::scene;
    {
        jage::rhi::DeviceDesc dd;
        dd.name = "jage-async-prefab-tsan-check";
        auto dev = jage::rhi::create_device(dd);
        if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    }
    const jage::test::TempDir folder_tmp_ap("frame-host-async-prefab-tsan");
    const std::string& folder = folder_tmp_ap.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "AsyncPrefabTsan", error));
    const std::string assets_dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")));
    auto make_png = [](std::uint32_t side, std::uint8_t seed) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint32_t y = 0; y < side; ++y) {
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * side + x) * 4;
                img.pixels[i + 0] = static_cast<std::uint8_t>((x * 5 + seed) & 255);
                img.pixels[i + 1] = static_cast<std::uint8_t>((y * 7 + seed) & 255);
                img.pixels[i + 2] = 192;
                img.pixels[i + 3] = 255;
            }
        }
        return as::encode_png(img);
    };
    as::Model model;
    for (int i = 0; i < 4; ++i) {
        as::MeshPrimitive prim;
        prim.name = "hull" + std::to_string(i);
        const float ox = static_cast<float>(i) * 2.5f - 3.75f;
        prim.positions = {{ox - 1, -1, 0}, {ox + 1, -1, 0}, {ox + 1, 1, 0}, {ox - 1, 1, 0}};
        prim.normals.assign(4, as::Vec3{0, 0, 1});
        prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        prim.indices = {0, 1, 2, 0, 2, 3};
        prim.material = i;
        prim.bounds_min = {ox - 1, -1, 0};
        prim.bounds_max = {ox + 1, 1, 0};
        as::generate_tangents(prim);
        model.meshes.push_back(as::MeshData{prim.name, {prim}});
        model.nodes.push_back(as::NodeData{prim.name, -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, i, -1});
        model.roots.push_back(i);
        model.images.push_back("embedded:" + std::to_string(i));
        model.embedded_images.push_back(make_png(256, static_cast<std::uint8_t>(17 * (i + 1))));
        as::MaterialData md;
        md.name = "HullMat" + std::to_string(i);
        md.base_color = {0.2f * static_cast<float>(i + 1), 0.4f, 0.7f, 1.0f};
        md.base_color_texture.image = "embedded:" + std::to_string(i);
        model.materials.push_back(md);
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "models/ship.glb"), as::save_glb(model)));

    jage::jobs::start();
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    std::array<std::uint64_t, 4> mesh_ids{};
    std::array<std::uint64_t, 4> mat_ids{};
    {
        as::Database db(folder);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        const auto mrec = db.find_path("models/ship.glb");
        JAGE_CHECK(mrec != nullptr);
        if (mrec == nullptr) { jage::jobs::stop(); (void)p::remove_directory(folder); return; }
        std::array<std::string, 4> mesh_hex{}, mat_hex{};
        for (const as::SubAsset& s : mrec->subassets) {
            for (std::size_t i = 0; i < 4; ++i) {
                if (s.name == "mesh:hull" + std::to_string(i)) { mesh_ids[i] = s.id.value; mesh_hex[i] = s.id.str(); }
                if (s.name == "material:HullMat" + std::to_string(i)) { mat_ids[i] = s.id.value; mat_hex[i] = s.id.str(); }
            }
        }
        for (std::size_t i = 0; i < 4; ++i) JAGE_CHECK(mesh_ids[i] != 0 && mat_ids[i] != 0);

        // Save a minimal boot scene with a main camera and a prefab referencing all 4 meshes and materials.
        sc::Document main_doc;
        {
            jage::core::json::Object tr;
            tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{
                jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(8.0)}));
            jage::core::json::Object cam;
            cam.emplace_back("main", jage::core::json::Value(true));
            auto& o = main_doc.create("camera", sc::LocalId{});
            o.components["Transform"] = jage::core::json::Value(std::move(tr));
            o.components["Camera"] = jage::core::json::Value(std::move(cam));
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(main_doc.save(scene_dir(project, "main"), issues));

        sc::Document prefab_doc;
        sc::LocalId root_id{};
        for (std::size_t i = 0; i < 4; ++i) {
            jage::core::json::Object mr;
            mr.emplace_back("mesh", jage::core::json::Value(mesh_hex[i]));
            mr.emplace_back("material", jage::core::json::Value(mat_hex[i]));
            auto& o = prefab_doc.create("hull_" + std::to_string(i), i == 0 ? sc::LocalId{} : root_id);
            if (i == 0) root_id = o.id;
            o.components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        }
        JAGE_CHECK(project.add_document("ship", "prefab") && project.save(error));
        JAGE_CHECK(prefab_doc.save(scene_dir(project, "ship"), issues));
        const std::vector<rn::DerivedTexturePlan> plans = rn::document_texture_plans(db, prefab_doc, "desktop");
        JAGE_CHECK(plans.size() == 4);
        const rn::PrederiveResult pre = rn::prederive_textures(db.derivations(), plans);
        JAGE_CHECK(pre.failed == 0);
    }

    struct ProbeState {
        const JageApi* api = nullptr;
        std::array<std::uint64_t, 4> mesh_ids{};
        std::array<std::uint64_t, 4> mat_ids{};
        std::uint64_t spawned = 0;
        std::uint64_t instanced_mat = 0;
        std::uint64_t frames = 0;
        std::uint64_t concurrent_reads = 0;
        std::uint64_t ready_frames = 0;
        bool saw_not_ready = false;
        bool became_ready = false;
    };
    static ProbeState* g_probe = nullptr;
    ProbeState state;
    state.mesh_ids = mesh_ids;
    state.mat_ids = mat_ids;
    g_probe = &state;

    auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_probe->api = api;
        JageSystemDesc sd{};
        sd.name = "test.async_prefab_tsan_probe";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.user = g_probe;
        sd.main = [](JageWorld* w, const JageTick*, void* u) {
            auto* st = static_cast<ProbeState*>(u);
            ++st->frames;
            if (st->spawned == 0) {
                const std::uint64_t h = st->api->prefab_handle("prefabs/ship", 12);
                if (h != 0) st->spawned = st->api->entity_instantiate(w, h);
                if (st->spawned != 0 && st->api->entity_visual_ready(w, st->spawned) == 0) st->saw_not_ready = true;
            }
            if (st->spawned == 0) return;
            // Concurrent main-thread reads while the render thread runs StreamedAssets::upload on the previous frame.
            const std::int32_t ready = st->api->entity_visual_ready(w, st->spawned);
            for (std::size_t i = 0; i < 4; ++i) {
                (void)st->api->material_get_queue(st->mat_ids[i]);
                float color[4]{};
                (void)st->api->material_get(st->mat_ids[i], JAGE_MATERIAL_COLOR, "_BaseColor", 10, color);
                JageMeshInfo mi{};
                (void)st->api->mesh_info(st->mesh_ids[i], &mi);
                ++st->concurrent_reads;
            }
            if (st->instanced_mat == 0 && st->frames >= 2) st->instanced_mat = st->api->material_instance(w, st->spawned);
            if (st->frames >= 2) {
                const std::size_t idx = static_cast<std::size_t>((st->frames - 2) % 4);
                JageDrawParams dp{};
                dp.mesh = st->mesh_ids[idx];
                dp.material = st->mat_ids[idx];
                dp.layers = 1u;
                const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                st->api->draw_mesh(&dp, identity, 1, nullptr);
            }
            if (ready == 1) {
                st->became_ready = true;
                ++st->ready_frames;
            } else {
                st->saw_not_ready = true;
            }
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };

    pl::Options options;
    options.project = folder;
    options.static_name = "async_prefab_tsan";
    options.static_entry = +entry_fn;
    options.window = false;
    options.headless = false;
    options.pipelined = true;
    options.fixed_hz = 0;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    options.frames = 0;

    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (state.ready_frames < 4 && deadline.open()) {
            if (!game.frame()) break;
            p::sleep_ns(2'000'000);
        }
        close_run(game);
        const pl::Report& rep = game.report();
        JAGE_CHECK(rep.failure.empty() && rep.exit_code == 0);
        JAGE_CHECK(state.spawned != 0 && state.instanced_mat != 0);
        JAGE_CHECK(state.became_ready && state.ready_frames >= 4 && state.concurrent_reads >= 16);
        JAGE_CHECK(rep.play_prefab_binds_async >= 1 && rep.play_prefab_upload_frames >= 1);
        JAGE_CHECK(rep.play_mips_built == 0);
    }
    pl::startup::end_run();
    g_probe = nullptr;
    jage::jobs::stop();
    (void)p::remove_directory(folder);
}

// A thousand renderers entering in one frame wait for the instance store's budget, here 64 KiB, over frames on the
// wall clock or with --async-loads. The default fixed run takes them all in one frame.
JAGE_TEST(frame_host, the_instance_store_is_bounded_on_the_wall_clock_and_not_on_a_fixed_clock) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    {
        jage::rhi::DeviceDesc dd;
        dd.name = "jage-store-bound-check";
        auto dev = jage::rhi::create_device(dd);
        if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    }
    const jage::test::TempDir folder_tmp_sb("frame-host-store-bound");
    const std::string& folder = folder_tmp_sb.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "StoreBound", error));
    JAGE_CHECK(p::create_directories(p::join(folder, "assets/models")));
    as::Model model;
    as::MeshPrimitive prim;
    prim.name = "tile";
    prim.positions = {{-0.1f, -0.1f, 0}, {0.1f, -0.1f, 0}, {0.1f, 0.1f, 0}, {-0.1f, 0.1f, 0}};
    prim.normals.assign(4, as::Vec3{0, 0, 1});
    prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    prim.indices = {0, 1, 2, 0, 2, 3};
    prim.material = 0;
    prim.bounds_min = {-0.1f, -0.1f, 0};
    prim.bounds_max = {0.1f, 0.1f, 0};
    as::generate_tangents(prim);
    model.meshes.push_back(as::MeshData{prim.name, {prim}});
    model.nodes.push_back(as::NodeData{prim.name, -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    model.roots.push_back(0);
    as::MaterialData md;
    md.name = "TileMat";
    md.base_color = {0.8f, 0.5f, 0.2f, 1.0f};
    model.materials.push_back(md);
    JAGE_CHECK(p::write_file(p::join(folder, "assets/models/tile.glb"), as::save_glb(model)));
    std::uint64_t tile_assets[2] = {0, 0};
    jage::jobs::start();
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    {
        as::Database db(folder);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        const auto mrec = db.find_path("models/tile.glb");
        JAGE_CHECK(mrec != nullptr);
        if (mrec == nullptr) { jage::jobs::stop(); (void)p::remove_directory(folder); return; }
        std::string mesh_hex, mat_hex;
        for (const as::SubAsset& s : mrec->subassets) {
            if (s.name == "mesh:tile") { mesh_hex = s.id.str(); tile_assets[0] = s.id.value; }
            if (s.name == "material:TileMat") { mat_hex = s.id.str(); tile_assets[1] = s.id.value; }
        }
        JAGE_CHECK(!mesh_hex.empty() && !mat_hex.empty());
        sc::Document main_doc;
        {
            jage::core::json::Object tr;
            tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(8.0)}));
            jage::core::json::Object cam;
            cam.emplace_back("main", jage::core::json::Value(true));
            auto& o = main_doc.create("camera", sc::LocalId{});
            o.components["Transform"] = jage::core::json::Value(std::move(tr));
            o.components["Camera"] = jage::core::json::Value(std::move(cam));
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(main_doc.save(scene_dir(project, "main"), issues));
        sc::Document prefab_doc;
        jage::core::json::Object mr;
        mr.emplace_back("mesh", jage::core::json::Value(mesh_hex));
        mr.emplace_back("material", jage::core::json::Value(mat_hex));
        auto& tile = prefab_doc.create("tile", sc::LocalId{});
        tile.components["Transform"] = jage::core::json::Value(jage::core::json::Object{});
        tile.components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        JAGE_CHECK(project.add_document("tile", "prefab") && project.save(error));
        JAGE_CHECK(prefab_doc.save(scene_dir(project, "tile"), issues));
    }
    struct Spawner {
        const JageApi* api = nullptr;
        const std::uint64_t* assets = nullptr;
        std::uint64_t frames = 0, spawned = 0, group = 0;
        std::uint32_t pending_at_call = 0, failed = 0;
        bool playing = false;  // set by the test once the host's play began
    };
    static Spawner* g_spawner = nullptr;
    // the most records a frame of play held back for the store's budget (the report's play.store_waiting_peak)
    std::uint64_t frames_waiting = 0;
    const auto script = p::join(folder, "input.json");
    JAGE_CHECK(p::write_text(script, R"([{"frame": 2, "key": "Enter"}])"));
    const auto run = [&](std::uint32_t fixed_hz, bool async_loads = false) -> std::uint64_t {
        const bool beside = fixed_hz == 0 || async_loads;
        std::uint64_t peak = 0;
        Spawner spawner;
        spawner.assets = tile_assets;
        g_spawner = &spawner;
        auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
            g_spawner->api = api;
            JageSystemDesc sd{};
            sd.name = "test.store_bound_spawner";
            sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
            sd.user = g_spawner;
            sd.main = [](JageWorld* w, const JageTick*, void* u) {
                auto* st = static_cast<Spawner*>(u);
                // in play, so the batch enters in frames the report counts
                ++st->frames;
                if (!st->playing || st->spawned != 0) return;
                // the tile's mesh and material bound first: on the wall clock they bind off the frame and the renderers would enter only after it
                if (st->group == 0) {
                    st->group = st->api->assets_bind(st->assets, 2);
                    st->pending_at_call = st->api->assets_bind_state(st->group, &st->failed);
                }
                if (st->api->assets_bind_state(st->group, &st->failed) != 0) return;
                st->api->assets_bind_release(st->group);
                const std::uint64_t h = st->api->prefab_handle("prefabs/tile", 12);
                for (int i = 0; h != 0 && i < 1000; ++i) st->spawned += st->api->entity_instantiate(w, h) != 0 ? 1u : 0u;
            };
            return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
        };
        pl::Options options;
        options.project = folder;
        options.static_name = "store_bound";
        options.static_entry = +entry_fn;
        options.window = false;
        options.headless = false;
        options.pipelined = true;
        options.fixed_hz = fixed_hz;
        options.width = 64;
        options.height = 64;
        options.splash = pl::SplashMode::Off;
        options.prewarm = false;
        options.audio_device = "none";
        options.store_upload_bytes = std::uint64_t{64} << 10;
        if (fixed_hz != 0) options.input = script;
        if (async_loads) {
            const std::string_view args[] = {"--async-loads"};
            bool consumed = false;
            std::size_t i = 0;
            JAGE_CHECK(pl::detail::parse_option(args, i, options, consumed, error) && consumed);
        }
        pl::startup::begin_run();
        // the off-frame reads wait past the first 90 frames of play, longer than a spawn and the 60 frames after it
        jage::renderer::StreamedAssets::hold_reads(beside);
        {
            pl::Host game(options);
            // the game's frames begin once the boot load is in: run until the spawn and 60 frames after it
            std::uint64_t after = 0;
            for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && after < 60;) {
                if (!game.frame()) break;
                spawner.playing = game.report().play_frames >= 3;
                if (game.report().play_frames >= 90) jage::renderer::StreamedAssets::hold_reads(false);
                if (spawner.spawned != 0) ++after;
                p::sleep_ns(2'000'000);
            }
            jage::renderer::StreamedAssets::hold_reads(false);
            close_run(game);
            JAGE_CHECK(game.report().failure.empty());
            JAGE_CHECK(fixed_hz == 0 || game.report().input_steps > 0);
            const auto report = pl::detail::report_json(game.report());
            const auto* loads = report.find("loads");
            JAGE_CHECK(async_loads ? loads && loads->as_string() == "as in play" : !loads);
            peak = game.report().play_store_waiting_peak;
            frames_waiting = game.report().play_store_waiting_frames;
        }
        pl::startup::end_run();
        g_spawner = nullptr;
        std::printf("    %s clock: %llu frames of the system, %llu spawned\n", fixed_hz != 0 ? "fixed" : "wall", static_cast<unsigned long long>(spawner.frames), static_cast<unsigned long long>(spawner.spawned));
        std::printf("    %u Hz, async loads %d, pending at bind %u, failed %u\n", fixed_hz, async_loads ? 1 : 0, spawner.pending_at_call, spawner.failed);
        JAGE_CHECK(spawner.spawned == 1000 && spawner.failed == 0);
        JAGE_CHECK(beside ? spawner.pending_at_call > 0 : spawner.pending_at_call == 0);
        return peak;
    };
    const std::uint64_t wall = run(0);
    const std::uint64_t wall_frames = frames_waiting;
    const std::uint64_t fixed = run(50);
    std::printf("    1000 renderers entering under 64 KiB a frame: store_waiting peak %llu over %llu frames on the wall clock, %llu over %llu on a fixed 50 Hz clock\n",
                static_cast<unsigned long long>(wall), static_cast<unsigned long long>(wall_frames), static_cast<unsigned long long>(fixed), static_cast<unsigned long long>(frames_waiting));
    JAGE_CHECK(wall > 0 && fixed == 0);
    JAGE_CHECK(run(50, true) > 0);
    jage::jobs::stop();
    (void)p::remove_directory(folder);
}

JAGE_TEST(frame_host, a_thousand_assets_bind_under_a_held_splash_with_expensive_frames) {
    const ClockGuard clocks;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    {
        const auto device = jage::test::try_create_native_device("held-splash-bind", true);
        if (!jage::test::require_graphics_device(device != nullptr, "held splash bind")) return;
    }
    const jage::test::TempDir dir("held-splash-bind", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, 16};
    spec.render = {JAGE_CHUNK_MODEL, JAGE_CHUNK_PICTURE};
    spec.render_copies = 500;
    sc::WorldReport palette;
    std::string error;
    const bool made = sc::generate_synthetic_world(dir.path(), spec, palette, error);
    JAGE_CHECK(made && palette.meshes.size() == 500 && palette.materials.size() == 500);
    if (!made) return;
    jage::jobs::start();
    {
        jage::assets::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    struct Bind {
        const JageApi* api = nullptr;
        std::vector<std::uint64_t> ids;
        std::uint64_t group = 0;
        std::int64_t start = 0, end = 0;
        std::uint32_t frames = 0, failed = 0;
        bool ready = false, hidden = true;
    } bind;
    bind.ids = palette.meshes;
    bind.ids.insert(bind.ids.end(), palette.materials.begin(), palette.materials.end());
    static Bind* current = nullptr;
    current = &bind;
    pl::Options options;
    options.project = dir.path();
    options.static_name = "splash_bind";
    options.static_entry = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        current->api = api;
        api->app_hold_splash(120);
        JageSystemDesc sd{};
        sd.name = "test.splash_bind";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.main = [](JageWorld*, const JageTick*, void*) {
            Bind& state = *current;
            if (!state.ready || state.end != 0) return;
            state.hidden = state.hidden && state.api->app_hidden() != 0;
            if (state.group == 0) {
                jage::core::reset();
                state.start = p::monotonic_ns();
                state.group = state.api->assets_bind(state.ids.data(), static_cast<std::uint32_t>(state.ids.size()));
            }
            if (state.api->assets_bind_state(state.group, &state.failed) != 0) {
                ++state.frames;
                p::sleep_ns(35'000'000);
                return;
            }
            state.end = p::monotonic_ns();
            state.api->assets_bind_release(state.group);
            state.api->app_release_splash();
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };
    options.window = false;
    options.headless = false;
    options.fixed_hz = 0;
    options.width = options.height = 64;
    options.splash = pl::SplashMode::On;
    options.prewarm = false;
    options.audio_device = "none";
    pl::startup::begin_run();
    {
        pl::Host game(options);
        std::int64_t logos = 0;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && bind.end == 0;) {
            if (!game.frame()) break;
            if (game.report().logos_frame == 0) continue;
            if (logos == 0) logos = p::monotonic_ns();
            bind.ready = p::monotonic_ns() - logos >= 1'000'000'000;
        }
        JAGE_CHECK(bind.hidden && game.report().splash_held_frames > 0 && bind.frames > 0);
        JAGE_CHECK(bind.group != 0 && bind.end > bind.start && bind.failed == 0);
        std::printf("    held splash: %zu assets, 35 ms hidden work, %u frames, %.6f s, %u failed\n",
                    bind.ids.size(), bind.frames, static_cast<double>(bind.end - bind.start) / 1e9, bind.failed);
        close_run(game);
        JAGE_CHECK(game.report().failure.empty());
    }
    pl::startup::end_run();
    current = nullptr;
    jage::jobs::stop();
}

// Bug: a low memory warning left the model files the stream holds between the reads of their meshes, up to 128 MiB.
JAGE_TEST(frame_host, a_low_memory_warning_gives_back_the_model_files_the_stream_holds) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    {
        jage::rhi::DeviceDesc dd;
        dd.name = "jage-low-memory-check";
        auto dev = jage::rhi::create_device(dd);
        if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    }
    const jage::test::TempDir dir("frame-host-low-memory-models", false);
    const std::string& folder = dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "LowMemory", error) && p::create_directories(p::join(folder, "assets")));
    const auto save_kit = [&](const char* name, int meshes) {
        as::Model model;
        for (int m = 0; m < meshes; ++m) {
            as::MeshPrimitive tile;
            const float x = static_cast<float>(m);
            tile.positions = {{x, 0, 0}, {x + 1, 0, 0}, {x, 1, 0}};
            tile.normals.assign(3, as::Vec3{0, 0, 1});
            tile.indices = {0, 1, 2};
            tile.bounds_min = {x, 0, 0};
            tile.bounds_max = {x + 1, 1, 0};
            model.meshes.push_back(as::MeshData{std::string(name) + std::to_string(m), {tile}});
            as::NodeData node;
            node.name = "Node" + std::to_string(m);
            node.mesh = m;
            model.roots.push_back(m);
            model.nodes.push_back(node);
        }
        return p::write_file(p::join(folder, "assets/" + std::string(name) + ".glb"), as::save_glb(model));
    };
    JAGE_CHECK(save_kit("walls", 3) && save_kit("roofs", 4) && save_kit("last", 1));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    sc::Document scene;
    scene.create("camera", sc::LocalId{}).components["Camera"] = jage::core::json::Value(jage::core::json::Object{{"main", jage::core::json::Value(true)}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(scene.save(scene_dir(project, "main"), issues));
    jage::jobs::start();
    struct Binder {
        const JageApi* api = nullptr;
        std::vector<std::uint64_t> ids;
        std::uint64_t group = 0, files_before = 0;
        std::uint32_t pending = 0, failed = 0;
        bool playing = false;
    } binder;
    std::vector<as::AssetRecord> kits;
    {
        as::Database db(folder);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (const char* file : {"walls.glb", "roofs.glb", "last.glb"}) {
            const auto rec = db.find_path(file);
            JAGE_CHECK(rec != nullptr);
            if (rec == nullptr) { jage::jobs::stop(); return; }
            for (const as::SubAsset& s : rec->subassets) if (s.name.starts_with("mesh:")) binder.ids.push_back(s.id.value);
            kits.push_back(*rec);
        }
    }
    kits.pop_back();  // the file of one mesh is held by nobody: its read says that those before it are over
    static Binder* g_binder = nullptr;
    g_binder = &binder;
    pl::Options options;
    options.project = folder;
    options.static_name = "low_memory";
    options.static_entry = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_binder->api = api;
        JageSystemDesc sd{};
        sd.name = "test.low_memory_binder";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.main = [](JageWorld*, const JageTick*, void*) {
            Binder& b = *g_binder;
            if (!b.playing) return;
            if (b.group == 0) {
                b.files_before = as::model_files_read();
                b.group = b.api->assets_bind(b.ids.data(), static_cast<std::uint32_t>(b.ids.size()));
            }
            b.pending = b.api->assets_bind_state(b.group, &b.failed);
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };
    options.window = false;
    options.headless = false;
    options.fixed_hz = 0;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    pl::startup::begin_run();
    {
        pl::Host game(options);
        // what is read stays unbound, so the stream holds both files
        const auto frames_until = [&](double seconds, const std::function<bool()>& done) {
            for (const jage::test::HangDeadline deadline(seconds); !done() && deadline.open(); p::sleep_ns(2'000'000)) if (!game.frame()) return false;
            return done();
        };
        JAGE_CHECK(frames_until(kRunHangSeconds, [&] { return game.report().play_frames >= 3; }));
        jage::renderer::StreamedAssets::hold_prefab_commits(true);
        binder.playing = true;
        JAGE_CHECK(frames_until(kRunHangSeconds, [&] { return binder.group != 0 && as::model_files_read() >= binder.files_before + 3; }));
        std::vector<std::weak_ptr<const as::ParsedModel>> files;
        for (const as::AssetRecord& kit : kits) files.push_back(as::read_model(kit, error));
        const std::uint64_t read = as::model_files_read() - binder.files_before;
        const auto held = [&] { return std::ranges::count_if(files, [](const auto& f) { return !f.expired(); }); };
        const auto before = held();
        p::Event low;
        low.type = p::EventType::LowMemory;
        p::backend::queue_event(low);
        JAGE_CHECK(frames_until(kRunHangSeconds, [&] { return game.report().low_memory == 1; }));
        const bool gone = frames_until(3, [&] { return held() == 0; });
        std::printf("    %zu meshes of 3 files read with %llu reads; %d files held, %d after the warning\n", binder.ids.size(), static_cast<unsigned long long>(read), static_cast<int>(before), static_cast<int>(held()));
        JAGE_CHECK(read == 3 && before == 2 && gone);
        jage::renderer::StreamedAssets::hold_prefab_commits(false);
        JAGE_CHECK(frames_until(kRunHangSeconds, [&] { return binder.pending == 0; }) && binder.failed == 0);
        close_run(game);
        JAGE_CHECK(game.report().failure.empty());
    }
    pl::startup::end_run();
    g_binder = nullptr;
    jage::jobs::stop();
}

namespace {
// Starts of one player's game, whose first start's check reads 40 ms for every frame: with one tier alone it lowers the size once and ends.
struct SlowChipStarts {
    enum class Leave { InTheCheck, AfterTheCheck, AtOnce };
    struct Start {
        double began = 0;  // the render scale of its first frame
        bool lowered = false, ended = false;
        std::string filter, levels;
        jage::core::json::Value file{jage::core::json::Object{}};
        [[nodiscard]] bool keeps_a_choice() const { return file.find("recommended_tier") != nullptr; }
        [[nodiscard]] std::string key(std::string_view name) const {
            const jage::core::json::Value* keys = file.find("keys");
            const jage::core::json::Value* value = keys != nullptr ? keys->find(name) : nullptr;
            return value != nullptr && value->type() == jage::core::json::Type::Int ? std::to_string(value->as_int()) : std::string();
        }
    };
    static inline int judged = 0;  // frames the check read
    const ClockGuard clocks;
    const jage::jobs::ScopedStart jobs;
    const jage::test::TempDir dir;
    pl::Options options;
    std::string path;

    explicit SlowChipStarts(const std::string& name, bool automatic = true) : dir("frame-host-" + name, false) {
        namespace p = jage::platform;
        namespace sc = jage::scene;
        namespace j = jage::core::json;
        std::string error;
        sc::Project project;
        JAGE_CHECK(sc::Project::create(dir.path(), name, error) && project.open(dir.path(), error));
        if (!automatic) project.settings().set("player", j::Object{{"auto_tier", false}});
        project.settings().set("quality", j::Value(j::Object{{"default", j::Value("low")}}));
        JAGE_CHECK(project.save(error));
        sc::Document scene;
        scene.create("camera", sc::LocalId{}).components["Camera"] = j::Value(j::Object{{"main", j::Value(true)}});
        std::vector<sc::Issue> issues;
        JAGE_CHECK(scene.save(scene_dir(project, "main"), issues));
        p::set_application_name(name);
        path = p::join(p::persistent_data_path(), "graphics.json");
        JAGE_CHECK(!p::exists(path) || p::remove_file(path));
        options.project = dir.path();
        options.window = false;
        options.prewarm = false;
        options.width = options.height = 64;
        options.splash = pl::SplashMode::Off;
        options.audio_device = "none";
        options.auto_tier = true;
        pl::detail::set_first_start_clock([](std::uint64_t) { ++judged; return std::uint64_t{40'000'000}; });
    }
    ~SlowChipStarts() { pl::detail::set_first_start_clock(nullptr); }
    SlowChipStarts(const SlowChipStarts&) = delete;
    SlowChipStarts& operator=(const SlowChipStarts&) = delete;

    static std::string state(std::string_view key) {
        char text[64] = {};
        const std::uint32_t length = jage::scripting::api().quality_get(key.data(), static_cast<std::uint32_t>(key.size()), text, sizeof(text));
        return length < sizeof(text) ? std::string(text, length) : std::string();
    }
    // Plays up to `leave`, where the player changes `key`, and quits. A start without a check is left at its third frame of play.
    Start play(Leave leave, std::string_view key = {}, std::string_view value = {}) {
        Start start;
        judged = 0;
        pl::startup::begin_run();
        {
            pl::Host game(options);
            // the check gives up after 3600 frames, so those of a change that a cold machine prepares are spread out
            for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && game.frame(); jage::platform::sleep_ns(start.lowered ? 10'000'000 : 1'000'000)) {
                const pl::Report& report = game.report();
                const bool unchecked = judged == 0 && report.play_frames >= 3;
                if (start.filter.empty() && (judged != 0 || unchecked)) {
                    start.began = std::strtod(state("render.scale").c_str(), nullptr);
                    start.filter = state("shadows.filter");
                    start.levels = state("shadows.levels");
                }
                start.lowered = !report.quality_changes.empty();
                start.ended = !report.first_start.is_null();
                if (unchecked || (judged != 0 && leave == Leave::AtOnce) || (leave == Leave::InTheCheck ? start.lowered : start.ended)) break;
            }
            JAGE_CHECK(key.empty() || jage::scripting::api().quality_set(key.data(), static_cast<std::uint32_t>(key.size()), value.data(), static_cast<std::uint32_t>(value.size()), 1) == 1);
            close_run(game);
            JAGE_CHECK(game.report().failure.empty());
        }
        pl::startup::end_run();
        std::string text;
        jage::core::json::ParseError error;
        if (jage::platform::read_text(path, text)) JAGE_CHECK(jage::core::json::parse(text, start.file, error));
        std::printf("    began at %.2f, %d frames judged, %s, %s; shadows.filter %s, shadows.levels %s; the file keeps %s\n", start.began, judged, start.lowered ? "lowered" : "not lowered",
                    start.ended ? "ended" : "not ended", start.filter.c_str(), start.levels.c_str(), start.keeps_a_choice() ? "a choice" : "no choice");
        return start;
    }
};
}  // namespace

JAGE_TEST(frame_host, a_cover_holds_the_first_start_until_the_game_is_visible) {
    if (!jage::test::require_native_backend("the first start's check")) return;
    SlowChipStarts game("CoveredStart");
    SlowChipStarts::judged = 0;
    pl::startup::begin_run();
    {
        pl::Host host(game.options);
        const auto snapshot = [] {
            char buffer[512]{};
            const auto length = jage::scripting::api().app_text(JAGE_APP_FIRST_START, buffer, sizeof(buffer));
            return std::string(buffer, std::min<std::size_t>(length, sizeof(buffer)));
        };
        int covered = 0;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && host.frame();) {
            if (!SlowChipStarts::judged) continue;
            if (covered == 0) jage::scripting::bindings::begin_cover();
            if (++covered == 80) {
                JAGE_CHECK(host.report().first_start.is_null() && host.report().quality_changes.empty());
                JAGE_CHECK(snapshot() == R"({"ended":false})");
                jage::scripting::bindings::end_cover();
            }
            if (covered >= 80 && !host.report().first_start.is_null()) break;
            jage::platform::sleep_ns(1'000'000);
        }
        JAGE_CHECK(covered > 90 && !host.report().first_start.is_null());
        auto result = host.report().first_start;
        if (!result.is_null()) {
            result.set("ended", true);
            JAGE_CHECK(snapshot() == jage::core::json::write_line(result));
        }
        close_run(host);
    }
    pl::startup::end_run();
}

JAGE_TEST(frame_host, a_game_can_leave_the_first_start_at_its_own_quality) {
    if (!jage::test::require_native_backend("the first start's check")) return;
    SlowChipStarts game("NoAutoTier", false);
    const auto first = game.play(SlowChipStarts::Leave::AfterTheCheck);
    JAGE_CHECK(SlowChipStarts::judged == 0 && !first.lowered && !first.keeps_a_choice());
}

// Bug: a setting the player changed while the first start still measured saved the choice so far, and no later start measured again.
JAGE_TEST(frame_host, a_first_start_left_in_its_check_is_measured_again_and_keeps_the_players_settings) {
    if (!jage::test::require_native_backend("the first start's check")) return;
    using Leave = SlowChipStarts::Leave;
    SlowChipStarts game("LeftFirstStart");
    const SlowChipStarts::Start first = game.play(Leave::InTheCheck, "shadows.filter", "0");  // the tier sets this one
    JAGE_CHECK(first.began == 0.75 && first.lowered && !first.ended && !first.keeps_a_choice() && first.filter == "1" && first.key("shadows.filter") == "0");
    const SlowChipStarts::Start second = game.play(Leave::InTheCheck, "shadows.levels", "2");  // and not this one
    JAGE_CHECK(second.began == 0.75 && second.lowered && !second.ended && !second.keeps_a_choice() && second.filter == "0" && second.levels == "4" && second.key("shadows.levels") == "2");
    const SlowChipStarts::Start third = game.play(Leave::AfterTheCheck);
    JAGE_CHECK(third.began == 0.75 && third.lowered && third.ended && third.keeps_a_choice() && third.filter == "0" && third.levels == "2");
}

JAGE_TEST(frame_host, a_first_start_whose_check_ended_keeps_its_choice_beside_a_later_setting) {
    if (!jage::test::require_native_backend("the first start's check")) return;
    using Leave = SlowChipStarts::Leave;
    SlowChipStarts game("EndedFirstStart");
    const SlowChipStarts::Start first = game.play(Leave::AfterTheCheck, "shadows.levels", "2");
    JAGE_CHECK(first.began == 0.75 && first.lowered && first.ended && first.keeps_a_choice() && first.key("shadows.levels") == "2");
    const SlowChipStarts::Start second = game.play(Leave::AtOnce, "shadows.filter", "0");
    JAGE_CHECK(second.began == 0.5 && !second.lowered && second.keeps_a_choice() && second.levels == "2" && second.key("shadows.filter") == "0");
    const SlowChipStarts::Start third = game.play(Leave::AtOnce);
    JAGE_CHECK(third.began == 0.5 && !third.lowered && third.filter == "0" && jage::core::json::write(third.file) == jage::core::json::write(second.file));
}

// Bug: a change asked in the start's first frame, or in a run without a list beside play, made the build's whole list before it was drawn:
// on a driver that had seen none of it, minutes for a game with many materials.
JAGE_TEST(frame_host, a_change_at_run_time_makes_the_renderers_own_passes_and_not_the_builds_list) {
    if (!jage::test::require_native_backend("a change at run time")) return;
    namespace p = jage::platform;
    namespace r = jage::rhi;
    namespace sc = jage::scene;
    namespace j = jage::core::json;
    const jage::jobs::ScopedStart jobs;
    const jage::test::TempDir dir("frame-host-change-list", false);
    std::string error;
    sc::Project project;
    JAGE_CHECK(sc::Project::create(dir.path(), "ChangeList", error) && project.open(dir.path(), error));
    sc::Document scene;
    scene.create("camera", sc::LocalId{}).components["Camera"] = j::Value(j::Object{{"main", j::Value(true)}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(scene.save(scene_dir(project, "main"), issues));
    pl::Options options;
    options.project = dir.path();
    options.window = false;
    options.prewarm = false;
    options.width = options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.audio_device = "none";
    const std::string file = p::join(p::join(dir.path(), "cache"), "pipelines.list");
    options.pipeline_list = file;
    const auto play = [&](std::string_view what) {
        pl::Host game(options);
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && game.frame(); p::sleep_ns(1'000'000)) {
            const pl::Report& report = game.report();
            if (options.change_tiers.empty() ? report.play_frames >= 3 : !report.quality_changes.empty() && report.quality_changes.back().commit_frame != 0) break;
        }
        close_run(game);
        JAGE_CHECK(game.report().failure.empty() && game.report().quality_changes.size() == options.change_tiers.size());
        if (options.change_tiers.empty() || game.report().quality_changes.empty()) return std::uint64_t{0};
        const pl::Report::QualityChangeRecord& change = game.report().quality_changes.back();
        std::printf("    %s: asked at frame %llu, drawn at frame %llu, %llu pipelines made for it on jobs\n", std::string(what).c_str(), static_cast<unsigned long long>(change.asked_frame),
                    static_cast<unsigned long long>(change.commit_frame), static_cast<unsigned long long>(change.replayed));
        JAGE_CHECK(change.commit_frame > change.asked_frame);
        return change.replayed;
    };
    options.fixed_hz = 60;  // each frame makes what it draws
    (void)play("the build's run");
    options.fixed_hz = 0;
    // the list of a build: what its run drew and what the renderer described; a device of its own says how many of them can be made here
    const std::vector<std::uint8_t> drawn = r::recorded_pipelines();
    r::record_pipelines(false);
    const std::vector<std::uint8_t> built = r::merge_pipeline_lists(drawn, r::described_pipelines());
    JAGE_CHECK(p::write_file(file, built));
    std::size_t own = 0, whole = 0;
    bool software = false;
    if (const auto dev = jage::test::try_create_native_device("change-list")) {
        software = dev->capabilities().software;
        own = r::replay_pipelines(*dev, r::subtract_pipeline_lists(built, drawn));
        whole = r::replay_pipelines(*dev, built);
    }
    std::printf("    the build's list makes %zu of %zu pipelines, %zu of them the renderer's own that no frame drew\n", whole, r::pipeline_list_size(built), own);
    JAGE_CHECK(own != 0 && whole > own);
    options.pipeline_list.clear();
    for (const std::uint64_t frame : {std::uint64_t{0}, std::uint64_t{30}}) {
        options.change_tiers = {{frame, "aa.msaa=1"}};
        const std::uint64_t made = play(frame == 0 ? "asked in the first frame" : "asked in play");
        JAGE_CHECK(made <= (software ? 0 : own));  // a device that draws in software makes what its frames draw with alone
        if (!software) continue;
        options.prewarm_on_software = true;
        const std::uint64_t listed = play("the same with the list asked for");
        JAGE_CHECK(listed != 0 && listed <= own);
        options.prewarm_on_software = false;
    }
}

JAGE_TEST(frame_host, fixed_capture_and_recording_start_with_whole_detail) {
    if (!jage::test::require_native_backend("host loading detail")) return;
    const jage::jobs::ScopedStart jobs;
    const jage::test::TempDir out("host-detail");
    for (int mode = 0; mode < 4; ++mode) {
        pl::Options options;
        options.project = JAGE_FRAME_PROJECT;
        options.modules = {JAGE_FRAME_MODULE};
        options.window = false;
        options.pipelined = options.prewarm = false;
        options.splash = pl::SplashMode::Off;
        options.width = options.height = options.record_width = options.record_height = 64;
        options.load_detail = "coarse";
        options.frames = 8;
        options.fixed_hz = mode == 1 ? 60 : 0;
        if (mode == 2) options.screenshot = out.child("frame.png");
        if (mode == 3) options.record = out.child("frames.mp4");
        pl::startup::begin_run();
        {
            pl::Host game(options);
            const bool started = game_frames(game, 1);
            const auto* renderer = jage::scripting::bindings::detail::host().renderer;
            JAGE_CHECK(started && renderer && renderer->coarse_loading() == (mode == 0));
            close_run(game);
            JAGE_CHECK(game.report().failure.empty());
        }
        pl::startup::end_run();
    }
}

JAGE_TEST(frame_host, the_first_shown_frame_and_a_camera_at_36_metres_per_second) {
    namespace rn = jage::renderer;
    namespace sc = jage::scene;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace j = jage::core::json;
    if (!jage::test::require_native_backend("camera passage")) return;
    const jage::jobs::ScopedStart jobs;
    const jage::test::TempDir root("passage");
    const auto folder = root.child("level");
    std::string error;
    sc::Project project;
    const bool created = sc::Project::create(folder, "Passage", error) && project.open(folder, error);
    JAGE_CHECK(created);
    if (!created) return;
    const auto dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(dir));
    const auto model = [&](const std::string& name, as::MeshPrimitive primitive) {
        as::Model data;
        primitive.name = name;
        data.meshes.push_back({name, {std::move(primitive)}});
        auto& node = data.nodes.emplace_back();
        node.name = name;
        node.mesh = 0;
        data.roots.push_back(0);
        JAGE_CHECK(p::write_file(p::join(dir, name + ".glb"), as::save_glb(data)));
    };
    model("Wall", rn::make_cube(30));
    model("Railing", rn::make_cube(1));
    model("Crown", rn::make_sphere(1, 24, 16));
    model("Far", rn::make_sphere(1, 12, 8));
    constexpr unsigned count = 8;
    for (unsigned i = 0; i < count; ++i) model("Section" + std::to_string(i), rn::make_sphere(1, 30 + i, 20));
    as::Image map;
    map.width = map.height = 64;
    map.format = as::PixelFormat::RGBA8;
    map.pixels.assign(64 * 64 * 4, 170);
    JAGE_CHECK(p::write_file(p::join(dir, "wall.png"), as::encode_png(map)));
    JAGE_CHECK(p::write_text(p::join(dir, "wall.material.json"),
        R"({"format":"jage-material","version":2,"name":"wall","shader":"Lit","textures":{"_BaseMap":"wall.png"}})"));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto mesh = [&](const std::string& name) {
        if (const auto record = db.find_path(name + ".glb"))
            for (const auto& sub : record->subassets) if (sub.name == "mesh:" + name) return sub.id;
        return as::AssetId{};
    };
    const auto wall = mesh("Wall"), bar = mesh("Railing"), crown = mesh("Crown"), far = mesh("Far");
    const auto material = db.find_path("wall.material.json");
    JAGE_CHECK(wall.value && bar.value && crown.value && far.value && material);
    if (!material) return;
    sc::Document doc;
    const auto eye = [&](int priority, double z) {
        auto& row = doc.create("eye", {});
        row.components["Camera"] = j::Object{{"priority", priority}, {"main", priority > 0}};
        row.components["Transform"] = j::Object{{"position", j::Array{0, 0, z}}};
    };
    eye(5, 0);
    eye(0, 500);
    auto& surface = doc.create("Wall", {});
    surface.components["Transform"] = j::Object{{"position", j::Array{0, 0, -20}}, {"scale", j::Array{1, 1, 0.02}}};
    surface.components["MeshRenderer"] = j::Object{{"mesh", wall.str()}, {"material", material->id.str()}};
    for (int i = -3; i <= 3; ++i) {
        auto& rail = doc.create("Railing", {});
        rail.components["Transform"] = j::Object{{"position", j::Array{i * 0.5, -0.5, -4}}, {"scale", j::Array{0.08, 1, 0.08}}};
        rail.components["MeshRenderer"] = j::Object{{"mesh", bar.str()}};
        auto& tree = doc.create("Tree", {});
        tree.components["Transform"] = j::Object{{"position", j::Array{i * 1.5, 0.5, -8}}};
        tree.components["LodGroup"] = j::Object{{"size", 2}, {"levels", j::Array{
            j::Object{{"screen_height", 0.1}}, j::Object{{"screen_height", 0}}}}};
        const auto id = tree.id;
        for (int level = 0; level < 2; ++level) {
            auto& member = doc.create("Crown", id);
            member.components["Transform"] = j::Object{};
            member.components["MeshRenderer"] = j::Object{{"mesh", (level ? far : crown).str()}};
            member.components["LodMember"] = j::Object{{"group", id.str()}, {"level", level}};
        }
    }
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "main"), issues));
    const auto plan = rn::StreamedAssets::prepare_scene(project, doc);
    JAGE_CHECK(plan->groups && plan->groups->view.z == 0 && plan->groups->plan().needs_fine(material->id.value));
    pl::Options options;
    options.project = folder;
    options.static_name = "passage";
    options.static_entry = [](const JageApi*, JageSim*, std::uint32_t) -> std::int32_t { return 1; };
    options.window = false;
    options.pipelined = options.prewarm = false;
    options.width = 320;
    options.height = 180;
    options.fixed_hz = 0;
    options.load_detail = "coarse";
    options.splash = pl::SplashMode::On;
    options.gpu_frame_times = options.async_loads = true;
    options.audio_device = "none";
    for (bool loading : {true, false}) {
        pl::startup::begin_run();
        {
            pl::Host game(options);
            for (const jage::test::HangDeadline limit(kRunHangSeconds); limit.open() && !game.report().first_shown_frame;)
                if (!game.frame()) break;
            auto* renderer = jage::scripting::bindings::detail::host().renderer;
            auto* world = game.presented_world();
            JAGE_CHECK(game.report().splash && game.report().first_shown_frame && world && renderer);
            if (world && renderer && game.report().first_shown_frame) {
                JAGE_CHECK(renderer->coarse_loading() && renderer->bound_mesh(wall.value) && renderer->bound_mesh(bar.value));
                // a CPU device makes even a plain surface's program longer than the cover waits; a card shows every group at once
                const auto whole = [&] { return renderer->stats().visible >= 15; };
                const bool making = renderer->device().capabilities().software && game.report().programs_at_release != 0;
                JAGE_CHECK(renderer->bound_mesh(crown.value) && renderer->bound_mesh(far.value) && (whole() || making));
                JAGE_CHECK(renderer->textures().mip_count("wall.png") > 3 && renderer->textures().head_whole("wall.png"));
                for (const jage::test::HangDeadline limit(kRunHangSeconds); limit.open() && !whole();) if (!game.frame()) break;
                JAGE_CHECK(whole());
                const auto cameras = rn::cameras_in_render_order(*world);
                JAGE_CHECK(cameras.size() == 2);
                rn::StreamedAssets stream(*renderer, project);
                JAGE_CHECK(stream.start(error));
                std::vector<std::uint64_t> ids;
                std::vector<jage::ecs::Entity> objects;
                for (unsigned i = 0; i < count; ++i) {
                    ids.push_back(mesh("Section" + std::to_string(i)).value);
                    JAGE_CHECK(ids.back());
                    if (!loading) { stream.want(i, {&ids.back(), 1}); stream.finish(i); }
                    const auto object = world->create<sc::Transform, rn::MeshRenderer>();
                    world->get<sc::Transform>(object)->position = {0, 0, -30.f - 9.f * static_cast<float>(i)};
                    world->get<rn::MeshRenderer>(object)->mesh.id = far.value;
                    objects.push_back(object);
                }
                std::int64_t worst = 0;
                double graphics = 0;
                unsigned coarse = 0, near_frames = 0, travelled = 0;
                const auto waits = jage::core::frame_load_waits().count;
                for (unsigned frame = 0; frame < 165 && !cameras.empty(); ++frame) {
                    const auto start = p::monotonic_ns();
                    const float z = -36.f * static_cast<float>(frame) / 60.f;
                    world->get<sc::Transform>(cameras.back().entity)->position.z = z;
                    if (loading && frame % 15 == 0 && frame / 15 < count)
                        stream.want(frame / 15, {&ids[frame / 15], 1});
                    stream.upload();
                    bool close = false, missing = false;
                    std::array<bool, count> large{};
                    for (unsigned i = 0; i < count; ++i) {
                        auto& id = world->get<rn::MeshRenderer>(objects[i])->mesh.id;
                        if (renderer->bound_mesh(ids[i])) id = ids[i];
                        const auto distance = z - world->get_read<sc::Transform>(objects[i])->position.z;
                        if (distance > 1 && rn::LoadView{0, 0, static_cast<double>(z), 60, 0, true}.height(0, 0, static_cast<double>(z - distance), 2) >= rn::kFineHeight) {
                            close = large[i] = true;
                            if (id != ids[i]) missing = true;
                        }
                    }
                    if (close) ++near_frames;
                    if (!game.frame()) break;
                    ++travelled;
                    for (unsigned i = 0; i < count; ++i) if (large[i]) {
                        const auto lod = renderer->lod_choice(objects[i].id(), world->id());
                        if (lod.wanted != UINT32_MAX && lod.drawn > lod.wanted) missing = true;
                    }
                    if (missing) ++coarse;
                    worst = std::max(worst, p::monotonic_ns() - start);
                    graphics = std::max(graphics, game.last_gpu_frame_ms());
                    if (const auto left = start + 16'666'667 - p::monotonic_ns(); left > 0) p::sleep_ns(left);
                }
                std::printf("    36 m/s %s: %u near frames, %u coarse, worst %.3f ms, GPU %.3f ms\n",
                            loading ? "streaming" : "resident", near_frames, coarse, static_cast<double>(worst) / 1e6, graphics);
                JAGE_CHECK(travelled == 165 && near_frames > 100 && !coarse && !stream.counters().failed && stream.counters().bound == count);
                JAGE_CHECK(jage::core::frame_load_waits().count == waits);
            }
            close_run(game);
            JAGE_CHECK(game.report().failure.empty());
        }
        pl::startup::end_run();
    }
}

// A3: scene activation (both boot and Scenes.Load) binds project assets once, not twice across scene.sync and present().
JAGE_TEST(frame_host, scene_activation_binds_project_assets_once) {
    namespace p = jage::platform;
    namespace sc = jage::scene;
    if (!jage::test::require_native_backend("single scene asset bind")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir folder_tmp("framehost-single-bind", false);
    const std::string& folder = folder_tmp.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "SingleBind", error));
    {
        sc::Project project;
        JAGE_CHECK(project.open(folder, error));
        (void)project.add_document("arena", "scene");
        JAGE_CHECK(project.save(error));
        auto make_cam_doc = [] {
            sc::Document d;
            jage::core::json::Object tr;
            tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(5.0)}));
            jage::core::json::Object cam;
            cam.emplace_back("main", jage::core::json::Value(true));
            auto& o = d.create("camera", sc::LocalId{});
            o.components["Transform"] = jage::core::json::Value(std::move(tr));
            o.components["Camera"] = jage::core::json::Value(std::move(cam));
            return d;
        };
        std::vector<sc::Issue> issues;
        JAGE_CHECK(make_cam_doc().save(scene_dir(project, "main"), issues));
        JAGE_CHECK(make_cam_doc().save(scene_dir(project, "arena"), issues));
    }
    struct LoaderState {
        const JageApi* api = nullptr;
        bool trigger_arena = false;
        std::uint32_t arena_handle = 0;
        bool loaded_arena = false;
    };
    static LoaderState* g_loader = nullptr;
    LoaderState state;
    g_loader = &state;
    auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_loader->api = api;
        JageSystemDesc sd{};
        sd.name = "test.single_bind_loader";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Simulation);
        sd.user = g_loader;
        sd.main = [](JageWorld* w, const JageTick*, void* u) {
            auto* st = static_cast<LoaderState*>(u);
            if (st->trigger_arena && st->arena_handle == 0) st->arena_handle = st->api->scene_load(w, "arena", 5, 1, 1);
            if (st->arena_handle != 0 && !st->loaded_arena && st->api->scene_state(w, st->arena_handle) == JAGE_SCENE_LOADED) st->loaded_arena = true;
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };
    pl::Options options;
    options.project = folder;
    options.static_name = "single_bind";
    options.static_entry = +entry_fn;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.fixed_hz = 60;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    const std::uint64_t before = jage::renderer::project_asset_bind_count();
    pl::startup::begin_run();
    std::uint64_t after_boot = 0, after_arena = 0;
    {
        pl::Host game(options);
        bool saw_boot = false;
        std::uint64_t after_load_frames = 0;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && after_load_frames < 5;) {
            if (!game.frame()) break;
            if (!saw_boot && game.report().play_frames >= 2) {
                saw_boot = true;
                after_boot = jage::renderer::project_asset_bind_count() - before;
                state.trigger_arena = true;
            }
            if (state.loaded_arena) ++after_load_frames;
            p::sleep_ns(2'000'000);
        }
        after_arena = jage::renderer::project_asset_bind_count() - before;
        close_run(game);
        JAGE_CHECK(game.report().failure.empty());
    }
    pl::startup::end_run();
    g_loader = nullptr;
    std::printf("    scene binds: after boot=%llu (expected 1), after arena load=%llu (expected 2)\n",
                static_cast<unsigned long long>(after_boot), static_cast<unsigned long long>(after_arena));
    JAGE_CHECK(after_boot == 1 && after_arena == 2);
    jage::jobs::stop();
    (void)p::remove_directory(folder);
}

// Built client packs JAGEIMT2 for every distinct tier grid so Host binds impostors with 0 bakes at boot, at Scenes.Load, and after a tier change.
JAGE_TEST(frame_host, built_game_binds_packed_impostors_with_zero_bakes_across_tiers) {
    namespace p = jage::platform;
    namespace sc = jage::scene;
    namespace as = jage::assets;
    namespace rn = jage::renderer;
    if (!jage::test::require_native_backend("built game packed impostors")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir root_tmp("framehost-built-impostors", false);
    const std::string& root = root_tmp.path();
    const std::string src = p::join(root, "project");
    const std::string runtime = p::join(root, "runtime");
    const std::string out = p::join(root, "out");
    std::string error;
    JAGE_CHECK(sc::Project::create(src, "BuiltImpostors", error));
    JAGE_CHECK(p::create_directories(p::join(src, "assets/models")));
    JAGE_CHECK(p::create_directories(p::join(src, "assets/materials")));
    // Minimal valid glTF 2.0 single triangle (positions + normals + UVs + indices) so the test is self-contained
    {
        const float pos[9] = {-0.5f, 0.0f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
        const float nrm[9] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
        const float uv[6] = {0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f};
        const std::uint16_t idx[4] = {0, 1, 2, 0};
        std::vector<std::uint8_t> bin;
        auto push = [&](const void* data, std::size_t bytes) {
            const auto* b = static_cast<const std::uint8_t*>(data);
            bin.insert(bin.end(), b, b + bytes);
        };
        push(pos, sizeof pos);  // 0..36
        push(nrm, sizeof nrm);  // 36..72
        push(uv, sizeof uv);    // 72..96
        push(idx, sizeof idx);  // 96..104
        JAGE_CHECK(p::write_file(p::join(src, "assets/models/tri.bin"), bin));
        const char* gltf = R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [0] } ],
  "nodes": [ { "name": "Prop", "mesh": 0 } ],
  "meshes": [ { "name": "Tri", "primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2 }, "indices": 3 } ] } ],
  "buffers": [ { "uri": "tri.bin", "byteLength": 104 } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 36 },
    { "buffer": 0, "byteOffset": 72, "byteLength": 24 },
    { "buffer": 0, "byteOffset": 96, "byteLength": 6 }
  ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [-0.5, 0.0, 0.0], "max": [0.5, 1.0, 0.0] },
    { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3" },
    { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2" },
    { "bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR" }
  ]
}
)";
        JAGE_CHECK(p::write_text(p::join(src, "assets/models/tri.gltf"), gltf));
    }
    rn::MaterialAsset mat_a, mat_b;
    mat_a.name = "prop_a"; mat_a.shader = "Lit"; mat_a.surface.base_color = {0.2f, 0.7f, 0.3f, 1.0f};
    mat_b.name = "prop_b"; mat_b.shader = "Lit"; mat_b.surface.base_color = {0.7f, 0.2f, 0.3f, 1.0f};
    JAGE_CHECK(p::write_text(p::join(src, "assets/materials/prop_a.material.json"), jage::core::json::write(mat_a.to_json()) + "\n"));
    JAGE_CHECK(p::write_text(p::join(src, "assets/materials/prop_b.material.json"), jage::core::json::write(mat_b.to_json()) + "\n"));
    std::string mesh_id, mat_a_id, mat_b_id;
    {
        as::Database db(src);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (const as::AssetRecord& r : db.records()) {
            for (const as::SubAsset& s : r.subassets) if (s.name == "mesh:Tri") mesh_id = s.id.str();
            if (r.path == "materials/prop_a.material.json") mat_a_id = r.id.str();
            if (r.path == "materials/prop_b.material.json") mat_b_id = r.id.str();
        }
    }
    JAGE_CHECK(!mesh_id.empty() && !mat_a_id.empty() && !mat_b_id.empty());
    {
        sc::Project project;
        JAGE_CHECK(project.open(src, error));
        (void)project.add_document("arena", "scene");
        JAGE_CHECK(project.save(error));
        auto make_scene = [&](const std::string& prop_name, const std::string& mat_id) {
            sc::Document d;
            jage::core::json::Object tr;
            tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(5.0)}));
            jage::core::json::Object cam;
            cam.emplace_back("main", jage::core::json::Value(true));
            auto& c = d.create("camera", sc::LocalId{});
            c.components["Transform"] = jage::core::json::Value(std::move(tr));
            c.components["Camera"] = jage::core::json::Value(std::move(cam));
            auto& prop = d.create(prop_name, sc::LocalId{});
            jage::core::json::Value mr, imp;
            jage::core::json::ParseError perr;
            JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\" }", mr, perr));
            // frames=0, frame_size=0 takes the active quality tier's grid (high: 12x128, low: 8x64)
            JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 0, "frame_size": 0 })", imp, perr));
            prop.components["MeshRenderer"] = std::move(mr);
            prop.components["Impostor"] = std::move(imp);
            return d;
        };
        std::vector<sc::Issue> issues;
        JAGE_CHECK(make_scene("PropA", mat_a_id).save(scene_dir(project, "main"), issues));
        JAGE_CHECK(make_scene("PropB", mat_b_id).save(scene_dir(project, "arena"), issues));
    }
    // Build desktop client with stub runtime: packs 2 impostors x 2 distinct tier grids (low 512x512, medium/high 1536x1536) = 4 JAGEIMT2 blobs
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));
    jage::build::BuildOptions bo;
    bo.project = src;
    bo.platform = jage::build::host_platform();
    bo.profile = "desktop";
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    JAGE_CHECK(jage::build::build_project(bo, br, error));
    if (!error.empty()) std::printf("    build error: %s\n", error.c_str());
    std::uint64_t low_bytes = 0, high_bytes = 0;
    for (const jage::build::ImpostorReport& imp : br.impostors) {
        if (imp.atlas_size == 512) low_bytes += imp.bytes;
        else if (imp.atlas_size == 1536) high_bytes += imp.bytes;
    }
    std::printf("    built impostors: %zu entries, total %llu B (low 512x512: %llu B, high/medium 1536x1536: %llu B)\n",
                br.impostors.size(), static_cast<unsigned long long>(br.impostor_bytes),
                static_cast<unsigned long long>(low_bytes), static_cast<unsigned long long>(high_bytes));
    JAGE_CHECK(br.impostors.size() == 4 && low_bytes > 0 && high_bytes > 0);

    // Mount built game read-only and run Host at start tier ("high"), load "arena", switch tier to "low", and reload "main"
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string mount_root = p::join(br.layout, "content");
    content.mount(mount_root);
    struct Unmount { std::string m; ~Unmount() { jage::platform::unmount(m); } } unmount{mount_root};

    struct LoaderState {
        const JageApi* api = nullptr;
        bool trigger_arena = false;
        std::uint32_t arena_handle = 0;
        bool loaded_arena = false;
        bool trigger_main_low = false;
        std::uint32_t main_low_handle = 0;
        bool loaded_main_low = false;
    };
    static LoaderState* g_built_loader = nullptr;
    LoaderState state;
    g_built_loader = &state;
    auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_built_loader->api = api;
        JageSystemDesc sd{};
        sd.name = "test.built_impostor_loader";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Simulation);
        sd.user = g_built_loader;
        sd.main = [](JageWorld* w, const JageTick*, void* u) {
            auto* st = static_cast<LoaderState*>(u);
            if (st->trigger_arena && st->arena_handle == 0) st->arena_handle = st->api->scene_load(w, "arena", 5, 1, 1);
            if (st->arena_handle != 0 && !st->loaded_arena && st->api->scene_state(w, st->arena_handle) == JAGE_SCENE_LOADED) st->loaded_arena = true;
            if (st->trigger_main_low && st->main_low_handle == 0) st->main_low_handle = st->api->scene_load(w, "main", 4, 1, 1);
            if (st->main_low_handle != 0 && !st->loaded_main_low && st->api->scene_state(w, st->main_low_handle) == JAGE_SCENE_LOADED) st->loaded_main_low = true;
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };

    pl::Options options;
    options.project = mount_root;
    options.profile = "desktop";
    options.tier = "high";
    options.change_tiers = {{8, "low"}};
    options.static_name = "built_impostors";
    options.static_entry = +entry_fn;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.fixed_hz = 60;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";

    const std::uint64_t bakes0 = rn::impostor_bake_count();
    const std::uint64_t hits0 = rn::impostor_packed_hit_count();
    const std::uint64_t binds0 = rn::project_asset_bind_count();
    pl::startup::begin_run();
    std::uint64_t bakes_boot = 0, hits_boot = 0, binds_boot = 0;
    std::uint64_t bakes_arena = 0, hits_arena = 0, binds_arena = 0;
    std::uint64_t bakes_low = 0, hits_low = 0, binds_low = 0;
    std::string final_tier;
    {
        pl::Host game(options);
        bool saw_boot = false, saw_arena = false, saw_low_tier = false;
        std::uint64_t after_low_frames = 0;
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && after_low_frames < 4;) {
            if (!game.frame()) break;
            if (!saw_boot && game.report().play_frames >= 2) {
                saw_boot = true;
                bakes_boot = rn::impostor_bake_count() - bakes0;
                hits_boot = rn::impostor_packed_hit_count() - hits0;
                binds_boot = rn::project_asset_bind_count() - binds0;
                state.trigger_arena = true;
            }
            if (saw_boot && !saw_arena && state.loaded_arena) {
                saw_arena = true;
                bakes_arena = rn::impostor_bake_count() - bakes0;
                hits_arena = rn::impostor_packed_hit_count() - hits0;
                binds_arena = rn::project_asset_bind_count() - binds0;
            }
            if (saw_arena && !saw_low_tier && game.report().quality_tier == "low") {
                saw_low_tier = true;
                state.trigger_main_low = true;
            }
            if (state.loaded_main_low) ++after_low_frames;
            p::sleep_ns(2'000'000);
        }
        bakes_low = rn::impostor_bake_count() - bakes0;
        hits_low = rn::impostor_packed_hit_count() - hits0;
        binds_low = rn::project_asset_bind_count() - binds0;
        final_tier = game.report().quality_tier;
        close_run(game);
        JAGE_CHECK(game.report().failure.empty());
    }
    pl::startup::end_run();
    g_built_loader = nullptr;
    std::printf("    built Host (high->low): boot(bakes=%llu hits=%llu binds=%llu) arena(bakes=%llu hits=%llu binds=%llu) low_main(bakes=%llu hits=%llu binds=%llu tier=%s)\n",
                static_cast<unsigned long long>(bakes_boot), static_cast<unsigned long long>(hits_boot), static_cast<unsigned long long>(binds_boot),
                static_cast<unsigned long long>(bakes_arena), static_cast<unsigned long long>(hits_arena), static_cast<unsigned long long>(binds_arena),
                static_cast<unsigned long long>(bakes_low), static_cast<unsigned long long>(hits_low), static_cast<unsigned long long>(binds_low), final_tier.c_str());
    JAGE_CHECK(final_tier == "low");
    JAGE_CHECK(bakes_boot == 0 && hits_boot == 1 && binds_boot == 1);
    JAGE_CHECK(bakes_arena == 0 && hits_arena == 2 && binds_arena == 2);
    JAGE_CHECK(bakes_low == 0 && hits_low == 3 && binds_low == 3);
    jage::jobs::stop();
    (void)p::remove_directory(root);
}

// Pipelined player TSan test: streamed TerrainLit, Skybox/6 Sided, Volume (LUT + dirt), and ReflectionProbe upload concurrently with Presentation reads.
JAGE_TEST(streamed_assets_tsan, terrain_lit_skybox_and_extra_docs_upload_with_concurrent_script_reads) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace rn = jage::renderer;
    namespace sc = jage::scene;

    std::unique_ptr<jage::rhi::Device> probe_dev = jage::test::create_native_device("player-streamed-assets-tsan-probe", true, "the streamed world");
    if (!probe_dev) return;
    probe_dev.reset();

    const jage::test::TempDir folder_tmp_7("player-streamed-assets-tsan", false);
    const std::string& folder = folder_tmp_7.path();
    (void)p::remove_directory(folder);
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "StreamedAssetsTsan", error));
    const std::string assets_dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")) &&
               p::create_directories(p::join(assets_dir, "materials")) &&
               p::create_directories(p::join(assets_dir, "textures")) &&
               p::create_directories(p::join(assets_dir, "volumes")));
    auto make_png = [](std::uint32_t side, std::uint8_t seed) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * side + x) * 4;
                img.pixels[i + 0] = static_cast<std::uint8_t>((x * 9 + seed) & 255);
                img.pixels[i + 1] = static_cast<std::uint8_t>((y * 11 + seed) & 255);
                img.pixels[i + 2] = 180;
                img.pixels[i + 3] = 255;
            }
        return as::encode_png(img);
    };
    as::Model quad_model;
    {
        as::MeshPrimitive prim;
        prim.name = "patch";
        prim.positions = {{-2, 0, -2}, {2, 0, -2}, {2, 0, 2}, {-2, 0, 2}};
        prim.normals.assign(4, as::Vec3{0, 1, 0});
        prim.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        prim.indices = {0, 1, 2, 0, 2, 3};
        prim.material = 0;
        prim.bounds_min = {-2, 0, -2};
        prim.bounds_max = {2, 0, 2};
        as::generate_tangents(prim);
        quad_model.meshes.push_back(as::MeshData{"patch", {prim}});
        quad_model.nodes.push_back(as::NodeData{"patch", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
        quad_model.roots = {0};
        as::MaterialData def_md;
        def_md.name = "Default";
        quad_model.materials.push_back(std::move(def_md));
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "models/patch.glb"), as::save_glb(quad_model)));
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/splat_" + std::to_string(i) + ".png"), make_png(64, static_cast<std::uint8_t>(11 * (i + 1)))));
        JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/norm_" + std::to_string(i) + ".png"), make_png(64, static_cast<std::uint8_t>(17 * (i + 1)))));
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/ctrl.png"), make_png(32, 71)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/holes.png"), make_png(32, 79)));
    for (const char* face : {"front", "back", "left", "right", "up", "down"}) {
        JAGE_CHECK(p::write_file(p::join(assets_dir, std::string("textures/sky_") + face + ".png"), make_png(32, static_cast<std::uint8_t>(face[0]))));
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/dirt.png"), make_png(32, 83)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/lut.png"), make_png(32, 89)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/probe.png"), make_png(32, 97)));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/terrain.material.json"),
        R"({"format": "jage-material", "version": 1, "shader": "TerrainLit", "properties": {"layers": [{}, {}, {}, {}]}, "textures": {"_Splat0": "textures/splat_0.png", "_Splat1": "textures/splat_1.png", "_Splat2": "textures/splat_2.png", "_Splat3": "textures/splat_3.png", "_Normal0": "textures/norm_0.png", "_Normal1": "textures/norm_1.png", "_Normal2": "textures/norm_2.png", "_Normal3": "textures/norm_3.png", "_Control": "textures/ctrl.png", "_TerrainHolesTexture": "textures/holes.png"}})"));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/sky.skybox.json"),
        R"({"format": "jage-material", "version": 1, "shader": "JAGE/FaceSky", "textures": {"pos_x": "textures/sky_right.png", "neg_x": "textures/sky_left.png", "pos_y": "textures/sky_up.png", "neg_y": "textures/sky_down.png", "pos_z": "textures/sky_front.png", "neg_z": "textures/sky_back.png"}})"));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "volumes/grade.volume.json"),
        R"({"format": "jage-volume-profile", "name": "grade", "effects": {"Bloom": {"dirt_texture": {"override": true, "value": "textures/dirt.png"}}, "ColorLookup": {"texture": {"override": true, "value": "textures/lut.png"}}}})"));

    jage::jobs::start();
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    std::uint64_t mesh_id = 0, mat_id = 0;
    {
        as::Database db(folder);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        const auto mrec = db.find_path("models/patch.glb");
        const auto trec = db.find_path("materials/terrain.material.json");
        const auto srec = db.find_path("materials/sky.skybox.json");
        const auto vrec = db.find_path("volumes/grade.volume.json");
        const auto prec = db.find_path("textures/probe.png");
        JAGE_CHECK(mrec != nullptr && trec != nullptr && srec != nullptr && vrec != nullptr && prec != nullptr);
        if (mrec == nullptr || trec == nullptr || srec == nullptr || vrec == nullptr || prec == nullptr) { jage::jobs::stop(); (void)p::remove_directory(folder); return; }
        std::string mesh_hex = mrec->id.str();
        mesh_id = mrec->id.value;
        for (const as::SubAsset& s : mrec->subassets) if (s.name == "mesh:patch") { mesh_id = s.id.value; mesh_hex = s.id.str(); }
        mat_id = trec->id.value;
        // Pre-derive TerrainLit slices into cache so runtime builds 0 mips.
        rn::TerrainMaterialPlan tplan;
        JAGE_CHECK(rn::plan_terrain_material_arrays(db, "materials/terrain.material.json", tplan, error));
        std::vector<rn::TerrainSlicePlan> slices;
        for (const rn::TerrainArrayPlan& ap : tplan.arrays) slices.insert(slices.end(), ap.slices.begin(), ap.slices.end());
        JAGE_CHECK(rn::prederive_terrain_slices(db.derivations(), slices).failed == 0);
        sc::Document main_doc;
        {
            jage::core::json::Object tr;
            tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(3.0), jage::core::json::Value(6.0)}));
            jage::core::json::Object cam;
            cam.emplace_back("main", jage::core::json::Value(true));
            auto& o = main_doc.create("camera", sc::LocalId{});
            o.components["Transform"] = jage::core::json::Value(std::move(tr));
            o.components["Camera"] = jage::core::json::Value(std::move(cam));
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(main_doc.save(scene_dir(project, "main"), issues));
        sc::Document prefab_doc;
        {
            jage::core::json::Object mr;
            mr.emplace_back("mesh", jage::core::json::Value(mesh_hex));
            mr.emplace_back("material", jage::core::json::Value(trec->id.str()));
            auto& root = prefab_doc.create("terrain_root", sc::LocalId{});
            root.components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
            jage::core::json::Object env_o;
            env_o.emplace_back("skybox", jage::core::json::Value(srec->id.str()));
            prefab_doc.create("env", root.id).components["Environment"] = jage::core::json::Value(std::move(env_o));
            jage::core::json::Object vol_o;
            vol_o.emplace_back("profile", jage::core::json::Value(vrec->id.str()));
            prefab_doc.create("vol", root.id).components["Volume"] = jage::core::json::Value(std::move(vol_o));
            jage::core::json::Object rp_o;
            rp_o.emplace_back("baked_texture", jage::core::json::Value(prec->id.str()));
            prefab_doc.create("probe", root.id).components["ReflectionProbe"] = jage::core::json::Value(std::move(rp_o));
        }
        JAGE_CHECK(project.add_document("terrain_pack", "prefab") && project.save(error));
        JAGE_CHECK(prefab_doc.save(scene_dir(project, "terrain_pack"), issues));
    }

    struct Probe {
        const JageApi* api = nullptr;
        std::uint64_t mesh_id = 0, mat_id = 0, spawned = 0, inst_mat = 0, frames = 0, reads = 0, ready_frames = 0;
        bool became_ready = false;
    };
    static Probe* g_p = nullptr;
    Probe state;
    state.mesh_id = mesh_id;
    state.mat_id = mat_id;
    g_p = &state;
    auto entry_fn = [](const JageApi* api, JageSim* sim, std::uint32_t) -> std::int32_t {
        g_p->api = api;
        JageSystemDesc sd{};
        sd.name = "test.streamed_assets_tsan_probe";
        sd.group = static_cast<std::uint32_t>(jage::sim::Group::Presentation);
        sd.user = g_p;
        sd.main = [](JageWorld* w, const JageTick*, void* u) {
            auto* st = static_cast<Probe*>(u);
            ++st->frames;
            if (st->spawned == 0) {
                const std::uint64_t h = st->api->prefab_handle("prefabs/terrain_pack", 20);
                if (h != 0) st->spawned = st->api->entity_instantiate(w, h);
            }
            if (st->spawned == 0) return;
            const std::int32_t ready = st->api->entity_visual_ready(w, st->spawned);
            (void)st->api->material_get_queue(st->mat_id);
            float col[4]{};
            (void)st->api->material_get(st->mat_id, JAGE_MATERIAL_COLOR, "_BaseColor", 10, col);
            JageMeshInfo mi{};
            (void)st->api->mesh_info(st->mesh_id, &mi);
            ++st->reads;
            if (st->inst_mat == 0 && st->frames >= 2) st->inst_mat = st->api->material_instance(w, st->spawned);
            if (st->frames >= 2) {
                JageDrawParams dp{};
                dp.mesh = st->mesh_id;
                dp.material = st->mat_id;
                dp.layers = 1u;
                const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                st->api->draw_mesh(&dp, identity, 1, nullptr);
            }
            if (ready == 1) { st->became_ready = true; ++st->ready_frames; }
        };
        return api->sim_add_system(sim, &sd) != 0 ? 1 : 0;
    };

    pl::Options options;
    options.project = folder;
    options.static_name = "streamed_assets_tsan";
    options.static_entry = +entry_fn;
    options.window = false;
    options.headless = false;
    options.pipelined = true;
    options.fixed_hz = 0;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    options.frames = 0;

    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (state.ready_frames < 4 && deadline.open()) {
            if (!game.frame()) break;
            p::sleep_ns(2'000'000);
        }
        close_run(game);
        const pl::Report& rep = game.report();
        JAGE_CHECK(rep.failure.empty() && rep.exit_code == 0);
        JAGE_CHECK(state.spawned != 0 && state.inst_mat != 0 && state.became_ready && state.ready_frames >= 4 && state.reads >= 4);
        JAGE_CHECK(rep.play_prefab_binds_async >= 1 && rep.play_prefab_upload_frames >= 1);
    }
    pl::startup::end_run();
    g_p = nullptr;
    jage::jobs::stop();
    (void)p::remove_directory(folder);
}

namespace {
class TerrainMemoryMount final : public jage::platform::MountedTree {
public:
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    mutable std::atomic<std::size_t> layer_png_reads{0};
    mutable std::function<void()> at_world_index;  // runs once, in the thread that reads the world's index next
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        if (relative.ends_with("/world.jageworld"))
            if (const auto once = std::exchange(at_world_index, nullptr)) once();
        if (relative.starts_with("assets/terrain_layers/") && relative.ends_with(".png")) {
            layer_png_reads.fetch_add(1, std::memory_order_relaxed);
        }
        const auto it = files.find(relative);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view relative, jage::platform::FileInfo& out) const override {
        if (const auto it = files.find(relative); it != files.end()) {
            out = jage::platform::FileInfo{};
            out.name = std::string(jage::platform::file_name(relative));
            out.size = it->second.size();
            out.directory = false;
            return true;
        }
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        for (const auto& [k, v] : files) {
            if (prefix.empty() || k.starts_with(prefix)) {
                out = jage::platform::FileInfo{};
                out.name = std::string(jage::platform::file_name(relative));
                out.directory = true;
                return true;
            }
        }
        return false;
    }
    bool list(std::string_view relative, std::vector<jage::platform::FileInfo>& out) const override {
        out.clear();
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        std::map<std::string, jage::platform::FileInfo> uniq;
        for (const auto& [k, v] : files) {
            if (!prefix.empty() && !k.starts_with(prefix)) continue;
            const std::string_view tail = std::string_view(k).substr(prefix.size());
            const std::size_t slash = tail.find('/');
            const std::string name(slash == std::string_view::npos ? tail : tail.substr(0, slash));
            auto& info = uniq[name];
            info.name = name;
            if (slash != std::string_view::npos) info.directory = true;
            else info.size = v.size();
        }
        for (auto& [k, v] : uniq) out.push_back(std::move(v));
        return !out.empty();
    }
};

void collect_mount_tree(const std::string& dir, const std::string& rel, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& out) {
    std::vector<jage::platform::FileInfo> entries;
    if (!jage::platform::list_directory(dir, entries)) return;
    for (const auto& f : entries) {
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        const std::string full = jage::platform::join(dir, f.name);
        if (f.directory) collect_mount_tree(full, r, out);
        else { std::vector<std::uint8_t> bytes; if (jage::platform::read_file(full, bytes)) out[r] = std::move(bytes); }
    }
}
}  // namespace

// A built read-only client whose terrain.layers.json is deleted fails start_terrain with an Error and 0 CPU mips built.
JAGE_TEST(streamed_assets_tsan, read_only_mount_missing_terrain_layers_fails_with_error_and_no_cpu_fallback) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    std::unique_ptr<jage::rhi::Device> probe_dev = jage::test::create_native_device("player-missing-terrain-layers-probe", true, "the streamed world");
    if (!probe_dev) return;
    probe_dev.reset();
    if (!jage::jobs::started()) jage::jobs::start();

    const jage::test::TempDir root_tmp_8("player-missing-terrain-layers", false);
    const std::string& root = root_tmp_8.path();
    (void)p::remove_directory(root);
    const std::string proj = p::join(root, "project");
    std::string error;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 4;
    sc::WorldReport wrep;
    JAGE_CHECK(sc::generate_synthetic_world(proj, spec, wrep, error));
    JAGE_CHECK(p::create_directories(p::join(proj, "assets/terrain_layers")));
    auto make_png = [](std::uint32_t side, std::uint8_t seed) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
            img.pixels[i + 0] = static_cast<std::uint8_t>((seed + i) & 255);
            img.pixels[i + 1] = static_cast<std::uint8_t>((seed * 3 + i) & 255);
            img.pixels[i + 2] = 160;
            img.pixels[i + 3] = 255;
        }
        return as::encode_png(img);
    };
    jage::core::json::Array jlayers;
    for (int i = 0; i < 4; ++i) {
        const std::string af = "a" + std::to_string(i) + ".png";
        JAGE_CHECK(p::write_file(p::join(proj, "assets/terrain_layers/" + af), make_png(64, static_cast<std::uint8_t>(i * 11 + 3))));
        jage::core::json::Object lo;
        lo.emplace_back("index", jage::core::json::Value(i));
        lo.emplace_back("albedo", jage::core::json::Value(af));
        lo.emplace_back("tile_size", jage::core::json::Value(10.0));
        jlayers.emplace_back(std::move(lo));
    }
    JAGE_CHECK(p::write_text(p::join(proj, "assets/terrain_layers/layers.json"), jage::core::json::write(jage::core::json::Value(jage::core::json::Object{{"layers", jage::core::json::Value(std::move(jlayers))}}))));
    // Keep a0.png referenced by a non-material asset so the pack test verifies a0.png stays while exclusive a1..a3.png are stripped.
    JAGE_CHECK(p::write_text(p::join(proj, "assets/keep_a0.txt"), "terrain_layers/a0.png\n"));
    {
        std::string ptxt;
        JAGE_CHECK(p::read_text(p::join(proj, "project.json"), ptxt));
        jage::core::json::Value pdoc;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(ptxt, pdoc, pe));
        jage::core::json::Object client_o;
        client_o.emplace_back("terrain_layers", jage::core::json::Value("assets/terrain_layers/layers.json"));
        jage::core::json::Object stream_o;
        stream_o.emplace_back("client", jage::core::json::Value(std::move(client_o)));
        if (auto* so = pdoc.find("settings"); so != nullptr && so->type() == jage::core::json::Type::Object) {
            so->as_object().emplace_back("streaming", jage::core::json::Value(std::move(stream_o)));
        } else {
            jage::core::json::Object settings_o;
            settings_o.emplace_back("streaming", jage::core::json::Value(std::move(stream_o)));
            pdoc.as_object().emplace_back("settings", jage::core::json::Value(std::move(settings_o)));
        }
        JAGE_CHECK(p::write_text(p::join(proj, "project.json"), jage::core::json::write(pdoc)));
    }
    as::Database db(proj);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const std::string runtime = p::join(root, "runtime");
    const std::string out = p::join(root, "out");
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"family\": \"desktop\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));
    jage::build::BuildOptions bo;
    bo.project = proj;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    JAGE_CHECK(jage::build::build_project(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string orig_mount = p::join(root, "content-src");
    content.mount(orig_mount);
    auto tree = std::make_shared<TerrainMemoryMount>();
    collect_mount_tree(orig_mount, "", tree->files);
    p::unmount(orig_mount);
    const std::string desc_rel = "streaming/world/" + std::string(jage::terrain::kTerrainLayersFile);
    JAGE_CHECK(tree->files.contains(desc_rel));
    // Exclusive streamed-terrain layer PNGs (a1..a3) are stripped from the built pack; layers.json and non-material-referenced a0.png stay.
    JAGE_CHECK(tree->files.contains("assets/terrain_layers/layers.json"));
    JAGE_CHECK(tree->files.contains("assets/terrain_layers/a0.png"));
    JAGE_CHECK(!tree->files.contains("assets/terrain_layers/a1.png") && !tree->files.contains("assets/terrain_layers/a2.png") && !tree->files.contains("assets/terrain_layers/a3.png"));
    const std::vector<std::uint8_t> saved_desc = tree->files.contains(desc_rel) ? tree->files.at(desc_rel) : std::vector<std::uint8_t>{};
    // Delete terrain.layers.json while keeping terrain.jagefar and assets/terrain_layers/* intact.
    tree->files.erase(desc_rel);
    const std::string bad_mount = p::join(root, "mount-no-layers");
    p::mount(bad_mount, tree);

    struct DiagCap {
        std::mutex mu;
        std::size_t errors = 0;
        static void fn(const jage::core::Diagnostic& d, void* u, void*) {
            auto* self = static_cast<DiagCap*>(u);
            if (d.severity == jage::core::Severity::Error && d.message.find("terrain.layers.json") != std::string::npos) {
                std::lock_guard lk(self->mu);
                ++self->errors;
            }
        }
    } cap;
    jage::core::set_diagnostic_listener(&DiagCap::fn, &cap, nullptr);
    jage::scene::Project mp;
    JAGE_CHECK(mp.open(bad_mount, error));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("player-missing-terrain-layers", true);
    JAGE_CHECK(dev != nullptr);
    if (dev != nullptr) {
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World w;
        (void)w.create<jage::scene::Transform, jage::renderer::Camera>();
        pl::ContentSource csrc;
        csrc.base = out;
        csrc.key = jage::build::SigningKey::development().public_hex();
        csrc.cache = p::join(root, "content-cache");
        const as::MipBuildStats m0 = as::mip_build_stats();
        pl::ClientStreaming cs;
        cs.set_waits(true);
        std::string serr;
        const bool started = cs.start(w, renderer, mp, "world", "desktop", true, csrc, [] {}, serr);
        const as::MipBuildStats md = as::mip_build_stats() - m0;
        std::printf("    missing terrain.layers.json: started=%d errors=%zu mips=%llu err=%s\n",
                    started ? 1 : 0, cap.errors, static_cast<unsigned long long>(md.engine_total()), serr.c_str());
        JAGE_CHECK(!started && serr.find("terrain.layers.json") != std::string::npos);
        JAGE_CHECK(cap.errors >= 1 && md.engine_total() == 0);
        // Restoring terrain.layers.json on the same read-only mount succeeds with 0 mips built and 0 layer PNG reads, even with layer PNGs absent.
        if (!saved_desc.empty()) {
            tree->files[desc_rel] = saved_desc;
            tree->layer_png_reads.store(0, std::memory_order_relaxed);
            {
                jage::ecs::World w_ok;
                (void)w_ok.create<jage::scene::Transform, jage::renderer::Camera>();
                const as::MipBuildStats m1 = as::mip_build_stats();
                pl::ClientStreaming cs_ok;
                cs_ok.set_waits(true);
                std::string ok_err;
                const bool ok_started = cs_ok.start(w_ok, renderer, mp, "world", "desktop", true, csrc, [] {}, ok_err);
                const as::MipBuildStats md_ok = as::mip_build_stats() - m1;
                const std::size_t png_reads_present = tree->layer_png_reads.load(std::memory_order_relaxed);
                std::printf("    restored terrain.layers.json: started=%d mips=%llu layer_png_reads=%zu\n",
                            ok_started ? 1 : 0, static_cast<unsigned long long>(md_ok.engine_total()), png_reads_present);
                JAGE_CHECK(ok_started && md_ok.engine_total() == 0 && png_reads_present == 0);
            }
            for (int i = 0; i < 4; ++i) tree->files.erase("assets/terrain_layers/a" + std::to_string(i) + ".png");
            tree->layer_png_reads.store(0, std::memory_order_relaxed);
            {
                jage::ecs::World w_nopng;
                (void)w_nopng.create<jage::scene::Transform, jage::renderer::Camera>();
                const as::MipBuildStats m2 = as::mip_build_stats();
                pl::ClientStreaming cs_nopng;
                cs_nopng.set_waits(true);
                std::string nopng_err;
                const bool nopng_started = cs_nopng.start(w_nopng, renderer, mp, "world", "desktop", true, csrc, [] {}, nopng_err);
                const as::MipBuildStats md_nopng = as::mip_build_stats() - m2;
                const std::size_t png_reads_absent = tree->layer_png_reads.load(std::memory_order_relaxed);
                std::printf("    read-only without layer PNGs: started=%d mips=%llu layer_png_reads=%zu err=%s\n",
                            nopng_started ? 1 : 0, static_cast<unsigned long long>(md_nopng.engine_total()), png_reads_absent, nopng_err.c_str());
                JAGE_CHECK(nopng_started && md_nopng.engine_total() == 0 && png_reads_absent == 0);
            }
            // a stream that ends while its thread reads the release keeps what the thread reads until the thread is joined
            {
                std::atomic<bool> reading{false};
                std::atomic<long> before{0}, after{0};
                tree->at_world_index = [&] {
                    before = mp.resolved_root().use_count();  // the stream's content holds the folder too
                    reading = true;
                    p::sleep_ns(300'000'000);
                    after = mp.resolved_root().use_count();
                };
                jage::ecs::World w_end;
                (void)w_end.create<jage::scene::Transform, jage::renderer::Camera>();
                std::string end_err;
                {
                    pl::ClientStreaming cs_end;
                    JAGE_CHECK(cs_end.start(w_end, renderer, mp, "world", "desktop", true, csrc, [] {}, end_err));
                    for (const jage::test::HangDeadline deadline; deadline.open() && !reading;) p::sleep_ns(1'000'000);
                }
                std::printf("    ended while its thread reads: %ld holders of the folder before, %ld after\n", before.load(), after.load());
                JAGE_CHECK(reading && after == before);
            }
        }
    }
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    p::unmount(bad_mount);
    jage::jobs::stop();
    (void)p::remove_directory(root);
}

// Built read-only client with srgb: false and external colour_map under assets/ strips raw PNGs and starts ClientStreaming with 0 mips built.
JAGE_TEST(streamed_assets_tsan, read_only_mount_unorm_layers_and_external_colour_map_starts_cleanly) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    std::unique_ptr<jage::rhi::Device> probe_dev = jage::test::create_native_device("player-unorm-terrain-probe", true, "the streamed world");
    if (!probe_dev) return;
    probe_dev.reset();
    if (!jage::jobs::started()) jage::jobs::start();

    const jage::test::TempDir root_tmp("player-unorm-terrain-layers", false);
    const std::string& root = root_tmp.path();
    (void)p::remove_directory(root);
    const std::string proj = p::join(root, "project");
    std::string error;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 2;
    sc::WorldReport wrep;
    JAGE_CHECK(sc::generate_synthetic_world(proj, spec, wrep, error));
    JAGE_CHECK(p::create_directories(p::join(proj, "assets/terrain_layers")));
    auto make_png = [](std::uint32_t side, std::uint8_t val) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.assign(static_cast<std::size_t>(side) * side * 4u, val);
        for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
        return as::encode_png(img);
    };
    JAGE_CHECK(p::write_file(p::join(proj, "assets/terrain_layers/a0.png"), make_png(32, 128)));
    JAGE_CHECK(p::write_file(p::join(proj, "assets/terrain_layers/a1.png"), make_png(32, 180)));
    JAGE_CHECK(p::write_file(p::join(proj, "assets/terrain_layers/far.png"), make_png(64, 128)));
    JAGE_CHECK(p::write_text(p::join(proj, "assets/terrain_layers/layers.json"),
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far.png\",\"colour_map_srgb\":false,"
                             "\"layers\":[{\"index\":0,\"albedo\":\"a0.png\"},{\"index\":1,\"albedo\":\"a1.png\"}]}"));
    {
        std::string ptxt;
        JAGE_CHECK(p::read_text(p::join(proj, "project.json"), ptxt));
        jage::core::json::Value pdoc;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(ptxt, pdoc, pe));
        jage::core::json::Object client_o;
        client_o.emplace_back("terrain_layers", jage::core::json::Value("assets/terrain_layers/layers.json"));
        jage::core::json::Object stream_o;
        stream_o.emplace_back("client", jage::core::json::Value(std::move(client_o)));
        if (auto* so = pdoc.find("settings"); so != nullptr && so->type() == jage::core::json::Type::Object) {
            so->as_object().emplace_back("streaming", jage::core::json::Value(std::move(stream_o)));
        } else {
            jage::core::json::Object settings_o;
            settings_o.emplace_back("streaming", jage::core::json::Value(std::move(stream_o)));
            pdoc.as_object().emplace_back("settings", jage::core::json::Value(std::move(settings_o)));
        }
        JAGE_CHECK(p::write_text(p::join(proj, "project.json"), jage::core::json::write(pdoc)));
    }
    as::Database db(proj);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const std::string runtime = p::join(root, "runtime");
    const std::string out = p::join(root, "out");
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"family\": \"desktop\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));
    jage::build::BuildOptions bo;
    bo.project = proj;
    bo.platform = jage::build::host_platform();
    bo.out = out;
    bo.runtime = runtime;
    jage::build::BuildResult br;
    JAGE_CHECK(jage::build::build_project(bo, br, error));
    jage::build::Content content;
    JAGE_CHECK(content.open(out, jage::build::SigningKey::development().public_hex(), error));
    const std::string orig_mount = p::join(root, "content-src");
    content.mount(orig_mount);
    auto tree = std::make_shared<TerrainMemoryMount>();
    collect_mount_tree(orig_mount, "", tree->files);
    p::unmount(orig_mount);
    const std::string desc_rel = "streaming/world/" + std::string(jage::terrain::kTerrainLayersFile);
    JAGE_CHECK(tree->files.contains(desc_rel));
    JAGE_CHECK(tree->files.contains("assets/terrain_layers/layers.json"));
    JAGE_CHECK(!tree->files.contains("assets/terrain_layers/a0.png") && !tree->files.contains("assets/terrain_layers/a1.png") && !tree->files.contains("assets/terrain_layers/far.png"));
    const std::string ro_mount = p::join(root, "mount-unorm");
    p::mount(ro_mount, tree);
    jage::scene::Project mp;
    JAGE_CHECK(mp.open(ro_mount, error));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("player-unorm-terrain", true);
    JAGE_CHECK(dev != nullptr);
    if (dev != nullptr) {
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World w;
        (void)w.create<jage::scene::Transform, jage::renderer::Camera>();
        pl::ContentSource csrc;
        csrc.base = out;
        csrc.key = jage::build::SigningKey::development().public_hex();
        csrc.cache = p::join(root, "content-cache");
        tree->layer_png_reads.store(0, std::memory_order_relaxed);
        const as::MipBuildStats m0 = as::mip_build_stats();
        pl::ClientStreaming cs;
        cs.set_waits(true);
        std::string serr;
        const bool started = cs.start(w, renderer, mp, "world", "desktop", true, csrc, [] {}, serr);
        const as::MipBuildStats md = as::mip_build_stats() - m0;
        const std::size_t png_reads = tree->layer_png_reads.load(std::memory_order_relaxed);
        std::printf("    unorm + external colour_map read-only start: started=%d mips=%llu png_reads=%zu err=%s\n",
                    started ? 1 : 0, static_cast<unsigned long long>(md.engine_total()), png_reads, serr.c_str());
        JAGE_CHECK(started && md.engine_total() == 0 && png_reads == 0);
    }
    p::unmount(ro_mount);
    jage::jobs::stop();
    (void)p::remove_directory(root);
}

namespace {
// A loose project whose scene shows a Lit material with a TGA base map stamped one day back, scanned, its index made version 1.
struct SettleProject {
    jage::test::TempDir dir;
    std::string folder;
    bool ok = false;
    explicit SettleProject(const char* tag) : dir(tag, false), folder(dir.path()) {
        namespace p = jage::platform;
        namespace sc = jage::scene;
        std::string error;
        if (!sc::Project::create(folder, "Settle", error)) return;
        (void)p::create_directories(p::join(folder, "assets/textures"));
        (void)p::create_directories(p::join(folder, "assets/materials"));
        jage::assets::Image img;
        img.width = img.height = 16;
        img.pixels.assign(16 * 16 * 4, 200);
        const std::string tex = p::join(folder, "assets/textures/base.tga");
        if (!p::write_file(tex, jage::assets::encode_tga(img))) return;
        if (!p::set_modified_time(tex, (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000)) return;
        jage::renderer::MaterialAsset m;
        m.shader = "Lit";
        m.textures["_BaseMap"] = "textures/base.tga";
        if (!p::write_text(p::join(folder, "assets/materials/m.material.json"), jage::core::json::write(m.to_json()))) return;
        std::string material;
        {
            jage::assets::Database db(folder);
            if (!db.open()) return;
            db.scan();
            const auto rec = db.find_path("materials/m.material.json");
            if (rec == nullptr || !db.save()) return;
            material = rec->id.str();
        }
        sc::Project project;
        if (!project.open(folder, error)) return;
        sc::Document d;
        jage::core::json::Object tr;
        tr.emplace_back("position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(5.0)}));
        jage::core::json::Object cam;
        cam.emplace_back("main", jage::core::json::Value(true));
        auto& c = d.create("camera", sc::LocalId{});
        c.components["Transform"] = jage::core::json::Value(std::move(tr));
        c.components["Camera"] = jage::core::json::Value(std::move(cam));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(material));
        d.create("renderer", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        std::vector<sc::Issue> issues;
        ok = project.save_document("main", d, issues, error) && old_index();
    }
    // the index as an older binary leaves it: version 1, no settled marks
    bool old_index() const {
        namespace p = jage::platform;
        const std::string file = p::join(folder, "cache/index.json");
        std::string text;
        jage::core::json::Value v;
        jage::core::json::ParseError err;
        if (!p::read_text(file, text) || !jage::core::json::parse(text, v, err)) return false;
        for (auto& [k, val] : v.as_object()) {
            if (k == "version") val = jage::core::json::Value(1);
            if (k == "records") for (jage::core::json::Value& r : val.as_array()) std::erase_if(r.as_object(), [](const auto& f) { return f.first == "settled"; });
        }
        return p::write_text(file, jage::core::json::write(v));
    }
    bool texture_settled() const {
        std::string text;
        jage::core::json::Value v;
        jage::core::json::ParseError err;
        if (!jage::platform::read_text(jage::platform::join(folder, "cache/index.json"), text) || !jage::core::json::parse(text, v, err)) return false;
        for (const jage::core::json::Value& r : v.find("records")->as_array())
            if (r.find("path")->as_string() == "textures/base.tga") { const auto* s = r.find("settled"); return s != nullptr && s->as_bool(); }
        return false;
    }
};

struct SettleLines {
    std::mutex mutex;
    std::vector<std::string> lines;
    static void fn(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.subsystem != "assets") return;
        auto* self = static_cast<SettleLines*>(user);
        const std::lock_guard lock(self->mutex);
        self->lines.emplace_back(d.message);
    }
    bool said(std::string_view part) {
        const std::lock_guard lock(mutex);
        return std::ranges::any_of(lines, [&](const std::string& l) { return l.find(part) != std::string::npos; });
    }
};

// A standalone run of the project for `play_frames` frames after its scene is up; false when it did not get there.
bool settle_run(const std::string& folder, std::uint64_t play_frames) {
    pl::Options options;
    options.project = folder;
    options.window = false;
    options.headless = false;
    options.pipelined = false;
    options.fixed_hz = 60;
    options.width = 64;
    options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    pl::startup::begin_run();
    bool reached = false;
    {
        pl::Host game(options);
        for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open();) {
            if (!game.frame()) break;
            if (game.report().play_frames >= play_frames) { reached = true; break; }
        }
        close_run(game);
        reached = reached && game.report().failure.empty();
    }
    pl::startup::end_run();
    return reached;
}
}  // namespace

// Bug: jage play of a fresh copy stood 99 s before its first frame, reading every scene file for the stencil answer one after the other.
JAGE_TEST(frame_host, a_players_first_frames_wait_for_no_stencil_scan_and_its_answer_turns_the_masks_on) {
    if (!jage::test::require_native_backend("the stencil answer of a start")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir("framehost-stencil", false);
    struct Missing {
        std::atomic<int> said{0};
        static void sink(const jage::core::Diagnostic& d, void* user) { if (d.message.find("need a stencil target") != std::string_view::npos) static_cast<Missing*>(user)->said.fetch_add(1); }
    } missing;
    void* user_before = nullptr;
    const jage::core::DiagnosticSink sink_before = jage::core::diagnostic_sink(&user_before);
    jage::core::set_diagnostic_sink(&Missing::sink, &missing);
    // without a camera no frame is drawn, and nothing waits for the answer's pipelines
    for (const bool camera : {true, false}) {
        const std::string root = dir.child(camera ? "seen" : "unseen");
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(root, "Masked", error));
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(root, "scenes/main"), issues));
        doc.create("Mask", {}).components["SpriteMask"] = jage::core::json::Value(jage::core::json::Object{});
        if (camera) doc.create("Camera", {}).components["Camera"] = jage::core::json::Value(jage::core::json::Object{{"main", jage::core::json::Value(true)}});
        JAGE_CHECK(doc.save(jage::platform::join(root, "scenes/main"), issues));
        pl::Options options;
        options.project = root;
        options.window = false;
        options.width = options.height = 64;
        options.splash = pl::SplashMode::Off;
        options.prewarm = false;
        options.audio_device = "none";
        pl::startup::begin_run();
        jage::renderer::hold_stencil_jobs(true);
        {
            pl::Host game(options);
            const jage::test::HangDeadline deadline(kRunHangSeconds);
            while (deadline.open() && game.report().play_frames < 5 && game.frame()) {}
            const std::uint64_t held = game.report().play_frames;
            const bool pending = game.stencil_pending();
            jage::renderer::hold_stencil_jobs(false);
            while (deadline.open() && game.stencil_pending() && game.frame()) {}
            const std::uint64_t answered = game.report().play_frames;
            while (deadline.open() && game.report().play_frames < answered + 3 && game.frame()) {}
            std::printf("    %s a camera: %llu frames while the scan was held (pending %d), drawn with the answer after %llu, %d reports of a missing target\n", camera ? "with" : "without", static_cast<unsigned long long>(held), pending ? 1 : 0,
                        static_cast<unsigned long long>(answered), missing.said.load());
            JAGE_CHECK(held >= 5 && pending && !game.stencil_pending() && game.report().play_frames == answered + 3 && missing.said.load() == 0 && game.report().failure.empty());
            close_run(game);
        }
        pl::startup::end_run();
    }
    jage::core::set_diagnostic_sink(sink_before, user_before);
}

// Bug: a start of a loose project read every scene and prefab for its mirrored materials before it opened the device, 2.6 s of a large one.
JAGE_TEST(frame_host, a_players_first_frames_wait_for_no_scan_for_mirrored_materials) {
    if (!jage::test::require_native_backend("the mirrored materials of a start")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    if (jage::jobs::worker_count() < 2) { std::printf("    one worker: nothing runs beside the start\n"); return; }
    const jage::test::TempDir dir("framehost-mirrored", false);
    const std::string root = dir.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Mirrored", error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(jage::platform::join(root, "scenes/main"), issues));
    doc.create("Camera", {}).components["Camera"] = jage::core::json::Value(jage::core::json::Object{{"main", jage::core::json::Value(true)}});
    JAGE_CHECK(doc.save(jage::platform::join(root, "scenes/main"), issues));
    pl::Options options;
    options.project = root;
    options.window = false;
    options.width = options.height = 64;
    options.splash = pl::SplashMode::Off;
    options.prewarm = false;
    options.audio_device = "none";
    pl::startup::begin_run();
    struct Held { Held() { jage::renderer::FlippedScan::hold_for_test(true); } ~Held() { jage::renderer::FlippedScan::hold_for_test(false); } };
    std::optional<Held> held(std::in_place);
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (deadline.open() && game.report().play_frames < 5 && game.frame()) {}
        const bool drew = game.report().play_frames >= 5, open = game.mirrored_scan_pending();
        held.reset();
        while (deadline.open() && game.mirrored_scan_pending() && game.frame()) {}
        const std::uint64_t answered = game.report().play_frames;
        while (deadline.open() && game.report().play_frames < answered + 3 && game.frame()) {}
        std::printf("    drew %d while the scan was held (pending %d), pending after it %d\n", drew ? 1 : 0, open ? 1 : 0, game.mirrored_scan_pending() ? 1 : 0);
        JAGE_CHECK(drew && open && !game.mirrored_scan_pending() && game.report().play_frames == answered + 3 && game.report().failure.empty());
        close_run(game);
    }
    pl::startup::end_run();
}

// Ruling 3: jage play persists what its binds verified, after the first frame on a job, so the next run reads nothing; an editor's lock keeps it out.
JAGE_TEST(frame_host, a_run_settles_what_its_binds_verified_and_the_next_run_reads_nothing) {
    if (!jage::test::require_native_backend("settled index after a run")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    SettleProject project("framehost-settle");
    JAGE_CHECK(project.ok);
    if (!project.ok) return;
    SettleLines seen;
    jage::core::set_diagnostic_listener(&SettleLines::fn, &seen, nullptr);
    JAGE_CHECK(settle_run(project.folder, 5));
    JAGE_CHECK(seen.said("verified by content") && project.texture_settled());
    seen.lines.clear();
    JAGE_CHECK(settle_run(project.folder, 5));
    JAGE_CHECK(!seen.said("verified by content"));
    JAGE_CHECK(project.old_index());
    {
        jage::platform::FileLock editor;
        JAGE_CHECK(editor.acquire(jage::platform::join(project.folder, "cache/editor.lock")));
        JAGE_CHECK(settle_run(project.folder, 5));
        JAGE_CHECK(!project.texture_settled() && seen.said("an editor holds the project"));
    }
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    jage::jobs::stop();
}

// A run that ends in the frame after its first, its settle job queued, leaves an index that parses; without the job system the exit saves.
JAGE_TEST(frame_host, a_run_that_ends_at_once_or_without_jobs_leaves_a_whole_index) {
    if (!jage::test::require_native_backend("settled index at exit")) return;
    SettleProject project("framehost-settle-exit");
    JAGE_CHECK(project.ok);
    if (!project.ok) return;
    jage::jobs::start();
    JAGE_CHECK(settle_run(project.folder, 1));
    jage::jobs::stop();
    jage::core::json::Value v;
    jage::core::json::ParseError err;
    std::string text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(project.folder, "cache/index.json"), text) && jage::core::json::parse(text, v, err) && v.find("records") != nullptr);
    // the job ran, or the exit save after waiting for it wrote the mark
    JAGE_CHECK(project.texture_settled());
    JAGE_CHECK(project.old_index() && !jage::jobs::started());
    JAGE_CHECK(settle_run(project.folder, 2));
    JAGE_CHECK(project.texture_settled());
}

JAGE_TEST(frame_host, frame_driven_host_populates_memory_report_and_footprint) {
    const ClockGuard clocks;
    pl::Options options;
    options.project = JAGE_FRAME_PROJECT;
    options.modules = {JAGE_FRAME_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 4;
    jage::core::reset();
    jage::jobs::start();
    pl::startup::begin_run();
    {
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        bool more = true;
        while (more && deadline.open()) more = game.frame();
        JAGE_CHECK(!more);
        const pl::Report& rep = game.report();
        JAGE_CHECK(rep.failure.empty() && rep.exit_code == 0 && rep.frames == 4);
        JAGE_CHECK(rep.footprint_bytes > 0);
        JAGE_CHECK(rep.memory.footprint > 0 && rep.memory.footprint == rep.footprint_bytes);
        JAGE_CHECK(!rep.memory.heap_source.empty() && !rep.memory.rows.empty());
        JAGE_CHECK(jage::core::latest_value("player.memory_report", false) >= 0);
    }
    pl::startup::end_run();
    jage::jobs::stop();
}

// Flipped shader census across empty-cache streamed start, built manifest/begin_game, and read-only ClientStreaming updates.
JAGE_TEST(streamed_assets_tsan, affine_flipped_census_empty_cache_and_built_readonly_swap) {
    const ClockGuard clocks;
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace sc = jage::scene;
    namespace j = jage::core::json;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("player-affine-census", true, "the streamed world");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();

    const jage::test::TempDir root_tmp("player-affine-census", false);
    const std::string& root = root_tmp.path();
    (void)p::remove_directory(root);
    const std::string proj_dir = p::join(root, "project");
    std::string error;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    sc::WorldReport wrep;
    JAGE_CHECK(sc::generate_synthetic_world(proj_dir, spec, wrep, error));
    JAGE_CHECK(p::create_directories(p::join(proj_dir, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(proj_dir, "assets/materials/m1.material.json"), "{\"shader\":\"Lit\",\"double_sided\":false}\n"));
    JAGE_CHECK(p::write_text(p::join(proj_dir, "assets/materials/m2.material.json"), "{\"shader\":\"Lit\",\"double_sided\":false}\n"));
    as::Database db(proj_dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto m1_rec = db.find_path("materials/m1.material.json");
    const auto m2_rec = db.find_path("materials/m2.material.json");
    JAGE_CHECK(m1_rec != nullptr && m2_rec != nullptr);
    if (!m1_rec || !m2_rec) return;
    const std::string m1_id = m1_rec->id.str();
    const std::string m2_id = m2_rec->id.str();
    JAGE_CHECK(!m1_id.empty() && !m2_id.empty() && m1_id != m2_id);
    // verify client package kRenderBatchKey splits unmirrored vs mirrored static MeshRenderer rows
    {
        const jage::schema::Type* mr_type = jage::schema::find_type("MeshRenderer");
        const jage::schema::Type* tr_type = jage::schema::find_type("Transform");
        JAGE_CHECK(mr_type != nullptr && tr_type != nullptr);
        if (mr_type && tr_type) {
            sc::Document cdoc;
            cdoc.set_name("world/c_0_0");
            j::Value mr_val = jage::schema::to_json(*mr_type, mr_type->defaults);
            mr_val.set("mesh", j::Value("0000000000000001"));
            mr_val.set("material", j::Value(m1_id));
            sc::Entity& ea = cdoc.create("Pos", {});
            j::Value ta = jage::schema::to_json(*tr_type, tr_type->defaults);
            ta.set("position", j::Value(j::Array{j::Value(10.0), j::Value(0.0), j::Value(10.0)}));
            ea.components["Transform"] = std::move(ta);
            ea.components["MeshRenderer"] = mr_val;
            sc::Entity& eb = cdoc.create("Neg", {});
            eb.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(j::Array{
                j::Value(-1.0), j::Value(0.0), j::Value(0.0),
                j::Value(0.25), j::Value(1.0), j::Value(0.0),
                j::Value(0.0), j::Value(0.0), j::Value(1.0),
                j::Value(20.0), j::Value(0.0), j::Value(10.0)
            })}});
            eb.components["MeshRenderer"] = mr_val;
            sc::WorldGrid g; g.cell = 64; g.count_x = g.count_z = 2;
            jage::streaming::ChunkSlot slot; slot.grid = &g; slot.x = 0; slot.z = 0; slot.chunk = 0;
            std::vector<std::uint8_t> cbytes;
            jage::streaming::ClientStats cstats;
            std::vector<sc::Issue> cissues;
            JAGE_CHECK(jage::streaming::bake_client_package(cdoc, root, slot, cbytes, cstats, cissues) && cissues.empty());
            JAGE_CHECK(cstats.batched == 2 && cstats.archetypes == 2);
            // unmirrored TRS MeshRenderer chunk: ClientPackage::entities matches f11d8c256 bit for bit (34256 bytes)
            sc::Document udoc;
            udoc.set_name("world/c_0_0");
            j::Value umr = jage::schema::to_json(*mr_type, mr_type->defaults);
            umr.set("mesh", j::Value("0000000000000001"));
            umr.set("material", j::Value("0000000000000002"));
            sc::Entity& ua = udoc.create("Pos1", {}, {}, 0x3001ull);
            j::Value uta = jage::schema::to_json(*tr_type, tr_type->defaults);
            uta.set("position", j::Value(j::Array{j::Value(10.0), j::Value(0.0), j::Value(10.0)}));
            ua.components["Transform"] = std::move(uta);
            ua.components["MeshRenderer"] = umr;
            sc::Entity& ub = udoc.create("Pos2", {}, {}, 0x3002ull);
            j::Value utb = jage::schema::to_json(*tr_type, tr_type->defaults);
            utb.set("position", j::Value(j::Array{j::Value(20.0), j::Value(0.0), j::Value(10.0)}));
            ub.components["Transform"] = std::move(utb);
            ub.components["MeshRenderer"] = umr;
            std::vector<std::uint8_t> ubytes;
            jage::streaming::ClientStats ustats;
            std::vector<sc::Issue> uissues;
            JAGE_CHECK(jage::streaming::bake_client_package(udoc, root, slot, ubytes, ustats, uissues) && uissues.empty());
            jage::streaming::ClientPackage ucp;
            std::string uerr;
            JAGE_CHECK(jage::streaming::decode_client_package(ubytes, ucp, uerr));
            JAGE_CHECK(ustats.batched == 2 && ustats.archetypes == 1);
            JAGE_CHECK(ucp.entities.size() == 34368 && jage::core::sha256(ucp.entities).hex() == "b9d28a838432da7a454fb9d6ae1f08bed2097de681f829fa00ab0842db217c92");
        }
    }
    // add a mirrored entity using m1 into chunk (0,0)
    {
        sc::Project pr;
        JAGE_CHECK(pr.open(proj_dir, error));
        sc::WorldGrid g; g.cell = 64; g.count_x = g.count_z = 2;
        std::string cdir;
        JAGE_CHECK(pr.scene_path("world/" + g.key_of(0, 0), "", cdir, error));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(cdir, issues));
        const jage::schema::Type* mr_type = jage::schema::find_type("MeshRenderer");
        JAGE_CHECK(mr_type != nullptr);
        j::Value mr_val = jage::schema::to_json(*mr_type, mr_type->defaults);
        mr_val.set("material", j::Value(m1_id));
        sc::Entity& e = doc.create("MirroredProp", {});
        e.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(j::Array{
            j::Value(-1.0), j::Value(0.0), j::Value(0.0),
            j::Value(0.25), j::Value(1.0), j::Value(0.0),
            j::Value(0.0), j::Value(0.0), j::Value(1.0),
            j::Value(16.0), j::Value(0.0), j::Value(16.0)
        })}});
        e.components["MeshRenderer"] = std::move(mr_val);
        JAGE_CHECK(doc.save(cdir, issues, false));
    }
    // 1. Empty cache/: unbuilt streamed world packs client.jageworld v6 and registers m1 as flipped on renderer
    (void)p::remove_directory(p::join(proj_dir, "cache"));
    JAGE_CHECK(!p::exists(p::join(proj_dir, "cache")));
    {
        sc::Project pr;
        JAGE_CHECK(pr.open(proj_dir, error));
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        std::vector<std::string> init_flipped;
        renderer.set_census_flipped_materials(init_flipped, false);
        {
            jage::ecs::World w;
            (void)w.create<sc::Transform, jage::renderer::Camera>();
            pl::ClientStreaming cs;
            cs.set_waits(true);
            std::string serr;
            JAGE_CHECK(cs.start(w, renderer, pr, "world", "desktop", false, {}, [] {}, serr));
        }
        JAGE_CHECK(renderer.census_flipped_configured() && !renderer.census_flipped_read_only());
        // verify m1 is flagged: rendering a mirrored cube with m1 produces 0 census warnings
        jage::ecs::World rw;
        (void)rw.create<sc::Transform, jage::renderer::Camera>();
        const std::uint32_t cube = renderer.meshes().add_primitive("test/cs-cube", jage::renderer::make_cube(1.0f));
        jage::renderer::GpuMaterial gm{};
        gm.sampler = renderer.textures().sampler();
        const std::uint32_t mid = renderer.materials().add(m1_id, gm, "Lit", false, false);
        renderer.bind_mesh(9501, cube);
        renderer.bind_material(9502, mid);
        const jage::ecs::Entity obj = rw.create<sc::Transform, jage::renderer::MeshRenderer>();
        rw.get<sc::Transform>(obj)->scale = {-1, 1, 1};
        rw.get<jage::renderer::MeshRenderer>(obj)->mesh.id = 9501;
        rw.get<jage::renderer::MeshRenderer>(obj)->material.id = 9502;
        std::size_t census_warns = 0;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Warning && d.message.find("flipped shader census") != std::string_view::npos) ++(*static_cast<std::size_t*>(u));
        }, &census_warns);
        jage::renderer::RenderSettings st;
        st.width = 64; st.height = 64;
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(rw, st, rgba, error));
        jage::test::install_sink();
        JAGE_CHECK(census_warns == 0);
    }
    // 2. Built player: manifest carries player.flipped_materials, Content::begin_game reads it, live ClientContent swap adds m2, and resumed start loads cached v2
    const std::string runtime = p::join(root, "runtime");
    const std::string out1 = p::join(root, "out1");
    const std::string out2 = p::join(root, "out2");
    const std::string origin_dir = p::join(root, "origin");
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + jage::build::host_platform() + "\", \"family\": \"desktop\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));
    jage::build::BuildOptions bo;
    bo.project = proj_dir;
    bo.platform = jage::build::host_platform();
    bo.out = out1;
    bo.runtime = runtime;
    bo.sequence = 1;
    jage::build::BuildResult br1;
    jage::jobs::stop();
    JAGE_CHECK(jage::build::build_project(bo, br1, error));
    // release 2 adds a mirrored entity using m2 into chunk (0,0) and publishes to origin_dir
    {
        sc::Project pr;
        JAGE_CHECK(pr.open(proj_dir, error));
        sc::WorldGrid g; g.cell = 64; g.count_x = g.count_z = 2;
        std::string cdir;
        JAGE_CHECK(pr.scene_path("world/" + g.key_of(0, 0), "", cdir, error));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(cdir, issues));
        const jage::schema::Type* mr_type = jage::schema::find_type("MeshRenderer");
        JAGE_CHECK(mr_type != nullptr);
        j::Value mr_val = jage::schema::to_json(*mr_type, mr_type->defaults);
        mr_val.set("material", j::Value(m2_id));
        sc::Entity& e2 = doc.create("MirroredProp2", {});
        e2.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(j::Array{
            j::Value(-1.0), j::Value(0.0), j::Value(0.0),
            j::Value(0.0), j::Value(1.0), j::Value(0.0),
            j::Value(0.0), j::Value(0.0), j::Value(1.0),
            j::Value(24.0), j::Value(0.0), j::Value(24.0)
        })}});
        e2.components["MeshRenderer"] = std::move(mr_val);
        JAGE_CHECK(doc.save(cdir, issues, false));
    }
    bo.out = out2;
    bo.sequence = 2;
    jage::build::BuildResult br2;
    JAGE_CHECK(jage::build::build_project(bo, br2, error));
    jage::build::PublishReport pub;
    JAGE_CHECK(jage::build::publish_origin(br2.layout, br2.layout, jage::build::SigningKey::development().public_hex(), origin_dir, pub, error));
    jage::jobs::start();
    const std::string content_cache = p::join(root, "content-cache");
    auto render_m2 = [&](jage::renderer::Renderer& renderer, std::size_t& out_warns, std::size_t& out_errs, bool& out_flipped) {
        jage::ecs::World rw;
        const jage::ecs::Entity cam = rw.create<sc::Transform, jage::renderer::Camera>();
        rw.get<sc::Transform>(cam)->position = {0, 0, 3};
        const std::uint32_t cube = renderer.meshes().add_primitive("test/cs-cube-m2", jage::renderer::make_cube(1.0f));
        jage::renderer::GpuMaterial gm{};
        gm.sampler = renderer.textures().sampler();
        const std::uint32_t mid = renderer.materials().add(m2_id, gm, "Lit", false, false);
        renderer.bind_mesh(9511, cube);
        renderer.bind_material(9512, mid);
        const jage::ecs::Entity obj = rw.create<sc::Transform, jage::renderer::MeshRenderer>();
        rw.get<sc::Transform>(obj)->scale = {-1, 1, 1};
        rw.get<jage::renderer::MeshRenderer>(obj)->mesh.id = 9511;
        rw.get<jage::renderer::MeshRenderer>(obj)->material.id = 9512;
        out_warns = out_errs = 0;
        std::pair<std::size_t*, std::size_t*> cnt{&out_warns, &out_errs};
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<std::pair<std::size_t*, std::size_t*>*>(u);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Warning && d.message.find("flipped shader census") != std::string_view::npos) ++(*c->first);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Error) ++(*c->second);
        }, &cnt);
        jage::renderer::RenderSettings st;
        st.width = 64; st.height = 64;
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(rw, st, rgba, error));
        jage::test::install_sink();
        out_flipped = !renderer.buckets().empty() && renderer.buckets()[0].flipped;
    };
    // 2a. Live ClientContent swap on built player v1 -> v2
    {
        jage::build::Content content;
        jage::build::GameSetup setup;
        JAGE_CHECK(content.begin_game(out1, jage::build::SigningKey::development().public_hex(), p::join(root, "state1"), setup, error));
        JAGE_CHECK(std::find(setup.flipped_materials.begin(), setup.flipped_materials.end(), m1_id) != setup.flipped_materials.end());
        JAGE_CHECK(std::find(setup.flipped_materials.begin(), setup.flipped_materials.end(), m2_id) == setup.flipped_materials.end());
        content.mount(setup.project);
        {
            sc::Project mp;
            JAGE_CHECK(mp.open(setup.project, error));
            jage::renderer::Renderer renderer(*dev);
            JAGE_CHECK(renderer.init(error));
            renderer.set_census_flipped_materials(setup.flipped_materials, true);
            JAGE_CHECK(renderer.census_flipped_read_only());
            jage::ecs::World w;
            (void)w.create<sc::Transform, jage::renderer::Camera>();
            pl::ContentSource csrc;
            csrc.base = br1.layout;
            csrc.key = jage::build::SigningKey::development().public_hex();
            csrc.cache = content_cache;
            csrc.origin = origin_dir;
            std::size_t gate_calls = 0;
            pl::ClientStreaming cs;
            cs.set_waits(true);
            std::string serr;
            JAGE_CHECK(cs.start(w, renderer, mp, "world", "desktop", true, csrc, [&] { ++gate_calls; }, serr));
            JAGE_CHECK(renderer.census_flipped_read_only());
            // before v2 swap: m2 is unflagged -> read-only falls back to CCW with 1 warning, 0 errors
            std::size_t warns = 0, errs = 0;
            bool flipped = false;
            render_m2(renderer, warns, errs, flipped);
            JAGE_CHECK(warns == 1 && errs == 0 && !flipped);
            // trigger live v2 fetch and drive ClientStreaming::frame -> follow_content -> gate -> swap -> add_census_flipped_materials
            const std::size_t gates_before = gate_calls;
            jage::persist::ClientContent* cc = jage::persist::active_client_content();
            JAGE_CHECK(cc != nullptr && cc->apply_newest(serr));
            pl::StreamingReport srep;
            for (std::uint64_t tick = 1; tick <= 400; ++tick) {
                JAGE_CHECK(cs.frame(w, &w, tick, serr));
                cs.report(srep);
                if (srep.content_swaps >= 1) break;
                p::sleep_ns(2'000'000);
            }
            JAGE_CHECK(srep.content_swaps == 1 && gate_calls > gates_before && renderer.census_flipped_read_only());
            const auto capture = jage::core::capture();
            const jage::core::Zone* refresh = nullptr;
            const jage::core::Zone* frame = nullptr;
            for (const auto& z : capture.zones) {
                if (z.name == "stream.assets.refresh" && (refresh == nullptr || z.end > refresh->end)) refresh = &z;
                if (z.name == "player.stream" && (frame == nullptr || z.end > frame->end)) frame = &z;
            }
            JAGE_CHECK(frame != nullptr && refresh != nullptr && refresh->thread == frame->thread &&
                       refresh->start >= frame->start && refresh->end <= frame->end);
            if (frame != nullptr) {
                int calls = 0;
                for (const auto& z : capture.zones)
                    if (z.thread == frame->thread && z.start >= frame->start && z.end <= frame->end &&
                        z.subsystem == "platform" && z.name.starts_with("file.")) ++calls;
                std::printf("    live release swap file calls on the frame thread = %d\n", calls);
                JAGE_CHECK(calls == 0);
            }
            // after v2 swap: m2 is now flagged in read-only mode -> draws flipped with 0 warnings, 0 errors
            render_m2(renderer, warns, errs, flipped);
            JAGE_CHECK(warns == 0 && errs == 0 && flipped);
        }
        p::unmount(setup.project);
    }
    // 2b. Resumed start: fresh Renderer seeded with v1 manifest (m1 only, read-only), fresh ClientStreaming resumes cached v2 in open()
    {
        jage::build::Content content;
        jage::build::GameSetup setup;
        JAGE_CHECK(content.begin_game(out1, jage::build::SigningKey::development().public_hex(), p::join(root, "state2"), setup, error));
        content.mount(setup.project);
        {
            sc::Project mp;
            JAGE_CHECK(mp.open(setup.project, error));
            jage::renderer::Renderer renderer(*dev);
            JAGE_CHECK(renderer.init(error));
            renderer.set_census_flipped_materials(setup.flipped_materials, true);
            jage::ecs::World w;
            (void)w.create<sc::Transform, jage::renderer::Camera>();
            pl::ContentSource csrc;
            csrc.base = br1.layout;
            csrc.key = jage::build::SigningKey::development().public_hex();
            csrc.cache = content_cache;
            csrc.origin = origin_dir;
            pl::ClientStreaming cs;
            cs.set_waits(true);
            std::string serr;
            JAGE_CHECK(cs.start(w, renderer, mp, "world", "desktop", true, csrc, [] {}, serr));
            JAGE_CHECK(renderer.census_flipped_read_only());
            std::size_t warns = 0, errs = 0;
            bool flipped = false;
            render_m2(renderer, warns, errs, flipped);
            JAGE_CHECK(warns == 0 && errs == 0 && flipped);
        }
        p::unmount(setup.project);
    }
    jage::jobs::stop();
    (void)p::remove_directory(root);
}

namespace {
// The owner's device behind an external backend with the platform's capabilities; it counts the calls nobody but the owner makes.
class FrameCountingDevice final : public jage::rhi::testing::PausableDevice {
public:
    using PausableDevice::PausableDevice;
    bool lose_on_begin = false;
    std::string lost_reason() const override {
        if (lose_on_begin && open.load()) return "D3D12 wait on queue 0: no progress";
        return ForwardingDevice::lost_reason();
    }
    void begin_frame() override {
        if (open.exchange(true)) ++nested;
        if (!owner) ++begins[in_pump ? 1 : 0];
        ForwardingDevice::begin_frame();
    }
    void end_frame() override {
        if (!owner) ++ends[in_pump ? 1 : 0];
        ForwardingDevice::end_frame();
        open = false;
    }
    void present(jage::rhi::SwapchainHandle sc) override {
        if (!owner) ++presents;
        ForwardingDevice::present(sc);
    }
    void wait_idle() override {
        ++idle_waits;
        ForwardingDevice::wait_idle();
    }
    std::atomic<std::uint64_t> idle_waits{0};
    std::atomic<bool> owner{false}, in_pump{false}, open{false};
    // the host's own calls, [0] outside pump and [1] inside it; nested: a begin_frame while a frame was open
    std::atomic<std::uint64_t> begins[2]{}, ends[2]{}, presents{0}, nested{0};
};

// The platform's device of an embedded host's owner; null, said once, on a machine without one.
std::unique_ptr<jage::rhi::Device> owner_device(bool counting, std::source_location where = std::source_location::current()) {
    jage::rhi::DeviceDesc dd;
    dd.name = "jage-embed-owner";
    std::unique_ptr<jage::rhi::Device> d = jage::test::create_native_device(dd, "the embedded host's frame", where);
    if (d == nullptr) return nullptr;
    if (!counting) return d;
    const jage::rhi::Capabilities caps = d->capabilities();
    return std::make_unique<FrameCountingDevice>(std::move(d), caps);
}

// The test as the owner: it opens its device frame once at the host's first gate call and ends it after the present.
struct EmbedOwner {
    jage::rhi::Device* device = nullptr;
    FrameCountingDevice* counting = nullptr;
    bool open = false;
    std::uint64_t asked = 0;
    static void open_frame(void* user) {
        auto* o = static_cast<EmbedOwner*>(user);
        ++o->asked;
        if (o->open) return;
        o->own([o] { o->device->begin_frame(); });
        o->open = true;
    }
    // under the services' lock, as every open_frame call is
    void end() {
        const auto lock = jage::scripting::bindings::lock_services();
        if (!open) return;
        own([this] { device->end_frame(); });
        open = false;
    }
    template <typename Fn> void own(Fn fn) {
        if (counting != nullptr) counting->owner = true;
        fn();
        if (counting != nullptr) counting->owner = false;
    }
};

// The test game's scene Main as a world, its transforms resolved: what an editor's mirror holds.
struct MainWorld {
    jage::scene::Document document;
    jage::ecs::World world;
    bool loaded = false;
    MainWorld() {
        jage::scene::Project project;
        std::vector<jage::scene::Issue> issues;
        std::string error;
        if (!project.open(JAGE_FRAME_PROJECT, error) || !project.load_document("Main", document, issues, error)) { std::printf("    scene Main: %s\n", error.c_str()); return; }
        const jage::scene::Instantiated made = jage::scene::instantiate(document, world);
        for (const jage::ecs::Entity e : made.order)
            if (const jage::scene::Transform* t = world.get<jage::scene::Transform>(e)) world.set<jage::scene::LocalToWorld>(e, jage::scene::LocalToWorld{jage::scene::local_matrix(*t)});
        loaded = !made.order.empty();
    }
};

// The services' host flags an embedded host sets (isEditor, isPlaying) back to a player's at the case's end.
struct HostFlagsReset {
    HostFlagsReset() = default;
    HostFlagsReset(const HostFlagsReset&) = delete;
    HostFlagsReset& operator=(const HostFlagsReset&) = delete;
    ~HostFlagsReset() { jage::scripting::bindings::set_host(false, false); }
};

pl::Options embedded_options() {
    pl::Options options = offscreen_options();
    options.fixed_hz = 60;
    return options;
}

bool embed_on(pl::Host& host, EmbedOwner& owner, jage::ecs::World* world, const jage::scene::Document* document, jage::platform::WindowId window = 0) {
    jage::scripting::set_host_clock(-1);
    pl::EmbedDesc desc;
    desc.device = owner.device;
    desc.open_frame = &EmbedOwner::open_frame;
    desc.user = &owner;
    desc.window = window;
    desc.world = world;
    desc.project = JAGE_FRAME_PROJECT;
    desc.document = document;
    std::string error;
    if (host.embed(desc, error)) return true;
    std::printf("    embed refused: %s\n", error.c_str());
    return false;
}

// One editor frame: a frame a stray gate call opened ended and pump under one hold of the lock, the services frame, the present, the end.
void embedded_frame(pl::Host& host, EmbedOwner& owner, std::unique_ptr<jage::renderer::RendererFeature> probe = {}) {
    {
        const auto lock = jage::scripting::bindings::lock_services();
        owner.end();
        if (owner.counting != nullptr) owner.counting->in_pump = true;
        host.pump();
        if (owner.counting != nullptr) owner.counting->in_pump = false;
    }
    // A hidden tier change in pump replaces the renderer's features.
    if (probe) host.renderer()->add_feature(std::move(probe));
    jage::scripting::bindings::frame(1.0f / 60.0f);
    host.present_in_frame(1.0f / 60.0f);
    owner.end();
}

// A screen document whose top-left quarter of a 64-point screen is green.
std::uint64_t green_quarter() {
    const JageApi& api = jage::scripting::api();
    const std::uint64_t doc = api.ui_document_create(64.0f, 64.0f);
    const char* markup = R"(<UI><VisualElement style="position: absolute; left: 0; top: 0; width: 32px; height: 32px; background-color: rgb(0, 255, 0);"/></UI>)";
    if (doc == 0 || api.ui_document_load(doc, markup, static_cast<std::uint32_t>(std::strlen(markup))) != 1) return 0;
    return doc;
}

const std::uint8_t* rgba_at(const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t x, std::uint32_t y) {
    return rgba.data() + (static_cast<std::size_t>(y) * width + x) * 4u;
}

// The threads that make programs beside the frames stand still while it lives.
struct HeldPrograms {
    std::atomic<bool> open{false};
    std::deque<jage::rhi::OffFrameBuild> threads;
    HeldPrograms() {
        for (std::uint32_t i = jage::rhi::lazy_threads(); i != 0; --i) JAGE_CHECK(threads.emplace_back().start_on_worker([this] { open.wait(false); }));
    }
    ~HeldPrograms() {
        open = true;
        open.notify_all();
    }
    HeldPrograms(const HeldPrograms&) = delete;
    HeldPrograms& operator=(const HeldPrograms&) = delete;
};

bool refuses_without_a_device() {
    pl::Host host(embedded_options());
    pl::EmbedDesc desc;
    std::string error;
    return !host.embed(desc, error) && !error.empty();
}
}  // namespace

JAGE_TEST(frame_host, play_reports_the_camera_light_and_speeds_it_only_while_covered) {
    namespace rn = jage::renderer;
    namespace b = jage::scripting::bindings;
    const ClockGuard clocks;
    const HostFlagsReset flags;
    rn::link_renderer_components();
    auto device = owner_device(false);
    if (!device) { JAGE_CHECK(refuses_without_a_device()); return; }
    if (!rn::scene_clipmap_capable(device->capabilities())) return;
    jage::jobs::start();
    {
        jage::ecs::World world;
        const auto camera = world.create<jage::scene::Transform, jage::scene::LocalToWorld, rn::Camera>();
        world.get<jage::scene::LocalToWorld>(camera)->value = jage::scene::local_matrix(*world.get<jage::scene::Transform>(camera));
        const auto environment = world.create<rn::Environment>();
        EmbedOwner owner{device.get()};
        pl::Options options = embedded_options();
        options.tier = "low";
        pl::Host host(options);
        pl::EmbedDesc desc;
        desc.device = device.get();
        desc.open_frame = &EmbedOwner::open_frame;
        desc.user = &owner;
        desc.world = &world;
        desc.project = JAGE_FRAME_PROJECT;
        desc.playing = true;
        std::string error;
        if (host.embed(desc, error) && host.renderer()) {
            embedded_frame(host, owner);
            JAGE_CHECK(b::lighting_settled());
            world.get<rn::Environment>(environment)->dynamic_gi = true;
            b::begin_cover(600);
            const auto boost = [&] {
                const auto* c = host.renderer()->scene_clipmap();
                return c ? c->stats().boost : 0u;
            };
            constexpr std::uint32_t kLeft = 60;
            for (std::uint32_t i = kLeft; i < b::kLightingFrameLimit; ++i) {
                JAGE_CHECK(b::begin_lighting_frame(true));
                b::end_lighting_frame(false);
            }
            {
                const HeldPrograms held;  // the light's programs take longer than the frames that are left
                for (std::uint32_t i = 0; i <= kLeft; ++i) {
                    world.advance_tick();
                    embedded_frame(host, owner);
                }
                JAGE_CHECK(host.renderer()->sky_light_comes() && boost() != 8);
            }
            const jage::test::HangDeadline deadline;
            do {
                world.advance_tick();
                embedded_frame(host, owner);
            } while (deadline.open() && host.renderer()->sky_light_comes() && boost() != 8);
            JAGE_CHECK(boost() == 8 && !b::lighting_settled());
            b::wait_for_lighting(1);
            b::end_cover();
            embedded_frame(host, owner);
            JAGE_CHECK(boost() == 8 && !b::cover_active());
            embedded_frame(host, owner);
            JAGE_CHECK(boost() != 8 && b::lighting_settled() == host.renderer()->sky_light_settled());
            b::show_loading_screen();
            embedded_frame(host, owner);
            JAGE_CHECK(boost() == 8);
            b::hide_loading_screen();
            world.get<rn::Environment>(environment)->dynamic_gi = false;
            world.advance_tick();
            embedded_frame(host, owner);
            JAGE_CHECK(!host.renderer()->scene_clipmap() && b::lighting_settled());
        } else {
            std::printf("    play lighting: %s\n", error.c_str());
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, an_embedded_host_draws_in_the_owners_device_frame_what_a_standalone_host_draws) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    constexpr std::uint64_t kFrames = 6;
    jage::jobs::start();
    std::vector<std::uint8_t> alone, embedded;
    std::uint32_t aw = 0, ah = 0, ew = 0, eh = 0;
    pl::startup::begin_run();
    {
        pl::Options options = embedded_options();
        options.project = JAGE_FRAME_PROJECT;
        pl::Host game(options);
        const jage::test::HangDeadline deadline(kRunHangSeconds);
        while (game.report().frames < 1 && deadline.open() && game.frame()) {}
        const std::uint64_t doc = green_quarter();
        JAGE_CHECK(doc != 0);
        while (game.report().frames < kFrames - 1 && deadline.open() && game.frame()) {}
        game.capture_next_frame();
        while (game.report().frames < kFrames && deadline.open() && game.frame()) {}
        JAGE_CHECK(game.captured(alone, aw, ah));
        jage::scripting::api().ui_document_destroy(doc);
    }
    pl::startup::end_run();
    {
        MainWorld main;
        JAGE_CHECK(main.loaded);
        EmbedOwner owner{device.get()};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &main.world, &main.document)) {
            embedded_frame(host, owner);
            const std::uint64_t doc = green_quarter();
            JAGE_CHECK(doc != 0);
            while (host.report().frames < kFrames - 1) embedded_frame(host, owner);
            host.capture_next_frame();
            embedded_frame(host, owner);
            JAGE_CHECK(host.captured(embedded, ew, eh));
            jage::scripting::api().ui_document_destroy(doc);
        } else {
            JAGE_CHECK(false);
        }
    }
    std::size_t first = alone.size();
    for (std::size_t i = 0; i < std::min(alone.size(), embedded.size()); ++i) if (alone[i] != embedded[i]) { first = i; break; }
    std::printf("    standalone %ux%u, embedded %ux%u, first differing byte %zu of %zu\n", aw, ah, ew, eh, first, alone.size());
    JAGE_CHECK(aw == 64 && ah == 64 && ew == aw && eh == ah);
    JAGE_CHECK(!alone.empty() && alone == embedded);
    if (!embedded.empty()) {
        const std::uint8_t* ui = rgba_at(embedded, 64, 10, 10);
        JAGE_CHECK(ui[1] > 200 && ui[0] < 40 && ui[2] < 40);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_fence_loss_at_frame_open_stops_the_player_before_drawing) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    auto device = owner_device(true);
    if (!device) { JAGE_CHECK(refuses_without_a_device()); return; }
    auto* counting = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get(), counting};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &main.world, &main.document)) {
            owner.end();
            counting->lose_on_begin = true;
            const auto before = host.report().frames;
            host.present_in_frame(1.0f / 60.0f);
            JAGE_CHECK(owner.open);
            JAGE_CHECK(host.report().exit_code == 3 && host.report().device_lost.find("no progress") != std::string::npos);
            JAGE_CHECK(host.report().frames == before);
            owner.end();
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

// Only drawing rests in the pause after a hang: an object moved and one made meanwhile stand in the picture after it.
JAGE_TEST(frame_host, what_a_game_changes_in_the_pause_after_a_hang_stands_in_the_picture_after_it) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    const JageApi& api = jage::scripting::api();
    for (const bool hang : {false, true}) {
        const std::unique_ptr<jage::rhi::Device> device = owner_device(true);
        if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
        if (hang && device->capabilities().backend != jage::rhi::Backend::Metal) return;
        auto* counting = static_cast<FrameCountingDevice*>(device.get());
        jage::jobs::start();
        {
            jage::ecs::World world;
            const auto at = [](float x, float y, float z) {
                jage::scene::Transform t{};
                t.position = {x, y, z};
                return t;
            };
            const auto place = [&](jage::ecs::Entity e, const jage::scene::Transform& t) {
                world.set<jage::scene::Transform>(e, t);
                world.set<jage::scene::LocalToWorld>(e, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            };
            const jage::ecs::Entity cam = world.create();
            place(cam, at(0, 0, 5));
            jage::renderer::Camera c{};
            c.main = true;
            c.far_plane = 50.0f;
            c.clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            c.clear_color = {0.05f, 0.1f, 0.7f, 1.0f};
            world.set<jage::renderer::Camera>(cam, c);
            EmbedOwner owner{device.get(), counting};
            pl::Host host(embedded_options());
            const bool embedded = embed_on(host, owner, &world, nullptr);
            JAGE_CHECK(embedded);
            if (!embedded) { jage::jobs::stop(); return; }
            const std::uint64_t mesh = api.mesh_create("pause-quad", 10);
            const float pos[] = {-0.7f, -0.7f, 0.0f, 0.7f, -0.7f, 0.0f, 0.7f, 0.7f, 0.0f, -0.7f, 0.7f, 0.0f};
            const float nrm[] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
            const float uv[] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
            const std::uint32_t idx[] = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
            JAGE_CHECK(mesh != 0 && api.mesh_set(mesh, 0u, pos, 4, 0, 0) == 1 && api.mesh_set(mesh, 1u, nrm, 4, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_UV0, uv, 4, 0, 0) == 1);
            JAGE_CHECK(api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 12, 0, 0) == 1 && api.mesh_recalculate(mesh, JAGE_MESH_BOUNDS) == 1);
            const std::uint64_t mat = api.material_create("Unlit", 5, 0);
            const float red[4] = {1.0f, 0.05f, 0.05f, 1.0f};
            JAGE_CHECK(mat != 0 && api.material_set(mat, JAGE_MATERIAL_COLOR, "_BaseColor", 10, red) == 1);
            const auto quad = [&](float x, float y) {
                const jage::ecs::Entity e = world.create();
                place(e, at(x, y, 0));
                jage::renderer::MeshRenderer mr{};
                mr.mesh.id = mesh;
                mr.material.id = mat;
                world.set<jage::renderer::MeshRenderer>(e, mr);
                return e;
            };
            const auto red_at = [](const std::vector<std::uint8_t>& shot, std::uint32_t x, std::uint32_t y) {
                return shot.size() == 64u * 64u * 4u && rgba_at(shot, 64, x, y)[0] > 180 && rgba_at(shot, 64, x, y)[1] < 70;
            };
            const auto snap = [&] {
                std::vector<std::uint8_t> shot;
                std::uint32_t w = 0, h = 0;
                host.capture_next_frame();
                embedded_frame(host, owner);
                if (!host.captured(shot, w, h)) shot.clear();
                return shot;
            };
            const jage::ecs::Entity moved = quad(-1.5f, 0.0f);  // about pixel 15, 32
            std::vector<std::uint8_t> shot;
            for (const jage::test::HangDeadline deadline(kRunHangSeconds); deadline.open() && !red_at(shot, 15, 32);) shot = snap();
            JAGE_CHECK(red_at(shot, 15, 32) && !red_at(shot, 48, 15) && !red_at(shot, 15, 48));
            device->wait_idle();
            const std::uint64_t drawn = host.report().frames, refused = device->refused_submits();
            counting->pause(hang);
            JAGE_CHECK(!device->takes_work());
            world.advance_tick();
            place(moved, at(1.5f, 1.5f, 0));
            (void)quad(-1.5f, -1.5f);
            for (int f = 0; f < 3; ++f) embedded_frame(host, owner);
            const std::uint64_t in_pause = host.report().frames - drawn, lost = device->refused_submits() - refused;
            counting->resume();
            for (const jage::test::HangDeadline deadline; deadline.open() && !device->takes_work();) embedded_frame(host, owner);
            shot = snap();
            std::printf("    %s pause: %llu pictures and %llu refused submits in it; after it the moved object %s, the made one %s\n", hang ? "an injected" : "a simulated", static_cast<unsigned long long>(in_pause),
                        static_cast<unsigned long long>(lost), red_at(shot, 48, 15) && !red_at(shot, 15, 32) ? "stands" : "is missing", red_at(shot, 15, 48) ? "stands" : "is missing");
            JAGE_CHECK(in_pause == 0 && lost == 0);
            JAGE_CHECK(red_at(shot, 48, 15) && !red_at(shot, 15, 32) && red_at(shot, 15, 48));
        }
        jage::jobs::stop();
    }
}

JAGE_TEST(frame_host, a_panel_changed_once_in_a_pause_repaints_its_texture_on_recovery) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    const auto device = owner_device(true);
    if (!device) return;
    auto* gpu = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::ScopedStart jobs;
    jage::ecs::World world;
    EmbedOwner owner{gpu, gpu};
    pl::Host host(embedded_options());
    const bool ready = embed_on(host, owner, &world, nullptr);
    JAGE_CHECK(ready);
    if (!ready) return;
    const JageApi& api = jage::scripting::api();
    const auto target = api.render_texture_create("panel", 5, 64, 64);
    const auto read = api.texture_create("pixel", 5, 1, 1, JAGE_TEXTURE_RGBA8, 0, 0);
    const auto doc = api.ui_document_create(64.0f, 64.0f);
    JAGE_CHECK(target && read && doc);
    JageUiPanel panel{};
    panel.target_texture = target;
    panel.clear = 1;
    panel.clear_a = panel.scale = 1.0f;
    const auto red = [&] {
        std::uint8_t pixel[4]{};
        JAGE_CHECK(api.texture_read_render(target, 32, 32, 1, 1, read, 0, 0) == 1);
        JAGE_CHECK(api.texture_pixels(read, 0, 0, 0, 1, 1, pixel, 0) == 1);
        owner.end();
        return static_cast<unsigned>(pixel[0]);
    };
    for (const bool hang : {false, true}) {
        if (hang && device->capabilities().backend != jage::rhi::Backend::Metal) break;
        panel.clear_r = 0;
        api.ui_document_set_panel(doc, &panel);
        embedded_frame(host, owner);
        JAGE_CHECK(jage::scripting::bindings::ui_targets_submitted() != 0 && red() < 40);
        gpu->wait_idle();
        const auto refused = gpu->refused_submits();
        gpu->pause(hang);
        JAGE_CHECK(!gpu->takes_work());
        panel.clear_r = 1;
        api.ui_document_set_panel(doc, &panel);
        embedded_frame(host, owner);
        const auto during = jage::scripting::bindings::ui_targets_submitted();
        gpu->resume();
        jage::rhi::wait_for_pause(*gpu);
        embedded_frame(host, owner);
        const auto after = jage::scripting::bindings::ui_targets_submitted();
        const auto value = red();
        std::printf("    %s pause: panel refused %llu, first red channel %u\n", hang ? "injected" : "simulated",
                    static_cast<unsigned long long>(gpu->refused_submits() - refused), value);
        JAGE_CHECK(during == 0 && gpu->refused_submits() == refused && after != 0 && value > 180);
    }
    api.ui_document_destroy(doc);
    api.texture_destroy(read);
    api.texture_destroy(target);
    owner.end();
}

JAGE_TEST(frame_host, a_command_captures_the_held_frame_after_the_pause) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    const auto device = owner_device(true);
    if (!device) return;
    auto* gpu = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::ScopedStart jobs;
    MainWorld main;
    EmbedOwner owner{gpu, gpu};
    pl::Host host(embedded_options());
    const bool ready = embed_on(host, owner, &main.world, &main.document);
    JAGE_CHECK(ready);
    if (!ready) return;
    const auto doc = green_quarter();
    JAGE_CHECK(doc != 0);
    embedded_frame(host, owner);
    std::vector<std::uint8_t> pixels;
    std::uint32_t w = 0, h = 0;
    pl::annotate::Telemetry telemetry;
    std::string error;
    const auto refused = gpu->refused_submits();
    gpu->pause_for_checks(2);
    const bool ok = pl::detail::recapture_capture_frame(host, false, pixels, w, h, telemetry, error);
    gpu->resume();
    std::printf("    held frame: %zu bytes, %llu refused submits\n", pixels.size(), static_cast<unsigned long long>(gpu->refused_submits() - refused));
    JAGE_CHECK(ok && gpu->refused_submits() == refused && w == 64 && h == 64 && pixels.size() == 64u * 64u * 4u && rgba_at(pixels, w, 10, 10)[1] > 200);
    jage::scripting::api().ui_document_destroy(doc);
    owner.end();
}

JAGE_TEST(frame_host, an_embedded_host_never_begins_ends_or_presents_the_owners_device) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(true);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    auto* counting = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::start();
    bool asked_each = true;
    {
        MainWorld main;
        EmbedOwner owner{device.get(), counting};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &main.world, &main.document)) {
            const std::uint64_t doc = green_quarter();
            for (int f = 0; f < 5; ++f) {
                const std::uint64_t before = owner.asked;
                embedded_frame(host, owner);
                asked_each = asked_each && owner.asked > before;
            }
            JAGE_CHECK(host.report().frames == 5);
            jage::scripting::api().ui_document_destroy(doc);
        } else {
            JAGE_CHECK(false);
        }
    }
    const std::uint64_t begins = counting->begins[0] + counting->begins[1], ends = counting->ends[0] + counting->ends[1];
    std::printf("    the host's own calls: begin_frame %llu, end_frame %llu, present %llu\n", static_cast<unsigned long long>(begins),
                static_cast<unsigned long long>(ends), static_cast<unsigned long long>(counting->presents.load()));
    JAGE_CHECK(begins == 0 && ends == 0 && counting->presents == 0);
    JAGE_CHECK(asked_each);
    jage::jobs::stop();
}

JAGE_TEST(frame_host, repeated_pictures_restore_direct_bounds_and_indirect_commands_at_both_origins) {
    namespace rn = jage::renderer;
    namespace sg = jage::shadergraph;
    const ClockGuard clocks;
    const HostFlagsReset flags;
    rn::link_renderer_components();
    auto device = owner_device(false);
    if (!device) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::ScopedStart jobs;
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const auto camera = world.create<rn::Camera, jage::scene::Transform, jage::scene::LocalToWorld>();
    world.get<rn::Camera>(camera)->main = true;
    const auto origin = world.create<jage::scene::SceneOrigin>();
    EmbedOwner owner{device.get()};
    pl::Host host(embedded_options());
    pl::EmbedDesc desc;
    desc.device = device.get();
    desc.user = &owner;
    desc.open_frame = &EmbedOwner::open_frame;
    desc.project = JAGE_FRAME_PROJECT;
    desc.sim = &sim;
    desc.world = &world;
    desc.playing = true;
    desc.waits = true;
    std::string error;
    JAGE_CHECK(host.embed(desc, error));
    if (!host.renderer()) return;
    auto& renderer = *host.renderer();
    const auto graph = sg::new_graph("repeat/lit", sg::TargetMaterial::Lit);
    auto material = sg::default_material(graph, "repeat/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const auto slot = rn::add_graph_material(renderer.materials(), renderer.textures(), "repeat/lit", graph, "repeat/lit", material, none, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && slot != 0xFFFFFFFFu);
    renderer.bind_material(5201, slot);
    renderer.bind_mesh(5200, renderer.meshes().add_primitive("repeat/cube", rn::make_cube(1)));
    const auto buffer = renderer.create_draw_buffer("repeat", 1, 16);
    const rn::IndirectCommand command{0, 1, 0, 0, 0};
    for (const float x : {3072.0f, 0.0f}) {
        const double shift = x == 0 ? 500.0 : 0.0;
        world.advance_tick();
        world.set<jage::scene::SceneOrigin>(origin, jage::scene::SceneOrigin{{shift, 0.0, 0.0}, {}, 2, jage::scene::WorldSpace::Flat});
        jage::scene::Transform transform{};
        transform.position = {x, 0, 5};
        world.set<jage::scene::Transform>(camera, transform);
        world.set<jage::scene::LocalToWorld>(camera, jage::scene::LocalToWorld{jage::scene::local_matrix(transform)});
        rn::DrawParams draw;
        draw.mesh = 5200;
        draw.material = 5201;
        draw.has_bounds = true;
        draw.bounds_min = {x - 2, -1, -1};
        draw.bounds_max = {x + 2, 1, 1};
        renderer.draw_mesh(draw, rn::Mat4::translation(x - 1, 0, 0), 42);
        const rn::DrawBounds bounds{draw.bounds_min, draw.bounds_max};
        JAGE_CHECK(renderer.draw_mesh_indirect(draw, buffer, {&command, 1}, rn::Mat4::translation(x + 1, 0, 0), {&bounds, 1}));
        for (int repeat = 0; repeat < 3; ++repeat) {
            embedded_frame(host, owner);
            const float dx = renderer.render_origin().x;
            JAGE_CHECK(dx == (x == 0 ? -500.0f : x) && renderer.stats().indirect_draws == 1 && renderer.queued_draws() == 0);
            bool indirect = false;
            for (const auto& instance : renderer.instances()) if (instance.world[12] + dx == x + 1) indirect = true;
            JAGE_CHECK(indirect);
            std::size_t count = 0;
            for (const auto& part : renderer.extracted()) if (part.drawn) {
                JAGE_CHECK(part.user_value == 42 && part.world.m[12] + dx == x - 1);
                JAGE_CHECK(part.has_bounds && part.bounds_min.x + dx == x - 2 && part.bounds_max.x + dx == x + 2);
                ++count;
            }
            JAGE_CHECK(count == 1);
        }
    }
    JAGE_CHECK(renderer.destroy_draw_buffer(buffer));
    embedded_frame(host, owner);
    JAGE_CHECK(renderer.stats().indirect_draws == 0);
}

JAGE_TEST(frame_host, retarget_keeps_the_bound_assets_and_release_world_leaves_the_panels_over_black) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        MainWorld edit, play;
        EmbedOwner owner{device.get()};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &edit.world, &edit.document) && host.renderer() != nullptr) {
            const JageApi& api = jage::scripting::api();
            const std::uint64_t doc = green_quarter();
            const std::uint64_t mesh = api.mesh_create("embed-quad", 10);
            const float pos[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f};
            const std::uint32_t idx[] = {0, 1, 2};
            JAGE_CHECK(mesh != 0 && api.mesh_set(mesh, 0u, pos, 3, 0, 0) == 1 && api.mesh_set(mesh, JAGE_MESH_INDICES, idx, 3, 0, 0) == 1);
            const std::uint64_t mat = api.material_create("Unlit", 5, 0);
            JAGE_CHECK(mat != 0);
            for (int f = 0; f < 3; ++f) embedded_frame(host, owner);
            const jage::renderer::Renderer::AssetCounts before = host.renderer()->asset_counts();
            std::string error;
            JAGE_CHECK(host.retarget(play.world, nullptr, &play.document, true, error));
            for (int f = 0; f < 3; ++f) embedded_frame(host, owner);
            const jage::renderer::Renderer::AssetCounts after = host.renderer()->asset_counts();
            std::printf("    live meshes %zu -> %zu, materials %zu -> %zu, textures %zu -> %zu, freed %llu -> %llu, rebound %llu -> %llu\n", before.meshes, after.meshes,
                        before.materials, after.materials, before.textures, after.textures,
                        static_cast<unsigned long long>(before.freed_meshes + before.freed_materials + before.freed_textures),
                        static_cast<unsigned long long>(after.freed_meshes + after.freed_materials + after.freed_textures), static_cast<unsigned long long>(before.rebound),
                        static_cast<unsigned long long>(after.rebound));
            JAGE_CHECK(after.meshes == before.meshes && after.materials == before.materials && after.textures == before.textures);
            JAGE_CHECK(after.freed_meshes == before.freed_meshes && after.freed_materials == before.freed_materials && after.freed_textures == before.freed_textures);
            JAGE_CHECK(after.rebound == before.rebound);
            std::vector<std::uint8_t> shown;
            std::uint32_t w = 0, h = 0;
            host.capture_next_frame();
            embedded_frame(host, owner);
            JAGE_CHECK(host.captured(shown, w, h) && w == 64 && h == 64);
            const bool world_drawn = shown.size() == 64u * 64u * 4u && rgba_at(shown, 64, 48, 48)[2] > 60;
            host.release_world();
            JAGE_CHECK(host.presented_world() == nullptr);
            host.capture_next_frame();
            embedded_frame(host, owner);
            JAGE_CHECK(host.captured(shown, w, h) && w == 64 && h == 64);
            if (shown.size() == 64u * 64u * 4u) {
                const std::uint8_t* ui = rgba_at(shown, 64, 10, 10);
                const std::uint8_t* bare = rgba_at(shown, 64, 48, 48);
                std::printf("    after release_world: panel %u %u %u, elsewhere %u %u %u (the world drew %s before)\n", ui[0], ui[1], ui[2], bare[0], bare[1], bare[2], world_drawn ? "blue" : "nothing");
                JAGE_CHECK(world_drawn);
                JAGE_CHECK(ui[1] > 200 && ui[0] < 40 && ui[2] < 40);
                JAGE_CHECK(bare[0] == 0 && bare[1] == 0 && bare[2] == 0);
            }
            api.material_destroy(mat);
            api.mesh_destroy(mesh);
            api.ui_document_destroy(doc);
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_resize_with_a_capture_armed_captures_the_new_size) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get()};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &main.world, &main.document)) {
            embedded_frame(host, owner);
            host.capture_next_frame();
            host.resize(96, 48, 1.0f);
            embedded_frame(host, owner);
            std::vector<std::uint8_t> shown;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(host.captured(shown, w, h));
            const jage::rhi::TextureDesc td = device->texture_desc(host.target());
            std::printf("    captured %ux%u, target %ux%u\n", w, h, td.width, td.height);
            JAGE_CHECK(w == 96 && h == 48 && shown.size() == 96u * 48u * 4u);
            JAGE_CHECK(td.width == 96 && td.height == 48 && (td.usage & jage::rhi::TextureUsage::Sampled) != 0);
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, the_annotation_overlay_opens_from_an_event_the_owner_passes) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get()};
        pl::Options options = embedded_options();
        options.development = true;
        pl::Host host(options);
        constexpr jage::platform::WindowId kOwnerWindow = 7;
        if (embed_on(host, owner, &main.world, &main.document, kOwnerWindow)) {
            embedded_frame(host, owner);
            jage::platform::Event f9{};
            f9.type = jage::platform::EventType::KeyDown;
            f9.key = jage::platform::Key::F9;
            f9.window = kOwnerWindow + 1;
            host.handle_event(f9);
            host.pump();
            const bool other_window_opened = host.annotate_overlay_open();
            f9.window = kOwnerWindow;
            host.handle_event(f9);
            host.pump();
            const bool available = jage::scripting::api().annotate_available() == 1;
            std::printf("    overlay %s, from another window's event %s\n", available ? (host.annotate_overlay_open() ? "open" : "closed") : "not built", other_window_opened ? "open" : "closed");
            JAGE_CHECK(!other_window_opened);
            if (available) {
                JAGE_CHECK(host.annotate_overlay_open());
                embedded_frame(host, owner);
                host.handle_event(f9);
                host.pump();
                JAGE_CHECK(!host.annotate_overlay_open());
            }
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

// A mark is a part of the picture: a view that changed its shape shows the picture whole in its middle and takes a click there.
JAGE_TEST(frame_host, a_pin_of_the_annotation_overlay_lands_where_it_was_clicked_after_a_resize) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        const jage::test::TempDir tmp("frame-annotate");
        MainWorld main;
        EmbedOwner owner{device.get()};
        pl::Options options = embedded_options();
        options.development = true;
        options.annotate_dir = tmp.path();
        pl::Host host(options);
        constexpr jage::platform::WindowId kOwnerWindow = 7;
        JAGE_CHECK(embed_on(host, owner, &main.world, &main.document, kOwnerWindow));
        host.resize(1280, 720, 1.0f);
        embedded_frame(host, owner);
        const auto send = [&](jage::platform::EventType type, jage::platform::Key key, float x, float y) {
            jage::platform::Event e{};
            e.type = type;
            e.key = key;
            e.x = x;
            e.y = y;
            e.window = kOwnerWindow;
            host.handle_event(e);
        };
        const auto click = [&](float x, float y) {
            for (const auto type : {jage::platform::EventType::MouseMove, jage::platform::EventType::MouseDown, jage::platform::EventType::MouseUp}) send(type, jage::platform::Key::Unknown, x, y);
            embedded_frame(host, owner);
        };
        send(jage::platform::EventType::KeyDown, jage::platform::Key::F9, 0, 0);
        host.pump();
        embedded_frame(host, owner);
        if (jage::scripting::api().annotate_available() == 1) {
            JAGE_CHECK(host.annotate_overlay_open());
            click(320.0f, 540.0f);
            // 1280 x 720 stands in 800 x 700 as 800 x 450 with 125 above it
            host.resize(800, 700, 1.0f);
            embedded_frame(host, owner);
            embedded_frame(host, owner);
            click(600.0f, 125.0f + 225.0f);
            const std::vector<std::array<float, 2>> pins = host.annotate_draft_pins();
            JAGE_CHECK(pins.size() == 2);
            for (const auto& [index, u, v] : {std::tuple<std::size_t, float, float>{0, 0.25f, 0.75f}, {1, 0.75f, 0.5f}}) {
                if (index >= pins.size()) break;
                std::printf("    pin %zu at (%.4f, %.4f)\n", index + 1, static_cast<double>(pins[index][0]), static_cast<double>(pins[index][1]));
                JAGE_CHECK(std::abs(pins[index][0] - u) < 0.004f && std::abs(pins[index][1] - v) < 0.004f);
            }
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_destroyed_embedded_host_leaves_the_owners_device_drawing) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    jage::rhi::TextureHandle target;
    {
        MainWorld main;
        EmbedOwner owner{device.get()};
        pl::Host host(embedded_options());
        if (embed_on(host, owner, &main.world, &main.document)) {
            for (int f = 0; f < 3; ++f) embedded_frame(host, owner);
            target = host.target();
            JAGE_CHECK(target.valid() && device->alive(target));
        } else {
            JAGE_CHECK(false);
        }
    }
    const std::uint32_t frames = device->frames_in_flight() + 1;
    for (std::uint32_t f = 0; f < frames; ++f) {
        device->begin_frame();
        jage::rhi::CommandList* cl = device->create_command_list(jage::rhi::QueueType::Graphics, "embed-owner-after");
        cl->begin();
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        device->wait(jage::rhi::QueueType::Graphics, device->submit(jage::rhi::QueueType::Graphics, lists));
        device->destroy_command_list(cl);
        device->end_frame();
    }
    device->wait_idle();
    std::printf("    the owner drew %u frames after the host; lost: \"%s\"; target alive %s\n", frames, device->lost_reason().c_str(), device->alive(target) ? "yes" : "no");
    JAGE_CHECK(device->lost_reason().empty());
    JAGE_CHECK(!device->alive(target));
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_capture_keeps_its_quad_guard_across_quality_changes) {
    namespace rn = jage::renderer;
    struct GuardProbe final : rn::RendererFeature {
        explicit GuardProbe(std::optional<bool>& result) : guarded(result) {}
        std::optional<bool>& guarded;
        std::string_view name() const noexcept override { return "guard-probe"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::BeforeRendering; }
        void prepare(rn::Renderer&, const rn::RenderSettings& settings) override { guarded = settings.metal_quad_guard; }
        void record(rn::FeatureFrame&) override {}
    };
    const ClockGuard clocks;
    const HostFlagsReset flags;
    rn::link_renderer_components();
    auto device = owner_device(false);
    if (!device) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get(), nullptr};
        pl::Options options = embedded_options();
        options.metal_quad_guard = true;
        options.change_tiers = {{2, "ao.form=half"}, {8, "low"}, {14, "scene.metal_quad_guard=false"}};
        pl::Host host(options);
        if (embed_on(host, owner, &main.world, &main.document) && host.renderer()) {
            const auto check_frame = [&](const char* what, bool expected) {
                std::optional<bool> guarded;
                host.renderer()->add_feature(std::make_unique<GuardProbe>(guarded));
                embedded_frame(host, owner);
                std::printf("    %s: %s\n", what, !guarded.has_value() ? "no frame" : *guarded ? "guarded" : "not guarded");
                JAGE_CHECK(guarded == expected);
                JAGE_CHECK(host.renderer()->remove_feature("guard-probe"));
            };
            check_frame("at the start", true);
            for (std::size_t n = 0; n < options.change_tiers.size(); ++n) {
                const auto committed = [&] {
                    const auto& changes = host.report().quality_changes;
                    return changes.size() > n && changes[n].commit_frame != 0;
                };
                for (int f = 0; f < 120 && !committed(); ++f) embedded_frame(host, owner);
                JAGE_CHECK(committed());
                check_frame(options.change_tiers[n].second.c_str(), n < 2);
            }
        } else JAGE_CHECK(false);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_tier_change_draws_its_hidden_frame_in_pump_and_nowhere_else) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(true);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    auto* counting = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get(), counting};
        pl::Options options = embedded_options();
        options.change_tiers = {{2, "low"}};
        pl::Host host(options);
        if (embed_on(host, owner, &main.world, &main.document)) {
            embedded_frame(host, owner);
            embedded_frame(host, owner);
            counting->pause_for_checks(16);
            embedded_frame(host, owner);
            std::printf("    paused pump: %zu tier requests taken, %llu hidden frames\n", host.report().quality_changes.size(), static_cast<unsigned long long>(counting->begins[1].load()));
            JAGE_CHECK(host.report().quality_changes.empty() && counting->begins[1] == 0 && counting->refused_submits() == 0);
            counting->resume();
            for (int f = 2; f < 120 && (host.report().quality_changes.empty() || host.report().quality_changes.back().commit_frame == 0); ++f) embedded_frame(host, owner);
            const bool committed = !host.report().quality_changes.empty() && host.report().quality_changes.back().commit_frame != 0;
            embedded_frame(host, owner);
            std::printf("    tier change %s at frame %llu (quality tier %s); the host's begin/end inside pump %llu/%llu, outside %llu/%llu, present %llu, nested %llu\n",
                        committed ? "committed" : "not committed", committed ? static_cast<unsigned long long>(host.report().quality_changes.back().commit_frame) : 0ull,
                        host.report().quality_tier.c_str(), static_cast<unsigned long long>(counting->begins[1].load()), static_cast<unsigned long long>(counting->ends[1].load()),
                        static_cast<unsigned long long>(counting->begins[0].load()), static_cast<unsigned long long>(counting->ends[0].load()),
                        static_cast<unsigned long long>(counting->presents.load()), static_cast<unsigned long long>(counting->nested.load()));
            JAGE_CHECK(committed && host.report().quality_tier == "low");
            JAGE_CHECK(counting->begins[1] == 1 && counting->ends[1] == 1);
            JAGE_CHECK(counting->begins[0] == 0 && counting->ends[0] == 0 && counting->presents == 0 && counting->nested == 0);
            JAGE_CHECK(device->lost_reason().empty());
        } else {
            JAGE_CHECK(false);
        }
    }
    std::printf("    owner device idle waits through tier change and host destruction: %llu\n", static_cast<unsigned long long>(counting->idle_waits.load()));
    JAGE_CHECK(counting->idle_waits == 0);
    jage::jobs::stop();
}

JAGE_TEST(frame_host, clouds_set_to_the_layer_beside_a_tier_change_march_in_no_frame_after_its_commit) {
    namespace rn = jage::renderer;
    namespace wk = jage::weather;
    struct Picture {
        const jage::rendergraph::Graph* graph = nullptr;
        std::uint8_t clouds = 255;
    };
    struct CloudProbe final : rn::RendererFeature {
        explicit CloudProbe(Picture& out) : picture(out) {}
        Picture& picture;
        std::string_view name() const noexcept override { return "cloud-probe"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::BeforeRendering; }
        bool requires_motion_depth() const noexcept override { return false; }
        bool writes_camera_color() const noexcept override { return false; }
        void record(rn::FeatureFrame& frame) override { picture = {&frame.graph, frame.settings.quality_clouds}; }
    };
    const ClockGuard clocks;
    const HostFlagsReset flags;
    rn::link_renderer_components();
    wk::link_weather_components();
    auto device = owner_device(false);
    if (!device) { JAGE_CHECK(refuses_without_a_device()); return; }
    const bool software = device->capabilities().software;
    jage::jobs::start();
    {
        jage::ecs::World world;
        const auto camera = world.create<rn::Camera, jage::scene::Transform, jage::scene::LocalToWorld>();
        auto& view = *world.get<rn::Camera>(camera);
        view.main = true;
        view.msaa = 1;
        if (software) view.clear_flags = rn::CameraClearFlags::SolidColor;
        else {
            const auto sky = world.create<wk::Sky, wk::Weather>();
            world.get<wk::Weather>(sky)->preset = wk::WeatherPreset::Overcast;
        }
        EmbedOwner owner{device.get(), nullptr};
        pl::Options options = embedded_options();
        options.width = options.height = 8;
        options.tier = "low";
        options.quality_keys.set("weather.cloud_march_divisor", jage::core::json::Value(std::int64_t{8}));
        options.quality_keys.set("weather.cloud_march_steps", jage::core::json::Value(std::int64_t{8}));
        options.quality_keys.set("weather.cloud_history_divisor", jage::core::json::Value(std::int64_t{2}));
        pl::Host host(options);
        if (embed_on(host, owner, &world, nullptr) && host.renderer()) {
            const JageApi& api = jage::scripting::api();
            JAGE_CHECK(api.quality_set("weather.clouds", 14, "volumetric", 10, 0) == 1);
            bool asked = false;
            std::uint32_t checked = 0;
            const auto samples = device->frames_in_flight() + 1u;
            for (const jage::test::HangDeadline limit(kRunHangSeconds); checked < samples && limit.open();) {
                Picture picture;
                embedded_frame(host, owner, std::make_unique<CloudProbe>(picture));
                JAGE_CHECK(host.renderer()->remove_feature("cloud-probe"));
                // The synchronous host has compiled and executed this picture's graph.
                const bool drawn = picture.graph && !picture.graph->frame_data().passes.empty();
                const bool march = drawn && std::ranges::any_of(picture.graph->frame_data().passes, [](const auto& pass) {
                    return !pass.culled && pass.name == "weather-clouds-march";
                });
                if (!asked) {
                    if (!drawn || picture.clouds != static_cast<std::uint8_t>(wk::CloudTier::Volumetric) || (!software && !march)) continue;
                    asked = api.quality_set("weather.clouds", 14, "layer", 5, 0) == 1 && api.quality_set_tier("medium", 6) == 1;
                    if (!asked) break;
                    continue;
                }
                const auto& changes = host.report().quality_changes;
                if (changes.empty() || !changes.back().commit_frame) continue;
                JAGE_CHECK(drawn && picture.clouds == static_cast<std::uint8_t>(wk::CloudTier::Layer));
                JAGE_CHECK(!march);
                ++checked;
            }
            std::printf("    %s, change requested %s, %u pictures from the commit checked\n",
                        software ? "software, renderer settings" : "renderer settings and pass list", asked ? "yes" : "no", checked);
            JAGE_CHECK(asked && checked == samples && host.report().quality_tier == "medium" && host.report().failure.empty());
        } else JAGE_CHECK(false);
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_service_call_from_a_job_worker_during_a_tier_change_waits_for_the_hidden_frame) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(true);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    auto* counting = static_cast<FrameCountingDevice*>(device.get());
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get(), counting};
        pl::Options options = embedded_options();
        options.change_tiers = {{10, "low"}};
        pl::Host host(options);
        if (embed_on(host, owner, &main.world, &main.document)) {
            const JageApi& api = jage::scripting::api();
            const std::uint64_t texture = api.texture_create("embed-worker", 12, 16, 16, 0, 0, 0);
            JAGE_CHECK(texture != 0);
            std::atomic<bool> stop{false};
            std::atomic<std::uint64_t> applied{0};
            jage::jobs::Counter done;
            jage::jobs::JobDesc jd;
            jd.name = "embed-service-caller";
            jd.subsystem = "test";
            jd.signal = &done;
            jd.background = true;
            jd.fn = [&] {
                while (!stop.load()) {
                    applied += api.texture_apply(texture) == 1 ? 1u : 0u;
                    jage::platform::sleep_ns(100'000);
                }
            };
            jage::jobs::run(std::move(jd));
            for (const jage::test::HangDeadline deadline(kRunHangSeconds); applied < 100 && deadline.open();) jage::platform::sleep_ns(1'000'000);
            const std::uint64_t applied_before = applied.load();
            // the owner ends its frame and pumps without one hold of the lock over both: a worker's gate may come in between and inside pump
            const auto loose_frame = [&] {
                owner.end();
                counting->in_pump = true;
                host.pump();
                counting->in_pump = false;
                jage::platform::sleep_ns(1'000'000);  // the worker's calls come in this gap of a paced editor frame
                jage::scripting::bindings::frame(1.0f / 60.0f);
                host.present_in_frame(1.0f / 60.0f);
                owner.end();
            };
            for (int f = 0; f < 300 && (host.report().quality_changes.empty() || host.report().quality_changes.back().commit_frame == 0); ++f) loose_frame();
            for (int f = 0; f < 5; ++f) loose_frame();
            const std::uint64_t applied_during = applied.load() - applied_before;
            stop = true;
            jage::jobs::wait(done);
            owner.end();
            const bool committed = !host.report().quality_changes.empty() && host.report().quality_changes.back().commit_frame != 0;
            std::printf("    tier change %s, %llu applies from a worker during the frames; nested begin_frame %llu, the host's begin/end inside pump %llu/%llu, outside %llu/%llu\n",
                        committed ? "committed" : "not committed", static_cast<unsigned long long>(applied_during), static_cast<unsigned long long>(counting->nested.load()),
                        static_cast<unsigned long long>(counting->begins[1].load()), static_cast<unsigned long long>(counting->ends[1].load()),
                        static_cast<unsigned long long>(counting->begins[0].load()), static_cast<unsigned long long>(counting->ends[0].load()));
            JAGE_CHECK(committed && applied_during > 0);
            JAGE_CHECK(counting->nested == 0);
            JAGE_CHECK(counting->begins[0] == 0 && counting->ends[0] == 0);
            JAGE_CHECK(device->lost_reason().empty());
            api.texture_destroy(texture);
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, a_second_embedded_host_on_the_device_keeps_the_services_when_the_first_goes) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> device = owner_device(false);
    if (device == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    jage::jobs::start();
    {
        MainWorld main;
        EmbedOwner owner{device.get()};
        auto first = std::make_unique<pl::Host>(embedded_options());
        pl::Host second(embedded_options());
        if (embed_on(*first, owner, &main.world, &main.document) && embed_on(second, owner, &main.world, &main.document)) {
            first.reset();
            const std::uint64_t doc = green_quarter();
            embedded_frame(second, owner);
            second.capture_next_frame();
            embedded_frame(second, owner);
            std::vector<std::uint8_t> shown;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(second.captured(shown, w, h) && w == 64 && h == 64);
            if (shown.size() == 64u * 64u * 4u) {
                const std::uint8_t* ui = rgba_at(shown, 64, 10, 10);
                std::printf("    the second host's panel after the first went: %u %u %u\n", ui[0], ui[1], ui[2]);
                JAGE_CHECK(ui[1] > 200 && ui[0] < 40 && ui[2] < 40);
            }
            jage::scripting::api().ui_document_destroy(doc);
        } else {
            JAGE_CHECK(false);
        }
    }
    jage::jobs::stop();
}

JAGE_TEST(frame_host, default_player_compiles_without_metal_quad_guard_and_reference_run_with_it) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    std::unique_ptr<jage::rhi::Device> probe = owner_device(false);
    if (probe == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    if (probe->capabilities().backend != jage::rhi::Backend::Metal || !probe->capabilities().shader_barycentrics) return;
    probe.reset();

    const std::string saved_cache = jage::shaders::cache_directory();
    const jage::test::TempDir dir("player-metal-quad-guard", false);
    const auto run_and_count = [&](const char* sub, bool reference_mode, std::size_t& total_bins, std::size_t& guarded_bins) {
        total_bins = guarded_bins = 0;
        const std::string cache = jage::platform::join(dir.path(), sub);
        JAGE_CHECK(jage::platform::create_directories(cache));
        jage::shaders::set_cache_directory(cache);
        jage::jobs::start();
        {
            jage::ecs::World world;
            jage::sim::Simulation sim(world, 60);
            const jage::ecs::Entity cam = world.create();
            jage::scene::Transform t{};
            t.position = {0.0f, 0.0f, 5.0f};
            world.set<jage::scene::Transform>(cam, t);
            world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(t)});
            jage::renderer::Camera c{};
            c.main = true;
            c.far_plane = 50.0f;
            world.set<jage::renderer::Camera>(cam, c);
            pl::Options options = offscreen_options();
            options.fixed_hz = 0;
            options.metal_quad_guard = reference_mode;
            pl::Host host(options);
            JAGE_CHECK(attach_offscreen(host, world, sim));
            jage::scripting::bindings::frame(1.0f / 60.0f);
            host.present(1.0f / 60.0f);
        }
        jage::jobs::stop();
        std::vector<jage::platform::FileInfo> files;
        JAGE_CHECK(jage::platform::list_directory(cache, files));
        const std::string_view needle = "[[barycentric_coord]]";
        for (const jage::platform::FileInfo& f : files) {
            if (f.directory || !f.name.ends_with(".bin")) continue;
            ++total_bins;
            std::vector<std::uint8_t> bytes;
            if (!jage::platform::read_file(jage::platform::join(cache, f.name), bytes)) continue;
            const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (text.find(needle) != std::string_view::npos) ++guarded_bins;
        }
    };

    std::size_t def_total = 0, def_guarded = 0, ref_total = 0, ref_guarded = 0;
    run_and_count("default", false, def_total, def_guarded);
    run_and_count("reference", true, ref_total, ref_guarded);
    jage::shaders::set_cache_directory(saved_cache);
    std::printf("    default player: %zu/%zu guarded; reference run: %zu/%zu guarded\n", def_guarded, def_total, ref_guarded, ref_total);
    JAGE_CHECK(def_total > 0 && def_guarded == 0);
    JAGE_CHECK(ref_total > 0 && ref_guarded > 0);
    JAGE_CHECK(!jage::shaders::metal_quad_guard());
}

JAGE_TEST(frame_host, a_vfx_graph_scene_reports_particles_and_emitters_in_host_report) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    std::unique_ptr<jage::rhi::Device> probe = owner_device(false);
    if (probe == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    probe.reset();

    const jage::test::TempDir dir("player-vfx-graph-report", false);
    const std::string proj = dir.path();
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(proj, "assets/vfx")));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(proj, "scenes/main/objects")));
    std::vector<std::string> written;
    std::string err;
    JAGE_CHECK(jage::vfx::graph::write_test_effect("test-fire", jage::platform::join(proj, "assets/vfx"), "fire", written, err));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(proj, "project.json"),
        R"({"format":"jage-project","version":1,"name":"VfxReport","documents":[{"name":"main","kind":"scene","path":"scenes/main","boot":true,"persistent":false}],"settings":{"default_licence":"proprietary","time":{"base_rate_hz":60.0},"player":{"product_name":"VfxReport","version":"1.0.0","default_width":160,"default_height":90}},"profiles":[{"name":"desktop","settings":{}}]})"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(proj, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[{"id":"1122334455667701","path":"vfx/fire.vfxgraph.json","licence":"proprietary"},{"id":"1122334455667702","path":"vfx/textures/flame-flipbook.png","licence":"proprietary"}]})"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(proj, "scenes/main/scene.json"),
        R"({"format":"jage-scene","version":2,"name":"main","kind":"scene","singletons":{},"objects":["aaaaab","aaaaac"],"next_id":3})"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(proj, "scenes/main/objects/aaaaab.json"),
        R"({"id":"aaaaab","stable":"1000000000000001","name":"Camera","components":{"Camera":{"$v":2,"fov":50.0,"near_plane":0.1,"far_plane":100.0,"orthographic":false,"ortho_size":5.0,"layers":4294967295,"priority":0,"clear_flags":"SolidColor","clear_color":[0.05,0.06,0.09,1.0],"msaa":1,"exposure_mode":"Fixed","ev100":15.0,"post_processing":false,"dithering":false,"target_texture":"","viewport":[0.0,0.0,1.0,1.0],"main":true,"aspect":0.0,"lens_offset":[0.0,0.0],"occlusion_culling":false},"Transform":{"position":[0.0,1.0,6.0],"rotation":[0.0,0.0,0.0,1.0],"scale":[1.0,1.0,1.0]}}})"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(proj, "scenes/main/objects/aaaaac.json"),
        R"({"id":"aaaaac","stable":"1000000000000002","name":"Fire","components":{"Transform":{"position":[0.0,0.0,0.0],"rotation":[0.0,0.0,0.0,1.0],"scale":[1.0,1.0,1.0]},"ParticleGraph":{"asset":"1122334455667701","playing":true,"play_on_awake":true,"seed":5,"auto_random_seed":false,"simulation_speed":1.0,"use_unscaled_time":false,"stop_action":"None","culling":"AlwaysSimulate"}}})"));

    pl::Options options = offscreen_options();
    options.project = proj;
    options.width = 160;
    options.height = 90;
    options.frames = 30;
    options.fixed_hz = 60;
    pl::Host host(options);
    JAGE_CHECK(host.run() == 0);
    const pl::Report& r = host.report();
    std::printf("    graph report: emitters_peak=%llu particles_peak=%llu emitted=%llu graph_effects=%llu graph_systems=%llu graph_particles=%llu\n",
                static_cast<unsigned long long>(r.emitters_peak),
                static_cast<unsigned long long>(r.particles_peak),
                static_cast<unsigned long long>(r.particles_emitted),
                static_cast<unsigned long long>(r.graph_effects_peak),
                static_cast<unsigned long long>(r.graph_systems_peak),
                static_cast<unsigned long long>(r.graph_particles_peak));
    JAGE_CHECK(r.failure.empty() && r.exit_code == 0);
    JAGE_CHECK(r.emitters_peak == 3 && r.particles_peak > 10 && r.particles_emitted > 10);
    JAGE_CHECK(r.graph_effects_peak == 1 && r.graph_systems_peak == 3 && r.graph_particles_peak == r.particles_peak);
}

JAGE_TEST(frame_host, a_play_on_awake_gpu_vfx_graph_runs_on_gpu_from_frame_zero_in_host) {
    const ClockGuard clocks;
    const HostFlagsReset flags;
    jage::renderer::link_renderer_components();
    jage::vfx::link_vfx_components();
    std::unique_ptr<jage::rhi::Device> probe = owner_device(false);
    if (probe == nullptr) { JAGE_CHECK(refuses_without_a_device()); return; }
    bool expects_gpu = false;
    std::string err;
    {
        jage::renderer::Renderer rn(*probe);
        JAGE_CHECK(rn.init(err));
        jage::vfx::attach_renderer(rn);
        expects_gpu = jage::vfx::gpu_simulates(rn);
        jage::vfx::detach_renderer(rn);
    }
    probe.reset();

    jage::vfx::graph::Graph g;
    JAGE_CHECK(jage::vfx::graph::test_effect("test-sparks", g, err));
    std::vector<std::string> inits;
    for (const auto& n : g.nodes)
        if (n.kind == "Initialize") inits.push_back(n.id);
    for (const std::string& id : inits) JAGE_CHECK(jage::vfx::graph::set_setting(g, id, "path", jage::core::json::Value("gpu"), err));
    constexpr std::uint64_t kAssetId = 0x5f29430000000001ull;
    const auto bound = jage::vfx::bind_graph(kAssetId, g, {});
    JAGE_CHECK(bound && bound->ok);

    jage::jobs::start();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        const jage::ecs::Entity cam = world.create();
        jage::scene::Transform ct{};
        ct.position = {0.0f, 1.0f, 6.0f};
        world.set<jage::scene::Transform>(cam, ct);
        world.set<jage::scene::LocalToWorld>(cam, jage::scene::LocalToWorld{jage::scene::local_matrix(ct)});
        jage::renderer::Camera c{};
        c.main = true;
        c.far_plane = 50.0f;
        world.set<jage::renderer::Camera>(cam, c);

        const jage::ecs::Entity fx = world.create();
        jage::scene::Transform ft{};
        world.set<jage::scene::Transform>(fx, ft);
        world.set<jage::scene::LocalToWorld>(fx, jage::scene::LocalToWorld{jage::scene::local_matrix(ft)});
        jage::vfx::ParticleGraph pg{};
        pg.asset.id = kAssetId;
        pg.play_on_awake = true;
        pg.auto_random_seed = false;
        pg.seed = 7;
        world.set<jage::vfx::ParticleGraph>(fx, pg);

        pl::Options options = offscreen_options();
        options.fixed_hz = 60;
        pl::Host host(options);
        JAGE_CHECK(attach_offscreen(host, world, sim));
        // Frame 0 simulation before first present must match vfx::gpu_simulates for this device.
        jage::vfx::System* sys = jage::vfx::system_of(world);
        JAGE_CHECK(sys != nullptr);
        if (sys != nullptr) {
            sys->update(1.0f / 60.0f, 1.0f);
            const auto* st = world.get_read<jage::vfx::ParticleGraphState>(fx);
            JAGE_CHECK(st != nullptr && !st->systems.empty() && st->systems[0].on_gpu == expects_gpu);
            JAGE_CHECK(sys->graph_updates().empty() == !expects_gpu);
        }
        host.present(1.0f / 60.0f);
    }
    jage::jobs::stop();
    jage::vfx::unbind_graph(kAssetId);
}

// Editing a .particles.json file during `jage play --watch` rebinds the asset and respawns emitters within one frame.
JAGE_TEST(frame_host, player_watch_rebinds_edited_particle_asset_within_one_frame) {
    namespace pf = jage::platform;
    namespace j = jage::core::json;
    namespace v = jage::vfx;
    const jage::test::TempDir temp("player-watch-particles", false);
    const std::string& root = temp.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")) && pf::create_directories(pf::join(root, "scenes/Main/objects")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"),
                              R"({"format":"jage-project","version":1,"name":"WatchVfx","documents":[{"name":"Main","kind":"scene","path":"scenes/Main","boot":true,"persistent":false}],"settings":{"default_licence":"proprietary","player":{"product_name":"WatchVfx","default_width":320,"default_height":180,"run_in_background":true},"time":{"base_rate_hz":60.0}},"profiles":[{"name":"desktop","settings":{}}]})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"),
                              R"({"version":1,"default_licence":"proprietary","entries":[{"id":"d71b0e5ca1e5f701","path":"vfx/live.particles.json","licence":"proprietary","settings":{}}]})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scenes/Main/scene.json"), R"({"format":"jage-scene","version":1,"name":"Main","kind":"scene","objects":["aaaaab","aaaaac"],"next_id":3})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scenes/Main/objects/aaaaab.json"),
                              R"({"id":"aaaaab","name":"Cam","components":{"Transform":{"position":[0,1,4]},"Camera":{"main":true,"clear_flags":"SolidColor"}}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scenes/Main/objects/aaaaac.json"),
                              R"({"id":"aaaaac","name":"Fx","components":{"Transform":{"position":[0,0,0]},"ParticleEffect":{"asset":"d71b0e5ca1e5f701"}}})"));
    v::ParticleAsset fx;
    JAGE_CHECK(v::builtin_effect("smoke", fx) && fx.nodes.size() == 1);
    const std::string asset_file = pf::join(root, "assets/vfx/live.particles.json");
    JAGE_CHECK(pf::write_text(asset_file, j::write(v::asset_to_json(fx))));

    pl::Options options = offscreen_options();
    options.project = root;
    options.headless = true;
    options.fixed_hz = 60;
    options.watch = true;
    pl::Host host(options);
    std::string error;
    JAGE_CHECK(host.start(error));
    while (host.report().frames < 5 && host.frame()) {}
    jage::ecs::World* world = host.presented_world();
    JAGE_CHECK(world != nullptr);
    const v::System* sys = world != nullptr ? v::system_of(*world) : nullptr;
    JAGE_CHECK(sys != nullptr);
    const std::uint32_t before_emitters = sys != nullptr ? sys->stats().emitters : 0;
    JAGE_CHECK(before_emitters == 1);

    // Add a second emitter node on disk while playing: the very next frame rebinds and respawns it.
    v::ParticleAsset::Node second = fx.nodes[0];
    second.name = "smoke-second";
    second.parent = 0;
    fx.nodes.push_back(std::move(second));
    JAGE_CHECK(pf::write_text(asset_file, j::write(v::asset_to_json(fx))));
    JAGE_CHECK(host.frame());
    const std::uint32_t after_emitters = sys != nullptr ? sys->stats().emitters : 0;
    std::printf("    player --watch particle reload: before=%u after=%u (expected 2)\n", before_emitters, after_emitters);
    JAGE_CHECK(after_emitters == 2);
}

// Acceptance: a built mobile client with only one texture format delivered selects that format; universal delivery picks by device capability, and a device that samples no delivered format decodes the first.
JAGE_TEST(frame_host, present_texture_formats_selects_only_delivered_pack_in_player) {
    namespace pf = jage::platform;
    namespace pl = jage::player;
    // without a device the host reads no pack
    bool astc = false, etc2 = false;
    {
        const std::unique_ptr<jage::rhi::Device> probe = jage::test::try_create_native_device("player-tcf-select-probe", true);
        if (!probe) { std::printf("    skipped: no native graphics device\n"); return; }
        const auto samples = [&probe](std::string_view f) { return probe->supports_format(jage::assets::texture_format_probe(f), jage::rhi::TextureUsage::Sampled); };
        astc = samples("astc");
        etc2 = samples("etc2");
    }
    const jage::test::TempDir dir("player-tcf-select");
    const std::string root = dir.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "scenes/Main/objects")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"),
                              R"({"format":"jage-project","version":1,"name":"TcfSelect","documents":[{"name":"Main","kind":"scene","path":"scenes/Main","boot":true,"persistent":false}],"settings":{"default_licence":"proprietary","player":{"product_name":"TcfSelect","default_width":160,"default_height":90,"run_in_background":true,"android_textures":["astc","etc2"]},"time":{"base_rate_hz":60.0}},"profiles":[{"name":"mobile","settings":{}}]})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[]})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scenes/Main/scene.json"), R"({"format":"jage-scene","version":1,"name":"Main","kind":"scene","objects":["aaaaab"],"next_id":2})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scenes/Main/objects/aaaaab.json"),
                              R"({"id":"aaaaab","name":"Cam","components":{"Transform":{"position":[0,1,4]},"Camera":{"main":true,"clear_flags":"SolidColor"}}})"));

    // the pack the start names, with " decoded" when it decodes that pack; empty when it failed or its line and its report differ
    const auto pack_of = [&root](std::vector<std::string> present, std::vector<std::string> caps_off) -> std::string {
        pl::Options options = offscreen_options();
        options.project = root;
        options.manifest = pf::join(root, "manifest.json");
        options.family = "mobile";
        options.profile = "mobile";
        options.present_texture_formats = std::move(present);
        options.capabilities_off = std::move(caps_off);
        struct Seen {
            std::string line;
            jage::core::DiagnosticSink next = nullptr;
            void* next_user = nullptr;
        } seen;
        seen.next = jage::core::diagnostic_sink(&seen.next_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            Seen& self = *static_cast<Seen*>(u);
            if (d.subsystem == "player" && d.message.starts_with("textures: ") && d.message.find(" pack") != std::string_view::npos) self.line.assign(d.message);
            self.next(d, self.next_user);
        }, &seen);
        std::string error;
        pl::Host host(options);
        const bool started = host.start(error);
        // the device, and with it the choice, comes in the first frames
        while (started && host.report().frames < 1 && host.frame()) {}
        jage::core::replace_diagnostic_sink(seen.next, seen.next_user);
        if (!started) { std::printf("    start error: %s\n", error.c_str()); return {}; }
        const std::string& line = seen.line;
        const std::string pack = host.report().texture_pack;
        if (line == "textures: " + pack + " pack") return pack;
        if (line == "textures: " + pack + " pack, decoded: the device samples no listed format") return pack + " decoded";
        std::printf("    the start said '%s', the report '%s'\n", line.c_str(), pack.c_str());
        return {};
    };

    const std::string only_etc2 = pack_of({"etc2"}, {}), only_astc = pack_of({"astc"}, {}), no_astc = pack_of({"astc", "etc2"}, {"astc"}), universal = pack_of({"astc", "etc2"}, {}),
                      neither = pack_of({"astc", "etc2"}, {"astc", "etc2"});
    std::printf("    the device samples astc %d etc2 %d: only-etc2=%s, only-astc=%s, universal-no-astc=%s, universal=%s, universal-neither=%s\n", astc ? 1 : 0, etc2 ? 1 : 0, only_etc2.c_str(), only_astc.c_str(),
                no_astc.c_str(), universal.c_str(), neither.c_str());
    JAGE_CHECK(only_etc2 == (etc2 ? "etc2" : "etc2 decoded"));
    JAGE_CHECK(only_astc == (astc ? "astc" : "astc decoded"));
    JAGE_CHECK(no_astc == (etc2 ? "etc2" : "astc decoded"));
    JAGE_CHECK(universal == (astc ? "astc" : no_astc));
    JAGE_CHECK(neither == "astc decoded");
}

JAGE_TEST(frame_host, start_gate_refusal_dialog_policy_and_marks) {
    namespace p = jage::platform;
    namespace pl = jage::player;
    const jage::test::TempDir tmp("jage-start-gate-host");
    const std::string proj = tmp.child("proj");
    JAGE_CHECK(p::create_directories(p::join(proj, "scenes/main")));
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"),
                             R"({"format":"jage-project","version":1,"name":"GateHost","documents":[{"name":"main","kind":"scene","path":"scenes/main","boot":true,"persistent":false}],"settings":{"default_licence":"proprietary","time":{"base_rate_hz":60.0},"player":{"product_name":"GateHost","version":"1.0.0"}},"profiles":[{"name":"desktop","settings":{}},{"name":"server","settings":{}}]})"));
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/scene.json"),
                             R"({"format":"jage-scene","version":2,"name":"main","kind":"scene","singletons":{},"objects":[],"next_id":1})"));
    struct GateFixture {
        int mode = 0;  // 0 refuse box 76, 1 quiet 0, 2 pass
        int gate_calls = 0;
        int entry_calls = 0;
        std::int64_t seen_headless = -1, seen_offscreen = -1, seen_server = -1, seen_in_gate = -1;
        std::int64_t entry_in_gate = -1, entry_refuse_rc = -1;
    };
    static GateFixture* g_fix = nullptr;
    GateFixture fix;
    g_fix = &fix;
    auto gate_fn = [](const JageApi* api) -> std::int32_t {
        ++g_fix->gate_calls;
        g_fix->seen_headless = api->app_get(JAGE_APP_HEADLESS);
        g_fix->seen_offscreen = api->app_get(JAGE_APP_OFFSCREEN);
        g_fix->seen_server = api->app_get(JAGE_APP_SERVER);
        g_fix->seen_in_gate = api->app_get(JAGE_APP_IN_START_GATE);
        if (g_fix->mode == 0) {
            constexpr std::string_view title = "GateHost";
            constexpr std::string_view body = "Steam is required.";
            (void)api->app_refuse_start(title.data(), static_cast<std::uint32_t>(title.size()), body.data(), static_cast<std::uint32_t>(body.size()), 76, 1);
        } else if (g_fix->mode == 1) {
            (void)api->app_refuse_start("", 0, "", 0, 0, 0);
        }
        return 1;
    };
    auto entry_fn = [](const JageApi* api, JageSim*, std::uint32_t) -> std::int32_t {
        ++g_fix->entry_calls;
        g_fix->entry_in_gate = api->app_get(JAGE_APP_IN_START_GATE);
        g_fix->entry_refuse_rc = api->app_refuse_start("T", 1, "B", 1, 76, 1);
        return 1;
    };
    const bool prev_batch = p::batch_mode();
    struct BatchGuard {
        bool prev;
        ~BatchGuard() { p::clear_dialog_answers(); p::set_batch_mode(prev); }
    } guard{prev_batch};
    auto has_mark = [](const jage::core::json::Value& rep, std::string_view name) {
        const auto* ev = rep.find("events");
        if (ev == nullptr || ev->type() != jage::core::json::Type::Array) return false;
        for (const auto& e : ev->as_array()) {
            const auto* n = e.find("name");
            if (n != nullptr && n->as_string() == name) return true;
        }
        return false;
    };
    // 1. Windowed interactive refusal with box: consumes scripted fatal dialog, exit 76, no window_created.
    p::set_batch_mode(false);
    p::clear_dialog_answers();
    p::queue_dialog_answer({true, {}, p::MessageResult::Ok});
    fix = GateFixture{0};
    {
        const std::string sr = tmp.child("sr-refuse-box.json");
        pl::Options refused;
        refused.project = proj;
        refused.window = true;
        refused.headless = false;
        refused.splash = pl::SplashMode::Off;
        refused.audio_device = "none";
        refused.startup_report = sr;
        refused.static_name = "gate_test";
        refused.static_start_gate = +gate_fn;
        refused.static_entry = +entry_fn;
        pl::Report r;
        const int rc = pl::run(refused, &r);
        JAGE_CHECK(rc == 76 && r.start_refused && r.exit_code == 76 && fix.gate_calls == 1 && fix.entry_calls == 0);
        JAGE_CHECK(fix.seen_headless == 0 && fix.seen_offscreen == 0 && fix.seen_server == 0 && fix.seen_in_gate == 1);
        JAGE_CHECK(p::dialog_answers_pending() == 0);
        const p::DialogRecord dlg = p::last_dialog();
        JAGE_CHECK(dlg.kind == "fatal" && dlg.title == "GateHost" && dlg.text == "Steam is required.");
        std::string txt; jage::core::json::Value j; jage::core::json::ParseError pe;
        JAGE_CHECK(p::read_text(sr, txt) && jage::core::json::parse(txt, j, pe));
        JAGE_CHECK(j.find("failure") != nullptr && j.find("failure")->as_string() == "Steam is required.");
        JAGE_CHECK(has_mark(j, "start_gate") && !has_mark(j, "window_created") && !has_mark(j, "first_frame_presented"));
    }
    // 2. Windowed interactive quiet exit 0: leaves scripted dialog unconsumed, exit 0, no window_created.
    p::clear_dialog_answers();
    p::queue_dialog_answer({true, {}, p::MessageResult::Ok});
    fix = GateFixture{1};
    {
        const std::string sr = tmp.child("sr-quiet.json");
        pl::Options refused;
        refused.project = proj;
        refused.window = true;
        refused.splash = pl::SplashMode::Off;
        refused.audio_device = "none";
        refused.startup_report = sr;
        refused.static_name = "gate_test";
        refused.static_start_gate = +gate_fn;
        refused.static_entry = +entry_fn;
        pl::Report r;
        const int rc = pl::run(refused, &r);
        JAGE_CHECK(rc == 0 && r.start_refused && fix.gate_calls == 1 && fix.entry_calls == 0);
        JAGE_CHECK(p::dialog_answers_pending() == 1);
        std::string txt; jage::core::json::Value j; jage::core::json::ParseError pe;
        JAGE_CHECK(p::read_text(sr, txt) && jage::core::json::parse(txt, j, pe));
        JAGE_CHECK(has_mark(j, "start_gate") && !has_mark(j, "window_created") && !has_mark(j, "first_frame_presented"));
    }
    // 3. Batch mode, offscreen, headless and server never show a box.
    struct Case { bool batch, window, headless, server; std::int64_t exp_h, exp_o, exp_s; };
    for (const Case& c : {Case{true, true, false, false, 0, 0, 0}, Case{false, false, false, false, 0, 1, 0},
                          Case{false, false, true, false, 1, 0, 0}, Case{false, false, true, true, 1, 0, 1}}) {
        p::set_batch_mode(c.batch);
        p::clear_dialog_answers();
        p::queue_dialog_answer({true, {}, p::MessageResult::Ok});
        fix = GateFixture{0};
        pl::Options refused;
        refused.project = proj;
        refused.window = c.window;
        refused.headless = c.headless;
        refused.server = c.server;
        refused.splash = pl::SplashMode::Off;
        refused.audio_device = "none";
        refused.static_name = "gate_test";
        refused.static_start_gate = +gate_fn;
        refused.static_entry = +entry_fn;
        pl::Report r;
        const int rc = pl::run(refused, &r);
        JAGE_CHECK(rc == 76 && r.start_refused && p::dialog_answers_pending() == 1 && fix.entry_calls == 0);
        JAGE_CHECK(fix.seen_headless == c.exp_h && fix.seen_offscreen == c.exp_o && fix.seen_server == c.exp_s);
    }
    // 4. Pass-through gate runs once before boot, then normal start proceeds.
    p::set_batch_mode(true);
    p::clear_dialog_answers();
    fix = GateFixture{2};
    {
        const std::string sr = tmp.child("sr-pass.json");
        pl::Options o;
        o.project = proj;
        o.window = false;
        o.headless = true;
        o.frames = 2;
        o.fixed_hz = 60;
        o.splash = pl::SplashMode::Off;
        o.audio_device = "none";
        o.startup_report = sr;
        o.static_name = "gate_test";
        o.static_start_gate = +gate_fn;
        o.static_entry = +entry_fn;
        pl::Report r;
        const int rc = pl::run(o, &r);
        JAGE_CHECK(rc == 0 && !r.start_refused && fix.gate_calls == 1 && fix.entry_calls == 1);
        JAGE_CHECK(fix.entry_in_gate == 0 && fix.entry_refuse_rc == 0);
        std::string txt; jage::core::json::Value j; jage::core::json::ParseError pe;
        JAGE_CHECK(p::read_text(sr, txt) && jage::core::json::parse(txt, j, pe));
        JAGE_CHECK(has_mark(j, "start_gate") && has_mark(j, "game_code_loaded"));
    }
    // 5. C++ module start gate refusal (offscreen -> exit 77, no window_created) and single-image static reuse into jage_module_entry.
    {
        const std::string sr = tmp.child("sr-mod-refuse.json");
        pl::Options o;
        o.project = proj;
        o.window = false;
        o.headless = false;
        o.splash = pl::SplashMode::Off;
        o.audio_device = "none";
        o.startup_report = sr;
        o.modules = {JAGE_TEST_GATE_MODULE};
        pl::Report r;
        const int rc = pl::run(o, &r);
        JAGE_CHECK(rc == 77 && r.start_refused && r.exit_code == 77);
        std::string txt; jage::core::json::Value j; jage::core::json::ParseError pe;
        JAGE_CHECK(p::read_text(sr, txt) && jage::core::json::parse(txt, j, pe));
        JAGE_CHECK(j.find("failure") != nullptr && j.find("failure")->as_string() == "Module refused start.");
        JAGE_CHECK(has_mark(j, "start_gate") && !has_mark(j, "window_created"));
    }
    {
        std::string seen;
        struct Tap {
            std::string* out;
            jage::core::DiagnosticSink prev;
            void* prev_user;
            static void sink(const jage::core::Diagnostic& d, void* u) {
                auto* t = static_cast<Tap*>(u);
                if (d.subsystem == "modgate") *t->out += std::string(d.message) + "\n";
                if (t->prev != nullptr) t->prev(d, t->prev_user);
            }
        } tap{&seen, nullptr, nullptr};
        tap.prev = jage::core::diagnostic_sink(&tap.prev_user);
        jage::core::set_diagnostic_sink(&Tap::sink, &tap);
        pl::Options o;
        o.project = proj;
        o.window = false;
        o.headless = true;
        o.frames = 2;
        o.fixed_hz = 60;
        o.splash = pl::SplashMode::Off;
        o.audio_device = "none";
        o.modules = {JAGE_TEST_GATE_MODULE};
        pl::Report r;
        const int rc = pl::run(o, &r);
        jage::core::set_diagnostic_sink(tap.prev, tap.prev_user);
        JAGE_CHECK(rc == 0 && !r.start_refused);
        JAGE_CHECK(seen.find("token=4242 runs=1") != std::string::npos);
    }
    g_fix = nullptr;
}
