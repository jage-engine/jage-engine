// jage play and the player's test-scene probe (manual chapter 26).
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "options.hpp"
#include "startup.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/build/build.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/platform_lacks.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/lifecycle.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <csignal>
#endif

namespace jage::player {
namespace detail {

using core::json::Value;

Value report_json(const Report& r) {
    core::json::Object o;
    auto list = [](const std::vector<std::string>& v) {
        core::json::Array a;
        for (const std::string& s : v) a.emplace_back(s);
        return Value(std::move(a));
    };
    o.emplace_back("exit_code", Value(static_cast<std::int64_t>(r.exit_code)));
    if (r.async_loads) o.emplace_back("loads", Value("as in play"));
    if (!r.failure.empty()) o.emplace_back("failure", Value(r.failure));
    o.emplace_back("backend", Value(r.backend));
    if (!r.adapter.empty()) o.emplace_back("adapter", Value(core::json::Object{{"name", Value(r.adapter)}, {"driver", Value(r.adapter_driver)}}));
    if (!r.presented_world.empty()) {
        o.emplace_back("presented_world", Value(r.presented_world));
        o.emplace_back("presented_step", Value(static_cast<std::int64_t>(r.presented_step)));
    }
    o.emplace_back("audio", Value(r.audio));
    o.emplace_back("width", Value(static_cast<std::int64_t>(r.width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(r.height)));
    o.emplace_back("fullscreen", Value(r.fullscreen));
    o.emplace_back("vsync", Value(static_cast<std::int64_t>(r.vsync)));
    o.emplace_back("water_weather_tier", Value(r.tier));
    if (!r.hardware_test.is_null()) o.emplace_back("hardware_test", r.hardware_test);
    if (!r.first_start.is_null()) o.emplace_back("first_start", r.first_start);
    o.emplace_back("quality_tier", Value(r.quality_tier));
    o.emplace_back("texture_profile", Value(r.texture_profile));
    o.emplace_back("cull_stage", Value(r.gpu_cull ? "gpu" : "cpu"));
    o.emplace_back("exposure", Value(core::json::Object{{"ev100", Value(static_cast<double>(r.exposure_ev100))}, {"target_ev100", Value(static_cast<double>(r.exposure_target_ev100))}, {"auto", Value(r.exposure_auto)}}));
    core::json::Array changes;
    for (const Report::QualityChangeRecord& q : r.quality_changes)
        changes.emplace_back(core::json::Object{{"tier", Value(q.tier)}, {"asked_frame", Value(static_cast<std::int64_t>(q.asked_frame))}, {"commit_frame", Value(static_cast<std::int64_t>(q.commit_frame))},
                                                 {"objects_after_commit", Value(static_cast<std::int64_t>(q.objects_after))}, {"replayed_on_jobs", Value(static_cast<std::int64_t>(q.replayed))},
                                                 {"hidden_frame_objects", Value(static_cast<std::int64_t>(q.hidden_objects))}, {"hidden_frame_ms", Value(q.hidden_ms)}, {"textures_rebound", Value(static_cast<std::int64_t>(q.textures_rebound))},
                                                 {"texture_bytes", Value(static_cast<std::int64_t>(q.texture_bytes))}, {"replaced", Value(q.replaced)}, {"keys", q.keys}});
    o.emplace_back("quality_changes", Value(std::move(changes)));
    o.emplace_back("camera_cuts", Value(static_cast<std::int64_t>(r.camera_cuts)));
    o.emplace_back("validation", Value(core::json::Object{{"devices", Value(static_cast<std::int64_t>(r.validation_devices))}, {"messages", Value(static_cast<std::int64_t>(r.validation_messages))}}));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(r.frames)));
    o.emplace_back("render_size", Value(core::json::Array{Value(static_cast<std::int64_t>(r.render_width)), Value(static_cast<std::int64_t>(r.render_height))}));
    if (r.camera_known) o.emplace_back("camera", Value(core::json::Object{{"position", Value(core::json::Array{Value(r.camera[0]), Value(r.camera[1]), Value(r.camera[2])})}, {"virtual", Value(r.camera_virtual)}}));
    if (r.gpu_frame_collected) {
        o.emplace_back("gpu_frame", Value(core::json::Object{{"collected", Value(true)}, {"frames", Value(static_cast<std::int64_t>(r.gpu_frames))},
                                                             {"median_ms", Value(r.gpu_frame_median_ms)}, {"p95_ms", Value(r.gpu_frame_p95_ms)}}));
    } else {
        o.emplace_back("gpu_frame", Value(core::json::Object{{"collected", Value(false)}, {"frames", Value(static_cast<std::int64_t>(0))}}));
    }
    o.emplace_back("gpu_memory", Value(core::json::Object{{"named_bytes", Value(static_cast<std::int64_t>(r.gpu_memory_bytes))}, {"transient_attachments", Value(r.transient_attachments)},
                                                          {"transient_reserved", Value(static_cast<std::int64_t>(r.transient_reserved))}, {"transient_committed", Value(static_cast<std::int64_t>(r.transient_committed))}}));
    o.emplace_back("steps", Value(static_cast<std::int64_t>(r.steps)));
    o.emplace_back("entities", Value(static_cast<std::int64_t>(r.entities)));
    o.emplace_back("world_hash", Value(ecs::hash_text(r.world_hash)));
    o.emplace_back("overlapped", Value(static_cast<std::int64_t>(r.overlapped)));
    if (!r.long_frames.is_null()) o.emplace_back("long_frames", r.long_frames);
    if (!r.view_work.empty()) o.emplace_back("view_work", r.view_work);
    renderer::append_occlusion_counts(o, r);
    if (!r.frame_summary.is_null()) o.emplace_back("frame_summary", r.frame_summary);
    o.emplace_back("input_steps", Value(static_cast<std::int64_t>(r.input_steps)));
    o.emplace_back("paced_frames", Value(static_cast<std::int64_t>(r.paced_frames)));
    o.emplace_back("low_memory", Value(static_cast<std::int64_t>(r.low_memory)));
    o.emplace_back("low_memory_released", Value(static_cast<std::int64_t>(r.low_memory_released)));
    o.emplace_back("suspends", Value(static_cast<std::int64_t>(r.suspends)));
    o.emplace_back("unannounced_resumes", Value(static_cast<std::int64_t>(r.unannounced_resumes)));
    o.emplace_back("slept_ns", Value(r.slept_ns));
    o.emplace_back("suspend_save_ns", Value(r.suspend_save_ns));
    o.emplace_back("away_ns", Value(r.away_ns));
    o.emplace_back("suspend_overruns", Value(static_cast<std::int64_t>(r.suspend_overruns)));
    o.emplace_back("clamped_frames", Value(static_cast<std::int64_t>(r.clamped_frames)));
    o.emplace_back("shortest_frame_ns", Value(r.shortest_frame_ns));
    o.emplace_back("resume_frame_ns", Value(r.resume_frame_ns));
    o.emplace_back("vfx", Value(core::json::Object{{"particles_peak", Value(static_cast<std::int64_t>(r.particles_peak))}, {"gpu_particles_peak", Value(static_cast<std::int64_t>(r.gpu_particles_peak))},
                                       {"emitters_peak", Value(static_cast<std::int64_t>(r.emitters_peak))}, {"particles_emitted", Value(static_cast<std::int64_t>(r.particles_emitted))},
                                       {"graph_effects_peak", Value(static_cast<std::int64_t>(r.graph_effects_peak))}, {"graph_systems_peak", Value(static_cast<std::int64_t>(r.graph_systems_peak))},
                                       {"graph_gpu_systems_peak", Value(static_cast<std::int64_t>(r.graph_gpu_systems_peak))}, {"graph_particles_peak", Value(static_cast<std::int64_t>(r.graph_particles_peak))}}));
    if (r.audio_sources.type() != core::json::Type::Null) o.emplace_back("audio_sources", r.audio_sources);
    o.emplace_back("assets", Value(core::json::Object{{"meshes", Value(static_cast<std::int64_t>(r.live_meshes))}, {"materials", Value(static_cast<std::int64_t>(r.live_materials))},
                                          {"textures", Value(static_cast<std::int64_t>(r.live_textures))}, {"collider_meshes", Value(static_cast<std::int64_t>(r.collider_meshes))},
                                          {"footprint_bytes", Value(static_cast<std::int64_t>(r.footprint_bytes))}}));
    o.emplace_back("load_waits", Value(core::json::Object{{"count", Value(static_cast<std::int64_t>(r.load_waits.count))}, {"total_ns", Value(r.load_waits.total_ns)}, {"longest_ns", Value(r.load_waits.longest_ns)}, {"longest", Value(r.load_waits.longest)}}));
    if (r.streaming.active) {
        const StreamingReport& st = r.streaming;
        const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
        o.emplace_back("streaming", Value(core::json::Object{
            {"world", Value(st.world)}, {"sequence", Value(st.sequence)}, {"chunks", u(st.chunks)}, {"baked", u(st.baked)}, {"reused", u(st.reused)}, {"transitions", u(st.transitions)},
            {"chunks_active", u(st.chunks_active)}, {"chunks_loaded", u(st.chunks_loaded)},
            {"loads", u(st.loads)}, {"activations", u(st.activations)}, {"deactivations", u(st.deactivations)}, {"unloads", u(st.unloads)}, {"failures", u(st.failures)}, {"reads_unanswered", u(st.reads_unanswered)},
            {"stream_late", u(st.late)}, {"entry_misses", u(st.entry_misses)}, {"entries", u(st.entries)}, {"graph_entries", u(st.graph_entries)}, {"layer_changes", u(st.layer_changes)},
            {"world_changes", u(st.world_changes)}, {"jumps", u(st.jumps)}, {"load_ns", Value(st.load_ns)}, {"load_frames", u(st.load_frames)}, {"load_frame_max_ns", Value(st.load_frame_max_ns)}, {"activated_peak", u(st.activated_peak)}, {"loaded_peak", u(st.loaded_peak)},
            {"commits", u(st.commits)}, {"commit_max_ns", Value(st.commit_max_ns)}, {"commit_p99_ns", Value(st.commit_p99_ns)}, {"update_max_ns", Value(st.update_max_ns)},
            {"idle_frames", u(st.idle_frames)}, {"idle_mean_ns", Value(st.idle_mean_ns)}, {"idle_max_ns", Value(st.idle_max_ns)}, {"ground_holds", u(st.ground_holds)}, {"ground_hold_ns", Value(st.ground_hold_ns)}, {"loading_frames", u(st.loading_frames)}, {"loading_longest_ns", Value(st.loading_longest_ns)}, {"loading_render_longest_ns", Value(st.loading_render_longest_ns)}, {"spawn_hold_ns", Value(st.spawn_hold_ns)}, {"spawn_hold_limit_s", Value(st.spawn_hold_limit_s)}, {"spawn_hold_derivation_ns", Value(st.spawn_hold_derivation_ns)}, {"derivations", u(st.derivations)},
            {"upload_bytes", u(st.upload_bytes)}, {"upload_frame_peak", u(st.upload_frame_peak)}, {"upload_step_peak_ns", Value(st.upload_step_peak_ns)},
            {"store", Value(core::json::Object{{"bytes_peak", u(st.store_bytes_peak)}, {"frame_bytes_peak", u(st.frame_bytes_peak)}, {"records_peak", u(st.store_records_peak)},
                                               {"entered", u(st.store_entered)}, {"entered_peak", u(st.store_entered_peak)}, {"left", u(st.store_left)}, {"left_peak", u(st.store_left_peak)},
                                               {"waiting_peak", u(st.store_waiting_peak)}, {"waiting_frames", u(st.store_waiting_frames)}})},
            {"assets_bound", u(st.assets_bound)}, {"assets_released", u(st.assets_released)}, {"assets_failed", u(st.assets_failed)}, {"assets_hurried", u(st.assets_hurried)},
            {"gpu_resident_peak", u(st.gpu_resident_peak)}, {"chunk_data_peak", u(st.chunk_data_peak)}, {"charged_peak", u(st.charged_peak)}, {"memory_budget", u(st.memory_budget)},
            {"stand_ins", Value(core::json::Object{{"count", u(st.stand_ins)}, {"hidden_peak", u(st.stand_ins_hidden_peak)}, {"max_ns", Value(st.stand_ins_max_ns)}})},
            {"footprint_peak", u(st.footprint_peak)}, {"interest_radius", Value(st.interest_radius)},
            {"far_ring", Value(core::json::Object{{"proxy_radius", Value(static_cast<std::int64_t>(st.proxy_radius))}, {"proxy_chunks", u(st.proxy_chunks)}, {"packed", u(st.proxies_packed)}, {"stale", u(st.proxies_stale)},
                                                  {"loads", u(st.proxy_loads)}, {"unloads", u(st.proxy_unloads)}, {"late", u(st.proxy_late)}, {"failures", u(st.proxy_failures)}, {"read_bytes", u(st.proxy_read_bytes)},
                                                  {"sets_bound", u(st.proxy_sets_bound)}, {"sets_failed", u(st.proxy_sets_failed)}, {"upload_bytes", u(st.proxy_upload_bytes)}, {"gpu_peak", u(st.proxy_gpu_peak)},
                                                  {"cpu_peak", u(st.proxy_cpu_peak)}, {"shown_peak", u(st.proxy_shown_peak)}, {"shown_min", u(st.proxy_shown_min)}, {"sets_peak", u(st.proxy_sets_peak)},
                                                  {"hlod_max_ns", Value(st.hlod_max_ns)}, {"hlod_mean_ns", Value(st.hlod_mean_ns)}})},
            {"content", Value(core::json::Object{{"state", Value(st.content_state)}, {"build", Value(st.content_build)}, {"sequence", u(st.content_sequence)}, {"world", Value(st.content_world)},
                                                 {"swaps", u(st.content_swaps)}, {"units_swapped", u(st.content_units_swapped)}, {"fetched_bytes", u(st.content_fetched_bytes)},
                                                 {"refetched", u(st.content_refetched)}, {"swap_max_ns", Value(st.content_swap_max_ns)},
                                                 {"refusal", u(st.content_refusal)}, {"refusal_text", Value(st.content_refusal_text)}})},
            {"upload_combined_peak", u(st.upload_combined_peak)},
            {"terrain", Value(core::json::Object{{"active", Value(st.terrain)}, {"far_tiles", u(st.far_tiles)}, {"slots", u(st.terrain_slots)}, {"wanted", u(st.terrain_wanted)}, {"added", u(st.terrain_added)},
                                                {"removed", u(st.terrain_removed)}, {"slot_misses", u(st.terrain_slot_misses)}, {"failed", u(st.terrain_failed)}, {"hurried", u(st.terrain_hurried)},
                                                {"upload_bytes", u(st.terrain_upload_bytes)}, {"frame_peak", u(st.terrain_frame_peak)}, {"gpu_peak", u(st.terrain_gpu_peak)},
                                                {"clamped_frames", u(st.terrain_clamped_frames)}, {"clamped_peak", u(st.terrain_clamped_peak)}, {"build_max_ns", Value(st.terrain_build_max_ns)}})}}));
    }
    o.emplace_back("simulate_ns", Value(r.simulate_ns));
    o.emplace_back("wait_ns", Value(r.wait_ns));
    o.emplace_back("game_quit", Value(r.game_quit));
    if (!r.device_lost.empty()) o.emplace_back("device_lost", Value(r.device_lost));
    if (!r.gpu_pause_line.empty()) o.emplace_back("gpu_pauses", Value(r.gpu_pause_line));
    o.emplace_back("wall_ns", Value(r.wall_ns));
    o.emplace_back("scenes", list(r.scenes));
    o.emplace_back("units", list(r.units));
    o.emplace_back("issues", list(r.issues));
    o.emplace_back("warnings", Value(static_cast<std::int64_t>(r.warnings)));
    o.emplace_back("errors", Value(static_cast<std::int64_t>(r.errors)));
    o.emplace_back("fail_on", Value(std::string(fail_on_name(r.fail_on))));
    return Value(std::move(o));
}

}  // namespace detail

namespace {

using core::json::Value;

constexpr int kSkipped = 77;  // ctest's skip code: no native graphics device here

// The screenshot against a stored reference: mean colour difference and the share of pixels more than 8 levels off.
int compare(const std::string& shot, const std::string& reference, double tolerance) {
    std::vector<std::uint8_t> a, b;
    assets::Image ia, ib;
    std::string error;
    if (!platform::read_file(shot, a) || !assets::decode_image(a, ia, error)) { std::printf("cannot read %s %s\n", shot.c_str(), error.c_str()); return 1; }
    if (!platform::read_file(reference, b) || !assets::decode_image(b, ib, error)) { std::printf("no reference at %s (write it with --write-reference)\n", reference.c_str()); return 1; }
    if (ia.width != ib.width || ia.height != ib.height) { std::printf("size %ux%u, reference %ux%u\n", ia.width, ia.height, ib.width, ib.height); return 1; }
    const renderer::ImageDifference d = renderer::image_difference(ia.pixels, ib.pixels, 8);
    const bool ok = d.mean <= tolerance && d.over <= 0.01;
    std::printf("compare %s: mean %.4f max %u over-8 %.5f (tolerance %.2f): %s\n", reference.c_str(), d.mean, d.max, d.over, tolerance, ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}

// A project with C# and no game named: its code folder compiled and loaded (manual 39); unchanged code starts no compiler.
bool add_project_code(Options& o, bool debug, bool server = false) {
    if (!o.assemblies.empty()) return true;
    std::string own, error;
    if (!scripting::project_code_assembly(o.project, own, error, server, {}, true, debug)) { std::printf("%s\n", error.c_str()); return false; }
    if (!own.empty()) o.assemblies.push_back(own);
    return true;
}
// A window or a start picture is there before the code compiles: the host compiles it beside the splash, the device and the renderer (manual 26, "Startup").
void compile_project_code_beside(Options& o, bool debug) {
    if (!o.assemblies.empty()) return;
    o.code_beside = [project = o.project, debug](std::vector<std::string>& assemblies, std::string& error) {
        std::string own;
        if (!scripting::project_code_assembly(project, own, error, false, {}, true, debug)) return false;
        if (!own.empty()) assemblies.push_back(own);
        return true;
    };
}

// `--code <release|debug>` of play and serve: how the project's own C# compiles for this run (manual 22, "Debug code").
bool read_code(std::span<const std::string_view> args, std::size_t& i, std::optional<bool>& debug, std::string& error) {
    bool chosen = false;
    if (!scripting::read_code_choice(i + 1 < args.size() ? args[i + 1] : std::string_view(), chosen, error)) return false;
    ++i;
    debug = chosen;
    return true;
}
bool check_code(const Options& o, const std::optional<bool>& debug, std::string& error) {
    if (!debug) return true;
    if (!o.assemblies.empty()) error = "--code chooses how the project's own C# compiles: --assembly names a compiled one, which runs as it is";
    else if (scripting::project_names_assemblies(o.project)) error = "--code chooses how the project's own C# compiles: project.json names compiled assemblies (player.assemblies), which run as they are";
    return error.empty();
}

// `--wait-for-debugger` runs the project's own C# as Debug code; compiled assemblies run as they are.
bool choose_waiting_code(const Options& o, std::optional<bool>& debug, std::string& error) {
    if (!o.wait_for_debugger) return true;
    if (debug.has_value() && !*debug) {
        error = "--wait-for-debugger runs the project's C# as Debug code, where a debugger stops at every line: leave --code release out";
        return false;
    }
    if (o.assemblies.empty() && !scripting::project_names_assemblies(o.project) && !scripting::project_has_code(o.project)) {
        error = "--wait-for-debugger waits for a debugger of C# code, and this project has no C# code";
        return false;
    }
    debug = true;
    return true;
}

// The window, graphics and audio options of `jage play`: a server has none of the three and refuses them (manual 33, "jage serve").
constexpr std::string_view kServeRefused[] = {"--long-frames", "--async-loads", "--loading-screen", "--cover", "--hardware-test", "--hardware-test-consent", "--auto-tier", "--set", "--screenshot", "--size", "--fullscreen", "--windowed", "--vsync", "--late-input", "--low-dpi", "--dpi-scale", "--drawable-scale", "--safe-insets", "--safe-area", "--native-input", "--offscreen", "--host-window", "--cover-displays", "--headless", "--serial", "--tier", "--change-tier", "--change-key", "--cut-camera", "--render-setting", "--title", "--audio-device", "--audio-capture", "--tts", "--pass-times", "--gpu-frame-times", "--opaque-overdraw", "--shader-census", "--list-only", "--device-table", "--pipeline-ceiling", "--forms-only", "--splash", "--no-splash", "--full-splash", "--prewarm", "--no-prewarm", "--pacing", "--pacing-trace", "--frame-rate-policy", "--test-scene", "--test-scene-image", "--world-stage", "--ar-background", "--ar-capture", "--ar-capture-images", "--ar-replay", "--ar-markers", "--ar-marker-list", "--ar-route", "--ar-marker-budget", "--ar-marker-cost", "--ar-marker-legacy", "--ar-focus", "--ar-max-exposure-ms", "--ar-camera-image", "--target-limits", "--device-class", "--capability-off", "--validation", "--record", "--record-size", "--record-fps", "--record-seconds", "--record-audio", "--record-hud", "--platform-family", "--present", "--present-times", "--stream", "--stream-read-delay-ms", "--spawn-hold", "--frame-budget-ms", "--content-origin", "--net-correction-log", "--glyph-list", "--load-detail", "--record-loads", "--development", "--watch", "--annotate-hotkey", "--annotate-dir"};

// A dedicated server: the game headless until it quits or its zones drain (manual 33, "jage serve").
int cmd_serve(std::span<const std::string_view> args) {
    startup::mark("main");
    Options o;
    o.development = true;
    o.headless = true;
    o.server = true;
    o.window = false;
    std::optional<bool> debug_code;
    std::string error;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--") break;
        if (std::find(std::begin(kServeRefused), std::end(kServeRefused), args[i]) != std::end(kServeRefused)) {
            std::printf("%.*s is refused: serve has no window, graphics device or audio\n", static_cast<int>(args[i].size()), args[i].data());
            return 2;
        }
        if (args[i] == "--debug") { o.debug = true; continue; }
        if (args[i] == "--wait-for-debugger") { o.wait_for_debugger = o.debug = true; continue; }  // a server lets none attach without --debug
        if (args[i] == "--code") {
            if (!read_code(args, i, debug_code, error)) { std::printf("%s\n", error.c_str()); return 2; }
            continue;
        }
        bool consumed = false;
        if (!detail::parse_option(args, i, o, consumed, error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (consumed) continue;
        const std::string_view a = args[i];
        if (!a.starts_with("--") && o.project.empty()) o.project = platform::absolute_path(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (o.project.empty()) {
        std::fputs(core::usage_text(*core::find_command("serve")).c_str(), stdout);
        return 2;
    }
    {
        core::EnginePinCheck pin_check;
        std::string pin_error;
        scene::FileStepSnapshot after_save;
        if (!scene::begin_project_read(o.project, after_save, pin_error) || !platform::check_project_engine_pin(o.project, "serve", false, pin_check, pin_error)) {
            std::printf("%s\n", pin_error.c_str());
            return 1;
        }
    }
    if (!check_code(o, debug_code, error) || !choose_waiting_code(o, debug_code, error)) { std::printf("%s\n", error.c_str()); return 2; }
    scripting::set_clr_diagnostics(o.debug);
    if (!detail::validate_bench_options(o, error)) { std::printf("%s\n", error.c_str()); return 2; }
    if (!detail::validate_output_options(o, error, false)) { std::printf("%s\n", error.c_str()); return 2; }
    if (!add_project_code(o, debug_code.value_or(false), true)) return 2;
    const persist::TerminationDrain drain;
    Report r;
    const int code = run(o, &r);
    if (o.json) {
        std::printf("%s\n", core::json::write(detail::report_json(r)).c_str());
    } else {
        std::printf("served %" PRIu64 " frames (%" PRIu64 " steps, %" PRIu64 " entities), exit %d\n", r.frames, r.steps, r.entities, code);
        if (!r.frame_summary_line.empty()) std::printf("%s\n", r.frame_summary_line.c_str());
        for (const std::string& i : r.issues) std::printf("  issue: %s\n", i.c_str());
    }
    persist::clear_exit_request();
    return code;
}

// --left-out: the paths jage build writes for its census runs, a JSON array.
bool read_left_out(std::string_view file, std::vector<std::string>& out, std::string& error) {
    std::string text;
    Value v;
    core::json::ParseError pe;
    if (!platform::read_text(file, text) || !core::json::parse(text, v, pe) || v.type() != core::json::Type::Array ||
        std::ranges::any_of(v.as_array(), [](const Value& path) { return path.type() != core::json::Type::String; })) {
        error = "--left-out: " + std::string(file) + " is no JSON array of paths";
        return false;
    }
    out.clear();
    for (const Value& path : v.as_array()) out.push_back(path.as_string());
    return true;
}

std::atomic<bool> g_play_ends_process{false};

int play(std::span<const std::string_view> args, bool& ends_process) {
    startup::mark("main");
    Options o;
    o.development = true;  // jage play is a development run
    std::string compare_to, compare_given, write_reference, write_reference_given;
    double tolerance = 1.0;
    std::optional<bool> debug_code;
    std::string error;
    for (std::size_t i = 0; i < args.size(); ++i) {
        // what follows -- is the game's own command line (Environment.GetCommandLineArgs, SessionBootstrap.Arg)
        if (args[i] == "--") break;
        if (args[i] == "--accept-code" || args[i] == "--accept-build") {
            std::printf("%.*s is refused: only jage serve admits clients of another game code or engine build\n", static_cast<int>(args[i].size()), args[i].data());
            return 2;
        }
        bool consumed = false;
        if (!detail::parse_option(args, i, o, consumed, error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (consumed) continue;
        const std::string_view a = args[i];
        if (a == "--prepare-jit") o.prepare_jit = true;
        else if (a == "--wait-for-debugger") o.wait_for_debugger = true;
        else if (a == "--code") {
            if (!read_code(args, i, debug_code, error)) { std::printf("%s\n", error.c_str()); return 2; }
        }
        else if (a == "--compare") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--compare takes a PNG file path\n"); return 2; }
            compare_given = std::string(args[++i]);
            compare_to = platform::absolute_path(compare_given);
            o.metal_quad_guard = true;
        }
        else if (a == "--write-reference") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--write-reference takes a PNG file path\n"); return 2; }
            write_reference_given = std::string(args[++i]);
            write_reference = platform::absolute_path(write_reference_given);
            o.metal_quad_guard = true;
        }
        else if (a == "--shader-requests") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--shader-requests takes a file path\n"); return 2; }
            const std::string_view raw = args[++i];
            o.given_output_paths["--shader-requests"] = std::string(raw);
            o.shader_requests = platform::absolute_path(raw);
            o.shader_census = true;
        }
        else if (a == "--pipeline-list") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--pipeline-list takes a file path\n"); return 2; }
            const std::string_view raw = args[++i];
            o.given_output_paths["--pipeline-list"] = std::string(raw);
            o.pipeline_list = platform::absolute_path(raw);
        }
        else if (a == "--load-detail") {
            if (i + 1 == args.size() || (args[i + 1] != "coarse" && args[i + 1] != "whole")) {
                std::printf("--load-detail takes coarse or whole\n");
                return 2;
            }
            o.load_detail = args[++i];
        }
        else if (a == "--record-loads") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--record-loads takes a file path\n"); return 2; }
            const auto raw = args[++i];
            o.given_output_paths["--record-loads"] = std::string(raw);
            o.record_loads = platform::absolute_path(raw);
        }
        else if (a == "--glyph-list") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { std::printf("--glyph-list takes a file path\n"); return 2; }
            const std::string_view raw = args[++i];
            o.given_output_paths["--glyph-list"] = std::string(raw);
            o.glyph_list = platform::absolute_path(raw);
        }
        else if (a == "--left-out" && i + 1 < args.size()) {
            if (!read_left_out(args[++i], o.left_out, error)) { std::printf("%s\n", error.c_str()); return 2; }
        }
        else if (a == "--tolerance" && i + 1 < args.size()) tolerance = std::strtod(std::string(args[++i]).c_str(), nullptr);
        else if (!a.starts_with("--") && o.project.empty()) o.project = platform::absolute_path(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (o.project.empty()) {
        std::fputs(core::usage_text(*core::find_command("play")).c_str(), stdout);
        return 2;
    }
    if (!check_code(o, debug_code, error) || !choose_waiting_code(o, debug_code, error)) { std::printf("%s\n", error.c_str()); return 2; }
    const detail::ExtraOutputPaths extra_outputs{compare_given, compare_to, write_reference_given, write_reference};
    if (!detail::validate_load_options(o, error, &extra_outputs)) { std::printf("%s\n", error.c_str()); return 2; }
    if ((!o.screenshot.empty() || !compare_to.empty() || !write_reference.empty()) && o.frames == 0) { std::printf("a screenshot needs --frames N: it is the last frame\n"); return 2; }
    if (!detail::validate_bench_options(o, error)) { std::printf("%s\n", error.c_str()); return 2; }
    if (o.headless && !o.glyph_list.empty()) { std::printf("--glyph-list is refused with --headless: a run without a graphics device draws no UI text\n"); return 2; }
    if (!detail::validate_output_options(o, error, false, &extra_outputs)) { std::printf("%s\n", error.c_str()); return 2; }
    {
        core::EnginePinCheck pin_check;
        std::string pin_error;
        scene::FileStepSnapshot after_save;
        if (!scene::begin_project_read(o.project, after_save, pin_error) || !platform::check_project_engine_pin(o.project, "play", false, pin_check, pin_error)) {
            std::printf("%s\n", pin_error.c_str());
            return 1;
        }
    }
    // batch mode and a machine without a display play offscreen; without a native device a comparison run is skipped
    if (o.window && (platform::batch_mode() || !platform::init() || !platform::has_display())) {
        o.window = false;
        std::printf("no display (or batch mode): playing offscreen\n");
    }
    if ((o.window || o.splash == SplashMode::On) && !o.headless) compile_project_code_beside(o, debug_code.value_or(false));
    else if (!add_project_code(o, debug_code.value_or(false))) return 2;
    std::optional<platform::ScopedTempDir> temporary;  // the capture a comparison needs when no --screenshot keeps it
    if ((!compare_to.empty() || !write_reference.empty()) && o.screenshot.empty()) {
        temporary.emplace("play-shot");
        o.screenshot = temporary->child("shot.png");
    }
    if (!compare_to.empty()) {
        rhi::DeviceDesc dd;
        dd.name = "jage-play-check";
        if (auto dev = rhi::create_device(dd); !dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("skipped: no native graphics device\n"); return kSkipped; }
    }
    Report r;
    if (!o.record_loads.empty()) assets::begin_load_recording();
    o.ends_process = ends_process = g_play_ends_process.load(std::memory_order_relaxed) && o.shader_census;
    const int code = run(o, &r);
    if (!o.record_loads.empty()) {
        const auto paths = assets::end_load_recording();
        if (code == 0 && !build::write_recorded_loads(o.project, paths, o.record_loads, error)) {
            std::printf("%s\n", error.c_str());
            return 1;
        }
    }
    if ((r.code_failed || (code == 2 && r.frames == 0 && !r.failure.empty())) && !o.json) {
        std::printf("%s\n", r.failure.c_str());
        return 2;
    }
    if (o.json) std::printf("%s\n", core::json::write(detail::report_json(r)).c_str());
    else std::printf("played %" PRIu64 " frames (%" PRIu64 " steps, %" PRIu64 " entities, %" PRIu64 " overlapped) on %s at %ux%u, exit %d\n", r.frames, r.steps, r.entities, r.overlapped, r.backend.c_str(), r.width, r.height, code);
    if (!o.json && !r.gpu_pause_line.empty()) std::printf("%s\n", r.gpu_pause_line.c_str());
    if (!o.json && r.async_loads) std::printf("loads: as in play\n");
    if (!o.json && !r.hardware_test.is_null()) std::printf("hardware test recommended %s\n", r.hardware_test.find("recommended")->as_string().c_str());
    if (!o.json && !r.long_frames.is_null()) std::printf("%s\n", r.long_frames.find("verdict")->as_string().c_str());
    if (!o.json && !r.frame_summary_line.empty()) std::printf("%s\n", r.frame_summary_line.c_str());
    if (!o.json && !r.frame_rate_line.empty()) std::printf("%s\n", r.frame_rate_line.c_str());
    if (!o.json && !r.pass_summary_lines.empty()) std::printf("%s", r.pass_summary_lines.c_str());
    if (!o.json && (r.suspends != 0 || r.unannounced_resumes != 0))
        std::printf("suspended %" PRIu64 " times, %" PRIu64 " resumes unannounced, %.3f s away, longest suspend handler %.3f ms, %" PRIu64 " over their bound\n", r.suspends, r.unannounced_resumes,
                    static_cast<double>(r.slept_ns) / 1e9, static_cast<double>(r.suspend_save_ns) / 1e6, r.suspend_overruns);
    if (!o.json && r.streaming.active) {
        const StreamingReport& st = r.streaming;
        const auto summary = o.frame_summary ? st.summary() + ", " : std::string();
        std::printf("streamed world %s: %s%" PRIu64 " activations, %" PRIu64 " deactivations, %" PRIu64 " loads, %" PRIu64 " unloads, %" PRIu64 " failures, stream-late %" PRIu64 ", entry misses %" PRIu64
                    ", %u activated at most; commit max %.3f ms, idle %.2f us mean; uploads %.1f MiB, %.2f MiB at most a frame; footprint peak %.0f MiB; sequence %s\n",
                    st.world.c_str(), summary.c_str(), st.activations, st.deactivations, st.loads, st.unloads, st.failures, st.late, st.entry_misses, st.activated_peak, static_cast<double>(st.commit_max_ns) / 1e6,
                    static_cast<double>(st.idle_mean_ns) / 1e3, static_cast<double>(st.upload_bytes) / 1048576.0, static_cast<double>(st.upload_frame_peak) / 1048576.0,
                    static_cast<double>(st.footprint_peak) / 1048576.0, st.sequence.c_str());
        if (st.proxy_radius > 0)
            std::printf("far ring of %d cells: %u chunks with proxies, %" PRIu64 " proxy loads, %" PRIu64 " late, %" PRIu64 " sets bound, %u drawing at most, proxies' GPU peak %.1f MiB\n", static_cast<int>(st.proxy_radius), st.proxy_chunks,
                        st.proxy_loads, st.proxy_late, st.proxy_sets_bound, st.proxy_shown_peak, static_cast<double>(st.proxy_gpu_peak) / 1048576.0);
    }
    if (!o.json && o.validation) std::printf("validation: the layer on %u devices, %" PRIu64 " messages\n", r.validation_devices, r.validation_messages);
    // with --json the issues are the report's: stdout stays one JSON document
    if (!o.json) for (const std::string& i : r.issues) std::printf("  issue: %s\n", i.c_str());
    if (code != 0) return code;
    if (!write_reference.empty()) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(o.screenshot, bytes) || !platform::write_file(write_reference, bytes)) { std::printf("cannot write %s\n", write_reference.c_str()); return 1; }
        std::printf("wrote %s\n", write_reference.c_str());
    }
    if (!compare_to.empty()) {
        // a backend's own reference beside the shared one (testgame.d3d12.png next to testgame.png) wins when it exists
        const std::string_view ext = platform::extension(compare_to);
        const std::string own = compare_to.substr(0, compare_to.size() - ext.size()) + "." + r.backend + std::string(ext);
        return compare(o.screenshot, platform::exists(own) ? own : compare_to, tolerance);
    }
    if (!o.screenshot.empty() && !temporary.has_value()) std::printf("wrote %s\n", o.screenshot.c_str());
    return 0;
}

int cmd_play(std::span<const std::string_view> args) {
    bool ends_process = false;
    const int code = play(args, ends_process);
    if (ends_process) detail::end_census(code);
    return code;
}

// The probe: a project with a camera and a light played offscreen, pipelined and serial, the frames compared byte for byte.
bool probe_player() {
    {
        // batch mode (--batch-mode, JAGE_BATCH=1) decides before anything is initialised: no fatal box, whatever the run
        const bool before = platform::batch_mode();
        platform::set_batch_mode(true);
        const bool shown = fatal_box_allowed(true);
        platform::set_batch_mode(before);
        if (shown) return false;
    }
    rhi::DeviceDesc dd;
    dd.name = "player-probe";
    {
        // no native device, or a build whose renderer cannot start (cache-only shaders without the entries): nothing to play here
        auto dev = rhi::create_device(dd);
        if (!dev || dev->capabilities().backend == rhi::Backend::Null) return true;
        renderer::Renderer r(*dev);
        std::string reason;
        if (!r.init(reason)) return true;
    }
    platform::ScopedTempDir dir_temp("player-probe");
    const std::string& dir = dir_temp.path();
    std::string error;
    if (!scene::Project::create(dir, "PlayerProbe", error)) return false;
    {
        // the main scene gets a camera clearing to a colour and a light
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!doc.load(platform::join(dir, "scenes/main"), issues)) return false;
        auto json = [](std::string_view text) { Value v; core::json::ParseError e; (void)core::json::parse(text, v, e); return v; };
        scene::Entity& camera = doc.create("Camera", scene::LocalId{});
        camera.components["Camera"] = json(R"({"fov": 60.0, "near_plane": 0.3, "far_plane": 100.0, "clear_flags": "SolidColor", "clear_color": [0.2, 0.45, 0.7, 1.0], "main": true, "post_processing": false})");
        camera.components["Transform"] = json(R"({"position": [0.0, 1.0, 5.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        scene::Entity& light = doc.create("Light", scene::LocalId{});
        light.components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.0})");
        light.components["Transform"] = json(R"({"position": [0.0, 3.0, 0.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
        if (!doc.save(platform::join(dir, "scenes/main"), issues)) return false;
    }
    std::vector<std::uint8_t> frames[2];
    for (int pass = 0; pass < 2; ++pass) {
        Options o;
        o.project = dir;
        o.window = false;
        o.width = 96;
        o.height = 64;
        o.frames = 3;
        o.fixed_hz = 30;
        o.pipelined = pass == 0;
        o.screenshot = platform::join(dir, pass == 0 ? "pipelined.png" : "serial.png");
        Report r;
        if (run(o, &r) != 0 || r.frames != 3 || !platform::read_file(o.screenshot, frames[pass])) return false;
    }
    // the camera's clear colour reached the frame, and the bytes are the same both ways
    assets::Image img;
    if (frames[0] != frames[1] || !assets::decode_image(frames[0], img, error) || img.pixels.size() < 4) return false;
    return img.pixels[2] > 100 && img.pixels[0] < img.pixels[2];
}

#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
std::atomic<int> g_probe_signals{0};
void probe_signal(int) { g_probe_signals.fetch_add(1); }
#endif

// The probe: a run puts back the signal handlers it found and leaves no termination behind, so the next run in the process plays on.
bool probe_player_termination() {
    platform::ScopedTempDir dir_temp("player-term");
    const std::string& dir = dir_temp.path();
    std::string error;
    if (!scene::Project::create(dir, "TerminationProbe", error)) return false;
    const std::string script = platform::join(dir, "terminate.json");
    if (!platform::write_text(script, "[{\"frame\": 3, \"terminate\": true}]")) return false;
#if defined(JAGE_PLATFORM_LACKS_SIGNALS)
    core::emit(core::Severity::Info, "player", "the platform lacks C signals (termination_signals_available false): the probe skips the signal handler round trip");
    const bool restored = !platform::termination_signals_available(), again = restored, signalled = restored;
#else
    (void)std::signal(SIGTERM, &probe_signal);
#endif
    Options first;
    first.project = dir;
    first.headless = true;
    first.window = false;
    first.frames = 40;
    first.fixed_hz = 30;
    first.input = script;
    Report a;
    const int a_code = run(first, &a);
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    const bool restored = std::signal(SIGTERM, &probe_signal) == &probe_signal;
#endif
    Options second = first;
    second.frames = 6;
    second.input.clear();
    Report b;
    const int b_code = run(second, &b);
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    const bool again = std::signal(SIGTERM, &probe_signal) == &probe_signal;
    const bool signalled = std::raise(SIGTERM) == 0 && g_probe_signals.load() == 1;
    (void)std::signal(SIGTERM, SIG_DFL);
#endif
    // the terminate step ended the first run early with exit 0; the count it left did not end the second, which played its six frames
    return a_code == 0 && a.game_quit && a.frames < 40 && restored && b_code == 0 && !b.game_quit && b.frames == 6 && again && signalled;
}

// The probe: an injected suspension reaches the lifecycle listeners once each way and changes neither the steps nor the world of a fixed-rate run.
bool probe_player_suspend() {
    platform::ScopedTempDir dir_temp("player-suspend");
    const std::string& dir = dir_temp.path();
    std::string error;
    if (!scene::Project::create(dir, "SuspendProbe", error)) return false;
    const std::string script = platform::join(dir, "suspend.json");
    if (!platform::write_text(script, "[{\"frame\": 8, \"suspend\": 30}]")) return false;
    struct Heard { int suspending = 0, resumed = 0; std::int64_t slept = 0; } heard;
    add_lifecycle_listener(&heard, [](const platform::SuspendNotice&, void* user) { ++static_cast<Heard*>(user)->suspending; },
                           [](std::int64_t slept, void* user) { static_cast<Heard*>(user)->resumed += 1; static_cast<Heard*>(user)->slept = slept; }, &heard);
    Options o;
    o.project = dir;
    o.headless = true;
    o.window = false;
    o.frames = 20;
    o.fixed_hz = 30;
    Report plain, suspended;
    const int plain_code = run(o, &plain);
    o.input = script;
    const int suspended_code = run(o, &suspended);
    remove_lifecycle_listener(&heard);
    return plain_code == 0 && suspended_code == 0 && heard.suspending == 1 && heard.resumed == 1 && heard.slept == 30'000'000'000LL && suspended.suspends == 1 &&
           suspended.slept_ns == 30'000'000'000LL && suspended.steps == plain.steps && suspended.world_hash == plain.world_hash && suspended.suspend_overruns == 0;
}

// The probe: a close or a signal that arrives while the logos run ends the game through its end step, before the fade ever starts.
bool probe_player_logos() {
    {
        rhi::DeviceDesc dd;
        dd.name = "player-logos-probe";
        auto dev = rhi::create_device(dd);
        if (!dev || dev->capabilities().backend == rhi::Backend::Null) return true;
        renderer::Renderer r(*dev);
        std::string reason;
        if (!r.init(reason)) return true;
    }
    platform::ScopedTempDir dir_temp("player-logos");
    const std::string& dir = dir_temp.path();
    std::string error;
    if (!scene::Project::create(dir, "LogosProbe", error)) return false;
    bool ok = true;
    for (const bool signal : {false, true}) {
        Options o;
        o.project = dir;
        o.window = false;
        o.width = 96;
        o.height = 64;
        o.fixed_hz = 60;
        o.splash = SplashMode::On;
        // the moment the game is ready, before the wait for the logos: the event is there when that wait polls
        o.before_code = [signal](Options&, std::string&) {
            startup::on_mark("splash_released", [signal] {
                if (signal) {
                    platform::request_termination();
                    return;
                }
                platform::Event e;
                e.type = platform::EventType::WindowClose;
                platform::backend::queue_event(e);
            });
            return true;
        };
        Report r;
        const int code = run(o, &r);
        ok = ok && code == 0 && r.splash && r.game_quit && r.released_frame != 0 && r.logos_frame == 0;
    }
    return ok;
}

}  // namespace

void set_play_ends_process() noexcept { g_play_ends_process.store(true, std::memory_order_relaxed); }
}  // namespace jage::player

JAGE_COMMAND("play", "player", "run a project in the player window: renderer, UI, input and its C# or C++ game, captures and reference checks. See [input names](input-names.md) for --input",
             "(<project> | --project <dir>) [--scene <name>] [--assembly <dll>]... [--code <release|debug>] [--wait-for-debugger] [--prepare-jit] [--module <lib>]... [--frames N] [--fixed-hz N] [--async-loads] [--screenshot <png>] [--compare "
             "<png> [--tolerance <mean>]] [--write-reference <png>] [--size WxH] [--fullscreen | --windowed] [--vsync <off|on|0..4>] [--low-dpi] [--dpi-scale N] [--drawable-scale <x>] [--safe-insets <top,right,bottom,left>] [--safe-area <top,right,bottom,left>] [--offscreen] [--host-window <handle>] [--cover-displays] [--headless] [--serial] [--max-speed] [--splash | --no-splash] [--full-splash] [--prewarm | --no-prewarm] [--late-input <on|off>] [--frame-rate-policy <display|adaptive|half>] [--profile <name>] [--platform-family <desktop|mobile|console>] [--tier "
             "<name>] [--change-tier <tier@frame,..>] [--change-key <key=value@frame,..>] [--cut-camera <frame,..>] [--loading-screen <first:last>] [--cover <first:last>] [--render-setting <key>=<value>]... [--set key=value]... [--gc <profile>] [--title <text>] [--role <client|host>] [--input <script.json>] [--native-input] [--audio-device <backend>] [--audio-capture <wav>] [--tts <system|null>] [--record <mp4> [--record-size WxH] [--record-fps N[/D]] [--record-seconds S] [--record-audio] [--record-hud]] [--frame-times <csv>] [--frame-summary] [--long-frames] [--gpu-frame-times] [--net-correction-log] [--present <auto|host|client|<name>>] [--pacing <display|queue-aware>] [--pacing-trace <frames>] [--present-times <csv>] [--stream <world> [--stream-read-delay-ms D] [--spawn-hold <s>]] [--frame-budget-ms <ms>] [--content-origin <url>] [--run-protocol <csv>] [--protocol-interval <seconds>] [--pass-times <csv|->] [--opaque-overdraw] [--zones <json>] [--shader-requests <file>] [--pipeline-list <file>] [--glyph-list <file>] [--record-loads <file>] [--load-detail <coarse|whole>] [--left-out <json>] [--shader-census] [--list-only [--device-table <name|file.json>]] [--forms-only] [--pipeline-ceiling <n>] "
             "[--ar-background <on|off>] [--ar-capture <file> [--ar-capture-images <none|half|full|k|mapping>]] [--ar-focus <auto|fixed>] [--ar-max-exposure-ms <ms>] [--ar-camera-image <WxH>] [--ar-replay <recording>] [--ar-markers <oracle|recorded|library> [--ar-marker-list <json>] [--ar-marker-budget <share>] [--ar-marker-cost <ns>] [--ar-marker-legacy <ms>] [--ar-route <map.json>]] [--target-limits <none|vulkan-core|gles30>] [--device-class <class>] [--capability-off <astc|etc2>]... [--validation] [--development] [-simulate-fatal=<kind>[:<detail>]] [-simulate-fatal-after=<seconds>] [--watch] [--annotate-hotkey <shortcut|none>] [--annotate-dir <dir>] [--startup-report <json>] [--hardware-test [--hardware-test-consent]] [--auto-tier] [--bench-record <json> [--bench-case <name>] [--bench-warmup N]] [--memory <json>] [--log <file>] [--log-level <trace|info|warning|error>] [--fail-on <none|error|warning>] [--json] [-- <game arguments>]",
             &jage::player::cmd_play, Runs,
             {.values = "scene code frames fixed-hz pipeline-ceiling tolerance size vsync late-input dpi-scale drawable-scale safe-insets safe-area host-window frame-rate-policy profile platform-family "
                          "tier change-tier change-key cut-camera loading-screen cover render-setting set gc title role audio-device tts record-size record-fps "
                          "record-seconds present pacing pacing-trace stream stream-read-delay-ms spawn-hold frame-budget-ms protocol-interval load-detail "
                          "ar-background ar-capture-images ar-focus ar-max-exposure-ms ar-camera-image ar-marker-budget ar-marker-cost ar-marker-legacy target-limits "
                          "device-class capability-off annotate-hotkey bench-case bench-warmup log-level fail-on",
              .paths = "project assembly module screenshot compare write-reference input audio-capture record frame-times present-times content-origin run-protocol "
                         "pass-times zones shader-requests pipeline-list glyph-list record-loads left-out device-table ar-capture ar-replay ar-markers ar-marker-list ar-route "
                         "annotate-dir startup-report bench-record memory log",
              .flags = "wait-for-debugger prepare-jit forms-only async-loads fullscreen windowed low-dpi offscreen cover-displays headless serial max-speed splash no-splash full-splash prewarm no-prewarm "
                         "native-input record-audio record-hud frame-summary long-frames gpu-frame-times net-correction-log opaque-overdraw shader-census list-only "
                         "validation development watch hardware-test hardware-test-consent auto-tier json"});
JAGE_COMMAND("serve", "player", "run a project's game headless as a dedicated server: no window, no graphics device, no audio; its zones drain on a termination signal; "
             "--accept-code and --accept-build admit clients of one more game code or engine build beside the server's own (manual 27, \"Protocol version\")",
             "(<project> | --project <dir>) [--scene <name>] [--assembly <dll>]... [--code <release|debug>] [--wait-for-debugger] [--module <lib>]... [--frames N] [--fixed-hz N] [--max-speed] [--profile <name>] [--gc "
             "<profile>] [--input <script.json>] [--frame-times <csv>] [--frame-summary] [--json] [--zones <json>] [--run-protocol <csv>] [--protocol-interval <seconds>] [--startup-report <json>] [--bench-record <json> [--bench-case <name>] [--bench-warmup N]] [--memory <json>] [--log <file>] [--log-level <trace|info|warning|error>] [--fail-on <none|error|warning>] [--accept-code <16 hex>]... [--accept-build <12 hex>]... [--debug] [-- <game arguments>]", &jage::player::cmd_serve, Runs,
             {.values = "scene code frames fixed-hz profile gc protocol-interval bench-case bench-warmup log-level fail-on accept-code accept-build",
              .paths = "project assembly module input frame-times zones run-protocol startup-report bench-record memory log",
              .flags = "wait-for-debugger max-speed frame-summary json debug"});
JAGE_TEST_SCENE_PROBE("player", "player", &jage::player::probe_player);
JAGE_TEST_SCENE_PROBE("player_termination", "player", &jage::player::probe_player_termination);
JAGE_TEST_SCENE_PROBE("player_logos_end", "player", &jage::player::probe_player_logos);
JAGE_TEST_SCENE_PROBE("player_suspend", "player", &jage::player::probe_player_suspend);
