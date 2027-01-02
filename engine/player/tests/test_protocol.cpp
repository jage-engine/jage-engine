#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/options.hpp"
#include "../src/spawn_hold.hpp"
#include "../src/start_ground.hpp"
#include "../src/startup.hpp"
#include "java_fake.hpp"
#include "jage/assets/assets.hpp"
#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/player/capture.hpp"
#include "jage/player/player.hpp"
#include "jage/player/protocol.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/replication/replication.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/input_glyphs.hpp"

namespace {
namespace p = jage::platform;
namespace pl = jage::player;
namespace j = jage::core::json;
namespace ar = jage::ar;

struct File {
    jage::test::TempDir dir;
    std::string path;
    explicit File(std::string_view tag) : dir(tag), path(dir.child("protocol.csv")) {}
    std::string read() const { std::string text; JAGE_CHECK(p::read_text(path, text)); return text; }
    jage::core::json::Value summary() const {
        jage::core::json::Value out;
        std::string error;
        JAGE_CHECK(pl::read_protocol_summary(path, out, error));
        return out;
    }
};

ar::Thermal heat() { return {ar::ThermalStatus::Light, 0.86f}; }
double metric(const jage::core::json::Value& result, std::string_view name) {
    const auto* values = result.find("summary");
    const auto* value = values != nullptr ? values->find(name) : nullptr;
    JAGE_CHECK(value != nullptr && value->is_number());
    return value != nullptr ? value->as_double() : -1;
}
}  // namespace

// Bug: no test held that a run makes its project the shader root and gives the earlier root back (manual 07, "Shader roots").
JAGE_TEST(protocol, a_run_makes_its_project_the_shader_root_and_restores_the_root_after_it) {
    const jage::test::TempDir dir("player-shader-root", false);
    const std::string root = dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "rooted", error));
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"), R"({"format": "jage-scene", "version": 1, "name": "main", "kind": "scene", "entities": []})"));
    const std::string before = jage::shaders::project_root();
    const std::string marker = p::join(root, "elsewhere");
    jage::shaders::set_project_root(marker);
    std::string seen;
    pl::Options o;
    o.project = root;
    o.headless = true;
    o.server = true;
    o.window = false;
    o.frames = 1;
    o.fixed_hz = 30;
    o.before_code = [&seen](pl::Options&, std::string&) { seen = jage::shaders::project_root(); return true; };
    pl::Report r;
    const int code = pl::run(o, &r);
    if (code != 0 || seen != root || jage::shaders::project_root() != marker) std::printf("    code %d, root in the run '%s', after '%s', %s\n", code, seen.c_str(), jage::shaders::project_root().c_str(), r.failure.c_str());
    JAGE_CHECK(code == 0 && seen == root && jage::shaders::project_root() == marker);
    jage::shaders::set_project_root(before);
}

JAGE_TEST(protocol, intervals_use_the_players_samples_and_optional_sources) {
    File file("protocol-rows");
    pl::RunProtocol protocol;
    JAGE_CHECK(protocol.start(file.path));
    ar::set_thermal_source(&heat);
    for (const std::int64_t ns : {100'000'000, 200'000'000, 300'000'000, 400'000'000}) protocol.frame(ns, true, ar::platform_thermal(), ar::TrackingState::Tracking);
    ar::set_thermal_source(nullptr);
    protocol.frame(1'000'000'000, true, ar::platform_thermal());
    const std::string rows = file.read();
    JAGE_CHECK(rows.starts_with("time_s,kind,frames,fps,median_ms,p95_ms,max_ms,thermal_status,headroom,tracking,name,value\n"));
    JAGE_CHECK(rows.find("1.000000000,interval,4,4.000000000,250.000000000,400.000000000,400.000000000,light,0.860000014,tracking,,\n") != std::string::npos);
    JAGE_CHECK(rows.find("2.000000000,interval,1,1.000000000,1000.000000000,1000.000000000,1000.000000000,,,,,\n") != std::string::npos);
    JAGE_CHECK(rows.find("summary") == std::string::npos);
    JAGE_CHECK(protocol.stop());
}

JAGE_TEST(protocol, marks_escape_csv_and_keep_time_order_through_the_script_abi) {
    File file("protocol-marks");
    pl::RunProtocol protocol;
    pl::detail::bind_protocol(&protocol);
    const JageApi& api = jage::scripting::api();
    JAGE_CHECK(api.player_protocol_start(file.path.data(), static_cast<std::uint32_t>(file.path.size()), 1) == 1);
    protocol.frame(250'000'000, true, heat());
    JAGE_CHECK(pl::mark_protocol("a,\"b\"", "line\none\r\ntwo"));
    protocol.frame(750'000'000, true, heat());
    JAGE_CHECK(api.player_protocol_mark("end", 3, "", 0) == 1);
    JAGE_CHECK(api.player_protocol_stop() == 1);
    pl::detail::unbind_protocol(&protocol);
    const std::string rows = file.read();
    const std::size_t mark = rows.find("0.250000000,mark,,,,,,,,,\"a,\"\"b\"\"\",\"line\none\r\ntwo\"\n");
    JAGE_CHECK(mark != std::string::npos && mark < rows.find("1.000000000,interval"));
    JAGE_CHECK(rows.find("1.000000000,mark") > rows.find("1.000000000,interval"));
    const auto summary = file.summary();
    JAGE_CHECK(summary.find("complete")->as_bool() && summary.find("marks")->as_int() == 2);
}

JAGE_TEST(protocol, stop_and_app_end_summarize_partial_intervals_and_tracking_counts) {
    File file("protocol-summary");
    {
        pl::RunProtocol protocol;
        JAGE_CHECK(protocol.start(file.path));
        protocol.frame(500'000'000, true, {ar::ThermalStatus::Light, 0.8f}, ar::TrackingState::Tracking);
        protocol.frame(500'000'000, true, {ar::ThermalStatus::Severe, 1.2f}, ar::TrackingState::Paused);
        protocol.frame(250'000'000, true, {ar::ThermalStatus::Unknown, std::numeric_limits<float>::quiet_NaN()}, ar::TrackingState::Stopped);
    }
    const auto summary = file.summary();
    JAGE_CHECK(summary.find("complete")->as_bool() && summary.find("intervals")->as_int() == 2);
    JAGE_CHECK(metric(summary, "duration_s") == 1.25 && metric(summary, "frames") == 3);
    JAGE_CHECK(metric(summary, "mean_fps") == 2.4 && metric(summary, "lowest_interval_fps") == 2);
    JAGE_CHECK(std::abs(metric(summary, "lowest_headroom") - 0.8) < 0.000001 && std::abs(metric(summary, "highest_headroom") - 1.2) < 0.000001);
    JAGE_CHECK(summary.find("summary")->find("worst_thermal_status")->as_string() == "severe");
    JAGE_CHECK(metric(summary, "tracking_tracking") == 1 && metric(summary, "tracking_paused") == 1 && metric(summary, "tracking_stopped") == 1);
}

JAGE_TEST(protocol, abrupt_exit_keeps_the_flushed_interval_without_a_summary) {
    File file("protocol-abrupt");
    p::ProcessResult result;
    const std::string_view args[] = {"--abrupt", file.path};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), args, result));
    const auto summary = file.summary();
    JAGE_CHECK(!summary.find("complete")->as_bool() && summary.find("intervals")->as_int() == 1);
    JAGE_CHECK(summary.find("last_time_s")->as_double() == 1 && file.read().find("summary") == std::string::npos);
}

JAGE_TEST(protocol, the_headless_test_game_records_its_known_frame_count) {
    File file("protocol-testgame");
    pl::Options options;
    options.project = JAGE_PROTOCOL_PROJECT;
    options.modules = {JAGE_PROTOCOL_MODULE};
    options.headless = true;
    options.window = false;
    options.fixed_hz = 4;
    options.frames = 8;
    options.run_protocol = file.path;
    std::string error;
    ar::set_thermal_source(&heat);
    {
        pl::Host host(options);
        const bool started = host.start(error);
        JAGE_CHECK(started);
        if (started) {
            JAGE_CHECK(host.run() == 0);
            JAGE_CHECK(host.report().frames == 8 && !host.report().units.empty());
        }
    }
    ar::set_thermal_source(nullptr);
    const auto summary = file.summary();
    JAGE_CHECK(summary.find("complete")->as_bool() && summary.find("intervals")->as_int() == 2);
    JAGE_CHECK(metric(summary, "frames") == 8 && metric(summary, "duration_s") == 2 && metric(summary, "mean_fps") == 4);
    JAGE_CHECK(std::abs(metric(summary, "lowest_headroom") - 0.86) < 0.000001);
}

JAGE_TEST(protocol, invalid_starts_and_existing_files_are_refused_without_losing_a_run) {
    File file("protocol-refused");
    pl::RunProtocol protocol;
    JAGE_CHECK(!protocol.start(file.path, std::numeric_limits<double>::quiet_NaN()));
    JAGE_CHECK(protocol.start(file.path));
    JAGE_CHECK(!protocol.start(file.path));
    JAGE_CHECK(protocol.mark("still", "running"));
    JAGE_CHECK(protocol.stop() && protocol.stop());
    const std::string rows = file.read();
    JAGE_CHECK(!protocol.start(file.path));
    JAGE_CHECK(file.read() == rows);
    JAGE_CHECK(file.summary().find("complete")->as_bool());
    pl::Options options;
    std::string error;
    bool consumed = false;
    std::size_t index = 0;
    const std::string_view invalid[] = {"--protocol-interval", "nan"};
    JAGE_CHECK(!pl::detail::parse_option(invalid, index, options, consumed, error));
    const std::string_view valid[] = {"--run-protocol", file.path, "--protocol-interval", "0.25"};
    for (index = 0; index < std::size(valid); ++index) JAGE_CHECK(pl::detail::parse_option(valid, index, options, consumed, error) && consumed);
    JAGE_CHECK(options.run_protocol == file.path && options.protocol_interval == 0.25);
}

JAGE_TEST(protocol, a_fixed_rate_run_records_at_rational_rates_and_renders_its_sound_with_its_frames) {
    // under --fixed-hz the frames run on the frame clock: a real-time device made 12 s of sound for 60 s of video that ran in 12 s
    pl::Options options;
    std::string error;
    bool consumed = false;
    const std::string_view args[] = {"--fixed-hz", "60", "--record-fps", "60000/1001", "--record-audio"};
    for (std::size_t index = 0; index < std::size(args); ++index) JAGE_CHECK(pl::detail::parse_option(args, index, options, consumed, error) && consumed);
    JAGE_CHECK(options.record_fps == 60000 && options.record_fps_den == 1001);
    JAGE_CHECK(pl::detail::audio_device(options, false) == "offline" && pl::detail::audio_device(options, true) == "offline");
    options.audio_device = "coreaudio";
    JAGE_CHECK(pl::detail::audio_device(options, false) == "coreaudio");
    options.audio_device.clear();
    options.record_audio = false;
    JAGE_CHECK(pl::detail::audio_device(options, true) == "null" && pl::detail::audio_device(options, false).empty());
    options = {};
    JAGE_CHECK(pl::detail::audio_device(options, true) == "null" && pl::detail::audio_device(options, false).empty() == options.window);
    for (const std::string_view bad : {"121", "0", "60000/0", "1/1002", "121000/1000", "30/"}) {
        const std::string_view a[] = {"--record-fps", bad};
        std::size_t index = 0;
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error));
    }
}

// --spawn-hold: seconds above 0 and at most 3600; zero, a negative number, a non-number and one above the range end the parse by name.
JAGE_TEST(options, play_loading_keeps_the_script_clock_and_refuses_exact_pictures) {
    pl::Options options;
    JAGE_CHECK(!options.async_loads);
    const std::string_view args[] = {"--input", "input.json", "--async-loads", "--fixed-hz", "50"};
    std::string error;
    bool consumed = false;
    for (std::size_t i = 0; i < std::size(args); ++i) JAGE_CHECK(pl::detail::parse_option(args, i, options, consumed, error) && consumed);
    JAGE_CHECK(options.async_loads && options.fixed_hz == 50 && !options.input.empty());
    JAGE_CHECK(pl::detail::validate_load_options(options, error));
    options.fixed_hz = 0;
    JAGE_CHECK(pl::detail::validate_load_options(options, error));
    pl::detail::ExtraOutputPaths extra;
    const auto refused = [&](std::string_view conflict) {
        error.clear();
        return !pl::detail::validate_load_options(options, error, &extra) &&
               error.find("--async-loads") != std::string::npos && error.find(conflict) != std::string::npos;
    };
    extra.compare_given = "frame.png";
    JAGE_CHECK(refused("--compare"));
    extra.compare_given.clear();
    extra.write_reference_given = "frame.png";
    JAGE_CHECK(refused("--write-reference"));
    extra.write_reference_given.clear();
    options.shader_census = true;
    JAGE_CHECK(refused("--shader-census"));
    options.shader_requests = "requests.json";
    JAGE_CHECK(refused("--shader-requests"));
    JAGE_CHECK(pl::detail::built_player_usage().find("--async-loads") != std::string::npos);
    pl::Report run;
    const auto ordinary = pl::startup::report_json(run);
    JAGE_CHECK(ordinary.find("loads") == nullptr);
    run.async_loads = true;
    const auto timed = pl::startup::report_json(run);
    JAGE_CHECK(timed.find("loads") && timed.find("loads")->as_string() == "as in play");
}

// Bug: jage play --headless with --shader-requests or --pipeline-list wrote an empty list, and crashed with both.
JAGE_TEST(options, a_shader_census_list_is_refused_without_a_graphics_device) {
    for (const auto& [requests, list] : {std::pair(true, false), std::pair(false, true), std::pair(true, true)}) {
        pl::Options options;
        if (requests) { options.shader_requests = "requests.txt"; options.shader_census = true; }
        if (list) options.pipeline_list = "pipelines.list";
        std::string error;
        JAGE_CHECK(pl::detail::validate_load_options(options, error));
        const std::string_view headless[] = {"--headless"};
        std::size_t index = 0;
        bool consumed = false;
        JAGE_CHECK(pl::detail::parse_option(headless, index, options, consumed, error) && consumed);
        JAGE_CHECK(!pl::detail::validate_load_options(options, error));
        for (const std::string_view named : {"--shader-requests", "--pipeline-list", "--headless", "--offscreen"}) JAGE_CHECK(error.find(named) != std::string::npos);
    }
}

JAGE_TEST(options, the_console_shows_the_games_info_and_takes_a_level) {
    using S = jage::core::Severity;
    const auto shows = pl::detail::console_shows;
    JAGE_CHECK(shows(S::Info, "game", true, {}) && !shows(S::Trace, "game", true, {}) && !shows(S::Info, "renderer", false, {}) && shows(S::Warning, "renderer", false, {}));
    for (const S level : {S::Trace, S::Info, S::Warning, S::Error}) {
        JAGE_CHECK(shows(S::Info, "audit", false, level) && shows(S::Info, "engine-part", false, level) && shows(S::Info, "debugger", false, level) && shows(S::Fatal, "player", false, level));
        for (const bool game : {false, true}) JAGE_CHECK(shows(S::Info, "scene", game, level) == (level <= S::Info) && shows(S::Warning, "scene", game, level) == (level <= S::Warning));
    }
    pl::Options out;
    std::string error;
    bool consumed = false;
    std::size_t i = 0;
    const std::string_view level[] = {"--log-level", "error"}, loud[] = {"--log-level", "loud"};
    JAGE_CHECK(pl::detail::parse_option(level, i, out, consumed, error) && consumed && out.log_level == S::Error);
    i = 0;
    JAGE_CHECK(!pl::detail::parse_option(loud, i, out, consumed, error) && error == "--log-level takes trace, info, warning or error");
}

JAGE_TEST(options, the_spawn_hold_takes_seconds_and_refuses_zero_negatives_and_non_numbers_by_name) {
    pl::Options options;
    bool consumed = false;
    std::string error;
    {
        const std::string_view a[] = {"--spawn-hold", "7.5"};
        std::size_t index = 0;
        JAGE_CHECK(pl::detail::parse_option(a, index, options, consumed, error) && options.spawn_hold_seconds == 7.5);
    }
    {
        const std::string_view a[] = {"--spawn-hold"};
        std::size_t index = 0;
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error) && error == "--spawn-hold takes seconds above 0 and at most 3600, not a value");
    }
    for (const std::string_view bad : {"0", "-3", "ten", "3601", "1e400"}) {
        const std::string_view a[] = {"--spawn-hold", bad};
        std::size_t index = 0;
        error.clear();
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error));
        JAGE_CHECK(error == "--spawn-hold takes seconds above 0 and at most 3600, not " + std::string(bad));
    }
    JAGE_CHECK(pl::spawn_hold_error("streaming.client.spawn_hold_seconds", "0") == "streaming.client.spawn_hold_seconds takes seconds above 0 and at most 3600, not 0");
}

// --drawable-scale: a share of the display's pixels per point from 0.25 to 1; anything else ends the parse naming the range.
// A release build's player ignores the fault switches; a development build and an unbuilt project read them.
JAGE_TEST(options, a_release_build_ignores_the_fault_switches) {
    for (const char* name : {"JAGE_PLAYER_HOLD_UI_IMAGES", "JAGE_PLAYER_HOLD_UI_GLYPHS", "JAGE_PLAYER_DELAY_UI_FACE_READ_MS", "JAGE_PLAYER_HOLD_PREFABS", "JAGE_PLAYER_SLOW_DERIVATION_MS", "JAGE_PLAYER_STALL_DERIVATION_MS", "JAGE_PLAYER_HOLD_STREAM_READS_MS", "JAGE_PLAYER_HOLD_STREAM_PACKAGES", "JAGE_RHI_NO_NATIVE_DEVICE"}) {
        std::string had;
        const bool was = p::get_env(name, had);
        (void)p::set_env(name, "1");
        const auto held = [name](const pl::Options& o) {
            p::set_fault_switches(pl::detail::reads_fault_switches(o));
            std::string v;
            return p::get_fault_switch(name, v) && v == "1";
        };
        pl::Options unbuilt, development, release;
        development.manifest = release.manifest = "game/manifest.json";
        development.development = true;
        const bool on_unbuilt = held(unbuilt), on_development = held(development), on_release = held(release);
        p::set_fault_switches(true);
        (void)(was ? p::set_env(name, had) : p::unset_env(name));
        std::printf("    %s=1: unbuilt %d, development build %d, release build %d\n", name, on_unbuilt, on_development, on_release);
        JAGE_CHECK(on_unbuilt && on_development && !on_release);
    }
    std::string before;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before);
    (void)p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1");
    pl::Options unbuilt, development, release;
    development.manifest = release.manifest = "game/manifest.json";
    development.development = true;
    p::set_fault_switches(pl::detail::reads_fault_switches(unbuilt));
    const bool rhi_unbuilt = jage::rhi::native_devices_hidden();
    p::set_fault_switches(pl::detail::reads_fault_switches(development));
    const bool rhi_dev = jage::rhi::native_devices_hidden();
    p::set_fault_switches(pl::detail::reads_fault_switches(release));
    const bool rhi_rel = jage::rhi::native_devices_hidden();
    p::set_fault_switches(true);
    (void)(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
    std::printf("    rhi::native_devices_hidden (JAGE_RHI_NO_NATIVE_DEVICE=1): unbuilt %d, development %d, release %d\n",
                rhi_unbuilt ? 1 : 0, rhi_dev ? 1 : 0, rhi_rel ? 1 : 0);
    JAGE_CHECK(rhi_unbuilt && rhi_dev && !rhi_rel);
}

JAGE_TEST(options, the_pacing_trace_argument_takes_a_frame_count) {
    for (const std::string_view v : {"120", "0", "100001", "12x"}) {
        pl::Options options;
        std::string error;
        bool consumed = false;
        std::size_t index = 0;
        const std::string_view args[] = {"--pacing-trace", v};
        const bool ok = pl::detail::parse_option(args, index, options, consumed, error);
        JAGE_CHECK(ok == (v == "120") && options.pacing_trace == (ok ? 120u : 0u));
        if (!ok) JAGE_CHECK(error == "--pacing-trace takes a frame count from 1 to 100000");
    }
}

JAGE_TEST(options, the_identity_line_names_the_engine_commit_and_the_games_build) {
    j::Value manifest;
    j::ParseError parse_error;
    JAGE_CHECK(j::parse(R"({"identity": {"project": "vennhafen", "build": "72c3bd88d1c17d79980d", "content": "abfe3fae6f66516154d8", "engine": "0.1.0+9400e90236bc"}})", manifest, parse_error));
    JAGE_CHECK(pl::detail::identity_line("ae68348b3f1c", &manifest) == "jage ae68348b3f1c game vennhafen build 72c3bd88d1c1 content abfe3fae6f66 engine 0.1.0+9400e90236bc");
    JAGE_CHECK(pl::detail::identity_line("unknown", nullptr) == "jage unknown game none");
}

JAGE_TEST(options, late_input_distinguishes_an_override_from_the_project_default) {
    JAGE_CHECK(!pl::Options{}.late_input.has_value());
    bool project = false;
    j::Value player;
    j::ParseError parse_error;
    JAGE_CHECK(j::parse(R"({"late_input":true})", player, parse_error));
    JAGE_CHECK(pl::detail::project_late_input(&player, project).empty() && project);
    JAGE_CHECK(j::parse(R"({"late_input":"true"})", player, parse_error));
    JAGE_CHECK(pl::detail::project_late_input(&player, project) == "player.late_input takes true or false");
    for (const std::string_view value : {"on", "off", "auto", ""}) {
        pl::Options options;
        std::string error;
        bool consumed = false;
        std::size_t index = 0;
        const std::string_view args[] = {"--late-input", value};
        const bool ok = pl::detail::parse_option(std::span(args).first(value.empty() ? 1u : 2u), index, options, consumed, error);
        JAGE_CHECK(ok == (value == "on" || value == "off"));
        if (ok) JAGE_CHECK(consumed && index == 1 && options.late_input == (value == "on"));
        else JAGE_CHECK(!options.late_input && error == "--late-input takes on or off");
    }
}

JAGE_TEST(options, the_pacing_argument_is_display_unless_queue_aware_is_asked_for) {
    JAGE_CHECK(!pl::Options{}.pacing_queue_aware);
    for (const std::string_view v : {"display", "queue-aware", "queue"}) {
        pl::Options options;
        std::string error;
        bool consumed = false;
        std::size_t index = 0;
        const std::string_view args[] = {"--pacing", v};
        const bool ok = pl::detail::parse_option(args, index, options, consumed, error);
        JAGE_CHECK(ok == (v != "queue") && options.pacing_queue_aware == (v == "queue-aware"));
        if (!ok) JAGE_CHECK(error == "--pacing takes display or queue-aware");
    }
}

JAGE_TEST(options, the_drawable_scale_argument_takes_a_share_from_a_quarter_to_one) {
    for (const std::string_view v : {"0.5", "0.25", "1", "0.75"}) {
        pl::Options options;
        std::string error;
        bool consumed = false;
        std::size_t index = 0;
        const std::string_view args[] = {"--drawable-scale", v};
        JAGE_CHECK(pl::detail::parse_option(args, index, options, consumed, error) && consumed && index == 1 && options.drawable_scale == std::strtof(std::string(v).c_str(), nullptr));
    }
    for (const std::string_view v : {"0.2", "1.5", "0", "-0.5", "half", "0.5x", "", "nan"}) {
        pl::Options options;
        std::string error;
        bool consumed = false;
        std::size_t index = 0;
        const std::string_view args[] = {"--drawable-scale", v};
        JAGE_CHECK(!pl::detail::parse_option(args, index, options, consumed, error) && error == "--drawable-scale takes a share of the display's pixels per point from 0.25 to 1");
    }
}

namespace {

bool drawable_argument(std::string_view v, float& out) {
    pl::Options options;
    std::string error;
    bool consumed = false;
    std::size_t index = 0;
    const std::string_view args[] = {"--drawable-scale", v};
    const bool ok = pl::detail::parse_option(args, index, options, consumed, error);
    out = options.drawable_scale;
    return ok && error.empty();
}

std::string project_issue(std::string_view project_json, float& out) {
    jage::core::json::Value settings;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(project_json, settings, perr));
    return pl::detail::project_drawable_scale(settings.find("player"), out);
}

}  // namespace

// The argument is read as the project's JSON is: a hex float, which strtof would take, is refused.
JAGE_TEST(options, the_drawable_scale_argument_refuses_a_hex_float) {
    float scale = 0;
    for (const std::string_view v : {"0x1p-1", "0x0.8", "0X.8p0"}) JAGE_CHECK(!drawable_argument(v, scale) && scale == 0);
    JAGE_CHECK(drawable_argument("5e-1", scale) && scale == 0.5f);
}

// Whitespace around the number is refused, leading as strtof skips it and trailing.
JAGE_TEST(options, the_drawable_scale_argument_refuses_whitespace) {
    float scale = 0;
    for (const std::string_view v : {" 0.5", "\t0.5", "\n0.5", "0.5 ", " "}) JAGE_CHECK(!drawable_argument(v, scale) && scale == 0);
    JAGE_CHECK(drawable_argument("0.5", scale) && scale == 0.5f);
}

// A project played without a build: a drawable_scale that is no number says so and the run draws at 1.
JAGE_TEST(options, a_project_drawable_scale_that_is_no_number_is_named_as_such) {
    float scale = 0;
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": "0.5"}})", scale) ==
                   "player.drawable_scale is not a number: it takes a share of the display's pixels per point from 0.25 to 1, and the run draws at the display's own" &&
               scale == 1.0f);
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": true}})", scale).starts_with("player.drawable_scale is not a number:") && scale == 1.0f);
}

// A project played without a build: a number outside the range is named with its value, checked before the float cast.
JAGE_TEST(options, a_project_drawable_scale_out_of_range_names_its_value) {
    float scale = 0;
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": 0.2}})", scale) == "player.drawable_scale is 0.2, outside 0.25 to 1: the run draws at the display's own pixels per point" && scale == 1.0f);
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": 0.2499999999}})", scale).starts_with("player.drawable_scale is 0.2499999999, outside") && scale == 1.0f);
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": 1.00000000001}})", scale).starts_with("player.drawable_scale is 1.00000000001, outside") && scale == 1.0f);
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": 0.6}})", scale).empty() && scale == 0.6f);
    JAGE_CHECK(project_issue(R"({"player": {}})", scale).empty() && scale == 1.0f);
}

// --drawable-scale wins over player.drawable_scale for the run; without it the project's value holds.
JAGE_TEST(options, the_drawable_scale_argument_wins_over_the_project) {
    float project = 0;
    JAGE_CHECK(project_issue(R"({"player": {"drawable_scale": 0.75}})", project).empty());
    pl::Options options;
    JAGE_CHECK(pl::detail::run_drawable_scale(options, project) == 0.75f);
    std::string error;
    bool consumed = false;
    std::size_t index = 0;
    const std::string_view args[] = {"--drawable-scale", "0.5"};
    JAGE_CHECK(pl::detail::parse_option(args, index, options, consumed, error) && pl::detail::run_drawable_scale(options, project) == 0.5f);
}

// jage play, jage serve and a built player (read-only mount with its index) all run through Host::boot and hold an indexed database before first lookup.
JAGE_TEST(options, play_serve_and_built_player_index_a_cold_project_before_first_lookup) {
    const jage::test::TempDir root_dir("player-cold-assets", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "cold", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Hull.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Hull", "shader": "Unlit", "properties": {"_Smoothness": 0.75}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"),
        R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "1357000000000001", "path": "mats/Hull.material.json", "licence": "proprietary", "settings": {}}]})"));
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"), R"({"format": "jage-scene", "version": 1, "name": "main", "kind": "scene", "entities": ["aaaa01"]})"));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/aaaa01.json"),
        R"({"id": "aaaa01", "name": "HullObj", "enabled": true, "components": {"Transform": {"position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "MeshRenderer": {"material": "1357000000000001"}}})"));
    auto no_missing = [](const pl::Report& r) {
        for (const std::string& i : r.issues) if (i.find("missing") != std::string::npos || i.find("did not") != std::string::npos) return false;
        return true;
    };
    // offscreen, so the renderer looks the material up; a machine without a graphics device runs headless and says what that leaves out
    const auto play = [](std::string_view project, std::string_view run, pl::Report& r) {
        pl::Options o;
        o.project = std::string(project);
        o.window = false;
        o.width = 64;
        o.height = 64;
        o.frames = 1;
        o.fixed_hz = 30;
        int code = pl::run(o, &r);
        if (code != 3 || r.failure.find("no native graphics device") == std::string::npos) return code;
        if (jage::test::graphics_device_declared()) {
            std::printf("    a graphics device is declared on this machine and none was made (%s): %.*s fails\n", r.failure.c_str(), static_cast<int>(run.size()), run.data());
            return code;
        }
        std::printf("    no graphics device: %.*s ran headless, the renderer's material lookup is not checked\n", static_cast<int>(run.size()), run.data());
        o.headless = true;
        r = pl::Report{};
        return pl::run(o, &r);
    };
    // 1. jage play on a cold project without cache/index.json: manifest-first index answers lookups with zero cache writes
    (void)p::remove_directory(p::join(root, "cache"));
    JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
    {
        pl::Report r;
        const int code = play(root, "jage play", r);
        JAGE_CHECK(code == 0 && no_missing(r) && !p::exists(p::join(root, "cache/index.json")));
    }
    // 2. jage serve (headless server) on a cold project without cache/index.json
    (void)p::remove_directory(p::join(root, "cache"));
    JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
    {
        pl::Options o;
        o.project = root;
        o.headless = true;
        o.server = true;
        o.window = false;
        o.frames = 1;
        o.fixed_hz = 30;
        pl::Report r;
        const int code = pl::run(o, &r);
        JAGE_CHECK(code == 0 && no_missing(r) && !p::exists(p::join(root, "cache/index.json")));
    }
    // 3. built player read-only mount with cache/index.json: ensure_indexed uses the mounted index without writing
    {
        jage::assets::Database scan_db(root);
        JAGE_CHECK(scan_db.open());
        scan_db.scan();
        JAGE_CHECK(scan_db.save());
    }
    struct ReadOnlyTree final : p::MountedTree {
        std::string backing;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override { return p::read_file(p::join(backing, rel), out); }
        bool stat(std::string_view rel, p::FileInfo& out) const override { return p::stat(p::join(backing, rel), out); }
        bool list(std::string_view rel, std::vector<p::FileInfo>& out) const override { return p::list_directory(p::join(backing, rel), out); }
    };
    const jage::test::TempDir mounted_dir("player-built-ro", false);
    const std::string& mounted_root = mounted_dir.path();
    auto tree = std::make_shared<ReadOnlyTree>();
    tree->backing = root;
    p::mount(mounted_root, tree);
    {
        pl::Report r;
        const int code = play(mounted_root, "the built player's mount", r);
        JAGE_CHECK(code == 0 && no_missing(r));
    }
    p::unmount(mounted_root);
    (void)p::remove_directory(root);
}

// Bug: the fatal exit decided interactive=true before reading options, opening a modal box on --offscreen, --headless and server runs.
JAGE_TEST(options, the_fatal_path_never_opens_a_box_offscreen_headless_or_as_a_server) {
    const std::string_view plain[] = {"--size", "640x360"};
    const std::string_view offscreen_first[] = {"--offscreen", "--json"};
    const std::string_view offscreen_after[] = {"--json", "--offscreen"};
    const std::string_view headless[] = {"--headless", "--bogus"};
    const std::string_view server[] = {"--server", "--bogus"};
    const std::string_view batch[] = {"--bogus", "--batch-mode"};
    const std::string_view profile_server[] = {"--profile", "server", "--bogus"};
    const std::string_view after_separator[] = {"--", "--offscreen"};
    JAGE_CHECK(pl::detail::interactive_argv(plain));
    JAGE_CHECK(!pl::detail::interactive_argv(offscreen_first));
    JAGE_CHECK(!pl::detail::interactive_argv(offscreen_after));
    JAGE_CHECK(!pl::detail::interactive_argv(headless));
    JAGE_CHECK(!pl::detail::interactive_argv(server));
    JAGE_CHECK(!pl::detail::interactive_argv(batch));
    JAGE_CHECK(!pl::detail::interactive_argv(profile_server));
    JAGE_CHECK(pl::detail::interactive_argv(after_separator));
    j::Value server_manifest, client_manifest;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({"player": {"profile": "server"}})", server_manifest, perr));
    JAGE_CHECK(j::parse(R"({"player": {"profile": "desktop"}})", client_manifest, perr));
    JAGE_CHECK(!pl::detail::interactive_argv(plain, nullptr, &server_manifest));
    JAGE_CHECK(pl::detail::interactive_argv(plain, nullptr, &client_manifest));
    pl::Options o;
    JAGE_CHECK(pl::detail::interactive_options(o, &client_manifest));
    JAGE_CHECK(!pl::detail::interactive_options(o, &server_manifest));
    o.window = false;
    JAGE_CHECK(!pl::detail::interactive_options(o));
    o = {};
    o.headless = true;
    JAGE_CHECK(!pl::detail::interactive_options(o));
    o = {};
    o.server = true;
    JAGE_CHECK(!pl::detail::interactive_options(o));
    o = {};
    o.profile = "server";
    JAGE_CHECK(!pl::detail::interactive_options(o));
}

// Only a game somebody watches at the project's own size is fitted into the work area: a named size, a picture, a test and a hosted window are exact.
JAGE_TEST(options, a_window_is_fitted_into_the_screen_only_at_the_projects_own_size) {
    JAGE_CHECK(pl::detail::fits_work_area({}));
    const auto exact = [](auto&& change) { pl::Options o; change(o); return !pl::detail::fits_work_area(o); };
    JAGE_CHECK(exact([](pl::Options& o) { o.width = 1280; o.height = 720; }));
    JAGE_CHECK(exact([](pl::Options& o) { o.screenshot = "a.png"; }) && exact([](pl::Options& o) { o.frames = 5; }) && exact([](pl::Options& o) { o.fixed_hz = 60; }));
    JAGE_CHECK(exact([](pl::Options& o) { o.window = false; }) && exact([](pl::Options& o) { o.high_dpi = false; }) && exact([](pl::Options& o) { o.cover_displays = true; }));
    int view = 0;
    JAGE_CHECK(exact([&view](pl::Options& o) { o.host_window = &view; }));
}

JAGE_TEST(options, a_game_window_takes_the_first_click_and_the_keys_of_the_system_menu) {
    int view = 0;
    pl::Options own, hosted, cover;
    hosted.host_window = &view;
    cover.cover_displays = true;
    cover.high_dpi = false;
    for (const pl::Options* o : {&own, &hosted, &cover}) {
        const p::WindowDesc d = pl::detail::game_window(*o);
        JAGE_CHECK(d.click_through && !d.system_menu_keys && !d.visible);
        JAGE_CHECK(d.host == o->host_window && d.cover_displays == o->cover_displays && d.high_dpi == o->high_dpi);
    }
    JAGE_CHECK(p::WindowDesc{}.system_menu_keys);  // an editor window keeps the menu
}

// Bug: a windowed run with --frames whose start failed stood in a box nobody clicked, and its caller waited for the end.
JAGE_TEST(options, a_run_that_ends_by_itself_or_is_scripted_never_opens_the_fatal_box) {
    for (const std::string_view flag : {"--frames", "--fixed-hz", "--input", "--screenshot"}) {
        const std::string_view args[] = {"--bogus", flag, "1"}, after_separator[] = {"--", flag, "1"};
        JAGE_CHECK(!pl::detail::interactive_argv(args));
        JAGE_CHECK(pl::detail::interactive_argv(after_separator));
    }
    pl::Options watched, frames, stepped, scripted;
    frames.frames = 600;
    stepped.fixed_hz = 60;
    scripted.input = "input.json";
    JAGE_CHECK(pl::detail::interactive_options(watched));
    for (const pl::Options* o : {&frames, &stepped, &scripted}) JAGE_CHECK(!pl::detail::interactive_options(*o) && !pl::detail::interactive_argv({}, o));
}

// A start without a graphics device says first what a person can do, in both languages, and the technical line last: in the box of a watched run, and in the log alone where nobody sits.
JAGE_TEST(options, a_start_without_a_graphics_device_says_what_a_person_can_do) {
    namespace p = jage::platform;
    struct Said {
        std::string text;
        static void sink(const jage::core::Diagnostic& d, void* u) { if (d.subsystem == "FatalExit") static_cast<Said*>(u)->text = d.message; }
    } said;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(&Said::sink, &said);
    const bool batch = p::batch_mode();
    const jage::rhi::DeviceRefusal refusal{"You have Windows 10, the game needs Windows 11.", "Du hast Windows 10, das Spiel braucht Windows 11."};
    const std::string expected = "You have Windows 10, the game needs Windows 11.\n\nDu hast Windows 10, das Spiel braucht Windows 11.\n\nError code 3 / Fehlercode 3. Log / Protokoll: run.log\n\nno native graphics device: build 19045";
    p::clear_dialog_answers();
    for (const auto& [interactive, batched] : {std::pair{false, false}, std::pair{true, true}, std::pair{true, false}}) {
        const bool watched = interactive && !batched;
        said.text.clear();
        p::set_batch_mode(batched);
        p::queue_dialog_answer({true, {}, p::MessageResult::Ok});
        JAGE_CHECK(pl::fatal_no_device(refusal, "no native graphics device: build 19045", 3, interactive, "run.log") == 3);
        JAGE_CHECK(said.text == expected && p::dialog_answers_pending() == (watched ? 0u : 1u));
        if (watched) JAGE_CHECK(p::last_dialog().kind == "fatal" && p::last_dialog().text == expected);
        p::clear_dialog_answers();
    }
    p::set_batch_mode(batch);
    jage::core::set_diagnostic_sink(before, before_user);
}

// A server build's manifest names its role; the fatal exit counts it as a server, as it counts the server profile.
JAGE_TEST(options, a_manifest_with_the_server_role_counts_as_a_server) {
    const std::string_view plain[] = {"--size", "640x360"};
    j::Value role, client, profile;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({"player": {"profile": "desktop", "role": "server"}})", role, perr));
    JAGE_CHECK(j::parse(R"({"player": {"profile": "desktop"}, "identity": {"profile": "desktop"}})", client, perr));
    JAGE_CHECK(j::parse(R"({"player": {"profile": "server"}})", profile, perr));
    const pl::Options o;
    JAGE_CHECK(!pl::detail::interactive_options(o, &role) && !pl::detail::interactive_argv(plain, nullptr, &role));
    JAGE_CHECK(pl::detail::interactive_options(o, &client) && pl::detail::interactive_argv(plain, nullptr, &client));
    JAGE_CHECK(!pl::detail::interactive_options(o, &profile) && !pl::detail::interactive_argv(plain, nullptr, &profile));
}

JAGE_TEST(options, a_running_player_holds_the_derivation_cache_against_eviction) {
    const jage::test::TempDir root_dir("player-cache-hold", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "hold", error));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"hold","boot_scenes":["main"],"documents":[],"settings":{"cache":{"derivation_max_bytes":500}},"profiles":[]})"));
    const std::string derived = p::join(root, "cache/derived");
    const jage::core::Sha256 ka = jage::core::sha256("player-hold-a");
    const jage::core::Sha256 kb = jage::core::sha256("player-hold-b");
    const jage::core::Sha256 kc = jage::core::sha256("player-hold-c");
    const std::vector<std::uint8_t> blob400(400u, 0x33u);
    {
        jage::assets::DerivationCache seed(derived, std::string_view{}, 0u);
        JAGE_CHECK(seed.write(ka, blob400));
        p::sleep_ns(15'000'000);
        JAGE_CHECK(seed.write(kb, blob400));
        p::sleep_ns(15'000'000);
    }
    {
        pl::Options o;
        o.project = root;
        o.headless = true;
        o.window = false;
        o.frames = 4;
        o.fixed_hz = 30;
        pl::Host host(o);
        JAGE_CHECK(host.start(error));
        // the hold is taken by the player's boot on its loader thread: frames until its hold file stands, not one frame
        const std::string own_hold = ".hold-" + std::to_string(p::current_process_id()) + "-";
        const auto held = [&] {
            std::vector<p::FileInfo> files;
            if (!p::list_directory(derived, files)) return false;
            return std::any_of(files.begin(), files.end(), [&](const p::FileInfo& f) { return f.name.starts_with(own_hold); });
        };
        bool running = true;
        int frames = 0;
        for (const jage::test::HangDeadline wait; running && !held() && wait.open(); ++frames) running = host.frame();
        std::printf("    the player's hold stood after %d frames\n", frames);
        JAGE_CHECK(running && held());
        jage::assets::DerivationCache peer(derived, std::string_view{}, 500u);
        JAGE_CHECK(peer.write(kc, blob400));
        JAGE_CHECK(peer.evict() == 0);
        for (const jage::core::Sha256& k : {ka, kb, kc}) JAGE_CHECK(p::exists(peer.path_of(k)));  // the run asked for the third alone
    }
    // Releasing the player's PinScope at shutdown immediately reclaims unpinned entries past the bound.
    jage::assets::DerivationCache after(derived, std::string_view{}, 500u);
    (void)after.evict();
    JAGE_CHECK(after.bytes() <= 500u && !after.has(ka) && after.has(kc));
    (void)p::remove_directory(root);
}

// Bug: a project whose derived data is larger than its cache's bound lost entries at every end of a run and derived them again at the next start.
JAGE_TEST(options, the_second_and_third_run_of_a_project_over_its_cache_bound_derive_nothing) {
    const jage::test::TempDir root_dir("player-cache-starts", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "starts", error));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"starts","boot_scenes":["main"],"documents":[],"settings":{"cache":{"derivation_max_bytes":1000}},"profiles":[]})"));
    const std::vector<std::uint8_t> bytes(400u, 0x33u);
    for (int run = 0; run < 3; ++run) {
        int derived = 0;
        pl::Report report;
        {
            pl::Options o;
            o.project = root;
            o.headless = true;
            o.window = false;
            o.frames = 12;
            o.fixed_hz = 30;
            pl::Host host(o);
            JAGE_CHECK(host.start(error));
            // the player opens its cache on the loader thread: what loads before its hold stands is no load of this run
            const std::string derived_dir = p::join(root, "cache/derived"), own_hold = ".hold-" + std::to_string(p::current_process_id()) + "-";
            const auto held = [&] {
                std::vector<p::FileInfo> files;
                return p::list_if_there(derived_dir, files) && std::any_of(files.begin(), files.end(), [&](const p::FileInfo& i) { return i.name.starts_with(own_hold); });
            };
            bool running = true;
            for (const jage::test::HangDeadline wait; running && !held() && wait.open();) running = host.frame();
            JAGE_CHECK(running && held());
            // what a load does on its thread: read the entry, derive and write it when it is not there
            jage::assets::DerivationCache load(derived_dir);
            for (int n = 0; n < 5; ++n) {
                const jage::core::Sha256 key = jage::core::sha256("player-start-" + std::to_string(n));
                std::vector<std::uint8_t> got;
                if (load.read(key, got)) continue;
                ++derived;
                JAGE_CHECK(load.write(key, bytes));
            }
            while (host.frame()) {}
            report = host.report();
        }
        std::printf("    run %d derived %d entries; the report: made %llu, %llu thrown away before, %llu used, %llu bytes kept over %llu\n", run + 1, derived, static_cast<unsigned long long>(report.derived.made),
                    static_cast<unsigned long long>(report.derived.thrown_before), static_cast<unsigned long long>(report.derived.used), static_cast<unsigned long long>(report.derived.kept_bytes),
                    static_cast<unsigned long long>(report.derived.limit));
        JAGE_CHECK(derived == (run == 0 ? 5 : 0));
        JAGE_CHECK(report.derived.counted && report.derived.made >= static_cast<std::uint64_t>(derived) && report.derived.thrown_before == 0);
        JAGE_CHECK(report.derived.used >= 5 && report.derived.kept_bytes >= 2000 && report.derived.limit == 1000);
        const jage::core::json::Value text = pl::startup::report_json(report);
        const jage::core::json::Value* const of = text.find("derived");
        JAGE_CHECK(of != nullptr && of->find("over_limit") != nullptr && of->find("over_limit")->as_bool() && of->find("made")->as_int() == static_cast<std::int64_t>(report.derived.made));
    }
}

// A project nothing was derived in yet has no cache/derived: the player makes it, so a clearing beside the run sees its hold.
JAGE_TEST(options, a_running_player_holds_a_derivation_cache_that_was_not_there) {
    const jage::test::TempDir root_dir("player-cache-new", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "hold", error));
    const std::string derived = p::join(root, "cache/derived");
    JAGE_CHECK(!p::is_directory(derived));
    pl::Options o;
    o.project = root;
    o.headless = true;
    o.window = false;
    o.fixed_hz = 30;
    pl::Host host(o);
    JAGE_CHECK(host.start(error));
    const std::string own_hold = ".hold-" + std::to_string(p::current_process_id()) + "-";
    const auto held = [&] {
        std::vector<p::FileInfo> files;
        return p::list_directory(derived, files) && std::any_of(files.begin(), files.end(), [&](const p::FileInfo& f) { return f.name.starts_with(own_hold); });
    };
    bool running = true;
    for (const jage::test::HangDeadline wait; running && !held() && wait.open();) running = host.frame();
    JAGE_CHECK(running && held());
}

namespace {
struct Seen {
    int failed_errors = 0;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
};
void count_failures(const jage::core::Diagnostic& d, void* user) {
    auto& seen = *static_cast<Seen*>(user);
    if (d.severity == jage::core::Severity::Error && d.subsystem == "platform" && d.message == "java report FAILED") ++seen.failed_errors;
    if (seen.before != nullptr) seen.before(d, seen.before_user);
}
}  // namespace

// The Java report against the fake Java world (no framework classes, so its checks fail): exit 1 at once with "exit", and with
// "continue" the game runs its frames and the run still ends with 1; the end line at Error.
JAGE_TEST(java_report, a_failed_report_ends_the_run_with_exit_code_1) {
    namespace j = jage::platform::java;
    jage::platform::java::fake::Fake java;
    jage::platform::java::fake::install_world(java);
    j::detail::set_backend(&java);
    Seen seen;
    seen.before = jage::core::diagnostic_sink(&seen.before_user);
    jage::core::set_diagnostic_sink(&count_failures, &seen);
    pl::Options exit_now;
    exit_now.java_report = "exit";
    exit_now.java_bounds = {0.001, -1, -1};
    JAGE_CHECK(pl::run(exit_now) == 1 && seen.failed_errors == 1);
    pl::Options game;
    game.project = JAGE_PROTOCOL_PROJECT;
    game.modules = {JAGE_PROTOCOL_MODULE};
    game.headless = true;
    game.window = false;
    game.fixed_hz = 4;
    game.frames = 3;
    game.java_report = "continue";
    pl::Report report;
    JAGE_CHECK(pl::run(game, &report) == 1 && report.frames == 3 && seen.failed_errors == 2);
    game.java_report.clear();
    // a run that is no server empties the accept list a server run of the same process left
    const jage::replication::AcceptedVersion stale[] = {{jage::replication::VersionPart::Code, 1}};
    jage::replication::set_serve_accept(stale);
    JAGE_CHECK(pl::run(game) == 0 && jage::replication::serve_accept().empty());
    jage::core::set_diagnostic_sink(seen.before, seen.before_user);
    j::detail::set_backend(nullptr);
}

// A start by another program passes arguments only to a runtime that trusts the development key; a release-keyed one answers no.
JAGE_TEST(java_report, only_a_development_keyed_runtime_accepts_intent_arguments) {
    JAGE_CHECK(pl::accepts_intent_arguments(jage::build::SigningKey::development().public_hex()));
    jage::build::SigningKey release;
    release.seed.fill(7);
    JAGE_CHECK(!pl::accepts_intent_arguments(release.public_hex()) && !pl::accepts_intent_arguments(""));
}

// A development app's figures count for nothing: bounds given to it end the run with exit code 2 before any Java call or frame.
JAGE_TEST(java_report, bounds_in_a_development_app_are_refused_with_exit_code_2) {
    Seen seen;
    seen.before = jage::core::diagnostic_sink(&seen.before_user);
    jage::core::set_diagnostic_sink(&count_failures, &seen);
    jage::platform::set_development_app(true);
    pl::Options options;
    options.java_report = "exit";
    options.java_bounds = {375, 250, 5500};
    const int with_exit = pl::run(options);
    options.java_report = "continue";
    options.project = JAGE_PROTOCOL_PROJECT;
    options.modules = {JAGE_PROTOCOL_MODULE};
    options.headless = true;
    options.window = false;
    options.frames = 3;
    pl::Report report;
    const int with_continue = pl::run(options, &report);
    options.java_bounds = {};
    options.java_report = "exit";
    const int without_bounds = pl::run(options);
    jage::platform::set_development_app(false);
    jage::core::set_diagnostic_sink(seen.before, seen.before_user);
    JAGE_CHECK(with_exit == 2 && with_continue == 2 && report.frames == 0 && without_bounds == 0 && seen.failed_errors == 2);
}

namespace {
void count_tts_failures(const jage::core::Diagnostic& d, void* user) {
    auto& seen = *static_cast<Seen*>(user);
    if (d.severity == jage::core::Severity::Error && d.subsystem == "platform" && d.message == "tts report FAILED") ++seen.failed_errors;
    if (seen.before != nullptr) seen.before(d, seen.before_user);
}
}  // namespace

// The speech report on a null backend without a service: exit 1 at once with "exit", and with "continue" the game runs its frames
// and the run still ends with 1; the end line at Error.
JAGE_TEST(tts_report, a_failed_report_ends_the_run_with_exit_code_1) {
    namespace sp = jage::platform::speech;
    sp::select(sp::Backend::Null);
    sp::null_backend::Config off;
    off.available = false;
    off.reason = "no service in this test";
    sp::null_backend::configure(off);
    Seen seen;
    seen.before = jage::core::diagnostic_sink(&seen.before_user);
    jage::core::set_diagnostic_sink(&count_tts_failures, &seen);
    pl::Options exit_now;
    exit_now.tts_report = "exit";
    JAGE_CHECK(pl::run(exit_now) == 1 && seen.failed_errors == 1);
    pl::Options game;
    game.project = JAGE_PROTOCOL_PROJECT;
    game.modules = {JAGE_PROTOCOL_MODULE};
    game.headless = true;
    game.window = false;
    game.fixed_hz = 4;
    game.frames = 3;
    game.tts_report = "continue";
    pl::Report report;
    JAGE_CHECK(pl::run(game, &report) == 1 && report.frames == 3 && seen.failed_errors == 2);
    sp::null_backend::configure({});
    game.tts_report.clear();
    JAGE_CHECK(pl::run(game) == 0 && seen.failed_errors == 2);
    jage::core::set_diagnostic_sink(seen.before, seen.before_user);
}

// A server and a headless run make no font set and write no glyph list; its own process, as the services make their font set once.
JAGE_TEST(server_fonts, a_server_and_a_headless_run_make_no_font_set_and_write_no_glyph_list) {
    const auto initial_labels = jage::ui::key_label_epoch();
    const jage::test::TempDir cache_dir("server-fonts-cache");
    const std::string cache = p::normalize(cache_dir.path());
    struct Env { const char* name; std::string value; bool had = false; };
    Env env[] = {{"HOME", {}}, {"XDG_CACHE_HOME", {}}, {"LOCALAPPDATA", {}}, {"JAGE_USER_CACHE_DIR", {}}, {"JAGE_USER_DATA_DIR", {}}};
    for (Env& e : env) { e.had = p::get_env(e.name, e.value); (void)p::set_env(e.name, cache); }
    const std::string loading = p::join(p::normalize(p::engine_cache_directory()), "loading");
    // a server headless, a headless run, and a server that has a graphics device (offscreen)
    struct Leg { bool server, headless; const char* name; };
    for (const Leg leg : {Leg{true, true, "jage serve"}, Leg{false, true, "headless play"}, Leg{true, false, "a server with a device"}}) {
        const bool server = leg.server;
        pl::Options o;
        o.project = JAGE_PROTOCOL_PROJECT;
        o.modules = {JAGE_PROTOCOL_MODULE};
        o.headless = leg.headless;
        o.server = server;
        o.window = false;
        o.frames = 3;
        o.fixed_hz = 30;
        pl::Report r;
        const int code = pl::run(o, &r);
        std::printf("    %s: exit %d (%s), backend %s, font sets made %llu, glyphs drawn %llu, %s\n", leg.name, code, r.failure.c_str(), r.backend.c_str(), static_cast<unsigned long long>(jage::scripting::bindings::ui_font_sets_made()),
                    static_cast<unsigned long long>(r.glyphs_drawn), p::exists(loading) ? "a glyph list folder" : "no glyph list folder");
        if (!leg.headless && code != 0 && r.failure.find("no native graphics device") != std::string::npos && !jage::test::require_graphics_device(false, "the server with a device")) continue;
        JAGE_CHECK(code == 0 && (leg.headless || r.backend != "none"));
    }
    const bool under_test = loading.starts_with(cache), listed = p::exists(loading);
    for (const Env& e : env) { if (e.had) (void)p::set_env(e.name, e.value); else (void)p::unset_env(e.name); }
    (void)p::remove_directory(cache);
    JAGE_CHECK(under_test && jage::scripting::bindings::ui_font_sets_made() == 0 && !listed);
    JAGE_CHECK(jage::ui::key_label_epoch() == initial_labels);
}

JAGE_TEST(server_fonts, the_graphical_player_prepares_key_caps_before_the_first_prompt) {
    namespace ui = jage::ui;
    ui::set_key_label_provider(p::backend::english_key_label);
    const auto cold = ui::key_label_epoch();
    pl::Options o;
    o.project = JAGE_PROTOCOL_PROJECT;
    o.window = false;
    pl::Host host(o);
    std::string error;
    JAGE_CHECK(host.start(error));
    const auto ready = ui::key_label_epoch();
    const auto& keys = ui::builtin_glyph_set("keyboard-mouse");
    const auto& cap = keys.def(ui::key_glyph(p::Key::E));
    const auto shown = ui::key_label_epoch();
    std::printf("    key label revisions before start, after start and after the first prompt: %llu, %llu, %llu\n",
                static_cast<unsigned long long>(cold), static_cast<unsigned long long>(ready), static_cast<unsigned long long>(shown));
    JAGE_CHECK(ready > cold && shown == ready && std::string_view(cap.label) == "E");
    ui::set_key_label_provider(nullptr);
}

// Each picture a frame is asked for makes it a picture frame on the wall clock; a fixed clock needs none.
JAGE_TEST(options, every_picture_a_frame_is_asked_for_makes_it_a_picture_frame_on_the_wall_clock) {
    namespace d = jage::player::detail;
    bool d::PictureAsk::*const asks[] = {&d::PictureAsk::capture, &d::PictureAsk::script_capture, &d::PictureAsk::screenshot_frame, &d::PictureAsk::photo, &d::PictureAsk::record_due};
    int pictures = 0, fixed = 0;
    for (bool d::PictureAsk::*const ask : asks) {
        d::PictureAsk wall, on_fixed;
        wall.wall = true;
        wall.*ask = true;
        on_fixed.*ask = true;
        pictures += d::picture_frame(wall) ? 1 : 0;
        fixed += d::picture_frame(on_fixed) ? 1 : 0;
    }
    d::PictureAsk none;
    none.wall = true;
    std::printf("    picture frames on the wall clock: %d of 5 asks, on a fixed clock %d, without an ask %d\n", pictures, fixed, d::picture_frame(none) ? 1 : 0);
    JAGE_CHECK(pictures == 5 && fixed == 0 && !d::picture_frame(none));
}

// Headless player::Host pin-class script step (including "none"), unknown-class refusal, and hardware-class suppression/restoration.
JAGE_TEST(options, input_script_pin_class_and_hardware_suppression_lifecycle) {
    const jage::test::TempDir dir("pin-class-script");
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    // 1. Valid script pins gamepad-shapes on frame 2, unpins with "none" on frame 4; hardware TouchBegan during run is suppressed.
    const std::string good_path = dir.child("good.json");
    JAGE_CHECK(p::write_text(good_path, "[{\"frame\": 2, \"pin-class\": \"gamepad-shapes\"}, {\"frame\": 4, \"pin-class\": \"none\"}]"));
    bool saw_pinned = false, saw_unpinned = false, saw_hw_suppressed = false;
    {
        pl::Options o;
        o.project = JAGE_PROTOCOL_PROJECT;
        o.modules = {JAGE_PROTOCOL_MODULE};
        o.headless = true;
        o.window = false;
        o.frames = 5;
        o.fixed_hz = 60;
        o.input = good_path;
        pl::Host host(o);
        std::string err;
        JAGE_CHECK(host.start(err));
        while (host.frame()) {
            const std::uint64_t f = host.report().frames;
            if (f == 2) {
                saw_pinned = (p::pinned_device_class() == p::DeviceClass::GamepadShapes && p::active_device_class() == p::DeviceClass::GamepadShapes);
                p::Event hw;
                hw.type = p::EventType::TouchBegan;
                hw.injected = false;
                hw.indirect = false;
                hw.touch = 1;
                p::backend::queue_event(hw);
            } else if (f == 3) {
                saw_hw_suppressed = (p::detected_device_class() == p::DeviceClass::None);
            } else if (f == 4) {
                saw_unpinned = (p::pinned_device_class() == p::DeviceClass::None && p::active_device_class() == p::DeviceClass::KeyboardMouse);
            }
        }
        JAGE_CHECK(host.report().failure.empty() && host.report().frames == 5);
    }
    JAGE_CHECK(saw_pinned && saw_hw_suppressed && saw_unpinned);

    // 2. Hardware class detection is restored after Host exits.
    {
        p::Event hw;
        hw.type = p::EventType::TouchBegan;
        hw.injected = false;
        hw.indirect = false;
        hw.touch = 2;
        p::backend::queue_event(hw);
        (void)p::poll_events(evs);
        JAGE_CHECK(p::detected_device_class() == p::DeviceClass::Touch && p::active_device_class() == p::DeviceClass::Touch);
    }

    // 3. Unknown pin-class row and non-string pin-class row are refused cleanly.
    const std::string bad_name_path = dir.child("bad_name.json");
    JAGE_CHECK(p::write_text(bad_name_path, "[{\"frame\": 1, \"pin-class\": \"bogus-pad\"}]"));
    {
        pl::Options o;
        o.project = JAGE_PROTOCOL_PROJECT;
        o.modules = {JAGE_PROTOCOL_MODULE};
        o.headless = true;
        o.window = false;
        o.frames = 2;
        o.fixed_hz = 60;
        o.input = bad_name_path;
        pl::Host host(o);
        std::string err;
        JAGE_CHECK(!host.start(err) && err.find("unknown device class bogus-pad") != std::string::npos);
    }
    const std::string bad_type_path = dir.child("bad_type.json");
    JAGE_CHECK(p::write_text(bad_type_path, "[{\"frame\": 1, \"pin-class\": 42}]"));
    {
        pl::Options o;
        o.project = JAGE_PROTOCOL_PROJECT;
        o.modules = {JAGE_PROTOCOL_MODULE};
        o.headless = true;
        o.window = false;
        o.frames = 2;
        o.fixed_hz = 60;
        o.input = bad_type_path;
        pl::Host host(o);
        std::string err;
        JAGE_CHECK(!host.start(err) && err.find("must be a device class name or none") != std::string::npos);
    }

    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(evs);
}

// Non-key, non-gamepad input script rows require a positive integer frame and at most one step kind per row.
JAGE_TEST(options, input_script_refuses_bad_frames_and_mixed_step_kinds) {
    const jage::test::TempDir dir("input-script-validation");
    const auto run_script = [&](const char* name, const char* body, std::string& err) {
        const std::string path = dir.child(name);
        JAGE_CHECK(p::write_text(path, body));
        pl::Options o;
        o.project = JAGE_PROTOCOL_PROJECT;
        o.modules = {JAGE_PROTOCOL_MODULE};
        o.headless = true;
        o.window = false;
        o.frames = 3;
        o.fixed_hz = 60;
        o.input = path;
        pl::Host host(o);
        return host.start(err);
    };
    const std::pair<const char*, const char*> bad_frames[] = {
        {"frame_zero.json", "[{\"frame\": 0, \"blur\": true}]"},
        {"frame_neg.json", "[{\"frame\": -3, \"quit\": true}]"},
        {"frame_float.json", "[{\"frame\": 1.5, \"click\": [10, 20]}]"},
        {"frame_str.json", "[{\"frame\": \"2\", \"screenshot\": \"a.png\"}]"},
        {"frame_huge.json", "[{\"frame\": 1000000001, \"pin-class\": \"none\"}]"},
        {"non_object.json", "[42]"},
    };
    for (const auto& [name, body] : bad_frames) {
        std::string err;
        const bool ok = run_script(name, body, err);
        std::printf("    %s: started=%d err=%s\n", name, ok ? 1 : 0, err.c_str());
        JAGE_CHECK(!ok && !err.empty());
    }
    const std::pair<const char*, const char*> mixed_kinds[] = {
        {"mix_shot_quit.json", "[{\"frame\": 2, \"screenshot\": \"a.png\", \"quit\": true}]"},
        {"mix_text_dump.json", "[{\"frame\": 2, \"text\": \"hi\", \"dump\": \"out.txt\"}]"},
        {"mix_click_move.json", "[{\"frame\": 2, \"click\": [10, 20], \"move\": [30, 40]}]"},
        {"mix_blur_pin.json", "[{\"frame\": 2, \"blur\": true, \"pin-class\": \"none\"}]"},
        {"mix_suspend_quit.json", "[{\"frame\": 2, \"suspend\": 1, \"quit\": true}]"},
        {"mix_shot_camera.json", "[{\"frame\": 2, \"screenshot\": \"a.png\", \"camera\": [0, 1, 2]}]"},
        {"mix_click_camera.json", "[{\"frame\": 2, \"click\": [10, 20], \"camera\": [0, 1, 2]}]"},
    };
    for (const auto& [name, body] : mixed_kinds) {
        std::string err;
        const bool ok = run_script(name, body, err);
        std::printf("    %s: started=%d err=%s\n", name, ok ? 1 : 0, err.c_str());
        JAGE_CHECK(!ok && !err.empty());
    }
    std::string good_err;
    const bool good_ok = run_script(
        "valid_aux.json",
        "[{\"frame\": 1, \"camera\": [0, 1, 2], \"yaw\": 10, \"pitch\": -5}, {\"frame\": 2, \"blur\": true}, {\"frame\": 3, \"click\": [10, 20]}]",
        good_err);
    std::printf("    valid_aux.json: started=%d err=%s\n", good_ok ? 1 : 0, good_err.c_str());
    JAGE_CHECK(good_ok && good_err.empty());
}

// --ar-max-exposure-ms: 0 or positive milliseconds up to 1000; negative, non-number, or out-of-range fails.
JAGE_TEST(options, the_ar_max_exposure_ms_argument_takes_milliseconds_and_refuses_invalid_values) {
    pl::Options options;
    bool consumed = false;
    std::string error;
    for (const std::pair<std::string_view, float> good : std::initializer_list<std::pair<std::string_view, float>>{{"0", 0.0f}, {"4", 4.0f}, {"4.5", 4.5f}, {"1000", 1000.0f}}) {
        const std::string_view a[] = {"--ar-max-exposure-ms", good.first};
        std::size_t index = 0;
        consumed = false;
        error.clear();
        JAGE_CHECK(pl::detail::parse_option(a, index, options, consumed, error) && consumed && options.ar_max_exposure_ms == good.second);
    }
    for (const std::string_view bad : {"-1", "1001", "abc", "nan", "inf"}) {
        const std::string_view a[] = {"--ar-max-exposure-ms", bad};
        std::size_t index = 0;
        error.clear();
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error) && !error.empty());
    }
    {
        const std::string_view a[] = {"--ar-max-exposure-ms"};
        std::size_t index = 0;
        error.clear();
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error));
    }
}

JAGE_TEST(spawn_hold_clock, a_pause_neither_expires_the_hold_nor_ages_its_derivation_window) {
    constexpr std::int64_t ms = 1'000'000, resume = 1'200'000 * ms;
    pl::SpawnHoldClock clock(1.0, 0, 0, 0);
    JAGE_CHECK(!clock.step(100 * ms, 0, 0, 0));
    JAGE_CHECK(!clock.step(resume, 0, 0, 0));
    JAGE_CHECK(clock.counted_ns() == 100 * ms + ms / 2);
    JAGE_CHECK(!clock.step(resume + ms, 0, 1, 1));
    JAGE_CHECK(!clock.step(2 * resume, 0, 1, 1) && clock.progress_ns() == ms + ms / 2);
    for (int i = 1; i <= 17; ++i) JAGE_CHECK(!clock.step(2 * resume + i * 100 * ms, 0, 1, 1));
    JAGE_CHECK(clock.step(2 * resume + 1800 * ms, 0, 1, 1));
}

// The spawn hold's clock (manual 26, "The spawn hold"): a derivation that began before the hold and stalls gets no window, one that
// begins in the hold or notes work does, and a wait without either counts whole.
JAGE_TEST(spawn_hold_clock, starts_and_ends_before_the_hold_are_no_progress_and_work_in_it_is) {
    constexpr std::int64_t s = 1'000'000'000;
    pl::SpawnHoldClock stalled(2.0, 0, 1, 7);
    bool expired = false;
    std::int64_t at = 0;
    for (std::int64_t t = s / 10; t <= 5 * s && !expired; t += s / 10) { expired = stalled.step(t, 1, 7, 1); at = t; }
    std::printf("    stalled since before the hold: expired at %.1f s, %.1f s of progress\n", static_cast<double>(at) / 1e9, static_cast<double>(stalled.progress_ns()) / 1e9);
    JAGE_CHECK(expired && at <= 21 * s / 10 && stalled.progress_ns() == 0);
    pl::SpawnHoldClock begun(2.0, 0, 1, 7);
    for (std::int64_t t = s / 10; t <= 2 * s; t += s / 10) JAGE_CHECK(!begun.step(t, 2, 7, 1));
    JAGE_CHECK(begun.progress_ns() == 2 * s && begun.counted_ns() == 0);
    for (std::int64_t t = 22 * s / 10; t <= 4 * s; t += s / 5) JAGE_CHECK(!begun.step(t, 2, 7, 1));
    JAGE_CHECK(begun.step(41 * s / 10, 2, 7, 1));
    pl::SpawnHoldClock working(2.0, 0, 0, 0);
    std::uint64_t work = 0;
    for (std::int64_t t = s / 4; t <= 20 * s; t += s / 4) JAGE_CHECK(!working.step(t, 0, ++work, 1));
    JAGE_CHECK(working.counted_ns() == 0 && working.progress_ns() == 20 * s);
    pl::SpawnHoldClock warm(2.0, 0, 3, 9);
    for (std::int64_t t = s / 10; t <= 2 * s; t += s / 10) JAGE_CHECK(!warm.step(t, 3, 9, 0));
    JAGE_CHECK(warm.step(21 * s / 10, 3, 9, 0) && warm.progress_ns() == 0);
}

JAGE_TEST(protocol, player_modules_and_assemblies_that_leave_the_project_are_left_out) {
    jage::test::TempDir dir("player-modules", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "modules", error));
    j::Value doc;
    std::string text;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && j::parse(text, doc, pe));
    j::Value settings = doc.find("settings") != nullptr ? *doc.find("settings") : j::Value(j::Object{});
    settings.set("player", j::Value(j::Object{{"modules", j::Value(j::Array{j::Value("../outside/libgame.dylib"), j::Value("native/libgame.dylib")})},
                                           {"assemblies", j::Value(j::Array{j::Value("/elsewhere/Game.dll")})}}));
    doc.set("settings", std::move(settings));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(doc)));
    const pl::GameCode code = pl::project_game_code(root);
    JAGE_CHECK(code.modules.size() == 1 && code.modules[0].ends_with("native/libgame.dylib") && code.assemblies.empty());
}

// --capability-off: astc and etc2, repeatable, a repeat kept once; another name or none ends the parse naming the two.
JAGE_TEST(options, the_capability_off_option_takes_astc_and_etc2_and_refuses_the_rest) {
    pl::Options options;
    bool consumed = false;
    std::string error;
    for (const std::string_view name : {"astc", "etc2", "astc"}) {
        const std::string_view a[] = {"--capability-off", name};
        std::size_t index = 0;
        JAGE_CHECK(pl::detail::parse_option(a, index, options, consumed, error));
    }
    JAGE_CHECK(options.capabilities_off == std::vector<std::string>({"astc", "etc2"}));
    for (const std::string_view bad : {"bc7", "compute", ""}) {
        const std::string_view a[] = {"--capability-off", bad};
        std::size_t index = 0;
        error.clear();
        JAGE_CHECK(!pl::detail::parse_option(a, index, options, consumed, error) && error == "--capability-off takes astc or etc2");
    }
    const std::string_view missing[] = {"--capability-off"};
    std::size_t index = 0;
    error.clear();
    JAGE_CHECK(!pl::detail::parse_option(missing, index, options, consumed, error) && error == "--capability-off takes astc or etc2");
}

// Host::start with a NativeAOT game_library never mutates process GC env vars after jobs start and warns naming unapplied knobs.
JAGE_TEST(options, host_start_with_game_library_never_writes_gc_env_after_jobs_start) {
    struct EnvGuard {
        struct Saved { const char* k; bool had; std::string v; };
        std::vector<Saved> saved;
        EnvGuard() {
            for (const char* k : {"DOTNET_GCgen0size", "DOTNET_gcServer", "DOTNET_GCSegmentSize", "DOTNET_EnableDiagnostics"}) {
                std::string v;
                const bool had = p::get_env(k, v);
                saved.push_back({k, had, v});
                (void)p::unset_env(k);
            }
        }
        ~EnvGuard() {
            for (const Saved& s : saved) {
                if (s.had) (void)p::set_env(s.k, s.v);
                else (void)p::unset_env(s.k);
            }
        }
    } env_guard;

    const bool had_jobs = jage::jobs::started();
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

    std::atomic<bool> done{false}, seen_gc_env{false};
    std::thread reader([&] {
        std::string v;
        while (!done.load(std::memory_order_acquire)) {
            if (p::get_env("DOTNET_GCgen0size", v) || p::get_env("DOTNET_gcServer", v) || p::get_env("DOTNET_GCSegmentSize", v))
                seen_gc_env.store(true, std::memory_order_release);
            std::this_thread::yield();
        }
    });

    bool reached_library = true;
    for (const char* profile : {"desktop", "server"}) {
        pl::Options opts;
        opts.project = JAGE_PROTOCOL_PROJECT;
        opts.headless = true;
        opts.window = false;
        opts.frames = 1;
        opts.gc_profile = profile;
        opts.game_library = p::join(JAGE_PROTOCOL_PROJECT, "nonexistent_game_library.dylib");
        pl::Host host(opts);
        std::string host_err;
        if (host.start(host_err)) {
            (void)host.run();
            host_err = host.report().failure;
        }
        if (host_err.find("game library") == std::string::npos) {
            std::printf("    unexpected host_err (%s): %s\n", profile, host_err.c_str());
            reached_library = false;
        }
    }

    done.store(true, std::memory_order_release);
    reader.join();
    jage::core::set_diagnostic_sink(cap.before, cap.before_user);
    if (!had_jobs) jage::jobs::stop();

    bool warned_gen0 = false, warned_server = false;
    for (const std::string& w : cap.warnings) {
        if (w.find("DOTNET_GCgen0size=4000000") != std::string::npos) warned_gen0 = true;
        if (w.find("DOTNET_gcServer=1") != std::string::npos) warned_server = true;
    }
    std::string after_gen0, after_server;
    const bool has_gen0 = p::get_env("DOTNET_GCgen0size", after_gen0);
    const bool has_server = p::get_env("DOTNET_gcServer", after_server);
    const bool env_written = has_gen0 || has_server;
    std::printf("    player host reached_library=%s seen_gc_env=%s env_written=%s warned_gen0=%s warned_server=%s gen0=%s server=%s\n",
                reached_library ? "yes" : "no", seen_gc_env.load() ? "yes" : "no", env_written ? "yes" : "no",
                warned_gen0 ? "yes" : "no", warned_server ? "yes" : "no",
                after_gen0.c_str(), after_server.c_str());
    JAGE_CHECK(reached_library);
    JAGE_CHECK(!seen_gc_env.load());
    JAGE_CHECK(!env_written);
    JAGE_CHECK(warned_gen0 && warned_server);
}

JAGE_TEST(options, steam_launch_consumes_only_a_decimal_lobby_id) {
    auto parse = [](std::string_view id) {
        const std::string_view words[] = {"+connect_lobby", id, "--development"};
        pl::Options options;
        bool consumed = false;
        std::string error;
        std::size_t i = 0;
        return pl::detail::parse_option(words, i, options, consumed, error) && consumed && i == 1 && !options.development;
    };
    JAGE_CHECK(parse("109775241001234567"));
    JAGE_CHECK(!parse("0") && !parse("-1") && !parse("3 --development") && !parse("18446744073709551616"));
}

JAGE_TEST(options, parse_option_accepts_json) {
    pl::Options options;
    std::string error;
    bool consumed = false;
    std::size_t index = 0;
    const std::string_view args[] = {"--json"};
    JAGE_CHECK(pl::detail::parse_option(args, index, options, consumed, error) && consumed && index == 0 && options.json);
    pl::Report report;
    report.frames = 7;
    report.backend = "none";
    const j::Value v = pl::detail::report_json(report);
    JAGE_CHECK(v.find("frames")->as_int() == 7 && v.find("backend")->as_string() == "none");
    JAGE_CHECK(v.find("camera") == nullptr);
    report.camera_known = report.camera_virtual = true;
    report.camera = {1, 2.5, -3};
    const j::Value held = pl::detail::report_json(report);
    const j::Value* camera = held.find("camera");
    JAGE_CHECK(camera != nullptr && camera->find("virtual")->as_bool() && camera->find("position")->as_array()[2].as_double() == -3);
}

JAGE_TEST(start_ground, a_paused_start_keeps_waiting_for_its_ground) {
    pl::StartGroundClock clock;
    constexpr std::int64_t s = 1'000'000'000;
    JAGE_CHECK(!clock.stuck(0, 1));
    JAGE_CHECK(!clock.stuck(1200 * s, 1));
    JAGE_CHECK(clock.idle_seconds(1200 * s, 2) == 0);
    for (int i = 1; i < 80; ++i) JAGE_CHECK(!clock.stuck(1200 * s + i * (s / 4), 2));
    JAGE_CHECK(clock.stuck(1220 * s, 2));
}

JAGE_TEST(start_ground, reaches_thirty_metres_or_a_neighbour_within_the_ring_and_is_stuck_only_without_progress) {
    pl::StartGround ground;
    JAGE_CHECK(ground.state() == pl::GroundState::Ready);  // no chunk at the start
    ground.around = {3};
    JAGE_CHECK(ground.state() == pl::GroundState::Waiting);
    ground.lost = {1};
    JAGE_CHECK(ground.state() == pl::GroundState::Failed);
    JAGE_CHECK(pl::start_ground_cells(16, 4) == 2 && pl::start_ground_cells(64, 4) == 1 && pl::start_ground_cells(512, 4) == 1);
    JAGE_CHECK(pl::start_ground_cells(16, 1) == 1 && pl::start_ground_cells(16, 0) == 0);
    pl::StartGroundClock clock;
    const auto at = [](double seconds) { return static_cast<std::int64_t>((100 + seconds) * 1e9); };
    for (int i = 0; i <= 19; ++i) JAGE_CHECK(!clock.stuck(at(i), 7));
    for (int i = 0; i <= 39; ++i) JAGE_CHECK(!clock.stuck(at(19.5 + 0.5 * i), 8));
    JAGE_CHECK(clock.stuck(at(39.6), 8) && !clock.stuck(at(40), 9));
}

JAGE_TEST(options, fullscreen_windowed_and_vsync_options) {
    pl::Options opts;
    std::string error;
    bool consumed = false;
    std::size_t idx = 0;
    const std::string_view full[] = {"--fullscreen", "--vsync", "off"};
    JAGE_CHECK(pl::detail::parse_option(full, idx, opts, consumed, error) && consumed && opts.fullscreen.has_value() && *opts.fullscreen);
    idx = 1;
    JAGE_CHECK(pl::detail::parse_option(full, idx, opts, consumed, error) && consumed && idx == 2 && opts.vsync.has_value() && *opts.vsync == 0);
    const std::string_view win[] = {"--windowed", "--vsync", "on"};
    idx = 0;
    JAGE_CHECK(pl::detail::parse_option(win, idx, opts, consumed, error) && consumed && opts.fullscreen.has_value() && !*opts.fullscreen);
    idx = 1;
    JAGE_CHECK(pl::detail::parse_option(win, idx, opts, consumed, error) && consumed && idx == 2 && opts.vsync.has_value() && *opts.vsync == 1);
    const std::string_view two[] = {"--vsync", "2"};
    idx = 0;
    JAGE_CHECK(pl::detail::parse_option(two, idx, opts, consumed, error) && consumed && opts.vsync.has_value() && *opts.vsync == 2);
    for (const std::string_view bad_val : {"5", "-1", "fast", ""}) {
        const std::string_view bad[] = {"--vsync", bad_val};
        idx = 0;
        error.clear();
        JAGE_CHECK(!pl::detail::parse_option(bad, idx, opts, consumed, error) && error.find("--vsync") != std::string::npos);
    }
    const std::string_view missing[] = {"--vsync"};
    idx = 0;
    error.clear();
    JAGE_CHECK(!pl::detail::parse_option(missing, idx, opts, consumed, error) && error.find("--vsync") != std::string::npos);
}

JAGE_TEST(options, log_option_and_built_player_usage) {
    pl::Options opts;
    std::string error;
    bool consumed = false;
    const std::string_view valid[] = {"--log", "custom/player-run.log"};
    std::size_t idx = 0;
    JAGE_CHECK(pl::detail::parse_option(valid, idx, opts, consumed, error) && consumed && idx == 1 && !opts.log_file.empty());
    JAGE_CHECK(opts.log_file.ends_with("custom/player-run.log"));
    const std::string_view missing[] = {"--log"};
    idx = 0;
    JAGE_CHECK(!pl::detail::parse_option(missing, idx, opts, consumed, error) && error.find("--log") != std::string::npos);
    const std::string_view empty[] = {"--log", ""};
    idx = 0;
    JAGE_CHECK(!pl::detail::parse_option(empty, idx, opts, consumed, error) && error.find("--log") != std::string::npos);
    const std::string usage = pl::detail::built_player_usage();
    JAGE_CHECK(usage.starts_with("usage: " + std::string(p::file_name(p::executable_path())) + " [options]") && usage.find("--help") != std::string::npos && usage.find("--log <file>") != std::string::npos);
}

JAGE_TEST(options, validate_output_options_checks_paths_before_run) {
    const jage::test::TempDir tmp("output-options");
    const std::string blocker = p::join(tmp.path(), "blocker");
    JAGE_CHECK(p::write_text(blocker, "occupied"));
    const std::string ref_png = p::join(tmp.path(), "ref.png");
    JAGE_CHECK(p::write_text(ref_png, "png"));
    const std::string sibling_base = p::join(tmp.path(), "backend_only.png");
    const std::string sibling_metal = p::join(tmp.path(), "backend_only.metal.png");
    JAGE_CHECK(p::write_text(sibling_metal, "png"));
    std::string error;

    // --record with .. and unknown ending refused without touching disk
    {
        pl::Options o;
        o.record = "../runs/s1.mp4";
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--record") != std::string::npos && error.find("../runs/s1.mp4") != std::string::npos && error.find("'..'") != std::string::npos);
    }
    {
        pl::Options o;
        o.record = p::join(tmp.path(), "clip.mkv");
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--record") != std::string::npos && error.find(".mkv") != std::string::npos && error.find(".mp4") != std::string::npos);
    }
    // --screenshot, --write-reference, --compare and --audio-capture check endings, folders and readability
    {
        pl::Options o;
        o.screenshot = p::join(tmp.path(), "shot.bmp");
        o.given_output_paths["--screenshot"] = "shot.bmp";
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--screenshot") != std::string::npos && error.find("shot.bmp") != std::string::npos && error.find(".png") != std::string::npos);
    }
    {
        pl::Options o;
        o.screenshot = p::join(blocker, "sub/shot.png");
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--screenshot") != std::string::npos && error.find("cannot be created") != std::string::npos);
    }
    {
        pl::Options o;
        const pl::detail::ExtraOutputPaths ex{"missing.png", p::join(tmp.path(), "missing.png"), {}, {}};
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false, &ex));
        JAGE_CHECK(error.find("--compare") != std::string::npos && error.find("missing.png") != std::string::npos && error.find("does not exist") != std::string::npos);
    }
    {
        pl::Options o;
        const pl::detail::ExtraOutputPaths ex{sibling_base, sibling_base, {}, {}};
        JAGE_CHECK(pl::detail::validate_output_options(o, error, false, &ex));
    }
    {
        pl::Options o;
        const pl::detail::ExtraOutputPaths ex{{}, {}, "ref.jpg", p::join(tmp.path(), "ref.jpg")};
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false, &ex));
        JAGE_CHECK(error.find("--write-reference") != std::string::npos && error.find("ref.jpg") != std::string::npos && error.find(".png") != std::string::npos);
    }
    {
        pl::Options o;
        o.audio_capture = p::join(tmp.path(), "sound.ogg");
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--audio-capture") != std::string::npos && error.find(".ogg") != std::string::npos && error.find(".wav") != std::string::npos);
    }
    // --pass-times "-" writes to stdout and never probes disk; file paths and --annotate-dir are checked
    {
        pl::Options o;
        o.pass_times = "-";
        o.screenshot = p::join(tmp.path(), "good/shot.png");
        o.frame_times = p::join(tmp.path(), "good/frames.csv");
        o.run_protocol = p::join(tmp.path(), "proto.csv");
        o.annotate_dir = p::join(tmp.path(), "notes");
        const pl::detail::ExtraOutputPaths ex{ref_png, ref_png, p::join(tmp.path(), "good/out_ref.png"), p::join(tmp.path(), "good/out_ref.png")};
        JAGE_CHECK(pl::detail::validate_output_options(o, error, false, &ex));
        JAGE_CHECK(!p::exists(o.screenshot) && !p::exists(o.frame_times) && !p::exists(o.run_protocol));
    }
    {
        pl::Options o;
        o.annotate_dir = blocker;
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--annotate-dir") != std::string::npos && error.find("not a folder") != std::string::npos);
    }
    {
        pl::Options o;
        o.run_protocol = p::join(tmp.path(), "no-parent/proto.csv");
        JAGE_CHECK(!pl::detail::validate_output_options(o, error, false));
        JAGE_CHECK(error.find("--run-protocol") != std::string::npos && error.find("does not exist") != std::string::npos);
    }
}

JAGE_TEST(options, validate_record_path_and_start_recording_refuse_unusable_paths) {
    namespace cap = jage::player::capture;
    class NoopEncoder final : public cap::Encoder {
    public:
        cap::Status open(const std::string&, const cap::RecordingDesc& d, const cap::AudioFormat&, std::int64_t, cap::RecordingDesc& taken, std::string&) override {
            taken = d;
            return cap::Status::Ok;
        }
        jage::platform::NativeSurface surface() const noexcept override { return {}; }
        void frame(std::int64_t, std::int64_t, bool) override {}
        void audio(std::span<const float>, std::uint32_t, std::uint32_t, std::int64_t) override {}
        cap::Status poll(std::string&) override { return cap::Status::Ok; }
        cap::Status finish(std::string&) override { return cap::Status::Ok; }
    };
    struct ClearFactory { ~ClearFactory() { cap::set_encoder_factory({}); } } clear;
    cap::set_encoder_factory([] { return std::make_unique<NoopEncoder>(); });

    const jage::test::TempDir tmp("capture-paths");
    const std::string blocker = p::join(tmp.path(), "blocker");
    JAGE_CHECK(p::write_text(blocker, "file"));
    const std::string uncreatable = p::join(blocker, "sub/s1.mp4");
    const std::string bad_ext = p::join(tmp.path(), "s1.avi");
    const std::string no_ext = p::join(tmp.path(), "garden");
    const std::string good = p::join(tmp.path(), "nested/ok.mp4");

    std::string resolved, error;
    JAGE_CHECK(cap::validate_record_path("../runs/s1.mp4", "--record", true, resolved, error) == cap::Status::BadRequest);
    JAGE_CHECK(error.find("--record") != std::string::npos && error.find("../runs/s1.mp4") != std::string::npos &&
               error.find("'..'") != std::string::npos && error.find("absolute path") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path("/tmp/../s1.mp4", "--record", true, resolved, error) == cap::Status::BadRequest);
    JAGE_CHECK(error.find("'..'") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path(bad_ext, "--record", true, resolved, error) == cap::Status::BadRequest);
    JAGE_CHECK(error.find("--record") != std::string::npos && error.find(bad_ext) != std::string::npos && error.find(".avi") != std::string::npos && error.find(".mp4") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path(no_ext, "--record", true, resolved, error) == cap::Status::BadRequest);
    JAGE_CHECK(error.find("--record") != std::string::npos && error.find(".mp4") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path(uncreatable, "--record", true, resolved, error) == cap::Status::FileError);
    JAGE_CHECK(error.find("--record") != std::string::npos && error.find(uncreatable) != std::string::npos && error.find("cannot be created") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path(tmp.path() + ".mp4", "--record", false, resolved, error) == cap::Status::Ok);
    const std::string dir_mp4 = p::join(tmp.path(), "dir.mp4");
    JAGE_CHECK(p::create_directories(dir_mp4));
    JAGE_CHECK(cap::validate_record_path(dir_mp4, "--record", true, resolved, error) == cap::Status::FileError);
    JAGE_CHECK(error.find("folder") != std::string::npos);

    JAGE_CHECK(cap::validate_record_path(good, "--record", true, resolved, error) == cap::Status::Ok);
    JAGE_CHECK(!resolved.empty() && !p::exists(good));

    cap::RecordingDesc d;
    d.width = 1920;
    d.height = 1080;
    d.fps = 30;
    d.name = "../runs/s1.mp4";
    JAGE_CHECK(cap::start_recording(d, &error) == cap::Status::BadRequest && error.find("../runs/s1.mp4") != std::string::npos && error.find("'..'") != std::string::npos);
    d.name = bad_ext;
    JAGE_CHECK(cap::start_recording(d, &error) == cap::Status::BadRequest && error.find(".avi") != std::string::npos);
    d.name = uncreatable;
    JAGE_CHECK(cap::start_recording(d, &error) == cap::Status::FileError && error.find("cannot be created") != std::string::npos);
    JAGE_CHECK(!cap::recording());

    // Code and input scripts (empty option) append .mp4 when omitted; --record still refuses it.
    JAGE_CHECK(cap::validate_record_path(no_ext, "", true, resolved, error) == cap::Status::Ok && resolved == p::normalize(no_ext + ".mp4"));
    d.name = no_ext;
    JAGE_CHECK(cap::start_recording(d, &error) == cap::Status::Ok);
    cap::RecordingDesc queued;
    JAGE_CHECK(cap::take_start(queued) && queued.name == no_ext + ".mp4");
    d.name = "garden";
    JAGE_CHECK(cap::start_recording(d, &error) == cap::Status::Ok);
    JAGE_CHECK(cap::take_start(queued) && queued.name == "garden.mp4");
    JAGE_CHECK(!cap::recording());
}
