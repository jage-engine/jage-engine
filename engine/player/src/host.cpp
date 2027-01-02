// The player host (manual chapter 26): window, swapchain, renderer, UI canvas, input, the project's boot and the frame pipeline.
#if defined(JAGE_PLAYER_RENDER_TWINS)
#include "jage/sequencer/player.hpp"
#endif
#include "built_in_play.hpp"
#include "display_output.hpp"
#include <bit>
#include "hardware_menu.hpp"
#include "hardware_test.hpp"
#include "input_contacts.hpp"
#include "input_devices.hpp"
#include "lifecycle.hpp"
#include "report_session.hpp"
#include "jage/player/fatal.hpp"
#include "jage/player/game_frame.hpp"
#include "jage/ui/document.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/player/player.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/protocol.hpp"
#include "jage/player/capture.hpp"
#include "jage/player/screensaver.hpp"
#include "jage/player/start_shaders.hpp"
#if JAGE_PLAYER_ANNOTATE_OVERLAY
#include "annotate_overlay.hpp"
#include "annotate_clip.hpp"
#endif
#include "jage/core/version.hpp"
#include "jage/scripting/abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>

#include "capture_readback.hpp"
#include "frame_size.hpp"
#include "options.hpp"
#include "ui_hold.hpp"
#include "render_thread.hpp"
#include "replay_order.hpp"
#include "stop_at_exit.hpp"
#include "replay_pause.hpp"
#include "bench_host.hpp"
#include "ride.hpp"
#include "client_streaming.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/geo/geo.hpp"
#include "frame_rate_policy.hpp"
#include "late_input.hpp"
#include "jage/platform/display_rate.hpp"
#include "frame_snap.hpp"
#include "frame_summary.hpp"
#include "pipeline_identity.hpp"
#include "load_progress.hpp"
#include "stood_frame.hpp"
#include "options.hpp"
#include "splash_stage.hpp"
#include "startup.hpp"
#include "window_size.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/renderer/load_set.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/schema/schema.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/profile_stream.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/version.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/layout.hpp"
#if defined(JAGE_PLAYER_RENDER_TWINS)
#include "jage/video/presentation.hpp"
#endif
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/animation/system.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/step_times.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/memory.hpp"
#include "jage/platform/ios.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/replication/session.hpp"
#include "jage/water/render.hpp"
#include "jage/weather/render.hpp"
#include "jage/ar/ar.hpp"
#include "jage/ar/markers.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ar/route.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/gpu_runs.hpp"
#include "jage/rhi/pipeline_recording.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shaders/target.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/presentation.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/unit_load.hpp"
#include "jage/sim/sim.hpp"
#include "jage/splash/presenter.hpp"
#include "jage/streaming/streamed_world.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::renderer {

// Only one queue owns the storage. The next submission takes it back even without a repeat.
struct PresentationDraws {
    static void repeat(Renderer& r) {
        if (!r.presented_indirect_.empty()) r.exchange_indirect_queue();
    }

    static void begin(Renderer& r, bool repeatable) {
        r.recycle_indirect_queue();
        r.keep_indirect_queue_ = repeatable && !r.indirect_draws_.empty();
    }

    static void end(Renderer& r) {
        if (std::exchange(r.keep_indirect_queue_, false)) r.exchange_indirect_queue();
    }
};

}  // namespace jage::renderer

namespace jage::player {

void detail::set_picture_clock(renderer::RenderSettings& rs, const sim::Simulation& drawn, const sim::Simulation& driver, bool whole) {
    rs.sim_step = drawn.step();
    rs.sim_base_hz = drawn.clock().base_hz;
    rs.sim_alpha = 1;
    rs.time_seconds = driver.elapsed_seconds();
    rs.post_time = renderer::post_time_of(rs.time_seconds);
    if (whole || rs.fixed_frames || driver.capture_framerate() || driver.paused() || driver.held() ||
        drawn.capture_framerate() || drawn.paused() || drawn.held() || drawn.stats().frames == 0) return;
    if (const auto* client = replication::client_of(drawn.world())) {
        const double part = client->drawn_part();
        if (part >= 0) rs.sim_alpha = part;
    } else if (drawn.pace() == sim::Pace::RealTime) {
        rs.sim_alpha = drawn.stats().presentation_alpha;
    }
    rs.time_seconds = renderer::detail::picture_seconds(rs);
}

// A dedicated server's frame: the networked worlds step at their own rate inside it.
constexpr std::int64_t kServerFrameNs = 4'000'000;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Value;

namespace {

// A watched run's step for its frames (manual 04, "Watched runs"), one a second at most.
void frame_step(std::uint64_t frame) {
    static std::atomic<std::int64_t> last{0};
    if (!platform::progress_steps_on()) return;
    const std::int64_t now = platform::monotonic_ns();
    if (now - last.load(std::memory_order_relaxed) < 1'000'000'000) return;
    last.store(now, std::memory_order_relaxed);
    platform::progress_step("frame " + std::to_string(frame));
}

// project.json's "player", "time" and "quality" sections as the host reads them
struct ProjectSettings {
    std::string product;
    std::uint32_t width = 1280, height = 720;
    bool fullscreen = false;
    bool player_vsync_set = false;
    bool run_in_background = true;  // player.run_in_background, off on phones by default: false holds the simulation and the game's sound without focus
    float quit_grace_seconds = 5;  // the time its Ending handlers have
    float suspend_save_seconds = 2;  // the time its Suspending handlers have (build::AppSettings, player.suspend_save_seconds)
    int vsync = -1;  // -1: the platform's setting stays
    float lod_bias = 1;  // lod_bias of the project's quality level
    float mesh_lod_threshold = 1;  // the pixels of error a mesh level may show
    bool keep_screen_on = false;  // player.keep_screen_on, else player.android_kiosk
    bool late_input = false;
    bool back_default = true;     // player.back_default: a Back no consumer took runs the platform's default
    std::string controller_mappings;  // player.controller_mappings: the project's rows, one per line (manual 04, "Controller mappings")
    bool quit_on_system_failure = false;  // player.system_failure "quit": the run ends at the end of the frame a game system threw in
    float drawable_scale = 1;     // player.drawable_scale: iOS draws at this share of the display's pixels per point
    detail::FrameRatePolicy frame_rate_policy = detail::FrameRatePolicy::Display;  // player.frame_rate_policy (manual 26, "Frame-rate policy")
    std::string issue;            // a setting the host does not take, named with what it takes
    std::vector<std::string> assemblies, modules;
};

JAGE_SETTINGS_SECTION_ANY("framework");

ProjectSettings read_settings(const scene::Project& project, std::string_view family = {}) {
    ProjectSettings p;
    p.run_in_background = family != "mobile" && core::platform_descriptor::kName != "android" && core::platform_descriptor::kName != "ios";
    p.product = game_name(project);
    const Value& s = project.settings();
    if (const Value* pl = s.find("player")) {
        if (const Value* v = pl->find("default_width"); v != nullptr && v->is_number() && v->as_int() > 0) p.width = static_cast<std::uint32_t>(v->as_int());
        if (const Value* v = pl->find("default_height"); v != nullptr && v->is_number() && v->as_int() > 0) p.height = static_cast<std::uint32_t>(v->as_int());
        if (const Value* v = pl->find("fullscreen"); v != nullptr) {
            if (v->type() == core::json::Type::Bool) p.fullscreen = v->as_bool();
            else p.issue = "player.fullscreen takes true or false";
        }
        if (const Value* v = pl->find("vsync"); v != nullptr) {
            if (v->is_number() && v->as_int() >= 0 && v->as_int() <= 4 && static_cast<double>(v->as_int()) == v->as_double()) { p.vsync = static_cast<int>(v->as_int()); p.player_vsync_set = true; }
            else p.issue = "player.vsync takes an integer from 0 to 4";
        }
        if (const Value* v = pl->find("run_in_background"); v != nullptr && v->type() == core::json::Type::Bool) p.run_in_background = v->as_bool();
        if (const Value* v = pl->find("android_kiosk"); v != nullptr && v->type() == core::json::Type::Bool) p.keep_screen_on = v->as_bool();
        if (const Value* v = pl->find("keep_screen_on"); v != nullptr && v->type() == core::json::Type::Bool) p.keep_screen_on = v->as_bool();
        if (const Value* v = pl->find("back_default"); v != nullptr && v->type() == core::json::Type::Bool) p.back_default = v->as_bool();
        if (const Value* rows = pl->find("controller_mappings"); rows != nullptr && rows->type() == core::json::Type::Array)
            for (const Value& row : rows->as_array())
                if (row.type() == core::json::Type::String) p.controller_mappings += std::string(row.as_string()) + "\n";
        if (const Value* v = pl->find("system_failure"); v != nullptr && v->type() == core::json::Type::String) p.quit_on_system_failure = v->as_string() == "quit";
        p.issue = detail::project_drawable_scale(pl, p.drawable_scale);
        if (const auto issue = detail::project_late_input(pl, p.late_input); !issue.empty()) p.issue = issue;
        if (const Value* v = pl->find("frame_rate_policy"); v != nullptr && (v->type() != core::json::Type::String || !detail::parse_frame_rate_policy(v->as_string(), p.frame_rate_policy)))
            p.issue = "player.frame_rate_policy takes display, adaptive or half: the run paces at the display's rate";
        if (const Value* v = pl->find("quit_grace_seconds"); v != nullptr && v->is_number() && v->as_double() >= 0) p.quit_grace_seconds = static_cast<float>(std::min(v->as_double(), 600.0));
        for (const char* key : {"assemblies", "modules"})
            if (const Value* list = pl->find(key); list != nullptr && list->type() == core::json::Type::Array)
                for (const Value& f : list->as_array()) {
                    std::string full, error;
                    if (!project.resolved_root()->inside(f.as_string(), full, error)) { p.issue = "player." + std::string(key) + " leaves out an entry: " + error; continue; }
                    (std::string_view(key) == "assemblies" ? p.assemblies : p.modules).push_back(std::move(full));
                }
    }
    // the application settings jage build checks; a project never built may fail them: one Warning, and the bound read on its own or 2 s
    build::AppSettings app;
    if (std::string error; build::read_app_settings(s, project.name(), app, error)) p.suspend_save_seconds = app.suspend_save_seconds;
    else {
        bool set = false;
        std::string own;
        if (!build::read_suspend_save_seconds(s, p.suspend_save_seconds, set, own)) p.suspend_save_seconds = 2;
        core::emit(core::Severity::Warning, "player", "the project's application settings do not read (" + error + "): Suspending handlers have " + std::to_string(p.suspend_save_seconds).substr(0, 4) + " s");
    }
    if (const Value* level = renderer::selected_quality_level(s)) {
        const Value& l = *level;
        if (!p.player_vsync_set) if (const Value* v = l.find("vsync_count"); v != nullptr && v->is_number()) p.vsync = static_cast<int>(v->as_int());
        if (const Value* v = l.find("lod_bias"); v != nullptr && v->is_number()) p.lod_bias = static_cast<float>(v->as_double());
        if (const Value* v = l.find("mesh_lod_threshold"); v != nullptr && v->is_number() && v->as_double() > 0) p.mesh_lod_threshold = static_cast<float>(v->as_double());
    }
    return p;
}

// The game's first hidden steps, and the settle bound for synchronous draws and fade restarts.
constexpr std::uint64_t kSettleSteps = 10, kSettleFrames = 10;
// A frame of play that built something and took longer is a hitch (manual 26, "Builds in play"); the report lists the first builds.
constexpr std::int64_t kPlayHitchNs = 50'000'000;
constexpr std::size_t kMaxPlayBuilt = 64;
// Drawn frames in a row without one of their instances before the player says so.
constexpr int kEmptyDrawFrames = 10;
// The warm-up draws until a frame builds nothing, this many frames at most.
constexpr int kWarmFrames = 8;
// A hold requested by a game without the splash, with its programs already compiled.
constexpr std::uint64_t kBuiltProgramHoldMs = 10'000 * kUiHoldSanitizerScale;
constexpr std::int64_t kProgramsNamedNs = 250'000'000;  // a start that lacks nothing never names a count
constexpr std::int64_t kStoodNs = 250'000'000;          // a frame of a start that took longer is named in the log and the report
constexpr std::size_t kStoodKept = 32;
// How often the wait between two hidden frames looks for something the next one takes.
constexpr std::int64_t kHiddenLookNs = 250'000;
constexpr std::uint64_t kZonesWarmup = 30;  // --zones leaves out the first frames: pipelines and uploads
constexpr std::int64_t kWindowSizeWaitNs = 2'000'000'000;  // the longest wait of the loader for a late surface

bool any_camera(ecs::World& world) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
    return q.entity_count() > 0;
}

bool has_active_screen_camera(ecs::World& world) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const renderer::Camera> cams = v.get_read<renderer::Camera>();
        for (std::uint32_t row = 0; row < v.count; ++row)
            if (v.enabled(row) && cams[row].target_texture.id == 0) return true;
    }
    return false;
}

// A joined client. The one on the picture stays it while it changes its connection: a zone switch draws no other world in between.
bool joined(replication::Session* s, std::uint64_t shown) {
    if (s == nullptr || s->client() == nullptr || s->transport_client() == nullptr) return false;
    const net::ClientState state = s->transport_client()->state();
    return state == net::ClientState::Connected || (state != net::ClientState::Disconnected && shown == s->world().id());
}

ecs::World* joined_world_with_camera(std::uint64_t shown) {
    for (replication::Session* s : replication::sessions())
        if (joined(s, shown) && has_active_screen_camera(s->world())) return &s->world();
    return nullptr;
}

std::mutex g_present_mutex;
ecs::World* g_present_override = nullptr;
ecs::World* (*g_active_host_fn)(const void*, ecs::World*) = nullptr;
const void* g_active_host_ctx = nullptr;
void (*g_active_destroyed_fn)(void*, std::uint64_t) = nullptr;
void* g_active_destroyed_ctx = nullptr;
void (*g_active_ends_fn)(void*, std::uint64_t) = nullptr;
void (*g_active_movies_fn)(void*, double) = nullptr;
std::atomic<std::uint64_t> g_present_generation{1};

void on_present_world_destroyed(ecs::World& w) {
    const std::uint64_t wid = w.id();
    void (*ends)(void*, std::uint64_t) = nullptr;
    void* host = nullptr;
    {
        const std::lock_guard lock(g_present_mutex);
        ends = g_active_ends_fn;
        host = g_active_destroyed_ctx;
        if (g_present_override != nullptr && g_present_override->id() == wid) g_present_override = nullptr;
        if (g_active_destroyed_fn != nullptr) g_active_destroyed_fn(g_active_destroyed_ctx, wid);
    }
    if (ends != nullptr) ends(host, wid);  // outside the lock: the streamed chunks let go of the world
    g_present_generation.fetch_add(1, std::memory_order_release);
}

void abi_present_world(JageWorld* w) { present_world(w != nullptr ? &scripting::world_of(w) : nullptr); }
JageWorld* abi_presented_world() {
    ecs::World* w = presented_world();
    return w != nullptr ? scripting::handle(*w) : nullptr;
}
void fill_present_abi(JageApi& api) {
    api.player_present_world = &abi_present_world;
    api.player_presented_world = &abi_presented_world;
}
const schema::Registration g_present_abi{[] {
    scripting::provide(&fill_present_abi);
    ecs::on_world_destroy(&on_present_world_destroyed);
}};

}  // namespace

// Every program the frame's image can be presented with, their pipelines too; `now` makes them here, else a frame asks and goes on.
static void make_present_program(renderer::Renderer& renderer, const char* entry, r::Format format, renderer::Renderer::Blend blend, bool now) {
    std::string error;
    const renderer::Renderer::PostProgram* program = renderer.fullscreen_program("present.slang", entry, format, 1, blend, error);
    if (program == nullptr) core::emit(core::Severity::Error, "player", "present pass: " + error);
    else if (now) (void)renderer::Renderer::pipeline_of(*program);
    else (void)renderer.program_ready_off_frame(*program);
}
static void make_present_programs(renderer::Renderer& renderer, r::Format format, bool now) {
    for (const char* entry : {"fsPresent", "fsPresentBicubic"}) make_present_program(renderer, entry, format, renderer::Renderer::Blend::None, now);
    for (const char* entry : {"fsPresentOver", "fsPresentBicubicOver"}) make_present_program(renderer, entry, format, renderer::Renderer::Blend::Premultiplied, now);
    renderer.prepare_frame_background(format);
}

// The last passes of every frame, whatever its world holds: a start makes them before its first one.
static void make_last_passes(renderer::Renderer& renderer, r::Format format) {
    make_present_programs(renderer, format, true);
    make_present_program(renderer, "fsTurn", format, renderer::Renderer::Blend::None, true);
    for (const auto filter : {renderer::RenderScaleFilter::Bilinear, renderer::RenderScaleFilter::Bicubic}) renderer.prepare_upscale(filter);
}

void FirstPicture::make(renderer::Renderer& renderer, rhi::Device& device) {
    make_last_passes(renderer, target_format(device));
    renderer.prepare_texture_copies();
    canvases = scripting::bindings::make_ui_canvases(device, target_format(device));
    renderer.make_physical_sky();
}

struct Host::Impl {
    Options options;
    Report report;
    ProjectSettings settings;
    scene::Project project;
    std::string project_folder;
    scene::FileStepSnapshot start_file_step_snap;
    bool had_asset_cache = false;
    RunProtocol protocol;
    enum class State : std::uint8_t { Initial, Window, Loading, Loaded, Logos, Handover, FirstFrame, Game, Ended };
    State startup_state = State::Initial;
    std::int64_t wait_until_ns = 0;  // the native loop's deadline; -1 uses the platform's frame pace
    bool standalone = false;
    bool termination_held = false;
    std::optional<scripting::bindings::RunSettings> settings_before;  // the process's own, back at the run's end
    int termination_wait_before = 0;
    int screen_before = -1;  // keep_screen_on before the run set it; -1 untouched
    bool controller_mappings_set = false;  // the run gave the platform layer its rows
    std::string controller_mappings_before;  // the rows that were set before the run's: back when it ends
    void apply_controller_mappings() {
        if (settings.controller_mappings.empty()) return;
        if (!controller_mappings_set) controller_mappings_before = platform::backend::controller_mappings();
        (void)platform::backend::set_controller_mappings(settings.controller_mappings);
        controller_mappings_set = true;
    }
    bool speech_selected = false;  // --tts null selected the null speech backend for the run
    bool class_chosen = false;            // the start set the process's device class (Android)
    r::DeviceClass android_class = r::DeviceClass::None;  // the class it set
    std::string guard_dir;                // the folder of the start guard's file
    std::atomic<bool> guard_open{false};  // the guard file waits for the first presented frame
    bool class_auto = false;              // the class came from player.android_graphics auto, not by name
    std::string class_driver, failed_dir; // the identity of the class's driver and the folder of graphics-failed.json
    std::atomic<bool> indexed_failure_noted{false};  // a failed program of gl32's form wrote its record
    std::string probe_dir;                // the folder of the facts probes' records
    std::atomic<bool> healthy_vulkan{false}, healthy_gles{false};  // the API's facts probe ran minimal: the first frame counts a healthy start

    // the window and the device
    platform::WindowId window = 0;
    bool owns_platform = false;
    std::unique_ptr<r::Device> own_device;  // the standalone and attached modes'
    r::Device* device = nullptr;            // the device drawn on: the own one, or an embedded host's owner's
    // embedded (manual 26, "The host"): the owner's render gate and window; the host never begins or ends the owner's frame
    bool embedded = false;
    bool embed_waits = false;            // EmbedDesc::waits; an attached host always
    renderer::RendererStart* embed_renderer = nullptr;  // EmbedDesc::renderer, during embed
    std::span<const std::shared_ptr<scene::Document>> embed_persistent;  // EmbedDesc::persistent, during embed
    bool input_pictures = false;         // a step of the input script takes one
    void (*embed_open_frame)(void*) = nullptr;
    void* embed_user = nullptr;
    platform::WindowId embed_window = 0;
    bool project_loaded = false;  // this host loaded the project's settings, and unloads them
    bool settings_reported = false;
    bool embed_playing = false;  // the presented world is a played one: it may stream (manual 26, "Streamed worlds")
    bool picture_waits = false;  // embedded: nobody sees the frames yet
    bool owner_paused = false;
    renderer::MeteredExposure exposure_known;  // embedded: where its exposure begins
    bool exposure_holds = false, exposure_waits = false;  // the target keeps its picture before a metering; the last frame's exposure lacks one
    bool target_blank = false;                 // it kept none, since none was drawn yet
    double exposure_seconds = -1, exposure_since = 0;  // embedded, Edit Mode: the time its exposure adapts over, and when its picture last changed
    double paused_seconds = 0;  // the frames' time under the game's own pause
    // the game stopped its time itself: no owner that steps it and no hold without the focus
    bool pauses_itself() const { return sim != nullptr && sim->paused() && !sim->held() && !owner_paused; }
    std::string embed_document;  // the scene the embedded world was made of
    bool environment_beside = false;  // embedded: a window's frames, none of which waits for a bake's probe or a probe's capture
    bool captures_beside = false;     // the player's own frames, none of which waits for a bake's probe or a probe's capture
    std::atomic<std::uint64_t> stream_thread{0};  // the thread whose frames move the streamed chunks
    std::atomic<std::uint64_t> shown_client_id{0};  // the client world of the last picture
    bool stream_due = false;     // embedded: the played world's streaming starts at the owner's first step_streaming
    std::uint64_t stream_tick = 0;
    std::uint64_t owner_frame_opened = ~std::uint64_t{0};  // the device's frame index when the gate last opened the owner's frame
    std::uint64_t presented_frame = ~std::uint64_t{0};     // the device's frame index of the last present_in_frame
    std::uint64_t picture_asked = 0;                       // the shaders and pipelines asked for up to that frame
    bool picture_unfinished = false;                       // some of them were not made yet
    bool pump_held_warned = false, present_twice_warned = false;
    static inline Impl* services_host = nullptr;  // the host whose renderer, gate and window the services hold (under lock_services)
    std::set<std::string> bound_documents;  // the documents whose assets an embedded host bound, by name
    r::SwapchainHandle swapchain;
    r::Format target_format = r::Format::Unknown;  // the frame image's: player::target_format of the device, or the swapchain image's
    r::Format surface_format = r::Format::Unknown;
    detail::DisplayOutput display_output;
    float frame_headroom = 1.0f;
    r::TextureHandle capture_target;
    detail::CaptureTarget capture_status;
    r::ResourceState capture_state = r::ResourceState::Undefined;
    std::uint32_t turns = 0;  // quarter turns the upright frame takes into the swapchain's image (Android's pre-rotation)
    r::TextureHandle offscreen;  // the target without a window
    r::ResourceState offscreen_state = r::ResourceState::Common;
    std::uint32_t width = 0, height = 0;          // the frame in pixels
    std::uint32_t pending_width = 0, pending_height = 0;  // a resize the next presentation applies
    float scale = 1, pending_scale = 0;           // the frame's pixels per window point: pointer positions arrive in points
    int vsync_applied = 1;
    std::atomic<bool> focused{true};  // written by the window's events, read by the loader's boot
    bool minimized = false, closed = false;
    bool low_memory_pending = false;  // the system ran short of memory since the last frame
    // suspension (manual 26, "Suspend and resume"): parked from a Suspending to its Resumed, the time away taken out of the frame clocks
    bool parked = false, suspend_seen = false;
    bool game_armed = false;          // the game's frames run: its code may run in the suspend handler
    bool suspend_handler_set = false;
    std::int64_t suspend_mono = 0;    // when this suspension reached the host
    std::int64_t frame_away_ns = 0;   // what this frame took out of the clocks
    int resume_frames = 0;            // of the first three frames after a Resumed, those left to count into report.resume_frame_ns
    bool holding_in_background = false;  // inside hold_in_background: its held time is the frame clocks' one correction
    bool real_seen = false;           // a frame gave the simulation its real time (report.shortest_frame_ns)
    std::int64_t first_frame_mono_ns = 0;  // monotonic timestamp of the first game frame
    std::int64_t shown_ns = 0;                    // when the window was shown
    std::uint32_t fit_width = 0, fit_height = 0;  // the size to fit into the work area once the window manager has framed the window
    bool fit_pending = false;
    bool state_noted = false;                     // the log has what the window system gave this start
    bool safe_area_simulated = false;             // --safe-insets set the bindings' screen geometry, cleared at the end

    // the renderer and the frame pipeline
    std::unique_ptr<renderer::Renderer> renderer;
#if defined(JAGE_PLAYER_RENDER_TWINS)
    jage::video::Presentation movies;
#endif
    std::string quality_tier = "high";  // resolved at start (manual 15, "Quality tiers"), then the last change's
    renderer::QualityChange quality_change;  // a tier change without a restart (manual 15, "Changing the tier without a restart")
    std::string change_tier;                 // the tier the change warms
    std::vector<bool> change_done;
    bool screen_started = false, cover_started = false;
    std::size_t cuts_done = 0;  // of options.cut_frames, which are sorted
    renderer::QualityChangeStats change_base;  // the stats at the last request: a record holds its own change's
    std::vector<std::uint8_t> change_list;
    Value keys_over_tier = Value(core::json::Object{});  // registry keys asked over the running tier, the command-line layer
    std::uint64_t quality_live_submitted = 0;            // last QualitySettings::live_request_version() submitted to quality_change
    bool change_from_cli = false;                        // true for --change-tier/--change-key, false for C# Quality.SetTier/Set
    renderer::QualityResolution change_resolution;  // the next --change-tier or --change-key over the same layers as start
    std::uint64_t change_objects = 0;        // compiled_objects at the last commit
    float lod_bias_extra = 0;                // the project's lod_bias in addition to the tier's bias
    float mesh_lod_factor = 1;               // QualitySettings.meshLodThreshold over the tier's threshold
    renderer::RenderSettings render_settings;
    renderer::QualitySettings own_quality;
    renderer::QualitySettings* quality = &own_quality;  // or an embedding owner's, which outlives this host
    std::string previous_shader_profile;
    bool shader_profile_changed = false;
    bool previous_metal_quad_guard = false;
    bool metal_quad_guard_changed = false;
    bool textures_decode = false;  // the device samples no listed texture format: the first pack's blobs decode on the CPU
    std::string texture_formats_listed;  // the listed texture formats, "astc, etc2"
    std::unique_ptr<rg::Graph> graph;
    RenderThread render_thread;
    bool frame_open = false;  // a device frame is open (main thread while the render thread is idle)
    std::uint64_t drawn_world = 0, drawn_update = 0;
    bool camera_checked = false, drew_instance = false;  // the screen camera check ran after the first game frame
    int empty_draws = 0;  // drawn frames in a row that drew none of their instances
    std::atomic<bool> first_frame_marked{false};  // the render thread marked the start's first frame
    std::string pass_csv = "frame,pass,us,beside_us\n";  // --pass-times, written by the render thread
    // --frame-times: per frame the store's counters (frame thread) and the render thread's CPU time and asset bytes
    struct FrameRow { std::uint64_t store_bytes = 0; std::uint32_t entered = 0, left = 0, waiting = 0, carried = 0; bool remade = false, compacted = false; };
    std::vector<FrameRow> frame_rows;
    struct RenderRow { std::uint64_t frame = 0; std::int64_t cpu_ns = 0; std::uint64_t asset_bytes = 0; };
    std::vector<RenderRow> render_rows;  // the render thread's, read once it is idle
    core::ZoneTable zone_table, cpu_table;                    // --zones
    std::uint64_t zones_first = kZonesWarmup;
    bool zones_complete = true;
    // --bench-record or player/play bench scene: one session driven by Host::run, GPU passes on the render thread
    core::BenchSession* bench = nullptr;
    std::optional<std::array<renderer::Renderer::PlantShadow, 4>> bench_plants;
    std::unique_ptr<core::BenchSession> owned_bench;
    bool bench_external = false;
    bool bench_prepared = false;
    bool bench_profiler_attached = false;
    bool bench_first_graph_set = false;
    std::uint64_t bench_first_graph_frame = 0;
    std::uint64_t bench_last_timed_frame = ~std::uint64_t{0};
    std::string bench_input_hash;
    bool memory_captured = false;
    std::unique_ptr<detail::PassTimeSummary> pass_summary;  // --pass-times -: the render thread adds the GPU side, the frame thread the CPU side
    std::int64_t drawable_wait_ns = 0, gate_wait_ns = 0;  // the frame's waits for the swapchain's image and for the render thread
    std::int64_t frame_gate_wait_ns = 0, serial_present_wait_ns = 0;  // accumulated gate/begin_frame and inline serial present waits
    std::atomic<std::int64_t> csv_render_wait_ns{0}, csv_open_ns{0};
    std::string present_csv = "input_ns,present_ns\n";  // --present-times, written by the render thread
    bool time_input = false, previous_late_input = false;
    std::atomic<bool> input_scene_changed{false};
    detail::InputHistory input_history;
    detail::InputPicture input_picture;
    std::vector<detail::PresentRow> present_rows;
    std::array<std::uint32_t, 4> input_size{};
    std::int64_t frame_input_ns = 0;                     // when the frame being presented read its input
    struct DrawnFrame { std::uint64_t graph = ~std::uint64_t{0}, index = 0; bool inactive = false; };
    std::array<DrawnFrame, r::FrameRuns::kReadable + 1> drawn_frames{};
    std::uint64_t pass_frame = 0;
    detail::TimedPasses frame_passes;
    std::vector<detail::TimedPasses> camera_passes;
    std::uint64_t background_native_frames = 0;  // frames whose camera image the present pass drew at the window's size under a scaled scene
    // the frame GPU time's histogram in 0.05 ms steps up to 250 ms, written by the render thread, read after it stopped
    std::array<std::uint32_t, 5000> gpu_frame_hist{};
    // --ar-background: a tap anchors the marker cube on the floor under it; its drift line comes every second (manual 26)
    struct ArMarker {
        ecs::Entity anchor{}, cube{};
        bool pending = false, placed = false;
        ar::Vec2 tap{};
        ar::Vec3 camera_at_tap{};
        std::int64_t next_ns = 0;
    } ar_marker;
    // --ar-capture: the world's AR session streams into a recording from its first running frame to the run's end (manual 26)
    struct ArCaptureRun {
        bool started = false, done = false;
        std::string path;
        std::int64_t start_ns = 0;
    } ar_capture;
    // --ar-markers: the tracker's last counts and the entering-to-delivery latency of the listed markers (manual 26, "AR marker detection")
    struct ArMarkerRun {
        std::unique_ptr<ar::MarkerLatency> latency;
        std::uint64_t last_frame = 0;
        ar::TrackerStats last{};
        bool reported = false;
    } ar_markers;
    // --ar-route: when content first showed, frames shown while not tracking and the localiser's last counts (manual 26, "AR marker detection")
    struct ArRouteRun {
        std::int64_t first_observation_ns = -1, first_content_ns = -1;
        std::uint64_t shown_untracked = 0;
        ar::RouteStats last{};
        bool ran = false, reported = false;
    } ar_route;
    double background_pass_us[2] = {};          // --ar-background: the GPU microseconds of the upload and of the forward passes, summed
    std::uint64_t background_pass_count[2] = {};
    std::atomic<std::int64_t> first_input_ns{-1};

    // the start behind the splash: the splash on the main thread, the game's load on the loader thread
    std::unique_ptr<SplashStage> stage;
    platform::ThreadHandle loader_thread;
    // main thread: from the loader's start to its join the loader owns device, renderer, graph, render_thread, the world and the report;
    // the main thread keeps the window, the stage and the event fields, and the loader reads only `focused` of those
    bool loader_running = false;
    std::atomic<bool> load_done{false}, load_cancel{false};
    std::optional<r::BootReplay> boot_replay;
    bool boot_checks_follow = false;
    std::int64_t load_signal_ns = 0;  // when a signal asked the load to end
    static constexpr std::int64_t kLoadEndNs = 5'000'000'000;
    static constexpr std::int64_t kDebuggerLookNs = 20'000'000;
    // a shipped player's start on the wall clock makes its pipeline list on this thread once play began
    platform::ThreadHandle replay_thread;
    renderer::ReplaySettings replay_settings;
    std::atomic<bool> replay_started{false};
    std::optional<detail::StopAtExit> replay_exit;
    std::atomic<bool> replay_cancel{false};
    detail::ReplayPause replay_pause;
    detail::ReplayOrder replay_order;
    detail::ReplayTier below_tier;  // what the first start's check may lower the picture to
    struct MemoryNote { std::string tier; std::uint32_t width = 0, height = 0; bool dynamic_gi = false, due = false; } memory_note;  // taken at the first frame of play
    static constexpr std::int64_t kReplayStoreNs = 5'000'000'000;  // the replay beside play stores the pipeline cache this often
    bool load_ok = false;
    std::string load_error;
    struct UiWait {
        bool on = false;
        std::uint64_t from_ns = 0, frames = 0;  // the first held frame's time, and the frames held since
    };
    UiWait screen_wait;  // a loading screen in play waiting for UI images or glyphs after its load
    bool screen_held_images = false, screen_held_glyphs = false;
    UiWait release_wait;  // a release waiting for UI images or glyphs
    UiWait program_wait;              // a cover waiting for the programs its frames asked for
    std::uint64_t programs_asked = 0;  // requests up to the last check, including the engine's passes
    bool programs_unfinished = false;  // the frame before drew without some of them
    bool programs_timed_out = false;
    std::optional<std::uint64_t> program_hold_ms;  // only a held start without the splash or a test has a deadline
    std::int64_t program_delay_ns = 0;  // a test's slow program worker
    bool programs_held = false;       // it waits: the frames draw on and the game's time stands
    bool stand_ins_made = false;      // a start that compiles its programs: plain surfaces stand for those in the making
    bool start_programs = false;      // the start's programs are in the making, on as many lanes as while nobody sees the frames
    bool programs_followed = false;   // they were all made
    std::int64_t start_programs_ns = 0;  // the first shown frame that lacked some, 0: none did
    // A cover waiting for the environment its last frames changed: the change it waits for, and its own deadline after the others'
    struct EnvironmentWait {
        bool settled = false, asked = false, set = false;
        std::uint32_t air = 0, change = 0;
        LightTime time;
        std::string lacks;  // what the last held frame waited for
        UiWait wait;
    };
    EnvironmentWait screen_environment, release_environment;
    UiWait first_light_wait;    // without a cover: the first light, from its first frame
    bool without_light = false;  // the frame recorded last shows the clear colour in its place
    bool release_settle = false;  // a release that waited stays one frame more
    bool camera_viewer = false;
    bool ui_release_due = false;  // handed over: the stage shows the splash alone until a frame's UI is whole
    bool screen_was_wanted = false;
    std::uint64_t wait_in_play_frame = 0;  // JAGE_PLAYER_WAIT_IN_PLAY: the frame whose recording waits for the GPU once, a test's fault
    std::uint64_t native_fault_frame = 0;  // JAGE_PLAYER_NATIVE_FAULT: the game frame that faults natively, a test's fault
    bool wait_at_prefab = false;           // JAGE_PLAYER_WAIT_AT_PREFAB: the upload step that shows play's first async prefab waits for the GPU once
    std::uint64_t recording_frame = 0;     // the frame being recorded, on the thread that records
    std::uint32_t readback_waits = 0;      // the recorded frame's waits for its own readbacks (read_back), counted apart in play_readback_waits
    std::atomic<bool> gate_waited{false};  // a gate call found the render thread busy since the frame's simulation began
    std::set<std::string> bound_scenes;
    renderer::DrawBindings* boot_draws = nullptr;  // while the game boots: what its scenes bound and what they miss

    // the loading screen (manual 26, "Loading screen"): the loader's steps, the bar, and what the first shown frames cost
    LoadProgress progress{&r::compiled_objects};
    double bar_shown = 0;  // the bar of the start's loading screen, which never goes back
    std::uint64_t objects_seen = 0, objects_at_fade = 0;  // rhi::compiled_objects at the game frame before and when the fade began
    bool start_finished = false, late_counted = false, play_was = false;
    bool list_written = false;        // this start's pipeline list is in the user cache
    std::once_flag list_key_once;
    std::string local_list;
    bool audio_held = false;          // the game's audio waits for the fade
    bool opaque_was = false;          // the frame before was under the opaque splash or loading screen
    bool hidden = false;              // the game's frames run under the splash's own frames, nothing of them shown
    bool hidden_built = false, hidden_wait = false;  // the last of them built something; the loop's next wait is theirs
    bool unshown = false;             // the frame drew nothing into the window (no surface, no image): the loop waits
    bool surface_was_lost = false;    // the window's surface went once, so a new swapchain is its return
    assets::GlyphUserList user_glyphs;    // the per-user glyph list read at load, written with this start's glyphs at exit
    bool glyph_clock_wall = false;        // glyphs and fallback faces on background jobs (the wall-clock player)
    bool held_start = false;              // without the splash, the game holds its start (Application.HoldSplash): loading frames
    bool held_frame = false;              // this frame was such a loading frame: no frame of play, not in the frame summary
    bool first_shown_taken = false;       // the first frame somebody sees was counted
    ui::GlyphStats play_glyph_base;       // the UI's glyph counters when play began
    assets::MipBuildStats play_mips_base;  // choke-point mip build counts when play began
    std::uint64_t play_rebound_base = 0;   // the renderer's missed-asset rebinds when play began
    std::uint64_t play_worker_base = 0;    // the jobs handed to the renderer's pipeline worker when play began
    std::uint64_t play_awaited_base = 0;   // the renderer's awaited asset ids when play began
    std::uint64_t play_ahead_base = 0;     // the streamer's bytes bound ahead when play began
    renderer::TextureStore::DerivedStats play_derived_base;  // texture store derived counters when play began
    float hold_clear[3] = {};             // the clear colour under a hold without the splash: the project's splash background
    bool settled = false;             // a hidden frame followed one that ran the game and built nothing
    std::uint64_t steps_hidden = 0, steps_seen = 0;  // steps run hidden since the start or a scene load's hold; the step at the frame before
    std::uint64_t frames_after_steps = 0;  // hidden frames since the kSettleSteps-th step or the last hold
    bool hold_was = false;            // the hidden frame before was held
    bool feeding = false;             // this hidden frame is fed one fixed step, unpaced
    bool fade_held = false;           // a scene load in the start's fade holds the cover again
    bool restart_pending = false;     // the held fade was let go in the frame before
    std::uint64_t fade_in_frames = 0, fade_quiet = 0;  // frames of the held fade since its load was in; of them in a row that built nothing
    bool prepared = false;            // the game is ready: its updates wait for the logos' end
    std::uint64_t pictures_at_load = 0;  // the splash's pictures when its thread took over
    std::int64_t last_real_ns = 0;    // the last frame's real time step
    std::uint64_t steps_untimed = 0;  // --frame-summary: the steps of the frames since the last timed one
    detail::FrameRatePolicy rate_policy = detail::FrameRatePolicy::Display;
    detail::AdaptiveRate adaptive;   // the adaptive policy's state, fed by display-paced active frames
    int base_vsync = 1;              // the vsync count of the full rate
    std::int64_t full_period_ns = 0;  // the display's period at the full rate, as the paced frames last saw it
    std::int64_t last_work_ns = 0;    // the frame before's frame-thread work: start to hand-over, less the waits for the render thread and the drawable
    bool frame_inactive = false;      // this frame ran while the app was not active (no focus: iOS between resign and become active, the hold)
    bool inactive_untimed = false;    // --frame-summary: an inactive frame since the last timed one
    std::int64_t snap_remainder_ns = 0;  // what display-paced frames measured beyond their whole periods (detail::snap_frame_time)
    std::int64_t paced_period_ns = 0;    // --frame-summary: the display's period while it paced the frames
    bool first_shown = false;            // --frame-summary: the pipelines made from here on are counted
    r::CompileStats at_first_shown;
    bool issues_taken = false;        // the stage's issues are in the report
    int frame_class = 0;  // the frame presented last: 1 in the fade, 2 in the second after it
    std::map<std::string, std::uint64_t> frame_built;  // what the start's journal took since the last frame began, by kind
    std::int64_t start_draw_wait_ns = 0, start_card_wait_ns = 0;  // since then: the gate's waits for the recording before and for the card
    std::uint64_t frame_made_itself = 0, start_waits_seen = 0;    // since then: programs of a frame's thread; the process's waits for loading before it
    bool playing = false;  // the start is through: the frames are play's (manual 26, "Builds in play")
    std::uint64_t play_ui_images_base = 0;  // UiImageStats::images_uploaded when play began
    std::uint64_t play_objects_seen = 0;
    std::vector<LateObject> play_pending;  // what the frame presented last built
    std::uint64_t play_pending_objects = 0;
    std::int64_t fade_end_ns = 0;
    std::set<std::string> intended_streaming;
    bool late_closed = false;
    std::uint64_t fade_end_frame = 0;

    // the input script: steps by frame, and a screenshot it asked for that waits for its frame's capture
    struct Step {
        std::uint64_t frame = 0;
        std::string kind, value;
        float x = 0, y = 0;
        std::uint32_t fps = 30, fps_den = 1;
        bool audio = false, hud = true;
        std::int64_t slept_ns = 0;  // a suspend step's
        platform::MouseButton button = platform::MouseButton::Left;
    };
    std::vector<Step> steps;
    ContactScript contacts;
    KeyScript keys;
    GamepadScript gamepads;
    bool hardware_class_disabled = false;
    bool pinned_by_script = false;
    std::size_t next_step = 0;
    // the script's camera keys: the first camera flies through them, linearly between two keys (manual 26, "Input scripts")
    struct CameraKey {
        std::uint64_t frame = 0;
        double x = 0, y = 0, z = 0, yaw = 0, pitch = 0;
    };
    std::vector<CameraKey> camera_keys;
    ecs::Entity flown{};
    std::uint64_t flown_world_id = 0;
    ecs::World* frame_world = nullptr;
    std::uint64_t frame_world_id = 0;
    std::uint64_t frame_present_gen = 0;
    std::uint64_t composed_world_id = 0;
    std::vector<std::uint64_t> destroyed_worlds;  // queued under g_present_mutex from any thread, drained on the main thread
    bool warned_missing_present = false;
    GameFrame game_frame;
    std::unique_ptr<ClientStreaming> client_stream;
    std::vector<WorldChunks> unstreamed;
    std::uint64_t named_world = 0;       // the World whose streamed world was told before its stream began
    std::unique_ptr<renderer::StreamedAssets> prefab_assets;
    // ended streams, freed by the frame that finds their reads and jobs ended
    std::vector<std::unique_ptr<ClientStreaming>> closing_streams;
    std::vector<std::unique_ptr<renderer::StreamedAssets>> closing_assets;
    renderer::StreamedAssets* streamer_bound = nullptr;
    bool world_loading = false;          // a standalone run's streamed world is not in yet: its frames hold the simulation and count as none of the run's
    bool loading_seen = false;           // the frame before was one of them
    std::int64_t loading_longest_ns = 0, loading_render_longest_ns = 0;
    bool stencil_pending = false;  // the project's stencil scan has not answered yet
    bool stencil_scans = false;    // this player's start began it
    std::shared_ptr<renderer::FlippedScan> flipped_scan;  // the project's, not taken yet
    bool world_drawn = false;      // the last frame drew a world through a camera
    bool world_drew = false;       // the same since the list's thread was last told what it stands back for (tell_replay)
    bool made_ahead = false;       // mark_made_ahead has marked it
    std::vector<std::pair<platform::MouseButton, std::uint64_t>> mouse_ups;
    float script_x = 0, script_y = 0;  // where the script's pointer stands, in window points
    std::vector<std::string> pending_shots;
    jobs::Counter shots_written;  // the screenshot jobs still encoding or writing

    // the capture of a presented frame
    bool capture_requested = false, capture_ready = false;
    bool frame_pictures_taken = false, frame_record_due = false, frame_record_hud = false;  // the recording's slot of this frame, taken before its update
    std::int64_t frame_record_pts = 0;
    bool splash_shot = false;          // this hidden frame was asked for a picture: the splash's own
    bool capture_of_splash = false;    // the picture in capture_pixels is one
    std::vector<std::uint8_t> capture_pixels;
    std::uint32_t capture_width = 0, capture_height = 0;
    r::BufferHandle readback;
    std::uint64_t readback_size = 0;

    // asynchronous read-backs in play (Screen.Capture, Images.CaptureScreen, Capture.TakePhoto; manual 26)
    static constexpr std::size_t kMaxPendingCaptures = 4;
    static constexpr std::size_t kMaxDeferredPhotos = 8;
    struct ReadbackBuffer {
        r::BufferHandle handle;
        std::uint64_t size = 0;
    };
    struct AsyncReadback {
        r::TextureHandle source;
        r::ResourceState state = r::ResourceState::Common;
        std::uint32_t width = 0, height = 0, turns = 0;
        r::Format format = r::Format::RGBA8Unorm;
        ReadbackBuffer buffer;
        detail::CaptureReadback capture;
        r::CommandList* cmd = nullptr;
        std::uint64_t fence = 0;
        std::uint64_t gpu_errors_at_submit = 0;
        std::uint64_t screen_batch = 0;
        std::int64_t clip_stamp = -1;
        std::vector<capture::PhotoRequest> photos;
        bool failed = false;
    };
    std::vector<AsyncReadback> frame_async_readbacks;  // prepared on main thread for this frame, submitted on render thread
    std::vector<AsyncReadback> async_readbacks;        // in-flight on GPU, polled non-blocking in capture_begin()
    std::vector<ReadbackBuffer> free_readbacks;        // recycled Readback buffers (bounded by kMaxPendingCaptures)
    std::vector<capture::PhotoRequest> queued_photos;  // waiting for a free async readback slot (bounded by kMaxDeferredPhotos)
    std::uint64_t seen_refused_submits = 0;
    r::TextureHandle composite;  // the frame without the screen panels, for a capture without them
    r::ResourceState composite_state = r::ResourceState::Undefined;
    r::SwapchainHandle record_swapchain;  // on the encoder's surface
    struct RecordingClock {
        std::int64_t now = 0, last_host = -1;
        std::uint64_t frames = 0;
        std::uint32_t hz = 0;

        std::int64_t frame(std::int64_t host, std::uint32_t rate) {
            if (rate != hz) { hz = rate; frames = 0; }
            // Keep the last host sample even at a capture rate so clearing it adds only one host interval.
            if (last_host >= 0) now += hz ? sim::nth_frame_ns(++frames, hz) : host - last_host;
            else if (!hz) now = host;
            last_host = host;
            return now;
        }
    } record_clock;
    // A stopped recording's encoder finishing its file on its own thread, with the swapchain on its surface.
    struct Finishing {
        std::unique_ptr<capture::Encoder> encoder;
        r::Device* owner = nullptr;
        r::SwapchainHandle swapchain;
        std::string path, error;
        capture::Status status = capture::Status::Ok;
        std::atomic<bool> done{false};
        platform::ThreadHandle thread;
        bool threaded = false;
    };
    std::unique_ptr<Finishing> finishing;
    std::uint32_t tap_rate = 0, tap_channels = 0;  // the mixer's output a recording with sound takes
    bool tap_offline = false;
    audio::Fold tap_fold{};                        // onto the encoders' stereo pair
    audio::dsp::Limiter tap_limiter{};
    std::vector<float> tap_pair;
    bool record_requested = false;  // --record asked the service

    // the game: owned standalone, the editor session's when attached
    std::unique_ptr<ecs::World> own_world;
    std::unique_ptr<sim::Simulation> own_sim;
    std::unique_ptr<assets::Database> own_assets;  // standalone run's asset database, indexed once at boot and bound to the services
    struct WatchedParticle { std::uint64_t size = 0; std::int64_t modified_ns = 0; core::ContentHash hash{}; };
    std::unordered_map<std::uint64_t, WatchedParticle> watched_particles;
    std::unique_ptr<assets::DerivationCache::PinScope> derivation_hold;  // holds cache/derived against eviction while playing
    std::unique_ptr<assets::DerivationCache::PlayHold> embedded_hold;     // the same of an embedded host, whose frames wait for no lock file
    std::unique_ptr<assets::DerivationCache::UseSession> derivation_use;  // a run of its own lists what it uses there, an attached host's owner does
    bool assets_bound_by_host = false;
    // the host's own database opens on a thread of its own beside the device and the renderer: its index is as long as the game's content
    std::shared_ptr<const renderer::ProjectShaders> early_shaders;
    std::unique_ptr<assets::Database> early_assets;
    platform::ThreadHandle early_assets_thread;
    bool early_assets_started = false;
    bool early_assets_opened = false;
    std::string derivation_kind;
    std::uint64_t asset_lists_before = 0;  // assets::asset_lists_read at the start
    std::optional<assets::ListsHold> lists_hold;  // until the first game frame: many of a start's readers close before the next one comes
    platform::ThreadHandle code_thread;
    bool code_started = false, code_ok = true;
    bool code_read = false;                       // the game's assemblies are read ahead of their load
    std::vector<std::string> code_to_enter;       // of them those whose module initialisers run before their methods compile
    std::vector<std::string> code_assemblies;
    std::optional<renderer::ShaderCensus> census_read;
    std::string code_error;
    bool pre_bound_project = false;
    bool unbuilt_native_prepared = false;
    std::vector<std::string> unbuilt_package_modules;
    std::vector<std::string> prepared_gate_assemblies;
    std::vector<std::string> prepared_gate_modules;
    // what a device opened beside the start reported, from its opening thread
    bool audio_opened_beside = false;
    std::optional<capture::RecordingDesc> held_recording;
    std::mutex opened_audio_mutex;
    std::string opened_audio, opened_audio_error;
    bool settle_queued = false;                  // the job that marks verified sources in the index after the first frame
    std::unique_ptr<jobs::Counter> settle_done;
    std::unique_ptr<scripting::ScriptHost> scripts;
    ecs::World* world = nullptr;
    sim::Simulation* sim = nullptr;
    std::int64_t last_frame_ns = 0, start_ns = 0;
    std::int64_t host_clock_ns = -1;  // a fixed-rate run's frame clock, which the networked worlds follow
    std::uint64_t fixed_frames = 0;   // the frames of a fixed-rate run
    bool audio_attached = false;
    bool gpu_frame_requested = false;
    bool gpu_frame_collected = false;
    bool sky_beside = false;  // a changed physical sky builds beside the frames
    std::uint64_t last_gpu_frame_ns = 0;  // the newest frame GPU span the graph resolved
    bool annotate_timing_active = false;
    bool annotate_capturing = false;
    bool annotate_service_bound = false;
    bool annotate_pending_open = false;
    std::function<void(const std::string&)> on_annotate_saved;
    std::unique_ptr<hardware::Menu> hardware_menu;
    std::unique_ptr<hardware::Flight> hardware_flight;
    ecs::Entity hardware_source{};
    std::string hardware_original;
    build::HardwareTestSettings hardware_settings;
    std::unique_ptr<hardware::FirstStart> first_start;
    std::uint64_t first_start_version = 0;
    std::uint64_t first_start_pixels = 0;  // the picture this run judged
    double first_start_before = 0;         // a machine lowered at an earlier start: its time then, until this run has compared
    renderer::QualitySettings::Advice first_start_began;  // what the last start left
    bool first_start_lowered = false;                     // a check of this run lowered the picture
    // What says that nothing was made or loaded for a frame and its window stood: none of it differs from the frame before (calm_frame).
    struct FrameState {
        std::uint64_t objects = 0, asked = 0, unfinished = 0, uploads = 0;
        std::uint32_t width = 0, height = 0;
        bool operator==(const FrameState&) const = default;
    };
    std::optional<FrameState> frame_state;
    std::uint64_t hardware_world = 0;
    std::uint32_t hardware_scene = 0;
    bool recapture_view_ready = false;
    renderer::ExtractedCamera recapture_view{};
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    annotate::HotkeySpec annotate_hotkey{};
    std::unique_ptr<annotate::Overlay> annotate_overlay;
    std::unique_ptr<annotate::ClipRing> annotate_clips;
    std::unique_ptr<annotate::DraftCopy> annotate_copy;
    std::string annotate_copy_error;  // why there is none
    bool annotate_moved = false;  // the game went on since the draft's picture was taken
    bool annotate_prev_audio_paused = false;
    bool annotate_was_recording = false;
#endif

    [[nodiscard]] bool annotate_is_open() const noexcept {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        return annotate_overlay && annotate_overlay->open();
#else
        return false;
#endif
    }

    explicit Impl(Options o) : options(std::move(o)) {}
    ~Impl() { shutdown(); }

    static void gate_fn(void* user) { static_cast<Impl*>(user)->gate(); }
    // The window the services bind: the own one, or an embedded host's owner's.
    [[nodiscard]] platform::WindowId services_window() const noexcept { return embedded ? embed_window : window; }
    // A presentation that draws nothing ends the frame the gate opened; an embedded host leaves the owner's open.
    void drop_frame() {
        if (!embedded) device->end_frame();
        frame_open = false;
    }

    // The render gate of the services and of every presentation: the last frame's recording finished, a device frame open.
    void gate(bool after_simulation = false) {
        if (render_thread.on_thread() || !device) return;
        std::optional<core::ScopedZone> zone;
        if (after_simulation) zone.emplace("player.gate", "player");
        const auto lock = scripting::bindings::lock_services();
        // a recording ends the frame it was handed; frame_open is the main thread's only once the render thread is idle
        const bool recording_busy = render_thread.busy();
        if (!after_simulation && (recording_busy || !frame_open)) zone.emplace("player.early-gate", "player");
        std::optional<core::ZoneSequence> part;
        if (zone) part.emplace("wait-render", "player");
        const std::int64_t wait_start = platform::monotonic_ns();
        if (recording_busy) gate_waited.store(true, std::memory_order_relaxed);
        render_thread.wait();
        if (part) part->next("open-frame");
        const bool measure = !options.frame_times.empty();
        const bool opening = !frame_open;
        const std::int64_t worker_done = platform::monotonic_ns();
        open_gated_frame();
        const std::int64_t opened = platform::monotonic_ns();
        frame_gate_wait_ns += opened - wait_start;
        start_draw_wait_ns += worker_done - wait_start;
        start_card_wait_ns += opened - worker_done;
        if (measure) {
            csv_render_wait_ns.fetch_add(worker_done - wait_start, std::memory_order_relaxed);
            if (opening) csv_open_ns.fetch_add(opened - worker_done, std::memory_order_relaxed);
        }
        if (part) part->next("apply-staged");
        scripting::bindings::apply_staged_draws();
    }
    void open_gated_frame() {
        if (embedded) {
            // the owner keeps its frame open until it ends it; its gate is asked each time, except inside a frame of the host's own
            if (frame_open) return;
            if (graph) {
                const bool report_want = gpu_frame_requested || core::profiler_consumers() != 0;
                const bool timer_want = report_want || annotate_timing_active;
                graph->set_frame_timer(timer_want);
                if (report_want) gpu_frame_collected = true;
                if (!timer_want) { last_gpu_frame_ns = 0; scripting::bindings::set_frame_gpu_ns(0); }
            }
            embed_open_frame(embed_user);
            owner_frame_opened = device->frame_index();
            return;
        }
        if (!frame_open) {
            if (graph) {
                const bool report_want = gpu_frame_requested || core::profiler_consumers() != 0;
                const bool timer_want = report_want || annotate_timing_active;
                graph->set_frame_timer(timer_want || input_picture != nullptr);
                if (report_want) gpu_frame_collected = true;
                if (!timer_want) { last_gpu_frame_ns = 0; scripting::bindings::set_frame_gpu_ns(0); }
            }
            auto* sample = options.long_frames ? core::LongFrames::current() : nullptr;
            const auto card_start = sample ? platform::monotonic_ns() - platform::thread_cpu_ns() : 0;
            device->begin_frame();
            if (sample && device->frame_stats().pacing_waits)
                sample->gpu += std::max<std::int64_t>(0, platform::monotonic_ns() - platform::thread_cpu_ns() - card_start);
            frame_open = true;
        }
    }

    // Main thread: the window, hidden until its first frame and filled with `background` until then; without one the frame's size.
    bool open_window(std::string& error, const float* background = nullptr) {
        if (options.headless) options.window = false;
        if (options.headless && options.server) return true;
        if (platform::batch_mode()) options.window = false;  // batch mode opens no windows
        if (options.window) {
            if (!platform::init() || !platform::has_display()) { error = "no display to open the game window on (run with --offscreen)"; return false; }
            owns_platform = standalone;
            platform::WindowDesc wd;
            wd.title = options.title.empty() ? settings.product : options.title;
            wd.width = options.width != 0 ? options.width : settings.width;
            wd.height = options.height != 0 ? options.height : settings.height;
            wd.visible = false;  // shown with the first frame
            wd.high_dpi = options.high_dpi;
            wd.drawable_scale = detail::run_drawable_scale(options, settings.drawable_scale);
            report.drawable_scale = wd.drawable_scale;
            if (background != nullptr) std::copy(background, background + 3, wd.background);
            wd.click_through = true;
            wd.host = options.host_window;
            wd.cover_displays = options.cover_displays;
            window = platform::create_window(wd);
            if (window == 0) { error = "the game window did not open"; return false; }
            platform::set_surface_lost_handler(&Impl::surface_lost_fn, this);
            fit_width = wd.width;
            fit_height = wd.height;
            if (standalone && !scripting::bindings::prepare_game_window(project_folder, window, fit_width, fit_height, error)) return false;
            if (standalone && !report.fullscreen && detail::fits_work_area(options)) fit_pending = !platform::fit_to_work_area(window, fit_width, fit_height, true);
            startup::mark("window_created");
            report.windowed = true;
            platform::framebuffer_size(window, width, height);
            scale = platform::dpi_scale(window);
        } else {
            // no window: the size in points times the scale a display would have, so its pointer path runs without one
            scale = options.dpi_scale > 0 ? options.dpi_scale : 1.0f;
            width = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(options.width != 0 ? options.width : settings.width) * scale)));
            height = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(options.height != 0 ? options.height : settings.height) * scale)));
            report.drawable_scale = detail::run_drawable_scale(options, settings.drawable_scale);
            note_drawable(width, height, scale, false);
        }
        return true;
    }

    static void surface_lost_fn(platform::WindowId id, void* user) { static_cast<Impl*>(user)->surface_lost(id); }
    // The system takes the window's surface (Android's TERM_WINDOW), on the main thread while it is still valid: every swapchain on it
    // goes. It may arrive inside any pump of this thread, the waits for the splash's thread among them.
    void surface_lost(platform::WindowId id) {
        if (id != window || window == 0) return;
        if (stage) stage->surface_lost();
        surface_was_lost = true;
        // the loader owns the game's device and render thread until its join, and no swapchain of that device exists yet
        if (loader_running) return;
        render_thread.wait();
        if (device && swapchain.valid()) {
            device->wait_idle();
            device->destroy_swapchain(swapchain);
            swapchain = {};
        }
        core::emit(core::Severity::Info, "player", "the window's surface is gone: no frame until it is back");
    }

    // The window's swapchain on the game's device; main thread.
    bool open_swapchain(std::string& error) {
        r::SwapchainDesc sd;
        sd.surface = platform::native_surface(window);
        sd.output = render_settings.output_mode;
        sd.width = width;
        sd.height = height;
        sd.format = player::target_format(*device);
        sd.vsync_count = static_cast<std::uint32_t>(std::max(0, platform::vsync_count()));
        vsync_applied = platform::vsync_count();
        swapchain = device->create_swapchain(sd);
        if (!swapchain.valid() && sd.output != r::OutputMode::SDR) {
            auto fallback = sd;
            fallback.output = r::OutputMode::SDR;
            swapchain = device->create_swapchain(fallback);
        }
        if (!swapchain.valid()) { error = "the swapchain of the game window did not open"; return false; }
        display_output.opened(*device, swapchain, sd.output);
        if (display_output.current.active != sd.output) core::emit(core::Severity::Warning, "player", "HDR output unavailable on this display, using SDR");
        return true;
    }

    // The device, the renderer and the services' bindings; the loader thread's behind the splash, which holds the window until the handover.
    static std::string resolve_budget_tier(const Value& settings, std::string_view tier) {
        if (const auto row = detail::memory_budget_tier(tier); !row.empty()) return std::string(row);
        if (const Value* q = settings.find("quality")) {
            if (const Value* ts = q->find("tiers")) {
                if (const Value* block = ts->find(tier)) {
                    if (const Value* base = block->find("base"); base != nullptr && base->type() == core::json::Type::String) {
                        const auto row = detail::memory_budget_tier(base->as_string());
                        if (!row.empty()) return std::string(row);
                    }
                }
            }
        }
        return "high";
    }

    static void record_memory_counters(core::Nanoseconds) noexcept {
        JAGE_PROFILE_ZONE("player.profile.counters", "player");
        core::profile_memory_counters();
    }

    static void emit_memory_counters(std::uint64_t frame_num) noexcept {
        if (core::profiler_consumers() == 0 || frame_num == 0 || frame_num % 60 != 0) return;
        if (core::profile_stream_active()) platform::request_memory_sample(platform::MemorySample::Counters, core::now(), record_memory_counters);
        else record_memory_counters(0);
    }

    bool open_device(std::string& error, bool at_boot = false) {
        JAGE_PROFILE_ZONE("player.device", "player");
        if (options.hardware_test && (options.server || options.headless)) {
            error = "hardware test requires a graphics device";
            return false;
        }
        const Value* profile_settings = nullptr;
        for (const scene::Profile& p : project.profiles()) if (p.name == options.profile) profile_settings = &p.settings;
        const std::vector<std::string> tiers = renderer::quality_tier_names(project.settings(), profile_settings);
        quality_tier = renderer::resolve_quality_tier(project.settings(), profile_settings, options.profile, options.family, options.tier).name;
        {
            const ui::ImageCopyLimits limits = scripting::bindings::ui_image_copy_limits();
            report.ui_image_copy_bytes_per_frame = limits.copy_bytes_per_frame;
            report.ui_image_staging_bytes = limits.staging_bytes;
        }
        if (std::find(tiers.begin(), tiers.end(), quality_tier) == tiers.end()) {
            error = "--tier " + quality_tier + " is not a tier of this profile:";
            for (const std::string& t : tiers) error += " " + t;
            report.option_refused = true;
            return false;
        }
        report.quality_tier = quality_tier;
        report.quality_tier_base = resolve_budget_tier(project.settings(), quality_tier);
        if (std::string at; platform::get_fault_switch("JAGE_PLAYER_NATIVE_FAULT", at)) native_fault_frame = std::strtoull(at.c_str(), nullptr, 10);
        if (options.headless) {
            options.window = false;
            report.backend = "none";
            platform::set_input_needs_focus(0, true);
            scripting::bindings::bind_window(0, width, height, scale);
            simulate_safe_area();
            return true;
        }
        if (embedded) return finish_device(profile_settings, error);
        r::DeviceDesc dd;
        dd.name = "jage-player";
        dd.validation = options.validation;
        if (!options.backend.empty()) {
            r::Backend b = r::Backend::Null;
            if (!r::parse_backend(options.backend, b)) { error = "unknown backend " + options.backend; return false; }
            dd.backend = b;
            dd.prefer_native = false;
        }
        // an Android device offers what its pack was censused for: every Vulkan device's, or OpenGL ES 3.0's with gl30's forms
        if constexpr (core::platform_descriptor::kName == "android") dd.target_limits = r::is_gl_class(android_class) || dd.backend == r::Backend::Gles ? r::TargetLimits::Gles30 : r::TargetLimits::VulkanCore;
        if (!options.target_limits.empty()) (void)r::parse_target_limits(options.target_limits, dd.target_limits);
        if (!options.device_class.empty() && !class_chosen) (void)r::parse_device_class(options.device_class, dd.device_class);
        dd.capabilities_off.insert(dd.capabilities_off.end(), options.capabilities_off.begin(), options.capabilities_off.end());
        // only a census run may leave pipelines unmade: jage build names what the engine's package and this build's census proved
        std::string proven;
        if (options.shader_census && platform::get_env("JAGE_PROVEN_PIPELINES", proven)) dd.proven_pipelines = proven;
        r::DeviceTable table;
        if (!options.device_table.empty()) {
            if (!r::census_device_table(options.device_table, table, error)) { error = "--device-table: " + error; return false; }
            dd.table = &table;
            dd.backend = r::Backend::Null;
            dd.prefer_native = false;
        }
        own_device = r::create_device(dd);
        device = own_device.get();
        if (!device || device->capabilities().backend == r::Backend::Null) {
            error = r::no_native_device_message();
            report.device_refusal = r::device_refusal();  // on the thread that asked for the device
            return false;
        }
        report.backend = std::string(r::backend_name(device->capabilities().backend));
        surface_format = target_format = player::target_format(*device);
        startup::mark("device_created");
        assets::set_active_texture_table("");  // a process that played another client before starts from the default table
        if (!options.manifest.empty() && core::platform_descriptor::kName != "ios" && (core::platform_descriptor::kName == "android" || options.family == "mobile")) {
            assets::TexturePacks packs;
            if (!assets::read_texture_packs(project.settings(), packs, error)) return false;
            if (!options.present_texture_formats.empty()) {
                std::vector<std::string> present;
                for (const std::string& f : packs.formats)
                    if (std::find(options.present_texture_formats.begin(), options.present_texture_formats.end(), f) != options.present_texture_formats.end())
                        present.push_back(f);
                if (!present.empty()) packs.formats = std::move(present);
            }
            const renderer::TexturePackChoice pack = renderer::choose_texture_pack(packs, *device);
            assets::set_active_texture_table(pack.table);
            report.texture_pack = pack.format;
            textures_decode = pack.decodes;
            core::emit(core::Severity::Info, "player", "textures: " + pack.format + " pack" + (pack.decodes ? ", decoded: the device samples no listed format" : ""));
            for (const std::string& f : packs.formats) texture_formats_listed += (texture_formats_listed.empty() ? "" : ", ") + f;
        }
        // the sprite pages of that pack inflate on a low-priority thread while the renderer starts
        if (options.inflate_ahead) options.inflate_ahead(report.texture_pack);
        return finish_device(profile_settings, error, at_boot);
    }

    // Everything after the device exists: the frame's target, graph, quality and renderer, the services' bindings.
    bool finish_device(const Value* profile_settings, std::string& error, bool at_boot = false) {
        if (embedded) {
            report.backend = std::string(r::backend_name(device->capabilities().backend));
            startup::mark("device_created");
        }
        if (window != 0) {
            // a window without its surface yet (Android before INIT_WINDOW): the first frame that finds one opens the swapchain
            if (!standalone && platform::native_surface(window).layer_or_hwnd != nullptr && !open_swapchain(error)) return false;
        } else if (!make_offscreen(error)) {
            return false;
        }
        graph = std::make_unique<rg::Graph>(*device);
        if (!options.pass_times.empty() || bench != nullptr || !options.bench_record.empty()) graph->set_gpu_timing(rg::GpuTiming::On);
        renderer::QualityRequest q;
        q.project_settings = &project.settings(); q.profile_settings = profile_settings;
        q.profile = options.profile; q.family = options.family; q.platform = core::platform_descriptor::kName;
        const Value render_setting_keys(options.render_settings);
        q.tier = options.tier; q.command_keys = &options.quality_keys; q.command_renderer = &render_setting_keys; q.capabilities = &device->capabilities();
        const auto& caps = device->capabilities();
        const std::string adapter = std::string(r::backend_name(caps.backend)) + ":" + caps.device_name;
        const std::string player_file = standalone ? detail::graphics_file(options, bench != nullptr) : "";
        {
            const auto lock = scripting::bindings::lock_services();  // the game may ask while its next host comes up
            quality->configure_host(q, player_file, adapter, options.tier.empty());
        }
        quality_tier = quality->active().tier;
        report.adapter = caps.device_name;
        report.adapter_driver = caps.driver_version;
        report.quality_tier = quality_tier;
        report.quality_tier_base = resolve_budget_tier(project.settings(), quality_tier);
        const Value* shader = quality->active().keys.find("shaders.profile");
        if (shader != nullptr) {
            previous_shader_profile = shaders::default_profile();
            shader_profile_changed = true;
            shaders::set_default_profile(shader->as_string() == "default" ? "" : shader->as_string());
        }
        const bool run_metal_quad_guard = quad_guard_for(quality->active());
        previous_metal_quad_guard = shaders::metal_quad_guard();
        metal_quad_guard_changed = true;
        shaders::set_metal_quad_guard(run_metal_quad_guard);
        if (at_boot && options.prewarm && !makes_only_drawn() && !shipped_shaders() && !options.shader_census && !load_cancel.load()) {
            const auto& active = quality->active().settings;
            replay_settings = {active.reflections, active.reflections_transparent};
            boot_checks_follow = !impostors_wait();
            boot_replay.emplace().first_made = [] { startup::mark("first_listed_pipeline"); };
            if (!start_replay_thread()) boot_replay.reset();
        }
        begin_first_start();
        gpu_frame_requested = options.hardware_test || first_start || options.gpu_frame_times || !options.pass_times.empty() || !options.zones.empty();
        scripting::bindings::set_gpu_timing_forced(gpu_frame_requested);
        scripting::bindings::set_frame_gpu_ns(0);
        if (gpu_frame_requested || core::profiler_consumers() != 0) {
            graph->set_frame_timer(true);
            gpu_frame_collected = true;
        }
        if (options.pass_times == "-") pass_summary = std::make_unique<detail::PassTimeSummary>();
        if (embedded) {
            const core::BlockingLoad allowed(core::BlockingLoad::Why::HeadlessCommand, embed_waits);
            std::optional<renderer::RendererStart> here;
            renderer = (embed_renderer != nullptr && embed_renderer->fits() ? *embed_renderer : here.emplace(*device)).take(error);
        } else {
            renderer = std::make_unique<renderer::Renderer>(*device);
            // before the first frame, under the splash: what frames would compile on first use; an editor compiled it at its own start
            const bool stands = !frames_wait() && !pictures_by_frame() && !shipped_shaders();
            if (!frames_wait()) {
                std::vector<shaders::CompileRequest> programs = renderer->view_requests();
                {
                    // a program is through once its shader object is made too, so the words count one number down to none
                    progress.expect(programs.size());
                    shaders::BackgroundBatch batch(std::move(programs), "Preparing shaders", renderer->shader_maker(), stands && !impostors_wait());
                    if (stands) stand_ins_made = renderer->make_stand_in_surfaces();
                    wait_for_programs(batch.total(), [&] { return batch.done() ? 0 : std::max<std::size_t>(batch.total() - batch.compiled(), 1); });
                    if (load_cancel.load()) return false;
                }
            }
            if (!renderer->init(error)) renderer.reset();
            else if (stands) make_last_passes(*renderer, player::target_format(*device));
        }
        if (renderer == nullptr) { error = "the renderer did not start: " + error; return false; }
        renderer->time_skinning(gpu_frame_requested);
        renderer->set_side_by_side((frames_wait() || pictures_by_frame()) && !options.shader_census);  // such a picture waits for all it draws
        find_packed_forms();
        startup::mark("renderer_ready");
        // before anything binds a mesh; what measures frames measures the finished scene
        renderer->set_levels_beside(!frames_wait() && !pictures_by_frame() && (options.async_loads ||
            ((!bench_external || bench->setup().scene == "scene/ride") && options.bench_record.empty() && options.frame_times.empty() && options.pass_times.empty() && options.zones.empty() && !options.gpu_frame_times)));
        const auto* loading = project.settings().find("loading");
        const auto* detail_setting = loading ? loading->find("detail") : nullptr;
        const bool coarse = options.load_detail.empty() ? detail_setting && detail_setting->as_string() == "coarse" : options.load_detail == "coarse";
        renderer->set_coarse_loading(renderer::load_detail(coarse && !options.shader_census && !options.recapture_mode, options.fixed_hz != 0, takes_picture() || input_pictures,
            !options.record.empty() || !options.bench_record.empty()) == renderer::LoadDetail::Coarse);
        renderer->set_checks_follow(!impostors_wait());  // a person plays: a program is there before its check
        if (!impostors_wait()) renderer->set_impostors_beside(std::make_shared<renderer::ImpostorsBeside>(*renderer, project));
        sky_beside = renderer->levels_beside() && !deterministic_run();
        captures_beside = !embedded && renderer->levels_beside();
        if (captures_beside) SplashStage::project_background(project, options.profile, hold_clear);
        renderer->textures().set_coarsest_only(options.shader_census);
        std::vector<std::string> issues = renderer::quality_issues(project.settings(), profile_settings);
        render_settings = quality->active().settings;
        (void)renderer::apply_renderer_json(*renderer, quality->active().renderer, project.folder(), render_settings, issues);
        render_settings.metal_quad_guard = run_metal_quad_guard;
        if (textures_decode) {
            const renderer::QualitySource mip_source = renderer::renderer_key_source(quality->active(), "texture_mip_limit");
            if (mip_source == renderer::QualitySource::Default || mip_source == renderer::QualitySource::Tier || mip_source == renderer::QualitySource::Family ||
                mip_source == renderer::QualitySource::EngineProfile) {
                render_settings.texture_mip_limit = std::max<std::uint32_t>(render_settings.texture_mip_limit, 1);
                renderer->textures().set_mip_limit(render_settings.texture_mip_limit);
            }
        }
        renderer->set_sprite_settings(renderer::project_sprite_settings(project.settings(), &issues));
        // One stencil source per run kind: built games read the signed manifest flag; loose projects scan project materials at startup.
        // an embedded host's scan and that of a loose project somebody plays run on jobs: the answer turns stencil on at a later frame (late_stencil)
        const std::optional<bool> run_stencil = !options.manifest.empty() ? std::optional<bool>(options.built_stencil) : render_settings.stencil ? std::optional<bool>(true)
                                              : embedded || stencil_scans ? renderer::project_uses_stencil_async(project.folder(), &project.settings()) : std::optional<bool>(renderer::project_uses_stencil(project.folder(), &project.settings(), scene::left_out_files()));
        renderer->configure_stencil(run_stencil.value_or(false));
        stencil_pending = !run_stencil.has_value();
        renderer->set_stencil_awaited(stencil_pending);
        if (!options.manifest.empty()) {
            renderer->set_census_flipped_materials(options.built_flipped_materials, true);
        } else if (flipped_scan == nullptr && embedded && jobs::worker_count() > 1) {
            flipped_scan = renderer::FlippedScan::start(std::string(project.folder()), options.profile);
            renderer->set_flipped_awaited(true);
        } else if (flipped_scan != nullptr) {
            renderer->set_flipped_awaited(true);  // the answer comes in at a later frame (late_flipped)
        } else {
            assets::Database* existing_db = scripting::bindings::bound_assets();
            std::unique_ptr<assets::Database> local_db;
            if (existing_db == nullptr) {
                join_early_assets();
                if (early_assets && early_assets_opened) { early_assets->ensure_indexed(); existing_db = early_assets.get(); }  // the one boot binds
            }
            if (existing_db == nullptr) {
                local_db = std::make_unique<assets::Database>(project.resolved_root());
                if (local_db->open()) { local_db->ensure_indexed(); existing_db = local_db.get(); }
            }
            std::vector<std::string> flipped;
            if (existing_db != nullptr) flipped = renderer::collect_project_flipped_materials(project, *existing_db, options.profile);
            renderer->set_census_flipped_materials(flipped, false);
        }
        for (const std::string& i : issues) report.issues.push_back("renderer: " + i);
        // The quality level's lod_bias multiplies screen height. The renderer takes powers of two.
        if (settings.lod_bias > 0) lod_bias_extra = std::log2(settings.lod_bias);
        mesh_lod_factor = settings.mesh_lod_threshold;
        start_overlay(render_settings);
        quality_change.set_blocking(options.fixed_hz != 0 && !options.async_loads);
        scripting::bindings::bind_quality(quality, quality->active().settings.lod_bias);
        scripting::bindings::set_render_settings(render_settings);
        {
            // bound under the gate of the host bound before, whose screen panels' canvases the bind releases; then this host's gate
            const auto lock = scripting::bindings::lock_services();
            std::vector<std::string> global_issues;
            scripting::bindings::set_project_globals(renderer::read_shader_globals(project.folder(), global_issues));
            for (const std::string& i : global_issues) core::emit(core::Severity::Warning, "renderer", i);
            scripting::bindings::bind_renderer(renderer.get(), device);
            services_host = this;
            scripting::bindings::set_render_gate(&Impl::gate_fn, this);
            scripting::bindings::set_on_scene_bound(&Impl::on_scene_bound_fn, this);
            scripting::bindings::set_frame_capture_available(true);
        }
        scripting::bindings::bind_window(services_window(), width, height, scale);
        simulate_safe_area();
        if (!embedded) platform::set_input_needs_focus(window, true);
        if (std::string at; platform::get_fault_switch("JAGE_PLAYER_WAIT_IN_PLAY", at)) wait_in_play_frame = std::strtoull(at.c_str(), nullptr, 10);
        if (std::string at; platform::get_fault_switch("JAGE_PLAYER_WAIT_AT_PREFAB", at) && at == "1") wait_at_prefab = true;
        if (std::string held; platform::get_fault_switch("JAGE_PLAYER_HOLD_UI_IMAGES", held) && held == "1") scripting::bindings::hold_ui_image_decodes(true);
        if (std::string held; platform::get_fault_switch("JAGE_PLAYER_HOLD_UI_GLYPHS", held) && held == "1") scripting::bindings::hold_ui_glyph_jobs(true);
        if (std::string held; platform::get_fault_switch("JAGE_PLAYER_HOLD_PREFABS", held) && held == "1") renderer::StreamedAssets::hold_prefab_commits(true);
        if (std::string held; platform::get_fault_switch("JAGE_PLAYER_HOLD_STREAM_PACKAGES", held) && held == "1") streaming::Residency::fault_reads(streaming::Residency::ReadFault::Held);
        {
            std::string slow, stall, reads;
            renderer::StreamedAssets::slow_derivations(platform::get_fault_switch("JAGE_PLAYER_SLOW_DERIVATION_MS", slow) ? static_cast<std::int64_t>(std::strtoull(slow.c_str(), nullptr, 10)) * 1'000'000 : 0);
            renderer::StreamedAssets::stall_derivations(platform::get_fault_switch("JAGE_PLAYER_STALL_DERIVATION_MS", stall) ? static_cast<std::int64_t>(std::strtoull(stall.c_str(), nullptr, 10)) * 1'000'000 : 0);
            renderer::StreamedAssets::hold_reads_for(platform::get_fault_switch("JAGE_PLAYER_HOLD_STREAM_READS_MS", reads) ? static_cast<std::int64_t>(std::strtoull(reads.c_str(), nullptr, 10)) * 1'000'000 : 0);
        }
        if (std::string ms; platform::get_fault_switch("JAGE_PLAYER_PROGRAM_HOLD_MS", ms)) program_hold_ms = std::strtoull(ms.c_str(), nullptr, 10);
        else if (!stage) program_hold_ms = stand_ins_made ? kUiHoldCapMs : kBuiltProgramHoldMs;
        if (std::string ms; platform::get_fault_switch("JAGE_PLAYER_SLOW_PROGRAM_MS", ms)) program_delay_ns = static_cast<std::uint32_t>(std::strtoul(ms.c_str(), nullptr, 10)) * 1'000'000LL;
        if (std::string ms; platform::get_fault_switch("JAGE_PLAYER_DELAY_UI_FACE_READ_MS", ms)) scripting::bindings::delay_ui_face_reads(static_cast<std::uint32_t>(std::strtoul(ms.c_str(), nullptr, 10)));
        if (options.pipelined) (void)render_thread.start();
        return true;
    }

    // VFX (manual chapter 31): particles drawn, the profile's budget with the project's "vfx" keys and particle timestep
    void configure_vfx() {
        if (!renderer) return;
        vfx::attach_renderer(*renderer);
        apply_vfx_budget();
    }
    // The tier's particle budget with the project's and profile's vfx keys: at start and on every tier change.
    void apply_vfx_budget() {
        vfx::System* system = world != nullptr ? vfx::system_of(*world) : nullptr;
        if (system == nullptr) return;
        if (renderer) system->set_gpu(vfx::gpu_simulates(*renderer));
        std::vector<std::string> issues;
        vfx::Budget b = vfx::budget_for_tier(quality_tier, options.family);
        if (const Value* v = project.settings().find("vfx")) b = vfx::budget_from_json(*v, b, issues);
        for (const scene::Profile& pr : project.profiles())
            if (pr.name == options.profile) if (const Value* v = pr.settings.find("vfx")) b = vfx::budget_from_json(*v, b, issues);
        if (const Value* budget = quality->active().keys.find("vfx.budget")) b = vfx::budget_for(budget->as_string());
        const auto particle_step = [&b](const Value& of) {
            const Value* t = of.find("time");
            const Value* m = t != nullptr ? t->find("maximum_particle_step_s") : nullptr;
            if (m != nullptr && m->is_number() && m->as_double() > 0) b.max_step = static_cast<float>(m->as_double());
        };
        particle_step(project.settings());
        for (const scene::Profile& pr : project.profiles()) if (pr.name == options.profile) particle_step(pr.settings);
        system->set_budget(b);
        for (const std::string& i : issues) report.issues.push_back(i);
    }

    bool make_offscreen(std::string& error) {
        if (offscreen.valid()) device->destroy(offscreen);
        r::TextureDesc td;
        td.width = width;
        td.height = height;
        td.format = target_format;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        if (embedded) td.usage = td.usage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;  // the owner draws it
        td.name = embedded ? "player-embedded" : "player-offscreen";
        offscreen = device->create_texture(td);
        offscreen_state = r::ResourceState::Common;
        if (!offscreen.valid()) { error = "the offscreen target did not open"; return false; }
        return true;
    }

    // A document's renderer assets from the services' bound database (the editor's live one in play), else the project's on disk;
    // an embedded host leaves them to the streamer, so the owner's frame never waits for their files; a played world's effects bind here.
    bool bind_assets(const scene::Document& document, std::string& error, renderer::Renderer::AssetOwner owner = renderer::Renderer::AssetOwner::Caller, renderer::DrawBindings* draws = nullptr) {
        if (!project_folder.empty()) audio::prewarm_document(project_folder, document);
        const renderer::BindReads reads = !embedded ? renderer::BindReads::All : embed_playing ? renderer::BindReads::LeaveDrawn : renderer::BindReads::LeaveAwaited;
        if (assets::Database* live = scripting::bindings::bound_assets()) return renderer::bind_project_assets(*renderer, project, *live, document, error, &render_settings, owner, {}, reads, draws);
        return renderer::bind_project_assets(*renderer, project, document, error, &render_settings, owner, {}, reads, draws);
    }

    // The world this host presents on the current frame (manual 26, "Presented world").
    ecs::World* resolve_presented_world_with(ecs::World* override_world, bool warn_missing = false) {
        if (override_world != nullptr) return override_world;
        const std::string& spec = options.present_world;
        if (spec == "host") return world;
        if (spec == "client") {
            for (replication::Session* s : replication::sessions())
                if (joined(s, shown_client_id.load(std::memory_order_relaxed))) return &s->world();
            return world;
        }
        if (!spec.empty() && spec != "auto") {
            for (replication::Session* s : replication::sessions())
                if (s != nullptr && s->name() == spec) return &s->world();
            if (warn_missing && !warned_missing_present) {
                warned_missing_present = true;
                core::emit(core::Severity::Warning, "player", "--present " + spec + ": no registered session with that name; presenting the host world");
            }
            return world;
        }
        ecs::World* client = joined_world_with_camera(shown_client_id.load(std::memory_order_relaxed));
        return client != nullptr ? client : world;
    }
    ecs::World* resolve_presented_world(bool warn_missing = false) {
        ecs::World* ov = nullptr;
        {
            const std::lock_guard lock(g_present_mutex);
            ov = g_present_override;
        }
        return resolve_presented_world_with(ov, warn_missing);
    }
    void drain_destroyed_worlds() {
        std::vector<std::uint64_t> gone;
        {
            const std::lock_guard lock(g_present_mutex);
            if (destroyed_worlds.empty()) return;
            gone.swap(destroyed_worlds);
        }
        for (const std::uint64_t wid : gone) {
            if (frame_world_id == wid) { frame_world = nullptr; frame_world_id = 0; }
            if (flown_world_id == wid) { flown_world_id = 0; flown = {}; }
            if (composed_world_id == wid) composed_world_id = 0;
            if (client_stream) client_stream->world_ends(wid);
            game_frame.world_ended(wid);
        }
    }
    void compose_presented_world(ecs::World* drawn) {
        if (drawn == nullptr || world == nullptr || drawn->id() == world->id()) return;
        if (composed_world_id == drawn->id()) return;
        sim::compose_frame(*drawn);
        composed_world_id = drawn->id();
    }
    ecs::World* begin_presented_frame() {
        drain_destroyed_worlds();
        frame_present_gen = g_present_generation.load(std::memory_order_acquire);
        frame_world = resolve_presented_world(true);
        frame_world_id = frame_world != nullptr ? frame_world->id() : 0;
        // a preview in front of a joined world leaves that the one the picture goes back to
        if (frame_world == nullptr || frame_world == world || replication::client_of(*frame_world) != nullptr)
            shown_client_id = frame_world != nullptr && replication::client_of(*frame_world) != nullptr ? frame_world_id : 0;
        return frame_world;
    }
    ecs::World* current_presented_world() {
        if (frame_world != nullptr && frame_present_gen == g_present_generation.load(std::memory_order_acquire)) return frame_world;
        return begin_presented_frame();
    }
    void on_world_destroyed(std::uint64_t wid) {
        destroyed_worlds.push_back(wid);
    }
    static ecs::World* active_host_world_fn(const void* ctx, ecs::World* ov) {
        return const_cast<Impl*>(static_cast<const Impl*>(ctx))->resolve_presented_world_with(ov, false);
    }
    static void active_destroyed_fn(void* ctx, std::uint64_t wid) {
        static_cast<Impl*>(ctx)->on_world_destroyed(wid);
    }
    static void active_ends_fn(void* ctx, std::uint64_t wid) {
        // another thread's worlds are drained at the next frame's start, before anything reads them
        if (Impl& m = *static_cast<Impl*>(ctx); m.stream_thread.load(std::memory_order_relaxed) == platform::current_thread_id() && m.client_stream) m.client_stream->world_ends(wid);
    }
    static void active_movies_fn(void* ctx, double seconds) { static_cast<Impl*>(ctx)->advance_movies(seconds); }
    void advance_movies([[maybe_unused]] double seconds) {
#if defined(JAGE_PLAYER_RENDER_TWINS)
        if (!renderer) return;
        if (!embedded) { movies.update(current_presented_world(), *renderer, seconds); return; }
        // the owner's frame opens for a film alone: without one its tick asks for no device frame
        if (!embed_playing || world == nullptr || device_lost()) return;
        ecs::World* shown = resolve_presented_world();
        if (movies.idle(shown)) return;
        const auto lock = scripting::bindings::lock_services();
        gate();
        movies.update(shown, *renderer, seconds);
#endif
    }
    static bool world_loading_now(void* ctx) {
        Impl& m = *static_cast<Impl*>(ctx);
        return m.client_stream && m.client_stream->loading(m.resolve_presented_world());
    }
    // The chunks follow the presented world, and what a frame's simulation needs of them is in or held (manual 26, "Which world is streamed").
    bool stream_frame(std::uint64_t tick, std::string& error) {
        stream_thread = platform::current_thread_id();
        drain_destroyed_worlds();
        return client_stream->frame(*world, resolve_presented_world(), tick, error);
    }
    // the simulation that steps the drawn world: its session's, else the process's own
    [[nodiscard]] const sim::Simulation* drawn_simulation() const {
        const ecs::World* drawn = frame_world != nullptr ? frame_world : world;
        replication::Session* session = drawn != nullptr ? replication::session_of(*drawn) : nullptr;
        return session != nullptr ? &session->simulation() : sim;
    }
    std::string presented_world_name(ecs::World* drawn) const {
        if (drawn == nullptr || (world != nullptr && drawn->id() == world->id())) return "host";
        if (const replication::Session* s = replication::session_of(*drawn)) return s->name().empty() ? std::string("client") : s->name();
        return "custom";
    }
    void bind_present_host() {
        const std::lock_guard lock(g_present_mutex);
        destroyed_worlds.clear();
        g_present_override = nullptr;
        g_active_host_fn = &Impl::active_host_world_fn;
        g_active_host_ctx = this;
        g_active_destroyed_fn = &Impl::active_destroyed_fn;
        g_active_destroyed_ctx = this;
        g_active_ends_fn = &Impl::active_ends_fn;
        g_active_movies_fn = &Impl::active_movies_fn;
    }
    void unbind_present_host() {
        const std::lock_guard lock(g_present_mutex);
        destroyed_worlds.clear();
        if (g_active_host_ctx == this) {
            g_active_host_fn = nullptr;
            g_active_host_ctx = nullptr;
            g_active_destroyed_fn = nullptr;
            g_active_destroyed_ctx = nullptr;
            g_active_ends_fn = nullptr;
            g_active_movies_fn = nullptr;
            g_present_override = nullptr;
        }
    }
    void sync_audio_world(ecs::World* drawn);

    static void on_scene_bound_fn(std::string_view scene_name, const renderer::DrawBindings& draws, void* user) {
        if (user == nullptr || scene_name.empty()) return;
        Impl& self = *static_cast<Impl*>(user);
        self.input_scene_changed.store(true, std::memory_order_relaxed);
        self.bound_scenes.insert(std::string(scene_name));
        if (self.boot_draws == nullptr) return;
        self.boot_draws->loaded |= draws.loaded;
        self.boot_draws->missing.insert(self.boot_draws->missing.end(), draws.missing.begin(), draws.missing.end());
    }

    // The renderer's materials and meshes of every scene document the host and presented worlds hold, once per load: a scene that left is bound
    // again when it comes back, as a release may have freed its assets.
    void bind_scene_assets(renderer::DrawBindings* bindings_at_start = nullptr) {
        JAGE_PROFILE_ZONE("player.bind-assets", "player");
        const bool audit = !renderer && bindings_at_start && options.headless && report.fail_on != FailOn::None;
        if ((!renderer && !audit) || world == nullptr) return;
        std::vector<std::string> loaded = scripting::bindings::loaded_scenes(*world);
        if (ecs::World* drawn = current_presented_world(); drawn != nullptr && drawn->id() != world->id()) {
            for (std::string& name : scripting::bindings::loaded_scenes(*drawn))
                if (std::find(loaded.begin(), loaded.end(), name) == loaded.end()) loaded.push_back(std::move(name));
        }
        std::erase_if(bound_scenes, [&](const std::string& name) {
            const bool left = std::find(loaded.begin(), loaded.end(), name) == loaded.end();
            if (left) bound_documents.erase(name);
            return left;
        });
        for (const std::string& name : loaded) {
            if (!bound_scenes.insert(name).second) continue;
            input_scene_changed.store(true, std::memory_order_relaxed);
            scene::Document doc, expanded;
            std::vector<scene::Issue> issues;
            scene::PrefabCache prefabs;
            std::string error;
            if (!project.load_document(name, doc, issues, error)) {
                report.issues.push_back("scene " + name + " did not load for its assets: " + error);
                if (bindings_at_start) bindings_at_start->missing.push_back(report.issues.back());
                continue;
            }
            (void)scene::expand_prefabs(doc, scene::project_prefab_loader(project, prefabs), expanded, issues, prefabs);
            for (const scene::Issue& i : issues) {
                const platform::PathRefusal why = i.field == "prefab" ? prefabs.refusal(i.expected) : platform::PathRefusal::None;
                if (why != platform::PathRefusal::None && why != platform::PathRefusal::WindowsName) report.issues.push_back("scene " + name + ": " + i.text());
            }
            if (audit) {
                assets::Database* db = scripting::bindings::bound_assets();
                if (!db) continue;
                for (const scene::LocalId id : expanded.all()) {
                    const scene::Entity* e = expanded.find(id);
                    const auto it = e->components.find("MeshRenderer");
                    if (it == e->components.end()) continue;
                    const auto check = [&](const Value& ref, std::string_view field) {
                        if (ref.type() != core::json::Type::String) return;
                        const assets::AssetId asset = assets::AssetId::parse(ref.as_string());
                        if (!asset.valid() || core::is_script_local_id(asset.value)) return;
                        const std::string object = e->name.empty() ? id.str() : e->name;
                        const auto req = assets::AssetRequester::component_field(name, object, "MeshRenderer", field);
                        std::string sub;
                        if (!db->lookup(asset, &sub, req)) bindings_at_start->missing.push_back(req.describe() + ": missing " + asset.str());
                    };
                    for (const char* field : {"mesh", "material", "materials"}) {
                        const Value* ref = it->second.find(field);
                        if (!ref) continue;
                        if (ref->type() == core::json::Type::Array) {
                            for (const Value& item : ref->as_array()) check(item, field);
                        } else check(*ref, field);
                    }
                }
            } else if (!bind_assets(expanded, error, renderer::Renderer::AssetOwner::Scenes, bindings_at_start)) {
                report.issues.push_back("assets of " + name + ": " + error);
            }
        }
    }

    static bool file_mentions_symbol(const std::string& path, std::string_view symbol) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(path, bytes)) return false;
        const std::string_view view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return view.find(symbol) != std::string_view::npos;
    }
    static void append_unique_path(std::vector<std::string>& dst, const std::string& path) {
        const std::string canon = platform::canonical_path(path);
        if (std::none_of(dst.begin(), dst.end(), [&](const std::string& x) { return platform::canonical_path(x) == canon; })) dst.push_back(path);
    }
    void discard_prepared_gates() {
        for (const std::string& m : prepared_gate_modules) scripting::discard_module_start_gate(m);
        prepared_gate_modules.clear();
        for (const std::string& a : prepared_gate_assemblies) scripting::discard_assembly_start_gate(a);
        prepared_gate_assemblies.clear();
    }
    bool prepare_unbuilt_native_libraries(std::string& error) {
        if (unbuilt_native_prepared) return true;
        // the closure's modules and native libraries of this machine's key, after the project's own (manual 45, "Native code")
        build::DevelopmentNativeCode code;
        if (!build::development_native_code(options.project, project.settings(), code, error)) return false;
        unbuilt_package_modules = std::move(code.modules);
        for (const std::string& note : code.notes) core::emit(core::Severity::Info, "player", note);
        // set on every load, an empty list too: an editor plays several projects in one process
        scripting::set_native_library_rule({false, std::move(code.libraries)});
        std::string lines;
        for (const assets::GamePackage& p : code.closure) lines += p.name + " " + p.version + " " + p.prefix + "\n";
        scripting::set_package_closure(std::move(lines));
        unbuilt_native_prepared = true;
        return true;
    }
    // Runs [assembly: Jage.StartGate] BeforeWindow() on the main thread before any window or graphics device opens (manual 26, "How the start gate runs").
    bool run_start_gate(std::string& error) {
        if (options.recapture_mode) return true;
        bool has_gate = options.static_start_gate != nullptr;
        if (!options.manifest.empty()) {
            if (options.start_gate && options.static_entry != nullptr && options.static_start_gate == nullptr &&
                options.game_library.empty() && options.assemblies.empty() && options.modules.empty()) {
                error = "manifest declares player.start_gate but this static player was linked without a start gate";
                report.failure = error;
                return false;
            }
            has_gate = has_gate || options.start_gate;
        } else {
            if (options.code_beside && scripting::project_code_mentions_start_gate(options.project)) {
                if (!join_code_beside(error)) { report.failure = error; return false; }
            }
            std::vector<std::string> candidate_assemblies = settings.assemblies;
            std::vector<std::string> candidate_modules = settings.modules;
            for (const std::string& a : options.assemblies) append_unique_path(candidate_assemblies, a);
            for (const std::string& m : options.modules) append_unique_path(candidate_modules, m);
            if (!has_gate) has_gate = std::any_of(candidate_assemblies.begin(), candidate_assemblies.end(), [](const std::string& a) { return scripting::assembly_file_has_start_gate(a); });
            if (!has_gate) has_gate = std::any_of(candidate_modules.begin(), candidate_modules.end(), [](const std::string& m) { return file_mentions_symbol(m, JAGE_MODULE_START_GATE_SYMBOL); });
            if (!has_gate && !options.game_library.empty()) has_gate = file_mentions_symbol(options.game_library, JAGE_GAME_START_GATE_SYMBOL);
        }
        if (!has_gate) return true;
        const scripting::GcProfile* gc = options.gc_profile.empty() ? nullptr : scripting::find_gc_profile(options.gc_profile);
        if (!options.gc_profile.empty() && gc == nullptr) { error = scripting::gc_profile_missing(options.gc_profile); return false; }
        if (options.before_code) {
            auto before = std::move(options.before_code);
            options.before_code = nullptr;
            if (!before(options, error)) return false;
        }
        std::vector<std::string> assemblies, modules;
        if (options.manifest.empty()) {
            assemblies = settings.assemblies;
            modules = settings.modules;
            if (!prepare_unbuilt_native_libraries(error)) return false;
            for (const std::string& m : unbuilt_package_modules) modules.push_back(m);
            for (const std::string& a : options.assemblies) append_unique_path(assemblies, a);
            for (const std::string& m : options.modules) append_unique_path(modules, m);
            if (!settings.assemblies.empty()) set_named_code(options.project);
        } else {
            assemblies = options.assemblies;
            modules = options.modules;
        }
        scripting::bindings::set_host(false, true);
        scripting::bindings::set_development(options.development);
        scripting::bindings::set_run_mode(options.headless || options.server, !options.window && !options.headless && !options.server);
        scripting::bindings::bind_project_root(project.resolved_root());
        if (!options.manifest.empty()) scripting::bindings::bind_built_version(options.project_version, options.storefront, options.store_settings);
        pre_bound_project = true;
        if (!options.game_library.empty()) (void)scripting::apply_gc_environment(gc != nullptr ? *gc : scripting::default_gc_profile());
        scripting::bindings::begin_start_gate();
        bool ok = true;
        for (const std::string& m : modules) {
            if (scripting::bindings::start_refused()) break;
            bool ran = false;
            if (!scripting::run_module_start_gate(m, ran, error)) { error = "game module " + m + ": " + error; ok = false; break; }
            if (ran) prepared_gate_modules.push_back(m);
        }
        if (ok) {
            for (const std::string& a : assemblies) {
                if (scripting::bindings::start_refused()) break;
                bool ran = false;
                if (!scripting::run_assembly_start_gate(a, ran, error, gc)) { error = "game assembly " + a + ": " + error; ok = false; break; }
                if (ran) prepared_gate_assemblies.push_back(a);
            }
        }
        if (ok && !options.game_library.empty() && !scripting::bindings::start_refused()) {
            bool ran = false;
            if (!scripting::run_library_start_gate(options.game_library, ran, error)) { error = "game library " + options.game_library + ": " + error; ok = false; }
        }
        if (ok && options.static_start_gate != nullptr && !scripting::bindings::start_refused()) {
            if (options.static_start_gate(&scripting::api()) == 0) {
                error = "game " + options.static_name + ": start gate failed";
                ok = false;
            }
        }
        const scripting::bindings::StartRefusal refusal = scripting::bindings::end_start_gate();
        startup::mark("start_gate");
        if (refusal.refused) {
            discard_prepared_gates();
            report.start_refused = true;
            report.start_refused_show_box = refusal.show_box;
            report.start_refused_title = refusal.title;
            report.start_refused_text = refusal.text;
            report.exit_code = refusal.exit_code;
            if (!refusal.text.empty()) report.failure = refusal.text;
            else if (!refusal.title.empty()) report.failure = refusal.title;
            else if (refusal.exit_code != 0) report.failure = "start refused with exit code " + std::to_string(refusal.exit_code);
            error.clear();
            return false;
        }
        if (!ok) {
            discard_prepared_gates();
            report.failure = error;
            return false;
        }
        return true;
    }
    bool load_game(std::string& error) {
        const scripting::UnitLoad loading;
        const scripting::GcProfile* gc = options.gc_profile.empty() ? nullptr : scripting::find_gc_profile(options.gc_profile);
        if (!options.gc_profile.empty() && gc == nullptr) { error = scripting::gc_profile_missing(options.gc_profile); return false; }
        // a built game starts the code of its manifest only, never what its project.json lists
        std::vector<std::string> assemblies, modules;
        if (options.manifest.empty()) {
            assemblies = settings.assemblies;
            modules = settings.modules;
            if (!prepare_unbuilt_native_libraries(error)) return false;
            for (const std::string& m : unbuilt_package_modules) modules.push_back(m);
        }
        // a census play names the project's assemblies and the closure's modules with --assembly and --module as well: each file loads once
        for (const std::string& a : options.assemblies) append_unique_path(assemblies, a);
        for (const std::string& m : options.modules) append_unique_path(modules, m);
        // a project that names its assemblies has no stamped build beside them: its sources hash is the game's code
        if (options.manifest.empty() && !settings.assemblies.empty()) set_named_code(options.project);
        for (const std::string& m : modules) {
            if (!scripts->load_module(m, error)) { error = "game module " + m + ": " + error; return false; }
            std::erase(prepared_gate_modules, m);
            report.units.push_back(m);
        }
        for (const std::string& a : assemblies) {
            if (!scripts->load_assembly(a, error, gc)) { error = "game assembly " + a + ": " + error; return false; }
            std::erase(prepared_gate_assemblies, a);
            report.units.push_back(a);
        }
        if (!options.game_library.empty()) {
            (void)scripting::apply_gc_environment(gc != nullptr ? *gc : scripting::default_gc_profile());
            if (!scripts->load_library(options.game_library, error)) { error = "game library " + options.game_library + ": " + error; return false; }
            report.units.push_back(options.game_library);
        }
        if (options.static_entry != nullptr) {
            (void)scripting::apply_gc_environment(gc != nullptr ? *gc : scripting::default_gc_profile());
            if (!scripts->load_static(options.static_name, options.static_entry, options.static_exit, error)) { error = "game " + options.static_name + ": " + error; return false; }
            report.units.push_back(options.static_name);
        }
        return true;
    }

    // A logoff or shutdown: the window system ends the process once its handler returns, so the game's end runs here, bounded by the grace.
    static void on_session_end(void*) {
        scripting::bindings::request_quit(scripting::bindings::QuitReason::SessionEnd);
        (void)scripting::managed_control(JAGE_CONTROL_QUIT_FRAME);
    }

    // The window system's session end reaches the game once its frames can run: before that the loader owns the game's code.
    bool arm_session_end() {
        platform::set_session_end_handler(&on_session_end, this);
        game_armed = true;
        return true;
    }

    static void on_suspend_notice(const platform::SuspendNotice& notice, void* self) { static_cast<Impl*>(self)->on_suspending(notice); }

    // The system is about to stop the process (manual 26, "Suspend and resume"): the game saves within its bound, audio holds, the marker
    // is written; the loop parks before its next step. On the main thread inside the system's notification.
    void on_suspending(const platform::SuspendNotice& notice) {
        if (auto fn = privacy_hooks().pause) fn(true);
        const std::int64_t handler_start = platform::monotonic_ns();
        // the time away counts from the system's notice: a handler that runs late still takes the sleep out
        suspend_mono = notice.began_ns > 0 ? notice.began_ns : handler_start;
        suspend_seen = true;
        parked = true;
        ++report.suspends;
        const std::int64_t setting = scripting::bindings::suspend_save_ns();
        const std::int64_t bound = notice.budget_ns > 0 ? std::min(setting, notice.budget_ns) : setting;
        static constexpr const char* kCauses[] = {"system sleep", "background", "injected"};
        core::emit(core::Severity::Info, "player", std::string("suspending (") + kCauses[static_cast<int>(notice.cause)] + "), budget " + std::to_string(bound / 1'000'000) + " ms");
        bool game_heard = false;
        if (game_armed) {
            const auto lock = scripting::bindings::lock_services();
            game_heard = detail::run_suspending_listeners(notice) != 0;
            game_heard = scripting::bindings::notify_suspending(notice) || game_heard;
        }
        if (audio_attached && game_armed) audio::engine().hold(audio::HoldReason::Suspended, true);
        const std::int64_t took = platform::monotonic_ns() - handler_start;
        // "saved" in the marker: a game handler ran and finished inside its bound
        const bool saved = game_heard && took <= bound;
        if (took > bound) {
            core::emit(core::Severity::Error, "player", "the suspend save took " + std::to_string(took / 1'000'000) + " ms, over its bound of " + std::to_string(bound / 1'000'000) + " ms");
            ++report.suspend_overruns;
        }
        platform::set_run_state_marker(&notice, saved);
        report.suspend_save_ns = std::max(report.suspend_save_ns, platform::monotonic_ns() - handler_start);
    }

    // The process runs again: the time away leaves the frame clocks before the frame's simulation, audio goes on, the game hears it first.
    void on_resumed(const platform::Event& e) {
        if (auto fn = privacy_hooks().pause) fn(false);
        if (standalone) {
            const std::int64_t now = platform::monotonic_ns();
            std::int64_t away = 0;
            if (!suspend_seen) ++report.unannounced_resumes;
            // inside the background hold the hold's own time is the one correction of that stretch: the Resumed only ends the park
            if (!holding_in_background) {
                away = suspend_seen ? now - suspend_mono : std::min(platform::suspend_state().last_counted_ns, now - last_frame_ns);
                // never more than the gap since the last frame: frames that ran while suspended (a quit the game refused) already took theirs
                away = std::clamp<std::int64_t>(away, 0, std::max<std::int64_t>(0, now - last_frame_ns));
                last_frame_ns += away;
                start_ns += away;
                frame_away_ns += away;
                report.away_ns += away;
            }
            parked = suspend_seen = false;
            resume_frames = 3;
            report.slept_ns += e.slept_ns;
            if (audio_attached && game_armed) audio::engine().hold(audio::HoldReason::Suspended, false);
            core::emit(core::Severity::Info, "player", "resumed after " + std::to_string(e.slept_ns / 1'000'000) + " ms away, " + std::to_string(away / 1'000'000) + " ms out of the frame clock");
            if (!game_armed) return;
        }
        const auto lock = scripting::bindings::lock_services();
        detail::run_resumed_listeners(e.slept_ns);
        scripting::bindings::notify_resumed(e.slept_ns);
    }

    // A Suspending event: an attached host's owner hears it here; a standalone host without its handler parks from here.
    void on_suspending_event() {
        if (!standalone) {
            const platform::SuspendState st = platform::suspend_state();
            const platform::SuspendNotice notice{st.cause, st.budget_ns, st.suspends, st.began_ns};
            const auto lock = scripting::bindings::lock_services();
            detail::run_suspending_listeners(notice);
            scripting::bindings::notify_suspending(notice);
            return;
        }
        if (suspend_seen) return;
        suspend_seen = parked = true;
        const std::int64_t began = platform::suspend_state().began_ns;
        suspend_mono = began > 0 ? began : platform::monotonic_ns();
    }

    // While suspended the loop runs no frame: it waits, serves a low memory warning and a quit, and goes on at the Resumed.
    void park_while_suspended() {
        if (!parked || !standalone || closed || scripting::bindings::quit_pending()) return;
        const std::int64_t start = platform::monotonic_ns();
        std::vector<platform::Event> events;
        int code = 0;
        while (parked && !closed && !scripting::bindings::quit_pending()) {
            // a termination signal ends the park as it ends a frame
            if (persist::exit_requested(code)) {
                scripting::bindings::request_quit(scripting::bindings::QuitReason::Signal, code);
                break;
            }
            (void)platform::wait_while_suspended();
            (void)platform::poll_events(events);
            for (const platform::Event& e : events) if (!end_event(e)) handle_event(e);
            if (low_memory_pending && game_armed) {
                const auto lock = scripting::bindings::lock_services();
                release_for_low_memory();
            }
        }
        core::emit(core::Severity::Trace, "player", "parked " + std::to_string((platform::monotonic_ns() - start) / 1'000'000) + " ms while suspended");
    }

    // A close or a system quit asks the game to end; nobody sees a game under the splash, so there its end is decided at once.
    bool end_event(const platform::Event& e) {
        if (!standalone || !(e.type == platform::EventType::Quit || (e.type == platform::EventType::WindowClose && e.window == window))) return false;
        const scripting::bindings::QuitReason why = e.type == platform::EventType::WindowClose ? scripting::bindings::QuitReason::WindowClosed
                                                  : e.session_end ? scripting::bindings::QuitReason::SessionEnd : scripting::bindings::QuitReason::SystemQuit;
        // a host that let its view go ends the game at once: there is no window left to ask in
        scripting::bindings::request_quit(why, 0, !hidden && !platform::window_hosted(window));
        return true;
    }

    // Every setting of the project a loader honours, before anything of the game runs (manual 11, "Project settings in every host").
    void load_project_settings() {
        const scene::ProjectHost host = options.server ? scene::ProjectHost::Server : options.built_player || !options.manifest.empty() ? scene::ProjectHost::Built : scene::ProjectHost::Play;
        for (const std::string& i : scene::load_project(host, project, options.profile, options.family, this)) core::emit(core::Severity::Warning, "player", i);
        project_loaded = true;
    }

    bool start(std::string& error) {
        if (startup_state != State::Initial) { error = "the host already started"; return false; }
        if (!detail::validate_load_options(options, error)) return false;
        report.async_loads = options.async_loads;
        if (!bench_external && !detail::validate_bench_options(options, error)) return false;
        standalone = true;
        asset_lists_before = assets::asset_lists_read();
        lists_hold.emplace();
        project_folder = platform::normalize(options.project);
        had_asset_cache = !options.manifest.empty() || platform::exists(platform::join(project_folder, "cache/index.json"));
        if (!scene::begin_project_read(project_folder, start_file_step_snap, error)) return false;
        if (!project.open(project_folder, error)) {
            std::vector<std::string> step_changed;
            std::string step_err;
            bool dead_step = false;
            if (!scene::end_project_read(start_file_step_snap, step_changed, step_err, &dead_step) && !dead_step &&
                scene::begin_project_read(project_folder, start_file_step_snap, error) && project.open(project_folder, error)) {
                error.clear();
            } else {
                if (!step_err.empty()) error = step_err;
                else error = "the project at " + project_folder + " did not open: " + error;
                return false;
            }
        }
        scene::set_left_out_files(scene::LeftOutFiles::of(options.left_out, project));
        scene::left_out_files().take_from(project);
        if (!assets::project_has_modules(project.folder(), error)) return false;
        if (std::string target; project.cache_outside(target)) core::emit(core::Severity::Warning, "player", "the project's cache folder is a link to " + target + ", outside the project; derived files are read and written there");
        for (const std::string& unknown : project.unknown_keys()) core::emit(core::Severity::Warning, "player", unknown);
        for (const std::string& unknown : assets::package_unknown_keys(project.folder())) core::emit(core::Severity::Warning, "player", unknown);
        for (const std::string& line : assets::missing_tools_lines(project.folder())) core::emit(core::Severity::Info, "player", line);
        {
            const Value* prof = nullptr;
            for (const scene::Profile& pr : project.profiles()) if (pr.name == options.profile) prof = &pr.settings;
            splash::SplashSettings splash_check;
            std::vector<std::string> splash_issues;
            (void)splash::settings_from_json(splash::project_splash_json(project.settings(), prof), splash_check, splash_issues);
            for (const std::string& si : splash_issues) {
                const std::string_view body = si.rfind("splash: ", 0) == 0 ? std::string_view(si).substr(8) : std::string_view(si);
                core::emit(core::Severity::Warning, "splash", std::string(body));
            }
        }
        if (!load_input(error)) return false;
        if ((bench_external || !options.bench_record.empty()) && !options.input.empty()) {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(options.input, bytes)) { error = "input script " + options.input + " cannot be read"; return false; }
            bench_input_hash = core::sha256(bytes).hex();
        }
        if (!bench_external && !options.bench_record.empty()) {
            core::profiler_attach();
            core::reset();
            bench_profiler_attached = true;
        }
        if (!options.zones.empty()) zones_first = core::current_frame() + kZonesWarmup;
        load_project_settings();
        if (!build::read_hardware_test_settings(project.settings(), hardware_settings, error)) return false;
        settings = read_settings(project, options.family);
        if (!settings.issue.empty()) {
            core::emit(core::Severity::Warning, "player", settings.issue);
            report.issues.push_back(settings.issue);
        }
        platform::set_data_path(project_folder);
        std::string refusal;
        if (const std::string name = platform::confined_game_name(settings.product, refusal); !name.empty() || refusal.empty()) platform::set_application_name(name);
        else {
            core::emit(core::Severity::Error, "player", refusal);
            report.issues.push_back(refusal);
        }
        if (refusal.empty() && platform::bundle_has_storage_attributes()) (void)platform::apply_bundle_storage_attributes(platform::persistent_data_path(), platform::temporary_cache_path());
        report.fail_on = options.fail_on.value_or(FailOn::None);
        if (const Value* player = project.settings().find("player")) {
            if (const Value* kinds = player->find("intended_streaming")) {
                if (kinds->type() != core::json::Type::Array) {
                    error = "player.intended_streaming takes a list of upload kinds";
                    return false;
                }
                for (const Value& v : kinds->as_array()) {
                    if (v.type() != core::json::Type::String || (v.as_string() != "mesh upload" && v.as_string() != "texture upload" &&
                        v.as_string() != "render texture" && v.as_string() != "font atlas" && v.as_string() != "glyph page")) {
                        error = "unknown player.intended_streaming kind " + core::json::write(v);
                        return false;
                    }
                    intended_streaming.insert(v.as_string());
                }
            }
            // the fail level: --fail-on over the project's player.fail_on, which is checked either way (manual 26, "Issues and the exit code")
            if (const Value* level = player->find("fail_on")) {
                FailOn from_project = FailOn::None;
                if (level->type() != core::json::Type::String || !fail_on_from(level->as_string(), from_project)) {
                    error = "player.fail_on is " + core::json::write(*level) + ": none, error or warning";
                    return false;
                }
                if (!options.fail_on) report.fail_on = from_project;
            }
            if (options.run_protocol.empty()) if (const Value* path = player->find("run_protocol")) options.run_protocol = path->as_string();
            if (options.protocol_interval == 0) if (const Value* interval = player->find("protocol_interval")) {
                if (!interval->is_number() || !std::isfinite(interval->as_double()) || interval->as_double() < 0.001 || interval->as_double() > 3600) {
                    error = "player.protocol_interval takes seconds from 0.001 to 3600";
                    return false;
                }
                options.protocol_interval = interval->as_double();
            }
#if JAGE_PLAYER_ANNOTATE_OVERLAY
            if (options.development && !options.server && !options.headless && !options.test_scene) {
                const auto* seconds = player->find("annotate_clip_seconds");
                const auto* size = player->find("annotate_clip_width");
                if (seconds && (seconds->type() != core::json::Type::Int || seconds->as_int() < 0 || seconds->as_int() > 15)) {
                    error = "player.annotate_clip_seconds takes an integer from 0 to 15";
                    return false;
                }
                if (size && (size->type() != core::json::Type::Int || size->as_int() < 160 || size->as_int() > 1280)) {
                    error = "player.annotate_clip_width takes an integer from 160 to 1280";
                    return false;
                }
                if (seconds && seconds->as_int() > 0) {
                    annotate_clips = std::make_unique<annotate::ClipRing>(static_cast<std::uint32_t>(seconds->as_int()),
                                                                         size ? static_cast<std::uint32_t>(size->as_int()) : 640u);
                }
            }
            if (options.annotate_hotkey.empty()) {
                if (const Value* hk = player->find("annotate_hotkey"); hk != nullptr && hk->type() == core::json::Type::String)
                    options.annotate_hotkey = hk->as_string();
            }
#endif
        }
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (options.development && !options.server && !options.headless && !options.test_scene) {
            if (!options.annotate_hotkey.empty() && !annotate::parse_hotkey(options.annotate_hotkey, annotate_hotkey, error)) return false;
            annotate_overlay = std::make_unique<annotate::Overlay>();
        }
        annotate::set_service_available(options.development && !options.server);
        annotate_service_bound = true;
#else
        annotate::set_service_available(false);
        annotate_service_bound = true;
#endif
        detail::bind_protocol(&protocol);
        if (!options.run_protocol.empty() && !protocol.start(options.run_protocol, options.protocol_interval == 0 ? 1 : options.protocol_interval)) {
            error = "the run protocol did not start";
            return false;
        }
        platform::install_termination_handler();
        termination_held = true;
        persist::clear_exit_request();
        scripting::reset_script_faults();
        settings_before = scripting::bindings::run_settings();
        termination_wait_before = platform::termination_wait_ms();
        platform::set_termination_wait_ms(settings.quit_grace_seconds > 0 ? static_cast<int>(settings.quit_grace_seconds * 1000.0f) + 500 : 600'000);
        scripting::bindings::set_quit_grace(settings.quit_grace_seconds);
        scripting::bindings::set_suspend_save(settings.suspend_save_seconds);
        if (platform::previous_run_ended_suspended()) core::emit(core::Severity::Info, "player", "the run before this one ended while suspended");
        platform::set_suspend_handler(&on_suspend_notice, this);
        suspend_handler_set = true;
        report.fullscreen = options.fullscreen.value_or(settings.fullscreen);
        scripting::bindings::set_window_mode_default(report.fullscreen ? static_cast<int>(platform::WindowMode::FullScreenWindow) : static_cast<int>(platform::WindowMode::Windowed));
        const int initial_vsync = options.vsync.has_value() ? *options.vsync : settings.vsync;
        if (initial_vsync >= 0) platform::set_vsync_count(initial_vsync);
        previous_late_input = platform::late_input();
        platform::set_late_input(options.late_input.value_or(settings.late_input));
#if JAGE_OS_MACOS || defined(_WIN32)
        time_input = detail::live_input(options);
#endif
        rate_policy = settings.frame_rate_policy;
        if (!options.frame_rate_policy.empty()) (void)detail::parse_frame_rate_policy(options.frame_rate_policy, rate_policy);
        base_vsync = std::max(1, platform::vsync_count());
        // half paces as the quality level's vsync count 2 does: every second tick, presented for two periods, two base steps a frame
        if (!options.vsync.has_value() && rate_policy == detail::FrameRatePolicy::Half) platform::set_vsync_count(2 * base_vsync);
        report.vsync = platform::vsync_count();
        screen_before = platform::keep_screen_on() ? 1 : 0;
        (void)platform::set_keep_screen_on(settings.keep_screen_on);
        platform::set_back_default(settings.back_default);
        apply_controller_mappings();
        if (options.tts == "null" && platform::speech::selected() != platform::speech::Backend::Null) {
            platform::speech::select(platform::speech::Backend::Null);
            speech_selected = true;
        }
        if (!options.pipeline_list.empty()) r::record_pipelines(true);
        if (!options.input.empty() || options.fixed_hz != 0 || options.frames != 0) {
            platform::set_class_from_hardware(false);
            hardware_class_disabled = true;
        }
        if (!run_start_gate(error)) return false;
        if (!choose_graphics_class(error)) return false;
        if (!options.headless && !options.server) {
            JAGE_PROFILE_ZONE("ui.prepare_key_labels", "ui");
            ui::prepare_key_labels();
        }
        startup_state = State::Window;
        return true;
    }

    // Android: the class every device of this start takes, from player.android_graphics, the driver lists, the classes the build runs and
    // the start guard (manual 08, "Selection at start"); a device without a class ends the start with the dialog's text and exit code 3.
    bool choose_graphics_class(std::string& error) {
        if (options.headless || !options.backend.empty() || core::platform_descriptor::kName != std::string_view("android")) return true;
        r::GraphicsChoice choice = r::GraphicsChoice::Auto;
        if (const Value* player = project.settings().find("player"))
            if (const Value* g = player->find("android_graphics"))
                if (g->type() != core::json::Type::String || !r::parse_graphics_choice(g->as_string(), choice)) {
                    std::string shown = core::json::write(*g);
                    while (!shown.empty() && shown.back() == '\n') shown.pop_back();
                    error = "player.android_graphics is " + shown + ": auto, vulkan or gles";
                    return false;
                }
        r::DriverList list, rows;
        std::string list_error, file;
        if (!r::engine_driver_list(list, list_error)) core::emit(core::Severity::Error, "player", "the engine's driver list: " + list_error);
        if (!r::read_project_driver_list(project.settings(), project_folder, rows, file, list_error)) core::emit(core::Severity::Warning, "player", list_error + "; the engine's rows decide alone");
        else list = r::merge_driver_lists(list, rows);
        r::StartQuery q;
        if (!r::read_graphics_packs(project.settings(), q.packs, error)) return false;
        q.choice = choice;
        q.list = &list;
        if (!options.device_class.empty()) (void)r::parse_device_class(options.device_class, q.named);
        const std::string engine(core::version_string());
        const std::string dir = platform::persistent_data_path();
        q.vulkan_facts = [](r::DeviceFacts& f, r::FactsProbe level) { return r::vulkan_device_facts(f, true, level); };
        q.gles_facts = [](r::DeviceFacts& f, r::FactsProbe level) { return r::gles_device_facts(f, level); };
        q.guarded = [&](const std::string& driver, std::string& reason) { return r::guarded_failure(dir, driver, engine, &reason); };
        const auto api_text = [](r::GraphicsChoice api) { return std::string(api == r::GraphicsChoice::Vulkan ? "Vulkan" : "OpenGL ES"); };
        bool mark_warned = false, removal_warned = false, record_warned = false;
        std::optional<r::GraphicsChoice> credited_api;  // the API whose dead probe this start found, whichever API's call moved the mark
        bool vulkan_asked = false, gles_asked = false;
        if (dir.empty()) {
            core::emit(core::Severity::Warning, "player", "graphics class: no data folder: a driver that dies in a facts probe or before its first frame is not stepped down");
        } else {
            q.probe_level = [&](r::GraphicsChoice api, r::ProbeRecord& found) {
                bool stored = true;
                r::ProbeRecord credit;
                const r::FactsProbe level = r::probe_level(dir, r::probe_identity(api, engine), &found, &stored, &credit);
                (api == r::GraphicsChoice::Vulkan ? vulkan_asked : gles_asked) = true;
                if (credit.fresh) credited_api = credit.api;
                if (!stored && credit.fresh && !record_warned) {
                    record_warned = true;
                    core::emit(core::Severity::Warning, "player", "graphics class: the failed record did not write into " + dir + ": the step holds for this start only");
                }
                if (credited_api == api) found.fresh = true;
                return level;
            };
            q.probe_begins = [&](r::GraphicsChoice api, r::FactsProbe level, bool retry) {
                r::ProbeRecord mark = r::probe_identity(api, engine);
                mark.level = level;
                mark.retry = retry;
                if (r::write_probe_mark(dir, mark) || mark_warned) return;
                mark_warned = true;
                core::emit(core::Severity::Warning, "player", "graphics class: the probe mark did not write into " + dir + ": a driver that dies in a facts probe is not stepped down");
            };
            q.probe_ended = [&](r::GraphicsChoice api, r::FactsProbe level) {
                if (r::probe_returned(dir, r::probe_identity(api, engine), level) || removal_warned) return;
                removal_warned = true;
                core::emit(core::Severity::Warning, "player", "graphics class: the probe mark could not be removed from " + dir + ": the next start steps " + api_text(api) + " down");
            };
        }
        startup::mark("graphics_probes_begin");
        const r::StartChoice start = r::choose_start_class(q);
        startup::mark("graphics_class_chosen");
        if (credited_api && !(*credited_api == r::GraphicsChoice::Vulkan ? vulkan_asked : gles_asked)) {
            const std::string api = api_text(*credited_api);
            core::emit(core::Severity::Warning, "player", "graphics class: " + api + " facts probe: died in the last start; recorded, " + api + " is asked at the stepped level from its next probe");
        }
        if (!start.error.empty()) { error = start.error; return false; }
        const r::Selection& chosen = start.selection;
        const std::string& driver = start.driver;
        if (q.named != r::DeviceClass::None) choice = r::is_gl_class(q.named) ? r::GraphicsChoice::Gles : r::GraphicsChoice::Vulkan;
        for (const std::string& n : chosen.notes) {
            const bool failed_program = !start.failed_reason.empty() && n.starts_with("an earlier start's program failed on ");
            const bool fresh_probe = (start.vulkan_fresh && n.starts_with("Vulkan facts probe: ")) || (start.gles_fresh && n.starts_with("OpenGL ES facts probe: "));
            core::emit(failed_program || fresh_probe ? core::Severity::Warning : core::Severity::Info, "player", "graphics class: " + n);
        }
        if (chosen.cls == r::DeviceClass::None) {
            error = r::no_class_message(chosen);
            return false;
        }
        core::emit(core::Severity::Info, "player", "graphics class: " + std::string(r::device_class_name(chosen.cls)));
        r::set_process_device_class(chosen.cls, chosen.off);
        if (r::is_gl_class(chosen.cls)) r::set_process_facts_probe(start.gles_level);
        class_chosen = true;
        android_class = chosen.cls;
        class_auto = choice == r::GraphicsChoice::Auto;
        class_driver = driver;
        failed_dir = dir;
        probe_dir = dir;
        healthy_vulkan.store(!dir.empty() && start.vulkan_level == r::FactsProbe::Minimal);
        healthy_gles.store(!dir.empty() && start.gles_level == r::FactsProbe::Minimal);
        if (choice == r::GraphicsChoice::Auto && !dir.empty()) {
            if (r::write_guard(dir, {chosen.cls, driver, engine, {}})) {
                guard_dir = dir;
                guard_open.store(true);
            } else {
                core::emit(core::Severity::Warning, "player", "the start guard's file did not write into " + dir + ": a start that dies before its first frame is not stepped down");
            }
        }
        return true;
    }

    // The game's first presented frame, after its device and its first pipelines: the start guard's file goes (manual 08, "Start guard").
    void first_frame_reached() {
        startup::mark("first_frame_presented");
        if (guard_open.exchange(false)) r::clear_guard(guard_dir);
        note_healthy_starts();
        note_indexed_failure();
    }
    // A start whose facts probe ran minimal reached its first frame: its record counts it (manual 08, "Start guard").
    void note_healthy_starts() {
        bool warned = false;
        for (const r::GraphicsChoice api : {r::GraphicsChoice::Vulkan, r::GraphicsChoice::Gles}) {
            if (!(api == r::GraphicsChoice::Vulkan ? healthy_vulkan : healthy_gles).exchange(false)) continue;
            if (r::note_healthy_start(probe_dir, r::probe_identity(api, core::version_string())) || warned) continue;
            warned = true;
            core::emit(core::Severity::Warning, "player", "graphics class: the healthy start did not write into " + probe_dir + ": it is not counted");
        }
    }
    // A program of gl32's form that did not link on this driver: its record steps the next start down to gl31 (manual 08, "Start guard").
    void note_indexed_failure() {
        if (!class_auto || android_class != r::DeviceClass::Gl32 || device == nullptr || indexed_failure_noted.load()) return;
        const std::string failure = r::gles::indexed_form_failure(*device);
        if (failure.empty() || indexed_failure_noted.exchange(true)) return;
        if (!r::write_failed_class(failed_dir, {r::DeviceClass::Gl32, class_driver, std::string(core::version_string()), failure}))
            core::emit(core::Severity::Warning, "player", "the start guard's failed record did not write into " + failed_dir + ": the next start takes gl32 again");
        core::emit(core::Severity::Warning, "player", "graphics class: a program of gl32's shader form failed on this driver (" + failure + "); the next start takes gl31");
    }

    // The splash runs before a game somebody watches start: a window on the wall clock that neither ends by itself nor is scripted, or --splash.
    // the frame may wait for loading: pictures compared by frame number, never the editor's host
    bool waits_for_loads() const { return !embedded && (options.shader_census || (options.fixed_hz != 0 && !options.async_loads)); }
    // a run that ends with a picture of its last frame (--screenshot, --compare, --write-reference): its caller asked for the finished scene
    bool takes_picture() const { return !embedded && options.frames != 0 && !options.screenshot.empty(); }
    bool frames_wait() const { return embed_waits || waits_for_loads() || (!options.async_loads && takes_picture()); }
    bool scripted_run() const { return options.shader_census || options.fixed_hz != 0 || !options.input.empty(); }
    bool deterministic_run() const { return scripted_run() && !options.async_loads; }
    // what is not there yet comes with a later frame: not for a picture, a recording or a measurement of the finished scene
    bool scene_arrives() const {
        return !frames_wait() && !pictures_by_frame() && !bench_external && options.bench_record.empty() && options.frame_times.empty() && options.pass_times.empty() && options.zones.empty() && !options.gpu_frame_times;
    }
    // so are a recording's pictures and an input script's: a program still in the making would be missing from them
    bool pictures_by_frame() const { return !options.async_loads && (takes_picture() || !options.record.empty() || input_pictures); }
    // The scene's bind makes the impostors the cache lacks: for a picture, a recording or a measurement, and for an attached host's owner.
    bool impostors_wait() const {
        if (options.async_loads && !embedded) return false;
        return frames_wait() || pictures_by_frame() || bench_external || options.gpu_frame_times ||
               (!embedded && (!standalone || detail::exact_run(options)));
    }
    // jage play shows the game as soon as it is ready; a built game, a fixed clock and --full-splash show the logos to their end
    bool logos_in_full() const { return options.built_player || !options.manifest.empty() || options.full_splash || options.fixed_hz != 0; }
    bool splash_wanted() const {
        if (options.headless || options.splash == SplashMode::Off) return false;
        if (options.splash == SplashMode::On) return true;
        return detail::watched(options) && !platform::batch_mode();
    }

    // One window step, then the same loader for every standalone start.
    bool begin_loading(std::string& error) {
        if (splash_wanted()) {
            stage = std::make_unique<SplashStage>();
            stage->read_settings(project, options.profile);
            float background[3];
            stage->background(background);
            if (!open_window(error, background)) return false;
            platform::suspend_input(true);
            scripting::bindings::hold_cursor(true);
            scripting::bindings::set_hidden(true);
            const std::uint32_t vsync = static_cast<std::uint32_t>(std::max(0, platform::vsync_count()));
            stage->set_validation(options.validation);
            if (!stage->open(window, width, height, options.fixed_hz, vsync, !frames_wait() && !pictures_by_frame(), error)) {
                error = "the splash did not start: " + error;
                report.device_refusal = stage->refusal();
                return false;
            }
            report.splash = true;
            if (window != 0) show_game_window();
        } else if (!open_window(error)) {
            return false;
        }
        // this thread is outside the job pool while the loader holds its main thread
        jobs::release_main();
        scripting::bindings::set_input_loading(true);
        // The canvas worker owns device creation and submission across browser callbacks.
        if constexpr (core::platform_descriptor::kName == "web") {
            load();
            scripting::bindings::set_input_loading(false);
            jobs::adopt_main();
            schema::set_owner_thread();
            startup_state = State::Loaded;
            return true;
        }
        loader_running = true;
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* self) { static_cast<Impl*>(self)->load(); }, this, loader_thread)) {
            loader_running = false;
            scripting::bindings::set_input_loading(false);
            jobs::adopt_main();
            schema::set_owner_thread();
            error = "the loader thread could not start";
            return false;
        }
        // the start's status pass builds while the loader already runs; no picture waits for it but one that is taken
        if (stage) stage->prepare_loading(!frames_wait());
        startup_state = State::Loading;
        return true;
    }

    // A signal while the game loads: the loader stops at its next step, and the process ends when that step does not come back.
    void end_load_at_signal() {
        const std::int64_t now = platform::monotonic_ns();
        if (load_signal_ns == 0) {
            if (!persist::exit_requested(report.exit_code)) return;
            load_signal_ns = now;
            closed = report.game_quit = true;
        }
        if (now - load_signal_ns < kLoadEndNs) return;
        core::emit(core::Severity::Error, "player", "the game's load did not stop within " + std::to_string(kLoadEndNs / 1'000'000) + " ms of the signal: the process ends with exit code " +
                                                        std::to_string(scripting::bindings::kQuitGraceExitCode));
        (void)std::fflush(stdout);
        (void)std::fflush(stderr);
        assets::DerivationCache::remove_process_hold_files();
        scripting::clr_forget_runtime_files();
        platform::exit_now(scripting::bindings::kQuitGraceExitCode);
    }

    // A pending load returns to the caller after one event pump and at most one splash picture.
    void loading_frame() {
        if (load_done.load()) {
            platform::join_thread(loader_thread);
            scripting::bindings::set_input_loading(false);
            loader_running = false;
            jobs::adopt_main();
            schema::set_owner_thread();
            (void)scripting::managed_control(JAGE_CONTROL_RENDER_ADOPT);
            startup_state = State::Loaded;
            return;
        }
        fit_shown_window();
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
        for (const platform::Event& e : events) handle_event(e);
        end_load_at_signal();
        if (closed && !load_cancel.exchange(true) && window != 0) platform::show_window(window, false);
        if (stage && pending_width != 0 && pending_height != 0) stage->resize(pending_width, pending_height);
        if (!stage || closed || minimized || options.fixed_hz != 0) {
            wait_until_ns = platform::monotonic_ns() + (stage ? 8'000'000 : 2'000'000);
            return;
        }
        feed_splash();
        std::string error;
        if (!stage->frame(error)) {
            core::emit(core::Severity::Error, "player", "splash: " + error);
            wait_until_ns = platform::monotonic_ns() + 8'000'000;
        } else if (!stage->paced()) {
            wait_until_ns = platform::monotonic_ns() + 2'000'000;
        }
    }

    bool finish_loading(std::string& error) {
        if (!load_ok) {
            if (window != 0) platform::show_window(window, false);
            error = load_error.empty() ? "the game load did not complete" : load_error;
            return false;
        }
        schema::set_owner_thread();
        if (!gamepads.empty()) {
            std::vector<platform::Event> events;
            (void)platform::poll_events(events);
            for (const platform::Event& event : events) handle_event(event);
            if (!gamepads.start(error)) return false;
        }
        if (!stage) {
            if (window != 0 && platform::native_surface(window).layer_or_hwnd != nullptr && !open_swapchain(error)) return false;
            // the frames before play note what they make, as the splash's hidden frames do
            r::note_objects(true);
            (void)r::take_noted_objects();
            // a hold the game asked for while it booted: its first update already runs hidden
            if (float timeout = 0; scripting::bindings::splash_held(timeout)) {
                held_start = true;
                scripting::bindings::set_hidden(true);
                SplashStage::project_background(project, options.profile, hold_clear);
            }
            start_ns = last_frame_ns = platform::monotonic_ns();
            return arm_session_end();
        }
        // the game's frames start now, hidden: the splash presents on its own thread until the logos ran out and the game is ready
        // a window without a size yet (Android behind the lock screen) gets its target with the first size
        if (window != 0 && width != 0 && height != 0 && !make_offscreen(error)) return false;
        if (!present_splash()) { error = "the splash's thread could not start"; return false; }
        hidden = true;
        r::note_objects(true);
        thread_start();
        steps_seen = sim != nullptr ? sim->step() : 0;
        pictures_at_load = stage->pictures();
        report.hidden_audio_paused = audio_attached;
        start_ns = last_frame_ns = platform::monotonic_ns();
        return arm_session_end();
    }

    // Before each frame of the splash, on the thread that presents it: the loading screen's values, and whether it is up.
    void feed_splash() {
        feed_loading();
        scripting::bindings::set_loading_screen_shown(stage->loading_up());
    }
    bool present_splash() {
        return stage->present_on_thread([](void* self) { static_cast<Impl*>(self)->feed_splash(); }, this, options.fixed_hz != 0);
    }
    void take_stage_issues() {
        if (issues_taken || !stage) return;
        issues_taken = true;
        auto add_stage_issue = [&](const std::string& i) {
            const std::string line = i.rfind("splash:", 0) == 0 || i.rfind("splash (", 0) == 0 ? i : ("splash: " + i);
            if (std::find(report.issues.begin(), report.issues.end(), line) == report.issues.end()) report.issues.push_back(line);
        };
        for (const std::string& i : stage->issues()) add_stage_issue(i);
        for (const std::string& i : stage->fade_issues()) add_stage_issue(i);
    }

    // The wait between two hidden frames ends early with a loaded asset the next one takes or with the last program in the making.
    void wait_for_arrivals() {
        const renderer::StreamedAssets* assets = active_streamer();
        const bool programs = renderer && renderer->off_frame_work().unfinished != 0;
        const std::int64_t from = platform::monotonic_ns();
        for (std::int64_t left = wait_until_ns - platform::monotonic_ns(); left > 0; left = wait_until_ns - platform::monotonic_ns()) {
            if ((assets != nullptr && assets->arrived()) || (programs && renderer->off_frame_work().unfinished == 0) || (renderer && renderer->reflection_probes_go_on())) break;
            platform::sleep_ns(std::min(left, kHiddenLookNs));
        }
        report.hidden_waited_ms += static_cast<double>(platform::monotonic_ns() - from) / 1e6;
    }
    // A game frame under the splash's own frames: is the game ready (its release, the settle, the hold's time).
    void hidden_frame(bool screen_wanted, std::uint64_t objects) {
        const std::uint64_t frame = report.frames + 1;
        ++report.hidden_frames;
        if (!audio_attached || !audio::engine().silenced()) report.hidden_audio_paused = false;
        float timeout = 0;
        bool held = scripting::bindings::splash_held(timeout);
        const double waited = options.fixed_hz != 0 ? static_cast<double>(report.frames) / options.fixed_hz : static_cast<double>(platform::monotonic_ns() - start_ns) / 1e9;
        if (held && waited >= static_cast<double>(timeout)) {
            core::emit(core::Severity::Warning, "player", "the game held the splash for " + std::to_string(timeout).substr(0, 5) + " s without Application.ReleaseSplash: the splash fades now");
            scripting::bindings::release_splash();
            held = false;
            settled = true;
        }
        // a frame fed a step that the simulation did not take (paused) counts as one: only steps run the game's code
        const std::uint64_t step = sim != nullptr ? sim->step() : steps_seen + 1;
        const std::uint64_t took = std::max<std::uint64_t>(step - steps_seen, feeding ? 1 : 0);
        steps_seen = step;
        // a scene load that asked for the loading screen holds as HoldSplash does, until it ends; the settle starts after it
        const bool hold = held || screen_wanted;
        hold_was = hold;
        if (hold) {
            ++report.splash_held_frames;
            settled = false;
            release_environment = {};  // the light of what is loaded now is waited for anew
            frames_after_steps = 0;
            // after a scene load the game's next ten steps run hidden too; Application.ReleaseSplash is the game's own word
            steps_hidden = screen_wanted ? 0 : steps_hidden + took;
        } else {
            steps_hidden += took;
            if (steps_hidden >= kSettleSteps) ++frames_after_steps;
        }
        if (hold) release_program_wait();
        else settle_hidden_frame(objects);
        hidden_built = log_built("built in hidden frame " + std::to_string(frame)) != 0;
        if (stage->logos_done() && report.logos_frame == 0) report.logos_frame = frame;
        if (hold || !settled) return;
        // its light comes here too, where no display paces the frames; what is left of its time counts on under the cover
        const UiHold light = options.fixed_hz != 0 ? UiHold::Release : environment_hold(release_environment);
        if (light == UiHold::Hold) { ++report.environment_held_frames; return; }
        if (light == UiHold::Release) {
            tell_light_wait(release_environment);
            release_environment.lacks.clear();
        }
        startup_state = State::Logos;
        report.built_before_ready = report.frames > 0 ? objects - objects_seen : objects;
        if (!start_programs) release_hidden_frame(frame);
    }

    void settle_hidden_frame(std::uint64_t objects) {
        if ((settled || steps_hidden >= kSettleSteps) && hold_for_programs()) return;
        if (settled) return;
        settled = programs_timed_out || (!start_programs && frames_after_steps > kSettleFrames) || (frames_after_steps > 1 && objects == objects_seen);
        if (!settled) ++report.splash_settle_frames;
    }

    void release_hidden_frame(std::uint64_t frame) {
        release_environment.time.hand_over();
        ask_light_again();
        release_program_wait();
        prepared = true;
        if (!logos_in_full()) stage->end_logos();
        report.released_frame = frame;
        startup::mark("splash_released");
    }

    // A release waits for the UI's images, glyphs and async prefabs, kUiHoldCapMs of wall time at most, then warns once (manual 26, "Startup").
    renderer::StreamedAssets* active_streamer() const noexcept { return client_stream ? client_stream->assets() : prefab_assets.get(); }
    std::size_t glyphs_pending() const { return glyph_clock_wall ? scripting::bindings::ui_glyphs_pending() : 0; }
    // the texts the last paint drew waiting: a paint can lay a text out again after the check and ask for its glyphs there
    std::size_t texts_waiting() const { return glyph_clock_wall ? scripting::bindings::ui_texts().waiting : 0; }
    static std::string ui_waited(std::size_t glyphs, std::size_t waiting) {
        std::string out = glyphs != 0 ? std::to_string(glyphs) + " UI glyphs pending" : std::to_string(waiting) + " UI texts drawn waiting";
        out += " after " + std::to_string(kUiHoldCapMs) + " ms held for them";
        if (glyphs != 0) out += ": " + scripting::bindings::ui_glyphs_pending_names();
        if (glyphs != 0 && waiting != 0) out += ", and " + std::to_string(waiting) + " texts drawn waiting";
        return out;
    }
    // one deadline per release for its images, glyphs and prefabs, from its first held frame: wall time, or held frames x step on a fixed clock
    std::uint64_t waited_ns(UiWait& w, bool pending) const {
        const auto now = static_cast<std::uint64_t>(platform::monotonic_ns());
        if (!w.on) {
            if (!pending) return 0;
            w = UiWait{true, now, 0};
        } else {
            ++w.frames;
        }
        return options.fixed_hz != 0 ? w.frames * 1000000000ull / options.fixed_hz : now - w.from_ns;
    }
    std::size_t prefabs_pending() const { const renderer::StreamedAssets* s = active_streamer(); return s != nullptr ? s->prefabs_pending() : 0; }
    renderer::ImpostorWork impostor_work() const { const renderer::ImpostorsBeside* b = renderer ? renderer->impostors_beside() : nullptr; return b != nullptr ? b->work() : renderer::ImpostorWork{}; }
    // the impostors read from the cache count, those to be made never do
    std::size_t assets_pending() const { const renderer::StreamedAssets* s = active_streamer(); return (s != nullptr ? s->assets_pending() : 0) + impostor_work().loading; }
    // the cap's Warning: prefabs alone as before, else prefabs and assets with both named
    std::string pending_held(std::size_t prefabs, std::size_t assets) const {
        const renderer::StreamedAssets* s = active_streamer();
        const std::string held = " pending after " + std::to_string(kUiHoldCapMs) + " ms held for them: ";
        if (assets == 0) return std::to_string(prefabs) + " prefabs" + held + (s != nullptr ? s->prefabs_pending_names() : std::string());
        const std::uint32_t impostors = impostor_work().loading;
        return std::to_string(prefabs) + " prefabs and " + std::to_string(assets) + " assets" + (impostors != 0 ? ", " + std::to_string(impostors) + " of them impostors," : "") + held + (s != nullptr ? s->pending_names() : std::string());
    }
    // the ids the game wrote into its MeshRenderers up to this decision count in it: no release before this frame's extract saw them
    void await_written() {
        if (!renderer) return;
        if (ecs::World* w = current_presented_world()) renderer->await_world(*w);
    }
    // A cover stays until the frames shade with the environment its last frame changed: a bake spread over frames switches frames later (manual 15).
    UiHold environment_hold(EnvironmentWait& w) {
        if (!renderer) return UiHold::Release;
        const renderer::FrameOverride& o = renderer->frame_override();
        // the air that frame asked for, or one that followed it: a game that changes its air every frame holds no screen
        if (!w.asked) { w.asked = true; w.air = o.environment_air; }
        const bool air = (o.environment_air_shown == o.environment_air || static_cast<std::int32_t>(o.environment_air_shown - w.air) >= 0) && !renderer->sky_comes();
        if (!w.set && air) { w.set = true; w.change = renderer->environment_change(); }
        const bool sky = !w.set, bake = w.set && static_cast<std::int32_t>(renderer->environment_shown() - w.change) < 0, probes = renderer->reflection_probes_come() || renderer->reflection_probes_due();
        const bool pending = sky || bake || probes;
        if (pending) {
            w.lacks = sky ? "its sky" : bake ? "its ambient light" : "a reflection probe's capture";
            if (!sky && !bake) if (const renderer::Renderer::ProbeWaits p = renderer->reflection_probe_waits(); !p.lacks.empty()) w.lacks += " (" + std::to_string(p.captures) + " to come) that lacks " + p.lacks;
            renderer->stand_environment();  // behind the cover nobody sees a step, and the fade would hold it longer
        }
        const bool drawing = &w == &screen_environment && renderer->programs_in_making() != 0;
        return w.time.hold(pending || drawing, waited_ns(w.wait, pending || drawing));
    }
    static void tell_light_wait(const EnvironmentWait& w) {
        if (w.time.waited != 0 && !w.lacks.empty()) core::emit(core::Severity::Info, "player", "the cover waited " + std::to_string(w.time.waited / 1'000'000) + " ms for its light, last for " + w.lacks);
    }
    // The next check asks for the light anew; what the hidden frames used of its time stays used.
    void ask_light_again() {
        EnvironmentWait again;
        again.time = release_environment.time;
        again.lacks = std::move(release_environment.lacks);
        release_environment = std::move(again);
    }
    bool release_with_ui(const char* what) {
        await_written();
        const std::size_t pending = scripting::bindings::ui_image_stats().pending(), glyphs = glyphs_pending(), waiting = texts_waiting(), prefab_groups = prefabs_pending(), assets = assets_pending();
        const std::size_t prefabs = prefab_groups + assets;
        const std::uint64_t waited = waited_ns(release_wait, pending != 0 || glyphs != 0 || waiting != 0 || prefabs != 0);
        const double waited_ms = static_cast<double>(waited) / 1e6;
        const UiHold images = ui_hold(pending != 0, waited), texts = ui_hold(glyphs != 0 || waiting != 0, waited), prefabs_h = ui_hold(prefabs != 0, waited);
        if (images != UiHold::Release) report.image_held_ms = waited_ms;
        if (texts != UiHold::Release) report.glyph_held_ms = waited_ms;
        if (images == UiHold::Hold || texts == UiHold::Hold || prefabs_h == UiHold::Hold) {
            if (images == UiHold::Hold) ++report.image_held_frames;
            if (texts == UiHold::Hold) ++report.glyph_held_frames;
            if (prefabs_h == UiHold::Hold) ++report.prefab_held_frames;
            release_settle = true;
            ask_light_again();
            return false;
        }
        // what it waited for is in: the cover stays one frame, which renders it, then until that frame's light is the frames'
        const bool settle = release_settle && images == UiHold::Release && texts == UiHold::Release && prefabs_h == UiHold::Release;
        release_settle = false;
        if (settle) return false;
        const UiHold light = environment_hold(release_environment);
        if (light == UiHold::Hold) { ++report.environment_held_frames; return false; }
        if (light == UiHold::ReleasePending) core::emit(core::Severity::Warning, "player", std::string(what) + " with its light in the making after " + std::to_string(kUiHoldCapMs) + " ms held for it: " + release_environment.lacks);
        else tell_light_wait(release_environment);
        release_environment = {};
        if (images == UiHold::ReleasePending)
            core::emit(core::Severity::Warning, "player", std::string(what) + " with " + std::to_string(pending) + " UI images pending after " + std::to_string(kUiHoldCapMs) + " ms held for them: " + scripting::bindings::ui_images_pending_names());
        if (texts == UiHold::ReleasePending) core::emit(core::Severity::Warning, "player", std::string(what) + " with " + ui_waited(glyphs, waiting));
        if (prefabs_h == UiHold::ReleasePending)
            core::emit(core::Severity::Warning, "player", std::string(what) + " with " + pending_held(prefab_groups, assets));
        release_wait = {};
        report.images_pending_at_release = pending;
        report.images_pending_names = scripting::bindings::ui_images_pending_list();
        report.image_decodes_at_release = scripting::bindings::ui_image_stats().decodes_started;
        report.glyphs_pending_at_release = glyphs;
        report.texts_waiting_at_release = waiting;
        report.prefabs_pending_at_release = prefabs;
        return true;
    }

    // Play without the splash, or loading frames while the game holds its start (manual 26, "Startup").
    void start_without_splash(std::uint64_t objects) {
        float timeout = 0;
        bool held = scripting::bindings::splash_held(timeout);
        const double waited = options.fixed_hz != 0 ? static_cast<double>(report.frames) / options.fixed_hz : static_cast<double>(platform::monotonic_ns() - start_ns) / 1e9;
        if (held && waited >= static_cast<double>(timeout)) {
            char ran[32];
            std::snprintf(ran, sizeof ran, "%.2f", static_cast<double>(platform::monotonic_ns() - start_ns) / 1e9);
            core::emit(core::Severity::Warning, "player", "the game held its start for " + std::to_string(timeout).substr(0, 5) + " s (" + std::to_string(report.frames) + " frames in " + ran +
                                                               " s of frames) without Application.ReleaseSplash: play begins now");
            scripting::bindings::release_splash();
            held = false;
            report.hold_timed_out = true;
        }
        if (held && !held_start) {
            held_start = true;
            scripting::bindings::set_hidden(true);
            SplashStage::project_background(project, options.profile, hold_clear);
        }
        if (!embedded && !start_programs && !programs_followed) thread_start();  // an embedded host's owner says what its pictures wait for
        if (!held && !held_start && sim->step() < kSettleSteps) return;
        if (held_start && held) release_wait = {};
        if (held_start && held) release_program_wait();
        if (held_start && (held || programs_come() || !release_with_ui("play begins"))) {
            ++report.hold_frames;
            return;
        }
        if (held_start) {
            held_start = false;
            scripting::bindings::set_hidden(false);
            report.hold_released_frame = report.frames + 1;
            release_program_wait();
            show_start();
        }
        thread_pipelines();
        begin_play(objects);
    }

    // Whether a text of a frame of play's screen waited for glyphs or a face: the frames until a missed glyph shows.
    void account_play_texts() {
        if (scripting::bindings::ui_texts().waiting == 0) return;
        const std::uint64_t frame = report.frames + 1;
        if (report.play_text_wait_frames++ == 0) report.play_text_wait_first = frame;
        report.play_text_wait_last = frame;
    }

    // A loading screen in play: up while its scene load runs, then while UI images, glyphs or async prefabs are on their way, kUiHoldCapMs at most.
    bool screen_held_for_images(bool screen_wanted) {
        if (screen_wanted) {
            screen_wait = {};
            screen_environment = {};
            screen_held_images = screen_held_glyphs = false;
            screen_was_wanted = true;
            return true;
        }
        if (!screen_was_wanted) return false;
        await_written();
        const std::size_t pending = scripting::bindings::ui_image_stats().pending(), glyphs = glyphs_pending(), waiting = texts_waiting(), prefab_groups = prefabs_pending(), assets = assets_pending();
        const std::size_t prefabs = prefab_groups + assets;
        const std::uint64_t waited = waited_ns(screen_wait, pending != 0 || glyphs != 0 || waiting != 0 || prefabs != 0);
        const UiHold images = ui_hold(pending != 0, waited), texts = ui_hold(glyphs != 0 || waiting != 0, waited), prefabs_h = ui_hold(prefabs != 0, waited);
        screen_held_images = screen_held_images || images != UiHold::Release;
        screen_held_glyphs = screen_held_glyphs || texts != UiHold::Release;
        if (images == UiHold::Hold || texts == UiHold::Hold || prefabs_h == UiHold::Hold) {
            if (images == UiHold::Hold) ++report.screen_image_held_frames;
            if (texts == UiHold::Hold) ++report.screen_glyph_held_frames;
            if (prefabs_h == UiHold::Hold) ++report.screen_prefab_held_frames;
            screen_environment = {};
            return true;
        }
        // the load and what it waited for are in: the screen stays one frame, which renders them, then until that frame's environment is the frames'
        const bool whole = images == UiHold::Release && texts == UiHold::Release && prefabs_h == UiHold::Release;
        if (whole && !screen_environment.settled) { screen_environment.settled = true; return true; }
        const UiHold environment = whole ? environment_hold(screen_environment) : UiHold::Release;
        if (environment == UiHold::Hold) { ++report.screen_environment_held_frames; return true; }
        if (environment == UiHold::ReleasePending) core::emit(core::Severity::Warning, "player", "the loading screen goes with the environment's bake in flight after " + std::to_string(kUiHoldCapMs) + " ms held for it");
        screen_environment = {};
        const double waited_ms = static_cast<double>(waited) / 1e6;
        if (screen_held_images) report.screen_image_held_ms += waited_ms;
        if (screen_held_glyphs) report.screen_glyph_held_ms += waited_ms;
        if (images == UiHold::ReleasePending)
            core::emit(core::Severity::Warning, "player", "the loading screen goes with " + std::to_string(pending) + " UI images pending after " + std::to_string(kUiHoldCapMs) + " ms held for them: " + scripting::bindings::ui_images_pending_names());
        if (texts == UiHold::ReleasePending) core::emit(core::Severity::Warning, "player", "the loading screen goes with " + ui_waited(glyphs, waiting));
        if (prefabs_h == UiHold::ReleasePending)
            core::emit(core::Severity::Warning, "player", "the loading screen goes with " + pending_held(prefab_groups, assets));
        screen_wait = {};
        screen_held_images = screen_held_glyphs = false;
        screen_was_wanted = false;
        return false;
    }

    // The window's messages while the main thread waits for the splash's thread, which may be presenting to that window.
    static void pump(void* self) {
        Impl& h = *static_cast<Impl*>(self);
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
        for (const platform::Event& e : events) if (!h.end_event(e)) h.handle_event(e);
    }
    void stop_splash() { stage->stop_thread(window != 0 ? &Impl::pump : nullptr, this); }

    // One logo step keeps the game's clock still and returns to the host's next callback.
    bool logos_frame() {
        if (!prepared) {
            // The last hidden frame has now submitted its draws, including any requests made while recording.
            render_thread.wait();
            if (hold_for_programs()) {
                startup_state = State::Game;
                return true;
            }
            (void)log_built("built in hidden frame " + std::to_string(report.frames));
            release_hidden_frame(report.frames);
        }
        if (stage->logos_done()) { startup_state = State::Handover; return true; }
        fit_shown_window();
        std::vector<platform::Event> events;
        (void)platform::poll_events(events);
        for (const platform::Event& e : events) if (!end_event(e)) handle_event(e);
        int code = 0;
        if (persist::exit_requested(code)) scripting::bindings::request_quit(scripting::bindings::QuitReason::Signal, code);
        if (scripting::bindings::quit_pending()) {
            (void)scripting::managed_control(JAGE_CONTROL_QUIT_FRAME);
            if (scripting::bindings::quit_requested(code)) {
                report.exit_code = code;
                report.game_quit = true;
                return false;
            }
        }
        if (closed || device_lost()) return false;
        if (pending_width != 0 && pending_height != 0) {
            render_thread.wait();
            apply_resize();
        }
        stage->set_paused(minimized);
        if (options.fixed_hz != 0) stage->tick(window != 0 ? &Impl::pump : nullptr, this);
        else wait_until_ns = platform::monotonic_ns() + 2'000'000;
        return true;
    }

    bool hand_over_splash() {
        if (report.logos_frame == 0) report.logos_frame = report.frames + 1;
        const auto lock = scripting::bindings::lock_services();
        gate();
        stop_splash();
        report.splash_pictures = stage->pictures() - pictures_at_load;
        take_stage_issues();
        stage->hand_over();
        std::string error, injected;
        if (platform::get_fault_switch("JAGE_PLAYER_FAIL_HANDOVER", injected) && injected == "1") error = "the swapchain of the game window did not open (JAGE_PLAYER_FAIL_HANDOVER)";
        if (window != 0) {
            if (offscreen.valid()) device->destroy(offscreen);
            offscreen = {};
            if (error.empty() && platform::native_surface(window).layer_or_hwnd != nullptr) (void)open_swapchain(error);
        }
        if (!error.empty()) {
            report.failure = error;
            return false;
        }
        // the stage shows the splash alone until a frame after its update and layout has its UI whole: that frame is the first shown
        ui_release_due = true;
        hidden = false;
        scripting::bindings::set_hidden(false);
        startup::mark("ready");
        (void)take_noted();
        objects_at_fade = r::compiled_objects();
        thread_pipelines();
        show_start();
        last_frame_ns = platform::monotonic_ns() - last_real_ns;
        return true;
    }

    // Startup has one dispatch outside the running game's frame path.
    bool startup_frame() {
        wait_until_ns = 0;
        std::string error;
        bool more = true;
        switch (startup_state) {
            case State::Initial: more = start(error); break;
            case State::Window: more = begin_loading(error); break;
            case State::Loading: loading_frame(); break;
            case State::Loaded:
                if (closed) { more = false; break; }
                more = finish_loading(error);
                if (more) startup_state = State::FirstFrame;
                break;
            case State::Logos: more = logos_frame(); break;
            case State::Handover:
                more = hand_over_splash();
                if (more) startup_state = State::FirstFrame;
                break;
            case State::FirstFrame:
                last_frame_ns = platform::monotonic_ns() - last_real_ns;
                if (report.frames == 0) start_ns = last_frame_ns;
                startup_state = State::Game;
                return frame();
            case State::Game: break;
            case State::Ended: return false;
        }
        if (!more) {
            if (!error.empty()) report.failure = std::move(error);
            if (!report.failure.empty()) report.exit_code = 3;
            startup_state = State::Ended;
        }
        return more;
    }

    // The loader thread: what the main thread did before the splash existed, in the same order.
    void load() {
        platform::set_current_thread_name("jage-loader");
        jobs::adopt_main();
        schema::set_owner_thread();
        (void)scripting::managed_control(JAGE_CONTROL_RENDER_ADOPT);  // a second run in this process finds the runtime attached to the first
        if (stage) read_totals();
        std::string e;
        progress.set_files(static_cast<bool>(options.before_code));
        if (options.before_code) progress.begin(LoadStep::Files);
        bool ok = (!options.before_code || options.before_code(options, e)) && !load_cancel.load();
        if (ok) {
            progress.begin(LoadStep::Shaders);
            compile_code_beside();
            // read beside the device and the renderer, which ask for the answer
            stencil_scans = options.manifest.empty() && !options.headless && scene_arrives();
            if (stencil_scans) (void)renderer::project_uses_stencil_async(project.folder(), &project.settings(), true);
            if (stencil_scans && jobs::worker_count() > 1) flipped_scan = renderer::FlippedScan::start(std::string(project.folder()), options.profile);
            open_assets_beside();
            open_audio_beside();
            // The recording lets boot and replay share each listed pipeline.
            if (stage || options.prewarm) r::record_pipelines(true);
            ok = open_device(e, true) && !load_cancel.load();
            // Play loading leaves missing glyphs and fallback faces to background jobs.
            glyph_clock_wall = (options.fixed_hz == 0 || options.async_loads) && draws_ui_text();
            report.glyph_clock_wall = glyph_clock_wall;
            report.job_workers = jobs::worker_count();
            if (ok && draws_ui_text()) scripting::bindings::set_ui_glyph_clock(glyph_clock_wall);
            // where nothing is made ahead the state still turns with the first game frame, so a game that waits for the event goes on
            const bool tells = ok && device != nullptr && list_after_start();
            scripting::bindings::set_pipeline_replay_state(tells && replay_in_play(), !tells);
            ok = ok && boot(e) && !load_cancel.load();
            if (ok && textures_decode) {
                // once, after the scenes bound: a start with or without the splash passes here
                const renderer::TextureStore::Decoded held = renderer->textures().decoded_held();
                char mib[32];
                std::snprintf(mib, sizeof mib, "%.1f", static_cast<double>(held.bytes) / (1024.0 * 1024.0));
                core::emit(core::Severity::Warning, "player", "textures: the device samples no listed format (" + texture_formats_listed + "): " + std::to_string(held.textures) + " textures decoded to RGBA8, " +
                           mib + " MiB held, mip limit " + std::to_string(renderer->textures().mip_limit()));
            }
            join_early_assets();
            if (code_started) {
                std::string ignored;
                (void)take_code_beside(ignored);  // a start given up enters none of it
            }
            if (ok && draws_ui_text()) {
                load_fonts();
                // the first frame is the first shown one: its faces and glyphs are made now (a splash or a hold shows none of it)
                float held_for = 0;
                std::string forced;  // a test's fault: the step on a fixed clock too, to compare its frames with a start without it
                if ((glyph_clock_wall || (platform::get_fault_switch("JAGE_PLAYER_TEXT_AT_LOAD", forced) && forced == "1")) && !stage && !scripting::bindings::splash_held(held_for)) {
                    const scripting::bindings::UiTextAtLoad t = scripting::bindings::prepare_ui_text_at_load();
                    report.faces_at_load = t.faces;
                    report.glyphs_at_load = t.glyphs;
                    report.text_at_load_documents = t.documents;
                    report.text_at_load_ms = static_cast<double>(t.ns) / 1e6;
                    startup::mark("ui_text_prepared");
                }
                scripting::bindings::load_ui_glyph_pages();  // the pages there now are created with their pixels here, never on a frame
            }
        }
        if (ok && !boot_replay) replay_settings = {render_settings.reflections, render_settings.reflections_transparent};
        if (ok && stage) {
            progress.begin(LoadStep::Warm);
            ok = stage->prepare_fade(*device, render_settings.output_mode != r::OutputMode::SDR, e);
        } else if (ok && world != nullptr) {
            // Match warm_up() and Editor Play Mode so LocalToWorld composes before step 1.
            (void)scene::compose_scheduled(*world);
        }
        if (boot_replay) {
            if (!ok) load_cancel.store(true);
            const core::LoadWait wait("the pipeline list at boot");
            join_replay();
            if (ok && !load_cancel.load()) {
                const std::size_t beside = boot_replay->finish();
                report.skipped_pipelines += beside;
                report.unmade_pipelines -= beside;
            }
            boot_replay.reset();
        } else if (ok && options.prewarm && device) {
            report.replay_in_play = replay_in_play();
            replay_lists(load_cancel);
        }
        if (ok && stage) {
            warm_up();
            // a player the system ends never destroys its device: what the start compiled is stored here
            device->pipeline_cache_flush();
            startup::mark("pipelines_stored");
        } else if (ok && options.prewarm && device) {
            if (report.replay_in_play && renderer && !load_cancel.load()) renderer->warm_cluster_pipelines();
            if (options.pipeline_list.empty()) r::record_pipelines(false);  // no list of this start is saved
        }
        if (ok && device && !shipped_shaders()) log_own_shaders(*device);
        progress.begin(LoadStep::Done);
        if (ok && stage) write_totals();
        jobs::release_main();
        load_ok = ok;
        load_error = std::move(e);
        if (stage) startup::mark("game_loaded");
        platform::wake_events();
        load_done.store(true);
        platform::release_free_heap();  // the load's temporary blocks: pipelines compiled, packages inflated, images decoded
    }

    // The counts of the last start of this game, which the bar of this one runs against.
    std::string totals_file() const {
        return platform::join(platform::join(platform::engine_cache_directory(), "loading"), std::to_string(core::fnv1a64(project_folder + "|" + options.profile)) + ".json");
    }
    void read_totals() {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, platform::parent_path(totals_file()), platform::EngineFolderOnly{});
        std::string text;
        Value v;
        core::json::ParseError pe;
        if (!platform::read_text(totals_file(), text) || !core::json::parse(text, v, pe) || v.type() != core::json::Type::Object) return;
        const Value* shaders = v.find("shaders");
        const Value* warm = v.find("warm");
        progress.set_totals(shaders != nullptr && shaders->is_number() && shaders->as_double() > 0 ? static_cast<std::uint64_t>(shaders->as_double()) : 0,
                            warm != nullptr && warm->is_number() && warm->as_double() > 0 ? static_cast<std::uint64_t>(warm->as_double()) : 0);
    }
    void write_totals() {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, platform::parent_path(totals_file()), platform::EngineFolderOnly{});
        const std::string file = totals_file();
        core::json::Object o;
        o.emplace_back("shaders", Value(static_cast<std::int64_t>(progress.made(0))));
        o.emplace_back("warm", Value(static_cast<std::int64_t>(progress.made(1))));
        if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_text(file, core::json::write(Value(std::move(o))) + "\n")) report.issues.push_back("loading: the counts did not write to " + file);
    }

    // The pipeline list of this game: what `jage build` recorded in its census runs, and what the last start made on this machine.
    // a GL device's list apart: its records name GLSL ES entries, which a Vulkan device's never do
    const std::string& list_file() {
        std::call_once(list_key_once, [this] {
            const bool gl = device != nullptr && device->capabilities().backend == r::Backend::Gles;
            const std::string api = !gl ? "" : device->capabilities().shader_code == r::ShaderCode::GlslEsIndexed ? "|gles-indexed" : "|gles";
            const std::string key = options.manifest.empty()
                ? detail::shader_library_key(shaders::engine_library_path(), shaders::platform_library(shaders::default_profile()), core::version_string(), shaders::slang_version(), shaders::dependency_library_path())
                : gl ? options.gles_pack_key : options.shader_pack_key;
            if (key.empty()) return;
            const auto id = core::fnv1a64(project_folder + "|" + options.profile + api + "|" + key);
            local_list = platform::join(platform::join(platform::engine_cache_directory(), "loading"), std::to_string(id) + ".pipelines");
        });
        return local_list;
    }

    void read_local_list(std::vector<std::uint8_t>& last, std::span<const std::uint8_t> built) {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, platform::parent_path(list_file()), platform::EngineFolderOnly{});
        const auto& file = list_file();
        if (!file.empty() && platform::read_file(file, last)) last = r::pipeline_list_beside(last, built);
    }
    // A shipped player's start on the wall clock: the frames make what they draw, the list waits for play (manual 26, "Prewarm").
    bool list_after_start() const { return options.prewarm && !waits_for_loads() && shipped_shaders(); }
    bool replay_in_play() const { return list_after_start() && !makes_only_drawn(); }
    // A software driver holds every pipeline's compiled program in memory: there none is made before something draws with it (manual 26, "Prewarm").
    bool makes_only_drawn() const { return device != nullptr && device->capabilities().software && !options.prewarm_on_software; }
    void start_replay_in_play() {
        if (!report.replay_in_play || replay_started) return;
        if (!device) { scripting::bindings::set_pipeline_replay_state(report.replay_in_play, true); return; }
        replay_cancel.store(false);
        replay_pause.begin();
        replay_order.begin();
        tell_replay(true);
        if (!start_replay_thread()) {
            report.issues.emplace_back("loading: the pipeline list's thread did not start");
            scripting::bindings::set_pipeline_replay_state(report.replay_in_play, true);
        }
    }
    bool start_replay_thread() {
        replay_exit.emplace([this] { end_replay(); });
        replay_started = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* self) {
            Impl& host = *static_cast<Impl*>(self);
            platform::set_current_thread_name("jage-pipelines");
            detail::StopAtExit::waited_for();
            (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);
            if (host.boot_replay) host.replay_lists(host.load_cancel);
            else host.replay_beside_play();
        }, this, replay_thread);
        if (!replay_started) replay_exit.reset();
        return replay_started;
    }
    // What the driver compiles at once and the process has CPUs for beside the frame's own; on a phone the cores and the graphics chip share one budget of heat.
    std::uint32_t replay_lanes_most() const {
#if defined(__ANDROID__) || JAGE_OS_IOS
        return 1;
#else
        return std::max(std::min(device->compiles_at_once(), platform::usable_threads() - 1), 1u);
#endif
    }
    static detail::ReplayTier replay_tier_of(const renderer::QualityResolution& res, std::string name) {
        return {std::move(name), {res.settings.reflections, res.settings.reflections_transparent}};
    }
    // What the replay thread stands back for: the programs of what is drawn, those a change of tier waits for, and of what the world holds out of view.
    void tell_replay(bool drew_world) {
        if (!hardware_flight) {
            const std::string_view below = first_start ? first_start->below() : std::string_view();
            if (below != below_tier.name) below_tier = below.empty() ? detail::ReplayTier{} : replay_tier_of(quality->resolve_change(std::string(below), Value(core::json::Object{})), std::string(below));
            const bool changing = quality_change.pending() && !change_tier.empty();
            replay_order.want(changing ? replay_tier_of(change_resolution, change_tier) : detail::ReplayTier{quality_tier, {render_settings.reflections, render_settings.reflections_transparent}}, below_tier);
        }
        if (!renderer) return;
        r::LazyWork drawn = program_work();
        drawn.asked += quality_change.stats().requests;
        drawn.unfinished += quality_change.replays() ? 1u : 0u;
        replay_pause.play_asked(drawn, renderer->world_programs(), drew_world);
    }
    // The replay thread and its lanes: at low priority, none of it counted as play's, each tier's list once and then the cache stored.
    void replay_beside_play() {
        const r::UncountedCompiles beside_play;
        const std::int64_t start = platform::monotonic_ns();
        std::atomic<std::int64_t> stored{start};
        std::atomic<bool> storing{false};
        // the cache is stored every few seconds, so a short session keeps what was made; one lane does it, the others go on
        const auto step = [&] {
            if (!replay_cancel.load() && platform::monotonic_ns() - stored.load() >= kReplayStoreNs && !storing.exchange(true)) {
                device->pipeline_cache_flush();
                stored.store(platform::monotonic_ns());
                storing.store(false);
            }
            return !replay_cancel.load() && replay_pause.pass();
        };
        detail::ReplayLanes lanes(replay_lanes_most());
        std::vector<std::uint8_t> built, last;
        read_lists(built, last);
        const std::vector<std::uint8_t> every = r::merge_pipeline_lists(built, last), described = own_pipelines(every);
        std::size_t made = 0;
        {
            // the renderer's own pipelines first: play makes each at its first use, so the sooner they wait ahead the better
            const std::vector<std::uint8_t> recorded = r::recorded_pipelines();
            made += r::replay_pipelines(*device, r::subtract_pipeline_lists(r::merge_pipeline_lists(described, recorded), recorded), &replay_cancel,
                                        [&](std::size_t count, const std::function<void(std::size_t)>& body) { (void)lanes.run(count, body, step); }, r::ReplayPart::Pipelines);
        }
        // what the device's start and the boot made already would be made again and kept for a create that never comes; one snapshot decides and counts it
        const std::vector<std::uint8_t> recorded = r::recorded_pipelines();
        std::vector<std::uint8_t> left = r::subtract_pipeline_lists(every, r::merge_pipeline_lists(recorded, described));
        bool told = false, again = false;
        while (!replay_cancel.load()) {
            const std::optional<detail::ReplayTier> tier = replay_order.next();
            if (!tier) {
                if (r::pipeline_list_size(left) == 0 || !replay_order.rest()) break;
                continue;
            }
            // what play made of another tier since
            if (std::exchange(again, true)) left = r::subtract_pipeline_lists(left, r::recorded_pipelines());
            const std::size_t before = made, makeable = r::pipeline_list_size(detail::pipelines_of_tier(*device, *tier, left));
            const bool whole = detail::replay_tier(*device, replay_order, *tier, lanes, step, left, made);
            if (told) report.other_tier_pipelines += made - before;
            else {
                const std::vector<std::uint8_t> listed = detail::pipelines_of_tier(*device, *tier, every);
                report.listed_tier = tier->name;
                report.listed_pipelines = r::pipeline_list_size(listed);
                report.skipped_pipelines = report.listed_pipelines - r::pipeline_list_size(r::subtract_pipeline_lists(listed, recorded));
                report.replayed_pipelines = made;
                report.unmade_pipelines = makeable - std::min(made - before, makeable);
                report.replay_ns = platform::monotonic_ns() - start;
            }
            if (!whole) continue;
            replay_order.done(*tier);
            note_indexed_failure();
            if (told && made == before) continue;
            device->pipeline_cache_flush();
            stored.store(platform::monotonic_ns());
            const bool first = !std::exchange(told, true);
            if (first) {
                const r::PipelineCacheStats c = device->pipeline_cache_stats();
                scripting::bindings::finish_pipeline_replay(report.replay_ns, report.replayed_pipelines, c.hits, c.misses);
                startup::mark("pipelines_replayed");
            }
            platform::release_free_heap();
            if (first) note_memory_in_play();
        }
        report.replay_pauses = replay_pause.pauses();
        report.replay_lanes = lanes.most_at_once();
        if (replay_cancel.load()) device->pipeline_cache_flush();
        note_indexed_failure();
        platform::release_free_heap();
    }
    void join_replay() {
        replay_exit.reset();
        if (replay_started) end_replay();  // an exit took the stop while the thread started
    }
    void end_replay() {
        if (!boot_replay) {
            replay_cancel.store(true);
            replay_pause.end();
            replay_order.end();
        }
        if (replay_started) platform::join_thread(replay_thread);
        replay_started = false;
    }
    // The build's pipeline list: an Android client's GL device reads its form's list of the GL pack (manual 28, "Android").
    const char* built_list() const {
        if (device == nullptr || device->capabilities().backend != r::Backend::Gles) return "cache/pipelines.list";
        return device->capabilities().shader_code == r::ShaderCode::GlslEsIndexed ? "cache/pipelines-gles-indexed.list" : "cache/pipelines-gles.list";
    }

    // The renderer's own passes, but for those of a feature `list` does not name: play makes them off the frame if it turns it on.
    static std::vector<std::uint8_t> own_pipelines(std::span<const std::uint8_t> list, const r::Device* unmade_on = nullptr) {
        std::vector<std::string> features, unnamed;
        if (r::pipeline_list_features(list, features))
            for (std::string& g : r::described_pipeline_groups())
                if (g.starts_with("feature|") && std::find(features.begin(), features.end(), g) == features.end()) unnamed.push_back(std::move(g));
        return r::described_pipelines_without(unnamed, unmade_on);
    }

    void read_lists(std::vector<std::uint8_t>& built, std::vector<std::uint8_t>& last) {
        (void)platform::read_file(platform::join(project_folder, built_list()), built);
        note_built_list(built);
        read_local_list(last, built);
    }

    // The loader: every pipeline the running tier lists made once, so a game frame that asks for one finds it in the device's archive and the driver's cache.
    // Their shader objects alone where the pipelines wait for play or for the frames that draw them.
    void replay_lists(const std::atomic<bool>& cancel) {
        const bool left = makes_only_drawn();
        const r::ReplayPart part = report.replay_in_play || left ? r::ReplayPart::Shaders : r::ReplayPart::Everything;
        const std::int64_t start = platform::monotonic_ns();
        std::vector<std::uint8_t> built, last;
        read_lists(built, last);
        // the counts are of what this device takes; the replay gets the whole list and tells what it left out
        const std::vector<std::uint8_t> every = r::pipeline_list_of_tier(replay_settings.pipelines(built, last), quality_tier);
        const std::vector<std::uint8_t> listed = r::supported_pipeline_list(every, device->capabilities());
        const std::size_t listed_count = r::pipeline_list_size(listed);
        // the shaders and pipelines across the job pool, which the loader holds the main thread of
        const r::ParallelFor across_jobs = [](std::size_t count, const std::function<void(std::size_t)>& body) {
            jobs::Counter done;
            jobs::ParallelForDesc pf;
            pf.name = "replay-pipelines";
            pf.subsystem = "player";
            pf.count = count;
            pf.batch = 1;
            pf.signal = &done;
            pf.fn = [&body](std::size_t begin, std::size_t end) { for (std::size_t i = begin; i < end; ++i) body(i); };
            jobs::parallel_for(std::move(pf));
            jobs::wait(done);
        };
        // A source start and play use the same lanes at different times.
        std::optional<detail::ReplayLanes> lanes;
        r::ParallelFor parallel;
        if (boot_replay) {
            lanes.emplace(replay_lanes_most());
            parallel = [&](std::size_t count, const std::function<void(std::size_t)>& body) {
                (void)lanes->run(count, [&](std::size_t i) {
                    std::optional<shaders::ChecksFollow> follow;
                    if (boot_checks_follow) follow.emplace();
                    body(i);
                }, [&] { return !cancel.load(); });
            };
        } else if (jobs::started()) parallel = across_jobs;
        const std::vector<std::uint8_t> recorded = r::recorded_pipelines();
        const std::vector<std::uint8_t> to_make = r::subtract_pipeline_lists(every, recorded);
        const std::size_t skipped = listed_count - r::pipeline_list_size(r::subtract_pipeline_lists(listed, recorded));
        const std::size_t made = boot_replay ? boot_replay->replay(*device, to_make, &cancel, parallel) : r::replay_pipelines(*device, to_make, &cancel, parallel, part);
        if (lanes) report.replay_lanes = lanes->most_at_once();
        if (report.replay_in_play) return;
        report.listed_tier = quality_tier;
        report.listed_pipelines = listed_count;
        report.skipped_pipelines = skipped;
        report.replayed_pipelines = made;
        const std::size_t makeable = r::pipeline_list_size(r::supported_pipeline_list(to_make, device->capabilities()));
        report.left_pipelines = left ? makeable : 0;
        report.unmade_pipelines = left ? 0 : makeable - std::min(made, makeable);
        report.replay_ns = platform::monotonic_ns() - start;
    }
    // What the start compiled until its first game frame, for the startup report.
    void count_compiled() {
        const r::CompileStats s = r::compile_stats();
        report.asset_lists_read = assets::asset_lists_read() - asset_lists_before;
        lists_hold.reset();
        report.manifests_read = build::manifest_texts_read();
        report.shaders_from_source = s.shaders_from_source;
        report.shaders_from_library = s.shaders_from_library;
        report.pipelines_made = s.pipelines;
        report.shader_ns = s.shader_ns;
        report.pipeline_ns = s.pipeline_ns;
        if (device) {
            const r::PipelineCacheStats c = device->pipeline_cache_stats();
            report.pipeline_cache = device->pipeline_cache_directory();
            report.pipeline_archives = c.archives;
            report.pipeline_archives_ignored = c.ignored;
            report.pipeline_archive_keys = c.keys;
            report.pipeline_hits = c.hits;
            report.pipeline_misses = c.misses;
        }
        scripting::bindings::StartupMetrics sm;
        sm.ready = true;
        for (const StartupEvent& e : startup::events()) {
            if (e.name == "first_game_frame") sm.first_frame_ns = e.ns;
            if (e.name == "window_shown" || e.name == "first_frame_presented") sm.first_pixel_ns = std::max(sm.first_pixel_ns, e.ns);
        }
        sm.shaders_from_source = report.shaders_from_source;
        sm.shaders_from_library = report.shaders_from_library;
        sm.pipelines = report.pipelines_made;
        sm.shader_ns = report.shader_ns;
        sm.pipeline_ns = report.pipeline_ns;
        sm.replay_in_play = report.replay_in_play;
        sm.replay_done = !report.replay_in_play;
        sm.replay_ns = report.replay_in_play ? 0 : report.replay_ns;
        sm.replayed_pipelines = report.replay_in_play ? 0 : report.replayed_pipelines;
        sm.pipeline_hits = report.pipeline_hits;
        sm.pipeline_misses = report.pipeline_misses;
        scripting::bindings::set_startup_metrics(sm);
    }
    // What this start made until now goes into the user cache for the next one; the recording ends.
    // The frame after a held fade's release, whose own render is under the full cover: from here on a build is late.
    void restart_fade(std::uint64_t objects) {
        restart_pending = false;
        (void)take_noted();
        objects_at_fade = objects;
        report.late.clear();
        report.late_counts.clear();
        report.intended_streaming.clear();
        late_closed = false;
        report.late_first_frame = 0;
        report.fade_frames = 0;
        report.fade_longest_frame_ns = 0;
    }

    // The journal so far; before play the device's creates with data in it are counted by object name.
    std::vector<r::NotedObject> take_noted() {
        std::vector<r::NotedObject> noted = r::take_noted_objects();
        if (!playing)
            for (const r::NotedObject& o : noted) {
                if (o.kind == "create with data") ++report.prelude_creates[o.name];
                else ++frame_built[o.kind];
                if (makes_program(o)) ++frame_made_itself;
            }
        return noted;
    }
    // What the hidden frames built, as development lines of the log.
    std::size_t log_built(const std::string& when) {
        const std::vector<r::NotedObject> noted = take_noted();
        for (const r::NotedObject& o : noted) {
            const bool stood = makes_program(o);
            if (stood) ++report.programs_made_by_frames;
            core::emit(core::Severity::Info, "startup", when + (stood ? ", on a frame's thread: " : ": ") + describe(o.kind, o.name, o.keys, o.cause));
        }
        return noted.size();
    }
    static std::string describe(const std::string& kind, const std::string& name, const std::vector<std::uint64_t>& keys, const std::string& cause) {
        std::string s = kind + " " + name;
        for (const std::uint64_t& k : keys) s += (&k == keys.data() ? " key " : ", ") + startup::key_hex(k);
        return cause.empty() ? s : s + " for " + cause;
    }
    static bool is_program(std::string_view kind) noexcept { return kind == "shader" || kind == "pipeline" || kind == "compute pipeline"; }
    bool makes_program(const r::NotedObject& o) const noexcept { return is_frame_thread(o.thread) && is_program(o.kind); }
    bool is_frame_thread(std::uint64_t tid) const noexcept {
        if (tid == 0) return false;
        const std::uint64_t render_tid = render_thread.running() ? render_thread.thread_id() : 0;
        return tid == platform::current_thread_id() || (render_tid != 0 && tid == render_tid);
    }
    void close_late_list() {
        if (late_closed) return;
        late_closed = true;
        if (report.late_counts.empty()) return;
        std::string summary = "late builds by kind";
        std::set<std::string> named;
        for (const LateObject& o : report.late) {
            if (is_program(o.kind) && !report.program_hold_timed_out && report.programs_at_release == 0)
                core::emit(core::Severity::Info, "startup", "frame " + std::to_string(o.frame) + ", first requested after the hidden frames: " + describe(o.kind, o.name, o.keys, o.cause));
            else if (named.size() < 8 && named.insert(o.kind).second)
                core::emit(core::Severity::Warning, "startup", "built after the fade began, frame " + std::to_string(o.frame) + ": " + describe(o.kind, o.name, o.keys, o.cause));
        }
        for (const auto& [kind, count] : report.late_counts) summary += " " + kind + "=" + std::to_string(count);
        core::emit(core::Severity::Warning, "startup", summary);
    }
    void take_late() {
        if (playing) return;
        std::vector<r::NotedObject> noted = take_noted();
        if (objects_at_fade == 0 || late_counted || late_closed) return;
        if (start_finished && report.frames - fade_end_frame >= 60) {
            close_late_list();
            return;
        }
        for (r::NotedObject& o : noted) {
            if (o.kind == "create with data") continue;
            if (intended_streaming.contains(o.kind)) {
                ++report.intended_streaming[o.kind];
                continue;
            }
            ++report.late_counts[o.kind];
            if (report.late.size() < r::kMaxNotedObjects)
                report.late.push_back(LateObject{report.frames, std::move(o.kind), std::move(o.name), std::move(o.cause), std::move(o.keys), o.thread, is_frame_thread(o.thread)});
        }
    }
    void end_late() {
        (void)take_noted();
        r::note_objects(false);
        close_late_list();
    }

    // A shipped player at a real-time rate makes the pipelines its frames first ask for off the frame (manual 15, "Pipelines off the frame").
    bool worker_makes_programs() const { return renderer && !waits_for_loads() && !embed_waits && (shipped_shaders() || !pictures_by_frame()); }
    void thread_pipelines() {
        if (worker_makes_programs())
            renderer->set_threaded_pipelines(true, embedded ? 0 : renderer::Renderer::kThreadedPipelineWaitNs, program_delay_ns);
        if (!renderer) return;
        renderer->set_world_programs_ahead(replay_in_play());
        renderer->set_plain_water_ahead(!makes_only_drawn());
    }
    // The frames under a cover wait for no program: what they miss is made beside them on every lane, plain surfaces in its place.
    void thread_start() {
        thread_pipelines();
        if (!renderer || !renderer->threaded_pipelines()) return;
        renderer->set_threaded_pipelines(true, 0);
        renderer->set_picture_waits(true);
        renderer->set_stand_in_surfaces(stand_ins_made);
        start_programs = true;
    }
    // The sky tables have their own deadline under the splash. Count only shader and pipeline jobs here.
    r::LazyWork start_work() const { return stage ? program_work() : renderer->off_frame_work(); }
    r::LazyWork program_work() const {
        r::LazyWork work = r::lazy_work();
        work.asked += renderer->threaded_jobs_asked();
        work.unfinished += renderer->threaded_jobs_unfinished();
        return work;
    }
    // A stage that came asks for its pipeline in the next draw.
    bool programs_come() {
        if (!start_programs) return false;
        const r::LazyWork work = start_work();
        // the frame before drew without what came in since: one frame has to draw with it
        const bool missed = std::exchange(programs_unfinished, work.unfinished != 0);
        const bool drew_pending = (!stage || (world_drawn && !renderer->sky_comes())) && renderer->programs_in_making() != 0;
        const bool pending = missed || programs_unfinished || work.asked != programs_asked || drew_pending;
        programs_asked = work.asked;
        const std::uint64_t waited = waited_ns(program_wait, pending);
        programs_timed_out = pending && program_hold_ms && waited / 1'000'000 >= *program_hold_ms;
        report.program_hold_timed_out = report.program_hold_timed_out || programs_timed_out;
        programs_held = pending && !programs_timed_out;
        if (waited >= static_cast<std::uint64_t>(kProgramsNamedNs)) progress.programs(programs_held ? work.unfinished : 0, 0);
        if (!programs_held) return false;
        report.program_held_ms = static_cast<double>(waited) / 1e6;
        ++report.program_held_frames;
        if (hidden && programs_unfinished && r::lazy_work().unfinished != 0) ++report.pass_held_frames;
        return true;
    }
    bool hold_for_programs() {
        if (!programs_come()) return false;
        settled = false;
        frames_after_steps = 1;
        ++report.splash_settle_frames;
        return true;
    }
    void release_program_wait() {
        progress.programs(0, 0);
        programs_held = programs_unfinished = programs_timed_out = false;
        program_wait = {};
    }
    // The first shown frame: how many programs it lacks.
    void show_start() {
        if (!start_programs) return;
        report.programs_at_release = start_work().unfinished;
        if (report.programs_at_release == 0) return;
        start_programs_ns = platform::monotonic_ns();
        core::emit(core::Severity::Info, "player", std::to_string(report.programs_at_release) + " programs of the first picture are still being made" +
                                                       (stand_ins_made ? ": their objects stand in plain surfaces until then" : ": their objects come with them"));
    }
    // Shown frames: the lanes rest once a frame asked for nothing and nothing is in the making.
    void follow_start() {
        const r::LazyWork work = start_work();
        if (work.unfinished != 0 || std::exchange(programs_asked, work.asked) != work.asked) return;
        start_programs = false;
        programs_followed = true;
        renderer->set_picture_waits(picture_waits);
        if (start_programs_ns == 0) return;
        report.programs_late_ms = static_cast<double>(platform::monotonic_ns() - start_programs_ns) / 1e6;
        core::emit(core::Severity::Info, "player", "the programs of the first picture were all made " + std::to_string(static_cast<std::int64_t>(report.programs_late_ms)) + " ms after it");
    }
    // Only ask for the forms the game packed (manual 38, "Lying snow"; manual 15, "The form without a clipmap").
    void find_packed_forms() {
        std::vector<std::uint8_t> built;
        std::vector<std::string> named;
        if (!shipped_shaders() || !platform::read_file(platform::join(project_folder, built_list()), built) || !r::pipeline_list_features(built, named)) return;
        renderer->set_listed_forms(named);
    }
    // What the project's content asks of a census, read once: the frames before the census draw the forms it lists.
    const renderer::ShaderCensus& read_census() {
        if (census_read) return *census_read;
        census_read = renderer::shader_census_from_json(project.settings());
        std::vector<std::string> engine_code;
        if (scripting::Toolchain tc; !options.assemblies.empty()) {
            std::string why;
            if (scripting::find_toolchain(tc, why) || scripting::find_csharp(tc, why)) engine_code = {tc.csharp, tc.dotnet_home};
        }
        renderer::scan_census_content(project, *census_read, scene::left_out_files(), options.assemblies, engine_code, options.modules);
        return *census_read;
    }
    static bool shipped_shaders() { return !shaders::compiler_available() && !shaders::precompiled_directory().empty(); }
    // The first of `names` (comma separated components) an entity of `w` holds, disabled ones included; empty: none.
    static std::string_view held_component(ecs::World& w, std::string_view names) {
        for (std::string_view rest = names; !rest.empty();) {
            const std::size_t comma = rest.find(',');
            const std::string_view name = rest.substr(0, comma);
            ecs::QueryDesc d;
            d.present = {core::fnv1a64(name)};
            d.include_disabled = true;
            if (ecs::Query(w, std::move(d)).any()) return name;
            rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
        }
        return {};
    }
    // The sets the build left out, from the list the loader read: never read on the frame's thread.
    void note_built_list(std::span<const std::uint8_t> built) {
        std::vector<std::string> named, out;
        if (r::pipeline_list_features(built, named)) {
            const bool wet_forms = renderer::lists_census_set(named, renderer::kWetnessSet) || renderer::lists_census_set(named, renderer::kWetBanksSet);
            for (std::string& g : renderer::shader_census_set_groups()) {
                const std::string_view set = std::string_view(g).substr(g.find('|') + 1);
                if (std::find(named.begin(), named.end(), g) != named.end() || (wet_forms && (set == renderer::kWetnessSet || set == renderer::kWetBanksSet))) continue;
                out.push_back(std::move(g));
            }
        }
        const std::lock_guard<std::mutex> lock(left_out_mutex);
        if (std::exchange(left_out_listed, true)) return;
        left_out_pending = std::move(out);
    }
    // A shipped game says once when its world holds a component whose census set its build left out (manual 28, "Sets the content does not hold").
    void note_left_out_sets(ecs::World* w) {
        if (w == nullptr || !shipped_shaders()) return;
        if (!left_out_read) {
            const std::lock_guard<std::mutex> lock(left_out_mutex);
            if (!left_out_listed) return;
            left_out_sets = std::move(left_out_pending);
            left_out_read = true;
        }
        const std::int64_t now = platform::monotonic_ns();
        // each of the first frames, whose systems fill the world, then once a second
        if (left_out_sets.empty() || (left_out_frames >= 64 && now - left_out_checked_ns < 1'000'000'000)) return;
        left_out_checked_ns = now;
        ++left_out_frames;
        for (std::size_t i = 0; i < left_out_sets.size();) {
            const std::string_view group(left_out_sets[i]);
            const std::string_view names = group.substr(group.find('|') + 1), found = held_component(*w, names);
            if (found.empty()) { ++i; continue; }
            core::emit(core::Severity::Warning, "player", "the world holds a " + std::string(found) + " and the game's shader pack was built without " +
                                                              (renderer::census_set_asks_forms(names) ? "the forms it gives other surfaces, so they are drawn without it (a dry shore, dry ground in the rain, no lying snow, no ground patch)" : "its shaders, so it is not drawn") + ": the build found none of " +
                                                              std::string(names) + " in the project's scenes, prefabs, chunks, sequences, sources or packages, nor in the worlds its census played; put one into a scene or a prefab of the project and build again");
            left_out_sets.erase(left_out_sets.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    std::mutex left_out_mutex;
    std::vector<std::string> left_out_pending, left_out_sets;
    std::int64_t left_out_checked_ns = 0;
    bool left_out_listed = false, left_out_read = false;
    int left_out_frames = 0;
    // Presentation frame budget in ms: CLI override, else target frame rate or display period, else 60 Hz (never simulation base_rate_hz).
    double resolve_play_frame_budget_ms() const {
        if (options.frame_budget_ms > 0.0) return options.frame_budget_ms;
        if (const int rate = platform::target_frame_rate(); rate > 0) return 1000.0 / static_cast<double>(rate);
        if (full_period_ns > 0) return static_cast<double>(full_period_ns) / 1e6;
        return 1000.0 / 60.0;
    }
    // One line a device run reads, of a start somebody watches: what the engine owns in play against its budget, once the list replayed beside play has ended.
    void note_memory_in_play() const {
        if (!memory_note.due) return;
        const MemoryBudget budget = memory_budget(memory_note.tier, memory_note.width, memory_note.height, memory_note.dynamic_gi);
        if (budget.total == 0) return;
        const core::MemoryTotals mt = core::memory_totals();
        char text[320];
        std::snprintf(text, sizeof text, "memory in play: engine-owned %.2f MiB of budget %.2f MiB (heap %.2f, committed %.2f, device %.2f), footprint budget %.2f MiB, tier %s at %ux%u",
                      static_cast<double>(mt.engine_owned()) / 1048576.0, static_cast<double>(budget.total) / 1048576.0, static_cast<double>(mt.heap_in_use) / 1048576.0,
                      static_cast<double>(mt.committed) / 1048576.0, static_cast<double>(mt.device_allocated) / 1048576.0, static_cast<double>(budget.footprint) / 1048576.0, memory_note.tier.c_str(),
                      memory_note.width, memory_note.height);
        core::emit(core::Severity::Info, "player", text);
    }

    // From here on every shader object and pipeline the frames build is play's, named in the log and the report.
    void begin_play(std::uint64_t objects) {
        if (playing) return;
        (void)take_noted();
        playing = true;
        report.play_first_frame = report.frames;
        startup::mark("play_started");
        count_derived();
        memory_note = MemoryNote{!report.quality_tier_base.empty() ? report.quality_tier_base : report.quality_tier, width, height,
                                 renderer && renderer->stats().scene_clipmap != renderer::SceneClipmapTier::Off, stage && device && width != 0 && height != 0};
        if (renderer) {
            renderer->set_rebind_warnings(true);
            renderer->start_is_over();
        }
        start_replay_in_play();
        if (!replay_started) note_memory_in_play();
        play_objects_seen = objects;
        play_ui_images_base = scripting::bindings::ui_image_stats().images_uploaded;
        play_glyph_base = scripting::bindings::ui_glyph_stats();
        play_mips_base = assets::mip_build_stats();
        play_rebound_base = renderer ? renderer->asset_counts().rebound : 0;
        play_worker_base = renderer ? renderer->threaded_jobs_asked() : 0;
        play_awaited_base = renderer ? renderer->await_counts().awaited : 0;
        play_ahead_base = active_streamer() != nullptr ? active_streamer()->counters().ahead_bytes : 0;
        play_derived_base = renderer ? renderer->textures().derived_stats() : renderer::TextureStore::DerivedStats{};
        report.play_frame_budget_ms = resolve_play_frame_budget_ms();
        r::note_objects(true);
        (void)r::take_noted_objects();
    }
    // The frame presented last, when it is one of the start's and stood: named with its time and what was built in it.
    void account_start(std::int64_t took) {
        StoodFrame f{report.frames, took, std::exchange(start_draw_wait_ns, 0), std::exchange(start_card_wait_ns, 0), std::exchange(frame_built, {}), std::exchange(frame_made_itself, 0)};
        if (playing) return;
        const std::uint64_t waits = core::frame_load_waits().count;
        f.load_waits = waits - std::exchange(start_waits_seen, waits);
        if (report.frames == 0 || took < kStoodNs) return;
        if (!renderer || !renderer->threaded_pipelines()) f.made_itself = f.load_waits = 0;  // a run whose pictures wait by frame number
        ++report.stood_frames;
        core::emit(stood_frame_severity(f), "startup", stood_frame_line(f));
        keep_longest(report.stood, std::move(f), kStoodKept);
    }
    // What the frame presented last built, now that its time is known: a hitch when it took long.
    void account_play(std::int64_t took) {
        if (!playing) return;
        ++report.play_frames;
        if (took > report.play_longest_frame_ns) {
            report.play_longest_frame_ns = took;
            report.play_longest_frame = report.play_frames;
        }
        report.play_frame_budget_ms = resolve_play_frame_budget_ms();
        if (static_cast<double>(took) / 1e6 > report.play_frame_budget_ms) ++report.play_frames_over_budget;
        if (play_pending_objects == 0 && play_pending.empty()) return;
        // a development run meets each shader for the first time: only a shipped player's long frame that built is a hitch
        const bool hitch = took > kPlayHitchNs && play_pending_objects != 0 && shipped_shaders();
        if (play_pending_objects != 0) ++report.play_build_frames;
        report.play_built_objects += play_pending_objects;
        if (hitch) ++report.play_hitches;
        char ms[32];
        std::snprintf(ms, sizeof ms, "%.1f", static_cast<double>(took) / 1e6);
        for (LateObject& o : play_pending) {
            if (o.on_frame_thread && (o.kind == "shader" || o.kind == "pipeline" || o.kind == "compute pipeline")) ++report.play_built_on_frame;
            const std::string line = built_in_play_line(o.frame, hitch ? std::string_view(ms) : std::string_view(), o.kind, o.name, o.keys, o.cause);
            core::emit(hitch ? core::Severity::Warning : core::Severity::Info, "player", line);
            if (report.play_built.size() < kMaxPlayBuilt) report.play_built.push_back(std::move(o));
        }
        play_pending.clear();
        play_pending_objects = 0;
    }
    // Render thread, after the frame's end_frame and before the main thread opens the next: the frame's waits for the GPU.
    void account_gpu_waits(std::uint64_t frame) {
        const r::FrameStats st = device->frame_stats();
        report.play_creates_with_data += st.creates_with_data;
        report.play_ui_image_copies += st.ui_image_copies;  // the frame's in-place copies, and repaints skipped at the staging cap
        report.play_ui_image_repaints_skipped += st.ui_image_repaints_skipped;
        const std::uint32_t own = std::min(st.gpu_waits, readback_waits);
        const std::uint32_t waits = st.gpu_waits - own;
        report.play_readback_waits += own;
        readback_waits = 0;
        if (waits == 0) return;
        report.play_gpu_waits += waits;
        if (report.play_gpu_wait_frames.size() < kMaxPlayBuilt) report.play_gpu_wait_frames.emplace_back(frame, waits);
        core::emit(core::Severity::Warning, "player", "frame " + std::to_string(frame) + " of play waited for the GPU " + std::to_string(waits) + (waits == 1 ? " time" : " times"));
    }
    void take_play(std::uint64_t objects) {
        if (!playing) return;
        play_pending_objects += objects - play_objects_seen;
        play_objects_seen = objects;
        for (r::NotedObject& o : r::take_noted_objects())
            play_pending.push_back(LateObject{report.frames, std::move(o.kind), std::move(o.name), std::move(o.cause), std::move(o.keys), o.thread, is_frame_thread(o.thread)});
    }

    // A server and a run without a graphics device make no font set, read no font file and keep no glyph list.
    bool draws_ui_text() const { return device != nullptr && !options.server; }
    std::string glyph_user_file() const { return platform::join(platform::join(platform::engine_cache_directory(), "loading"), std::to_string(core::fnv1a64(project_folder + "|" + options.profile)) + ".glyphs"); }
    // The project's fonts and page sets read at load (manual 26, "jage play").
    void load_fonts() {
        scripting::bindings::load_ui_fonts();
        std::vector<std::uint8_t> bytes;
        std::string why;
        const std::string loading(platform::parent_path(glyph_user_file()));
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, loading, platform::EngineFolderOnly{});
        if (platform::read_file(glyph_user_file(), bytes) && !assets::read_glyph_user_list(bytes, user_glyphs, why)) {
            report.issues.push_back("loading: the glyph list " + glyph_user_file() + " " + why + "; it starts again");
            user_glyphs = assets::GlyphUserList{};
        }
        report.glyph_user_start = user_glyphs.start;
        report.glyph_user_records = user_glyphs.records.size();
        std::vector<assets::GlyphUse> uses;
        uses.reserve(user_glyphs.records.size());
        for (const assets::GlyphUserRecord& r : user_glyphs.records) uses.push_back(r.use);
        if (glyph_clock_wall) scripting::bindings::prefetch_ui_glyphs(uses);
    }
    // What this start drew, into --glyph-list and the per-user list.
    void write_glyph_lists() {
        if (!draws_ui_text()) {
            if (!options.glyph_list.empty()) core::emit(core::Severity::Error, "player", "--glyph-list writes nothing: a run without a graphics device, or a server, draws no UI text");
            return;
        }
        const std::vector<assets::GlyphUse> drawn = scripting::bindings::ui_drawn_glyphs();
        report.glyphs_drawn = drawn.size();
        if (!options.glyph_list.empty() && !platform::write_file(options.glyph_list, assets::write_glyph_list(drawn))) core::emit(core::Severity::Error, "player", "the glyph list did not write to " + options.glyph_list);
        const scripting::bindings::UiGlyphPages pages = scripting::bindings::ui_glyph_pages();
        report.glyph_pages_at_load = pages.with_data;
        report.glyph_pages_unseen = pages.unseen;
        report.glyph_page_bands = pages.bands;
        const std::vector<assets::GlyphUse> on_demand = scripting::bindings::ui_drawn_glyphs(true);
        report.glyphs_on_demand = on_demand.size();
        assets::record_glyph_start(user_glyphs, on_demand);
        const std::string file = glyph_user_file();
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, platform::parent_path(file), platform::EngineFolderOnly{});
        if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_file(file, assets::write_glyph_user_list(user_glyphs))) report.issues.push_back("loading: the glyph list did not write to " + file);
    }

    void write_list() {
        if (list_written || !report.splash) return;
        list_written = true;
        const std::vector<std::uint8_t> made = r::recorded_pipelines(), list = r::pipeline_list_with_tier(made, quality_tier, made);
        r::record_pipelines(false);
        const auto& file = list_file();
        if (file.empty()) return;
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Loading, platform::parent_path(file), platform::EngineFolderOnly{});
        if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_file(file, list)) report.issues.push_back("loading: the pipeline list did not write to " + file);
    }

    // Loader thread: until none is left or the load is given up. The words of the load name what is left once it takes longer than a glance.
    template <class Left>
    void wait_for_programs(std::uint64_t asked, const Left& left) {
        const std::int64_t start = platform::monotonic_ns();
        std::uint64_t named = 0;
        for (std::uint64_t n = left(); n != 0 && !load_cancel.load(); n = left()) {
            if (named == 0 && platform::monotonic_ns() - start >= kProgramsNamedNs) {
                named = n;
                core::emit(core::Severity::Info, "player", "loading: " + std::to_string(n) + " programs are left to make");
            }
            if (named != 0) progress.programs(n, std::max(asked, n));
            platform::sleep_ns(1'000'000);
        }
        if (named == 0) return;
        progress.programs(0, asked);
        core::emit(core::Severity::Info, "player", "loading: they took " + std::to_string((platform::monotonic_ns() - start) / 1'000'000) + " ms");
    }
    // Loader thread: the booted world drawn into a texture nobody sees. Render only: no simulation and no script runs here, and
    // the services' lock and the draw queue are held as present() holds them.
    void warm_up() {
        if (!device || !renderer || width == 0 || height == 0) return;
        // a start that compiles asks for its programs with one frame: they are made beside the game's hidden frames
        if (stand_ins_made) thread_start();
        const bool beside = start_programs;
        for (int i = 0; i < (beside ? 1 : kWarmFrames) && !load_cancel.load(); ++i) {
            const std::uint64_t before = r::compiled_objects();
            const auto lock = scripting::bindings::lock_services_for_frame();
            gate();
            // no step has run since the boot: uncomposed, every object, light and camera stands at the origin
            if (ecs::World* shown = i == 0 ? current_presented_world() : nullptr) report.warm_placed = scene::compose_scheduled(*shown).composed;
            struct DrawsEnd { renderer::Renderer* drawn; ~DrawsEnd() { drawn->clear_draws(); } } draws_end{renderer.get()};
            rg::Graph& g = *graph;
            g.begin();
            r::TextureDesc td;
            td.width = width;
            td.height = height;
            td.format = target_format;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "player-warm";
            record_passes(g, g.create_texture(td), Cover::Warm);
            if (g.compile()) g.execute();
            else report.issues.emplace_back("loading: the warm-up frame's graph did not compile");
            device->end_frame();
            frame_open = false;
            ++report.warm_frames;
            if (i > 0 && r::compiled_objects() == before) break;
        }
        // a shipped player makes the forms a script reaches by a value here too, behind the splash, so play builds none of them
        if (shipped_shaders() && !makes_only_drawn() && !load_cancel.load()) {
            const auto lock = scripting::bindings::lock_services();
            render_thread.wait();
            const auto warm_settings = frame_render_settings();
            report.switched_pipelines = renderer->make_switched_pipelines(&warm_settings);
            renderer->warm_cluster_pipelines();
        }
        device->wait_idle();
    }

    // The game's audio waits while the splash or a loading screen covers its frames, unless the project lets it play there.
    void hold_audio(bool hold) {
        if (!audio_attached || hold == audio_held || (hold && stage->loading_audio())) return;
        audio_held = hold;
        audio::engine().hold(audio::HoldReason::Splash, hold);
    }

    bool engine_step_logged = false;
    LoadStep logged_step = LoadStep::Start;

    // The bar and the status line of the loading screen: the game's status; the engine's step words go to the log and the report, and to the line only by the project's wish.
    void feed_loading() {
        if (!stage) return;
        const scripting::bindings::LoadingState game = scripting::bindings::loading_state();
        if (stage->done()) {
            // a loading screen in play: the game's values, else the loads' own progress
            const float loads = game.progress >= 0 ? game.progress : scripting::bindings::loading_screen_progress();
            stage->feed(static_cast<double>(loads), game.status);
            return;
        }
        // a game that holds the splash or names its progress has the second half of the bar; the bar never goes back
        const bool streams = client_stream && world_loading;  // so has a streamed world whose first rings come in
        const bool shares = game.progress >= 0 || game.held || streams;
        const double engine = progress.fraction(), mine = std::clamp(static_cast<double>(streams ? client_stream->progress() : game.progress), 0.0, 1.0);
        const double bar = bar_shown = std::max(bar_shown, shares ? 0.5 * engine + 0.5 * mine : engine);
        const std::string engine_words = progress.status();
        if (const LoadStep at = progress.step(); !engine_words.empty() && (!engine_step_logged || at != logged_step)) {
            engine_step_logged = true;
            logged_step = at;
            core::emit(core::Severity::Info, "player", "loading: " + engine_words);
        }
        const std::string debugger = progress.debugger_words();
        stage->feed(bar, debugger.empty() ? stage->loading_status(game.status, engine_words) : debugger);
    }

    // a window whose surface comes later (Android's) gets its size before the game's code reads Screen
    void size_window_before_load() {
        if (!waits_for_window_size(window != 0, width, height)) return;
        const std::int64_t start = platform::monotonic_ns();
        std::uint32_t w = 0, h = 0;
        const bool sized = await_window_size([&](std::uint32_t& x, std::uint32_t& y) { platform::framebuffer_size(window, x, y); }, kWindowSizeWaitNs, w, h, &load_cancel);
        const std::int64_t waited_ms = (platform::monotonic_ns() - start) / 1'000'000;
        if (!sized) { core::emit(core::Severity::Warning, "player", "the window had no size after " + std::to_string(waited_ms) + " ms: the game's code loads with a screen of 0x0"); return; }
        width = w;
        height = h;
        scripting::bindings::bind_window(window, width, height, scale);
        core::emit(core::Severity::Info, "player", "the window's size before the game's code: " + std::to_string(w) + "x" + std::to_string(h) + " pixels, after " + std::to_string(waited_ms) + " ms");
    }

    // The world, the simulation, audio, the game code and the boot scenes with their assets.
    // The host's own database opened beside the device and the renderer, which need none of it; boot takes it.
    void open_assets_beside() {
        if (scripting::bindings::bound_assets() != nullptr || early_assets_started) return;
        early_assets = std::make_unique<assets::Database>(project.resolved_root());
        derivation_kind = run_kind();
        early_assets_started = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* self) {
            Impl& h = *static_cast<Impl*>(self);
            platform::set_current_thread_name("jage-assets");
            h.early_assets_opened = h.early_assets->open();
            if (h.early_assets_opened) {
                h.begin_use(*h.early_assets);
                h.early_shaders = build::read_project_shaders(*h.early_assets->manifest_snapshot(), *h.early_assets->resolved_root(), h.options.shader_census ? &scene::left_out_files() : nullptr);
            }
            startup::mark("assets_opened");
        }, this, early_assets_thread);
        report.assets_opened_beside = early_assets_started;
        if (!early_assets_started) early_assets.reset();
    }
    // the game's code beside the load: compiled (jage play), read, its methods in the making; without a thread it is done here
    void compile_code_beside() {
        if (code_started || code_read) return;
        if (!options.code_beside && options.assemblies.empty() && (!options.manifest.empty() || settings.assemblies.empty())) return;
        const auto compile = [](void* self) {
            Impl& h = *static_cast<Impl*>(self);
            platform::set_current_thread_name("jage-code");
            if (h.options.code_beside) {
                h.code_ok = h.options.code_beside(h.code_assemblies, h.code_error);
                if (h.code_ok) startup::mark("code_compiled");
            }
            if (h.code_ok) h.read_code_ahead();
        };
        code_started = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, compile, this, code_thread);
        if (!code_started) compile(this);
    }
    // What load_game finds done: the runtime started, the assemblies read, their methods compiling on threads of their own (manual 22, "Prepared before the load").
    void read_code_ahead() {
        const scripting::GcProfile* gc = options.gc_profile.empty() ? nullptr : scripting::find_gc_profile(options.gc_profile);
        if (!options.gc_profile.empty() && gc == nullptr) return;  // load_game says so
        std::vector<std::string> assemblies;
        if (options.manifest.empty()) assemblies = settings.assemblies;
        for (const std::string& a : options.assemblies) append_unique_path(assemblies, a);
        for (const std::string& a : code_assemblies) append_unique_path(assemblies, a);
        for (const std::string& a : assemblies) {
            if (load_cancel.load() || !scripting::prepare_assembly(a, scripting::AssemblyStep::Read, gc)) continue;
            code_read = true;
            if (!options.prepare_jit && !scripting::prepare_assembly(a, scripting::AssemblyStep::CompileBeside)) code_to_enter.push_back(a);
        }
        if (code_read) startup::mark("code_read");
    }
    bool take_code_beside(std::string& error) {
        compile_code_beside();
        if (code_started) platform::join_thread(code_thread);
        code_started = false;
        if (!code_ok) {
            error = code_error;
            report.code_failed = true;
            return false;
        }
        options.assemblies.insert(options.assemblies.end(), code_assemblies.begin(), code_assemblies.end());
        code_assemblies.clear();
        options.code_beside = nullptr;
        return true;
    }
    bool join_code_beside(std::string& error) {
        if (!take_code_beside(error)) return false;
        for (const std::string& a : code_to_enter)
            if (scripting::prepare_assembly(a, scripting::AssemblyStep::EnterModules)) (void)scripting::prepare_assembly(a, scripting::AssemblyStep::CompileBeside);
        code_to_enter.clear();
        return true;
    }
    // --wait-for-debugger, on the loader's thread: the game's code is read and none of it has run. A closed window or a signal ends the wait.
    bool await_debugger() {
        if (!options.wait_for_debugger || !scripting::managed_attached() || scripting::debugger_attached()) return true;  // without a runtime load_game says why
        const std::uint32_t process = platform::current_process_id();
        const std::int64_t start = platform::monotonic_ns();
        progress.waits_for_debugger(process);
        startup::mark("debugger_awaited");
        core::emit(core::Severity::Info, "debugger", "the game waits before its first line: attach a .NET debugger to process " + std::to_string(process) + ". " +
                                                         (window != 0 ? "Close the window or press Ctrl+C here" : "Press Ctrl+C") + " to end the run");
        while (!load_cancel.load() && !scripting::debugger_attached()) platform::sleep_ns(kDebuggerLookNs);
        progress.waits_for_debugger(0);
        if (load_cancel.load()) return false;
        startup::mark("debugger_attached");
        core::emit(core::Severity::Info, "debugger", "a debugger is attached after " + std::to_string((platform::monotonic_ns() - start) / 1'000'000'000) + " s: the game starts");
        return true;
    }
    // What this run is among the sessions of its project's derivation cache: what it shows and on what.
    std::string run_kind() const {
        std::string kind = options.server ? "serve" : options.recapture_mode ? "recapture" : options.headless ? "play headless" : "play";
        for (const std::string* part : {&options.scene, &options.stream_world, &options.world_stage, &options.profile, &options.family, &options.tier, &options.target_limits, &options.device_class}) (kind += '|') += *part;
        for (const std::string& off : options.capabilities_off) (kind += '|') += off;
        return kind;
    }
    void begin_use(assets::Database& db) {
        if (derivation_use || db.derivations().read_only()) return;
        derivation_use = std::make_unique<assets::DerivationCache::UseSession>(db.derivations(), derivation_kind);
    }
    // The start is through: what it derived goes to the log, and its list counts among the last sessions' from here on.
    void count_derived() {
        if (!derivation_use) return;
        derivation_use->started([](const assets::DerivationCache::UseSession::Use& use) {
            if (use.made != 0) core::emit(core::Severity::Info, "startup", assets::DerivationCache::UseSession::made_text(use));
        });
    }
    void end_use() {
        if (!derivation_use) return;
        if (report.frames != 0) count_derived();  // the run ended before its play began
        const assets::DerivationCache::UseSession::Use use = derivation_use->finish();
        derivation_use.reset();
        report.derived = {true, use.made, use.thrown_before, use.entries, use.bytes, use.kept_bytes, use.limit, use.made_seconds * 1e3};
    }
    void join_early_assets() {
        if (!early_assets_started) return;
        platform::join_thread(early_assets_thread);
        early_assets_started = false;
    }
    bool boot(std::string& error) {
        progress.begin(LoadStep::Code);
        // The load policy is independent of the simulation clock.
        scripting::set_fixed_clock(waits_for_loads());
        own_world = std::make_unique<ecs::World>();
        own_sim = std::make_unique<sim::Simulation>(*own_world, sim::project_base_hz());
        world = own_world.get();
        sim = own_sim.get();
        bind_present_host();
        configure_vfx();
        if (options.fixed_hz != 0) {
            sim->set_capture_framerate(options.fixed_hz);
            // from before the game loads: what it makes while booting (worlds, salts) already reads the run's clock and entropy
            host_clock_ns = platform::monotonic_ns();
            scripting::set_host_clock(host_clock_ns);
        }
        scripts = std::make_unique<scripting::ScriptHost>(*world, *sim);
        scripts->set_prepare_jit(options.prepare_jit && options.manifest.empty() && options.development);
        scripting::bindings::set_host(false, true);
        scripting::bindings::set_development(options.development);
        scripting::bindings::set_run_mode(options.headless || options.server, !options.window && !options.headless && !options.server);
        scripting::bindings::set_ui_hot_reload(options.watch || !scripted_run());  // the host's word; looking() refuses a built project (manual 13)
        if (!pre_bound_project) scripting::bindings::bind_project_root(project.resolved_root());
        // one indexed asset database for jage play, jage serve and a built player before code or scenes look up by id (manual 10)
        if (scripting::bindings::bound_assets() == nullptr) {
            join_early_assets();
            const bool beside = early_assets != nullptr;
            own_assets = beside ? std::move(early_assets) : std::make_unique<assets::Database>(project.resolved_root());
            if (!(beside ? early_assets_opened : own_assets->open())) {
                error = own_assets->package_refusal();
                if (error.empty()) error = "the project's asset database at " + project_folder + " did not open";
                return false;
            }
            if (!beside) derivation_kind = run_kind();
            begin_use(*own_assets);
            own_assets->ensure_indexed();
            if (!beside && options.shader_census)
                early_shaders = build::read_project_shaders(*own_assets->manifest_snapshot(), *own_assets->resolved_root(), &scene::left_out_files());
            scripting::bindings::bind_assets(own_assets.get(), std::move(early_shaders));
            assets_bound_by_host = true;
        }
        if (assets::Database* bound = scripting::bindings::bound_assets()) {
            if (derivation_kind.empty()) derivation_kind = run_kind();
            begin_use(*bound);
            derivation_hold = std::make_unique<assets::DerivationCache::PinScope>(bound->derivations(), true, true);
            report.texture_profile = renderer::built_texture_profile(*bound);
        }
        if (!pre_bound_project && !options.manifest.empty()) scripting::bindings::bind_built_version(options.project_version, options.storefront, options.store_settings);
        scripting::bindings::set_focus(focused, settings.run_in_background);  // before the game's code asks
        start_audio();
        if (!scripting::bindings::load_game_settings(error)) return false;
        if (stage) hold_audio(true);
        startup::mark("audio_ready");
        size_window_before_load();
        if (!take_code_beside(error) || !await_debugger() || !join_code_beside(error)) return false;
        audio::engine().take_opened();  // a device that opened meanwhile mixes from the game's first call on
        renderer::DrawBindings draws;
        boot_draws = &draws;
        struct DrawsEnd { Impl* host; ~DrawsEnd() { host->boot_draws = nullptr; } } draws_end{this};
        if (!options.recapture_mode) {
            if (!options.server && !options.test_scene && options.world_stage.empty() && !name_streamed(streamed_world(project, options.stream_world), error)) return false;
            if (!load_game(error)) return false;
        }
        startup::mark("game_code_loaded");
        if (load_cancel.load()) return false;
        progress.begin(LoadStep::Scenes);
        if (!options.world_stage.empty()) return boot_world_stage(error);
        if (options.test_scene) return boot_test_scene(error);
        if (options.recapture_mode) {
            if (!boot_recapture(error)) return false;
            start_ns = last_frame_ns = platform::monotonic_ns();
            return true;
        }
        std::vector<std::string> issues;
        const bool booted = scripting::bindings::boot_scenes(*world, options.scene, issues);
        report.scene_loads = scripting::bindings::scene_load_times(*world);
        report.issues.insert(report.issues.end(), issues.begin(), issues.end());
        if (!booted) {
            error = options.scene.empty() ? "the boot scenes did not load" : "scene " + options.scene + " did not load";
            for (const std::string& i : issues) error += "\n" + i;
            return false;
        }
        startup::mark("scenes_booted");
        bind_scene_assets(&draws);
        if (!draws.missing.empty()) {
            const bool stop = options.shader_census || (!options.headless && (!had_asset_cache || !draws.loaded));
            std::set<std::string> seen;
            for (const std::string& issue : draws.missing) {
                if (!seen.insert(issue).second) continue;
                core::emit(core::Severity::Error, "player", issue);
                if (stop) {
                    if (!error.empty()) error += '\n';
                    error += issue;
                }
            }
            if (stop) return false;
        }
        startup::mark("assets_bound");
        if (options.manifest.empty() && !start_file_step_snap.folder.empty()) {
            std::vector<std::string> step_changed;
            std::string step_err;
            if (!scene::end_project_read(start_file_step_snap, step_changed, step_err)) {
                error = std::move(step_err);
                return false;
            }
        }
        if (!start_streaming(error)) return false;
        if (!options.server && !client_stream) {
            for (const auto& name : scripting::bindings::world_scenes(*world)) {
                WorldChunks chunks = world_chunks(project, name);
                if (chunks.count != 0) unstreamed.push_back(std::move(chunks));
            }
            if (report.units.empty()) warn_unstreamed();
        }
        start_ns = last_frame_ns = platform::monotonic_ns();
        return true;
    }

    void warn_unstreamed() {
        for (const auto& chunks : unstreamed)
            if (const auto line = chunks.warning(*world, options.headless); !line.empty()) core::emit(core::Severity::Warning, "player", line);
        unstreamed.clear();
    }

    static renderer::ExtractedCamera build_recapture_camera(const annotate::CameraPose& pose) {
        auto norm3 = [](double x, double y, double z, double fx, double fy, double fz) {
            const double len = std::sqrt(x * x + y * y + z * z);
            if (len <= 1e-9) return std::array<double, 3>{fx, fy, fz};
            return std::array<double, 3>{x / len, y / len, z / len};
        };
        const auto fwd = norm3(static_cast<double>(pose.forward[0]), static_cast<double>(pose.forward[1]), static_cast<double>(pose.forward[2]), 0.0, 0.0, -1.0);
        auto up_hint = norm3(static_cast<double>(pose.up[0]), static_cast<double>(pose.up[1]), static_cast<double>(pose.up[2]), 0.0, 1.0, 0.0);
        double rx = fwd[1] * up_hint[2] - fwd[2] * up_hint[1];
        double ry = fwd[2] * up_hint[0] - fwd[0] * up_hint[2];
        double rz = fwd[0] * up_hint[1] - fwd[1] * up_hint[0];
        if (rx * rx + ry * ry + rz * rz <= 1e-12) {
            const std::array<double, 3> alt = std::fabs(fwd[1]) < 0.9 ? std::array<double, 3>{0.0, 1.0, 0.0} : std::array<double, 3>{1.0, 0.0, 0.0};
            rx = fwd[1] * alt[2] - fwd[2] * alt[1];
            ry = fwd[2] * alt[0] - fwd[0] * alt[2];
            rz = fwd[0] * alt[1] - fwd[1] * alt[0];
        }
        const auto right = norm3(rx, ry, rz, 1.0, 0.0, 0.0);
        const auto up = norm3(right[1] * fwd[2] - right[2] * fwd[1],
                              right[2] * fwd[0] - right[0] * fwd[2],
                              right[0] * fwd[1] - right[1] * fwd[0], 0.0, 1.0, 0.0);

        renderer::ExtractedCamera cam;
        cam.camera = renderer::Camera{};
        cam.camera.fov = pose.vfov > 1.0f ? pose.vfov : 60.0f;
        cam.camera.near_plane = pose.near_plane > 0.0f ? pose.near_plane : 0.1f;
        cam.camera.far_plane = pose.far_plane > cam.camera.near_plane ? pose.far_plane : 1000.0f;
        cam.camera.orthographic = pose.orthographic;
        cam.camera.ortho_size = pose.ortho_size > 0.0f ? pose.ortho_size : 5.0f;
        cam.camera.exposure_mode = renderer::ExposureMode::Fixed;
        cam.camera.ev100 = pose.exposure_ev100;
        cam.camera.post_processing = pose.post_processing;
        cam.camera.aspect = pose.aspect;

        float* m = cam.world.m;
        m[0] = static_cast<float>(right[0]); m[1] = static_cast<float>(right[1]); m[2] = static_cast<float>(right[2]); m[3] = 0.0f;
        m[4] = static_cast<float>(up[0]);    m[5] = static_cast<float>(up[1]);    m[6] = static_cast<float>(up[2]);    m[7] = 0.0f;
        m[8] = static_cast<float>(-fwd[0]);  m[9] = static_cast<float>(-fwd[1]);  m[10] = static_cast<float>(-fwd[2]); m[11] = 0.0f;
        m[12] = pose.eye[0];                 m[13] = pose.eye[1];                 m[14] = pose.eye[2];                 m[15] = 1.0f;
        cam.valid = true;
        cam.entity = 0;
        return cam;
    }

    bool boot_recapture(std::string& error) {
        std::vector<std::string> non_persistent;
        for (const std::string& name : options.recapture_scenes) {
            if (name.empty()) continue;
            bool is_persistent = false;
            for (const scene::DocumentEntry& de : project.documents()) {
                if (de.name == name && de.persistent && de.kind == "scene") { is_persistent = true; break; }
            }
            if (!is_persistent) non_persistent.push_back(name);
        }
        const std::string first_scene = !non_persistent.empty() ? non_persistent.front() : options.scene;
        std::vector<std::string> issues;
        const bool booted = scripting::bindings::boot_scenes(*world, first_scene, issues);
        report.issues.insert(report.issues.end(), issues.begin(), issues.end());
        if (!booted) {
            error = first_scene.empty() ? "the recapture scenes did not load" : "scene " + first_scene + " did not load";
            for (const std::string& i : issues) error += "\n" + i;
            return false;
        }
        // Load remaining non-persistent scenes through the world's scene flow so before_instantiate binds assets identically.
        auto* sworld = reinterpret_cast<JageWorld*>(world);
        for (std::size_t i = 1; i < non_persistent.size(); ++i) {
            const std::string& extra = non_persistent[i];
            if (scripting::api().scene_load(sworld, extra.c_str(), static_cast<std::uint32_t>(extra.size()), 0, 0) == 0) {
                error = "additive recapture scene " + extra + " did not load";
                return false;
            }
        }
        startup::mark("scenes_booted");
        if (options.recapture_origin_ecef.has_value()) {
            (void)geo::rebase_origin_immediate(*world, *options.recapture_origin_ecef);
        }
        scene::TransformSystem transforms;
        (void)transforms.update(*world);
        bind_scene_assets();
        startup::mark("assets_bound");
        if (options.recapture_camera.has_value()) {
            recapture_view = build_recapture_camera(*options.recapture_camera);
            recapture_view_ready = true;
            if (!options.stream_world.empty()) {
                streaming::link_streaming_components();
                std::vector<ecs::Entity> existing_sources;
                ecs::Query sq(*world, ecs::QueryDesc{{ecs::type_id<streaming::StreamingSource>()}, {}, {}, {}, true});
                for (ecs::ChunkView& v : sq.chunks()) {
                    for (std::uint32_t i = 0; i < v.count; ++i) existing_sources.push_back(v.entities()[i]);
                }
                for (const ecs::Entity e : existing_sources) world->remove(e, ecs::type_id<streaming::StreamingSource>());
                const ecs::Entity src_ent = world->create<scene::Transform, scene::LocalToWorld, streaming::StreamingSource>();
                if (scene::Transform* tr = world->get<scene::Transform>(src_ent)) {
                    tr->position = {options.recapture_camera->eye[0], options.recapture_camera->eye[1], options.recapture_camera->eye[2]};
                }
                if (streaming::StreamingSource* ss = world->get<streaming::StreamingSource>(src_ent)) {
                    *ss = client_streaming_source_defaults(project, options.profile);
                }
                (void)transforms.update(*world);
            }
        }
        if (!start_streaming(error)) return false;
        return true;
    }

    bool boot_world_stage(std::string& error) {
        const auto* view = renderer::preview_views.find("world");
        if (!view || !renderer) { error = "the requested preview needs a linked view and a graphics device"; return false; }
        if (!view->place(*renderer, *world, options.world_stage, error)) return false;
        startup::mark("scenes_booted");
        startup::mark("assets_bound");
        start_ns = last_frame_ns = platform::monotonic_ns();
        return true;
    }

    // The engine's renderer test scene in place of the project's scenes; with --test-scene-image once at its reference's size first.
    bool boot_test_scene(std::string& error) {
        if (!renderer) { error = "--test-scene draws: it needs the graphics device a headless run has not"; return false; }
        const auto* preview_stage = renderer::preview_stages.find("reference");
        if (!preview_stage) { error = "this build has no reference stage"; return false; }
        renderer::PreviewEntities ts;
        if (!preview_stage->build(*renderer, *world, ts, error)) return false;
        if (!options.ar_background.empty()) {
            // the platform's AR session drives the test scene's camera; the background is the only difference between on and off
            ar::ArSession ar_settings;
            ar_settings.focus = options.ar_focus == 1 ? ar::FocusMode::Fixed : ar::FocusMode::Auto;
            ar_settings.max_exposure_ms = options.ar_max_exposure_ms;
            if (options.ar_camera_image_width != 0) {
                ar_settings.camera_width = options.ar_camera_image_width;
                ar_settings.camera_height = options.ar_camera_image_height;
                ar_settings.camera_match = ar::CameraMatch::Image;
            }
            if (!options.ar_replay.empty()) {
                ar_settings.backend = ar::BackendKind::Null;
                ar_settings.recording = schema::intern(device_file(options.ar_replay));
                ar_settings.loop = true;
            }
            if (!world->set(world->create<ar::ArSession>(), ar_settings)) { error = "--ar-background: the AR session's settings were refused"; return false; }
            if (!options.ar_route.empty() && options.ar_markers.empty()) { error = "--ar-route needs --ar-markers"; return false; }
            if (!options.ar_markers.empty() && !start_ar_markers(error)) return false;
            ar::ArCamera camera;
            camera.background = options.ar_background == "on";
            if (!world->set(ts.camera, camera)) { error = "--ar-background: the test scene's camera takes no ArCamera"; return false; }
            // the marker: a 10 cm cube standing on its anchor, out of sight until a tap places it
            const renderer::MeshRenderer* look = ts.entities.size() > 1 ? world->get_read<renderer::MeshRenderer>(ts.entities[1]) : nullptr;
            if (look == nullptr) { error = "--ar-background: the test scene has no cube to copy"; return false; }
            const renderer::MeshRenderer cube_look = *look;
            ar_marker.anchor = world->create<scene::Transform>();
            world->get<scene::Transform>(ar_marker.anchor)->position = {0, -100, 0};
            ar_marker.cube = world->create<scene::Transform, renderer::MeshRenderer>();
            scene::Transform& t = *world->get<scene::Transform>(ar_marker.cube);
            t.position = {0, 0.05f, 0};
            t.scale = {0.1f, 0.1f, 0.1f};
            *world->get<renderer::MeshRenderer>(ar_marker.cube) = cube_look;
            (void)ecs::set_parent(*world, ar_marker.cube, ar_marker.anchor);
        }
        const renderer::RenderSettings reference = preview_stage->settings(shaders::default_profile());
        render_settings.shadow_atlas = reference.shadow_atlas;
        startup::mark("scenes_booted");
        if (!options.test_scene_image.empty()) {
            std::vector<std::uint8_t> pixels;
            renderer::RenderSettings rs = reference;
            rs.water_weather_tier = render_settings.water_weather_tier;
            // the image from a world of its own, as renderer.scene and `jage render test-scene` make the reference; the game's world draws on screen
            ecs::World own;
            renderer::PreviewEntities image_scene;
            if (!preview_stage->build(*renderer, own, image_scene, error)) return false;
            if (!renderer->render_to_image(own, rs, pixels, error)) { error = "the test scene did not render: " + error; return false; }
            if (!platform::write_file(options.test_scene_image, pixels)) { error = "cannot write " + options.test_scene_image; return false; }
            core::emit(core::Severity::Info, "player", "test scene " + std::to_string(rs.width) + "x" + std::to_string(rs.height) + " on " + std::string(r::backend_name(device->capabilities().backend)) + " (" +
                                                           device->capabilities().device_name + ") written to " + options.test_scene_image + ", " + std::to_string(pixels.size()) + " bytes, fnv1a64 " +
                                                           shaders::key_hex(core::fnv1a64(std::string_view(reinterpret_cast<const char*>(pixels.data()), pixels.size()))));
        }
        startup::mark("assets_bound");
        start_ns = last_frame_ns = platform::monotonic_ns();
        return true;
    }

    // The run's audio device; none for --audio-device none and a server.
    bool audio_desc(audio::EngineDesc& d) const {
        if (options.audio_device == "none" || options.server) return false;
        d = audio::run_engine_desc(project_folder);
        std::string ci;
        d.device = detail::audio_device(options, platform::get_env("CI", ci));
        d.capture = options.audio_capture;
        return true;
    }
    // a run on the wall clock opens the system's device beside its load: a slow or missing one never holds the window or the game
    bool audio_beside(const audio::EngineDesc& d) const { return !deterministic_run() && d.capture.empty() && !options.record_audio && d.device != "offline"; }
    // From the loader's start, beside the device and the renderer; the run's own device and state, not what an earlier user of the process left.
    void open_audio_beside() {
        audio::EngineDesc d;
        if (audio_opened_beside || !audio_desc(d) || !audio_beside(d)) return;
        audio::Engine& e = audio::engine();
        e.stop();
        e.reset();
        e.start_beside(d, [this](const audio::DeviceInfo* opened, const std::string& why) {
            startup::mark(opened != nullptr ? "device_open" : "device_failed");
            const std::lock_guard lock(opened_audio_mutex);
            opened_audio = opened != nullptr ? opened->backend : std::string();
            opened_audio_error = opened != nullptr ? std::string() : why;
        });
        audio_opened_beside = true;
    }
    // The audio engine on the project's settings, the world's audio systems, the project's mixers, groups and tracks.
    void start_audio() {
        audio::set_project_root(project.resolved_root());
        audio::EngineDesc d;
        if (!audio_desc(d)) {
            // a script's audio call starts no device behind the host's back: it would outlive the run into the process's exit
            audio::set_run_without_audio(true);
            return;
        }
        std::string error;
        audio::Engine& e = audio::engine();
        if (audio_beside(d)) {
            open_audio_beside();
        } else {
            e.stop();
            e.reset();
            if (!e.start(d, error)) {
                startup::mark("device_failed");
                report.issues.push_back("audio: " + error);
                audio::set_run_without_audio(true);
                return;
            }
            startup::mark("device_open");
            if (!d.capture.empty() && !e.capturing() && !e.start_capture(d.capture, error)) report.issues.push_back("audio capture: " + error);
        }
        std::vector<std::string> issues;
        (void)audio::load_project_audio(project_folder, issues);
        startup::mark("decode_ready");
        for (const std::string& i : issues) report.issues.push_back("audio: " + i);
        audio::attach_world(*world, project.resolved_root());
        game_frame.hear(*world);
        audio_attached = true;
        // beside the load, on a worker: the first clip the game loads finds the project's tables read
        jobs::run(jobs::JobDesc{.name = "audio-tables", .subsystem = "audio", .fn = [] { audio::prepare_clip_loads(); }, .background = true});
        if (e.running()) report.audio = e.device_info().backend;
    }

    bool attach(ecs::World& w, sim::Simulation& s, std::string_view folder, const scene::Document* document, std::string& error) {
        if (embedded || device != nullptr || standalone) { error = "the host runs already"; return false; }
        embed_waits = true;  // its owner takes the picture of the frame it asked for
        return attach_to(&w, &s, folder, document, error);
    }

    // The owner's device, its gate and window; then what attach does without a window and a device of its own.
    bool embed(const EmbedDesc& desc, std::string& error) {
        if (embedded || device != nullptr || standalone) { error = "the host runs already"; return false; }
        if (desc.device == nullptr || desc.open_frame == nullptr) { error = "an embedded host needs its owner's device and render gate"; return false; }
        embedded = true;
        device = desc.device;
        surface_format = target_format = player::target_format(*device);
        embed_open_frame = desc.open_frame;
        embed_user = desc.user;
        embed_window = desc.window;
        options.window = false;
        options.headless = false;
        options.pipelined = false;
        options.splash = SplashMode::Off;
        embed_playing = desc.playing;
        embed_waits = desc.waits;
        stream_due = desc.playing;
        embed_renderer = desc.renderer;
        embed_persistent = desc.persistent;
        if (desc.quality != nullptr) quality = desc.quality;
        const bool attached = attach_to(desc.world, desc.sim, desc.project, desc.document, error);
        embed_renderer = nullptr;
        embed_persistent = {};
        if (attached && desc.picture != nullptr) {
            const auto lock = scripting::bindings::lock_services();
            scripting::bindings::ui_take_canvases(std::move(desc.picture->canvases));
        }
        if (!attached) return false;
        thread_pipelines();  // before its first picture: the owner's frames wait for none of its programs
        if (desc.document != nullptr) bound_documents.insert(std::string(desc.document->name()));
        for (const auto& doc : desc.persistent) bound_documents.insert(std::string(doc->name()));
        embed_document = desc.document != nullptr ? std::string(desc.document->name()) : std::string();
        scripting::bindings::set_host(true, desc.playing);  // an embedded host's owner is an editor
        return true;
    }

    // The next frame presents `w`; the renderer drops the old world's state itself, what is keyed by asset id stays bound.
    bool retarget(ecs::World& w, sim::Simulation* s, const scene::Document* document, bool playing_world, std::string& error,
                  std::span<const std::shared_ptr<scene::Document>> persistent) {
        if (!embedded) { error = "only an embedded host is retargeted"; return false; }
        if (!device || !renderer) { error = "the embedded host has no renderer"; return false; }
        const auto lock = scripting::bindings::lock_services();
        forget_world();
        world = &w;
        sim = s;
        embed_playing = playing_world;
        embed_document = document != nullptr ? std::string(document->name()) : std::string();
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        annotate_moved = true;
#endif
        stream_due = playing_world;
        hold_derivations();
        scripting::bindings::set_host(true, playing_world);
        configure_vfx();
        if (!start_streaming(error)) return false;
        // a play's ticks read the effects an edited scene's document may still bring
        const std::vector<std::string> held = scripting::bindings::loaded_scenes(w);
        bound_scenes.clear();
        const auto bind_shown = [&](const scene::Document& doc) {
            if (std::find(held.begin(), held.end(), doc.name()) != held.end()) bound_scenes.insert(std::string(doc.name()));  // its files are not read once more
            if (!bound_documents.insert(std::string(doc.name())).second && (!playing_world || renderer->documents_awaited() == 0)) return;
            std::string bind_error;
            if (!bind_assets(doc, bind_error, renderer::Renderer::AssetOwner::Scenes)) report.issues.push_back("assets of " + std::string(doc.name()) + ": " + bind_error);
        };
        if (document != nullptr) bind_shown(*document);
        for (const auto& doc : persistent) bind_shown(*doc);
        bind_scene_assets();
        return true;
    }

    // What the stream committed stays in its world; the next stream of that world takes it over.
    void drop_stream() {
        const auto lock = scripting::bindings::lock_services();
        render_thread.wait();
        drain_destroyed_worlds();
        close_client_stream();
        forget_named();
        stream_due = false;
        stream_tick = 0;
    }

    // Nothing of the world the host presented is read after this.
    void forget_world() {
        drawn_world = 0;
        const auto lock = scripting::bindings::lock_services();
        render_thread.wait();
        if (renderer) renderer::PresentationDraws::begin(*renderer, false);
        drain_destroyed_worlds();
        frame_world = nullptr;
        frame_world_id = 0;
        composed_world_id = 0;
        flown = {};
        flown_world_id = 0;
        const bool streamed = client_stream != nullptr;
        drop_stream();
        if (streamed && renderer) (void)renderer->release_all_streamed();
        bind_present_host();
#if defined(JAGE_PLAYER_RENDER_TWINS)
        if (renderer) movies.clear(*renderer);
#endif
        world = nullptr;
        sim = nullptr;
        embedded_hold.reset();
    }

    // The bound database's derived files stay while a world plays: an attached host's for its play, an embedded host's while its world plays.
    void hold_derivations() {
        derivation_hold.reset();
        embedded_hold.reset();
        if (embedded && !embed_playing) return;
        assets::Database* bound = scripting::bindings::bound_assets();
        if (bound == nullptr) return;
        if (embedded) embedded_hold = std::make_unique<assets::DerivationCache::PlayHold>(bound->derivations());
        else derivation_hold = std::make_unique<assets::DerivationCache::PinScope>(bound->derivations(), true, true);
    }

    // Embedded, outside the owner's frame: the annotation requests and a tier change's hidden frame, each in device frames of the host's own.
    void embedded_pump() {
        // no service runs from the check to the last frame: a gate on another thread waits, one on this thread finds the host's frame open
        const auto lock = scripting::bindings::lock_services();
        if (device->frame_index() == owner_frame_opened) {
            if (!std::exchange(pump_held_warned, true))
                core::emit(core::Severity::Warning, "player", "pump inside the owner's device frame: the annotation requests and a tier change wait for a pump after its end");
            return;
        }
        free_closed_streams();
        // no frame of a host without a world does it: the geometry pages an ended stream's meshes left go here
        if (world == nullptr && renderer) renderer->meshes().pool_collect();
        poll_annotate_requests();
        if (!device->takes_work()) return;
        frame_open = true;
        step_quality_change(false);
        frame_open = false;
        frame_world = nullptr;
        frame_world_id = 0;
        composed_world_id = 0;
    }

    void poll_prefab_assets() {
        if (std::string why; prefab_assets && !prefab_assets->poll(why)) {
            core::emit(core::Severity::Warning, "player", "async prefab streamer did not start: " + why);
            close_prefab_assets();
            if (!client_stream) renderer->set_levels_beside(false);
        }
    }

    void upload_without_picture() {
        if (!embedded || embed_playing || !prefab_assets || device_lost() || !prefab_assets->assets_pending()) return;
        const auto lock = scripting::bindings::lock_services();
        gate();
        poll_prefab_assets();
        if (!prefab_assets) return;
        prefab_assets->register_graph_schemas();
        prefab_assets->publish_models();
        const auto period = static_cast<std::int64_t>(resolve_play_frame_budget_ms() * 1e6);
        auto time = renderer::FrameTime::of_frame(period, platform::monotonic_ns() - last_frame_ns);
        time.recorded = false;
        prefab_assets->upload(time);
    }

    // Embedded, before the owner steps the played world: what a standalone frame does before its simulation (manual 26, "Streamed worlds").
    bool step_streaming(std::string& error) {
        if (!embedded || !embed_playing || world == nullptr) return true;
        // before the lock: a start that waits bakes changed chunks on job threads, and a bake's world asks for the lock as it ends
        if (std::exchange(stream_due, false) && !start_streaming(error)) return false;
        const auto lock = scripting::bindings::lock_services();
        free_closed_streams();
        if (!client_stream) return true;
        if (stream_frame(++stream_tick, error)) { bind_streamer(); tell_world_loading(); return true; }
        error = "streamed world: " + error;
        return false;
    }

    void tell_world_loading() {
        using scripting::bindings::WorldLoading;
        const bool loads = client_stream && client_stream->loading(resolve_presented_world());
        scripting::bindings::set_world_loading(!loads ? WorldLoading::None : client_stream->started() && client_stream->ground_late() ? WorldLoading::GroundLate : WorldLoading::Starting,
                                               loads ? client_stream->progress() : 1.0f);
        scripting::bindings::set_waits_for_ground(client_stream && client_stream->waits_for_ground());
    }

    // The streamer the scripts' prefabs and assets come through; a streamed world has one once its databases are open.
    void bind_streamer() {
        renderer::StreamedAssets* s = active_streamer();
        if (s == streamer_bound) return;
        streamer_bound = s;
        if (s != nullptr && !report.texture_profile.empty()) s->set_texture_profile(report.texture_profile);
        if (s != nullptr) s->set_impostor_grid(render_settings);
        scripting::bindings::bind_prefab_streamer(s);
    }
    void unbind_streamer() {
        streamer_bound = nullptr;
        scripting::bindings::bind_prefab_streamer(nullptr);
    }
    // Behind the gate.
    void close_client_stream() {
        if (!client_stream) return;
        drain_destroyed_worlds();
        unbind_streamer();
        scripting::bindings::bind_world_loading(nullptr, nullptr);
        client_stream->close();
        closing_streams.push_back(std::move(client_stream));
        tell_world_loading();
    }
    void close_prefab_assets() {
        if (!prefab_assets) return;
        unbind_streamer();
        prefab_assets->close();
        closing_assets.push_back(std::move(prefab_assets));
    }
    void free_closed_streams() {
        std::erase_if(closing_streams, [](const auto& c) { return c->closed(); });
        std::erase_if(closing_assets, [](const auto& c) { return c->closed(); });
    }

    void end_unseen_stencil_turn() {
        if (world_drawn || !renderer || !renderer->stencil_turns()) return;
        render_thread.wait();
        renderer->stencil_turn_unseen();
    }
    // Embedded inside the owner's frame, a player of a loose project inside its own.
    void late_stencil() {
        if (!stencil_pending || !renderer) return;
        const std::optional<bool> st = renderer::project_uses_stencil_async(project.folder(), &project.settings());
        if (!st) return;
        stencil_pending = false;
        render_thread.wait();
        renderer->set_stencil_awaited(false);
        if (*st) renderer->turn_stencil_on();
    }

    void late_flipped() {
        if (!flipped_scan || !renderer || !flipped_scan->done()) return;
        render_thread.wait();
        renderer->add_census_flipped_materials(std::exchange(flipped_scan, nullptr)->take());
        renderer->set_flipped_awaited(false);
    }

    // What play asks for ahead of its need once a start is over is made and in the store.
    void mark_made_ahead() {
        if (made_ahead || !playing || !renderer || renderer->plain_water_comes() || renderer->world_programs().unfinished != 0 || program_work().unfinished != 0) return;
        made_ahead = true;
        startup::mark("ahead_programs_made");
    }

    // After a frame drew: whether a draw was out of it, for the first step of a streamed world (ClientStreaming::picture_drawn).
    void note_picture() {
        const bool drew = std::exchange(world_drew, false);
        if (replay_started) tell_replay(drew);
        if (drew) mark_made_ahead();
        if (!client_stream || !renderer || !renderer->threaded_pipelines()) return;
        const r::LazyWork work = renderer->off_frame_work();
        const bool asked = work.asked != std::exchange(picture_asked, work.asked), late = std::exchange(picture_unfinished, work.unfinished != 0);
        client_stream->picture_drawn(asked || late || picture_unfinished || renderer->first_environment_comes());
    }

    void set_picture_waits(bool on) {
        picture_waits = on;
        if (!renderer || renderer->picture_waits() == on) return;
        render_thread.wait();
        renderer->set_picture_waits(on);
    }
    void set_stand_in_surfaces(bool on) {
        if (!renderer || renderer->stand_in_surfaces() == on) return;
        render_thread.wait();
        renderer->set_stand_in_surfaces(on);
    }

    void present_in_frame(float dt) {
        end_unseen_stencil_turn();
        late_stencil();
        late_flipped();
        if (device->frame_index() == presented_frame) {
            if (!std::exchange(present_twice_warned, true)) core::emit(core::Severity::Warning, "player", "present_in_frame twice in one device frame of the owner: the second draws nothing");
            return;
        }
        std::string error;
        if (!offscreen.valid() && !make_offscreen(error)) { core::emit(core::Severity::Error, "player", error); return; }
        present(dt);
        presented_frame = device->frame_index();
        note_picture();
    }

    void rest() noexcept {
        render_thread.wait();
        if (graph) graph->empty_heap();
        if (renderer) renderer->rest();
        for (r::TextureHandle* t : {&offscreen, &composite}) { if (t->valid()) device->destroy(*t); *t = {}; }
    }

    bool attach_to(ecs::World* w, sim::Simulation* s, std::string_view folder, const scene::Document* document, std::string& error) {
        JAGE_PROFILE_ZONE("player.attach", "player");
        platform::StepTimes times;
        // the thread that plays owns the schema from here: the binding below reads definitions
        schema::set_owner_thread();
        project_folder = platform::normalize(folder);
        scene::FileStepSnapshot attach_snap;
        if (!embedded && !scene::loaded_project_host()) {
            if (!scene::begin_project_read(project_folder, attach_snap, error)) return false;
        } else if (error = platform::unfinished_file_step(project_folder); !error.empty()) {
            return false;
        }
        if (!project.open(project_folder, error)) return false;
        if (!embedded && !scene::loaded_project_host()) load_project_settings();  // an editor's session loaded its project
        settings = read_settings(project, options.family);
        apply_controller_mappings();
        scripting::reset_script_faults();
        if (options.title.empty()) options.title = settings.product + " - Play";
        world = w;
        sim = s;
        bind_present_host();
        hold_derivations();
        // play in the editor takes the fixed glyph path: its paints settle the glyphs and their uploads before they draw
        glyph_clock_wall = false;
        report.glyph_clock_wall = false;
        scripting::bindings::set_ui_glyph_clock(false);
        times.lap("project and physics");
        if (!open_window(error) || !open_device(error)) return false;
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (options.development && !options.server && !options.headless && !options.test_scene) {
            if (!options.annotate_hotkey.empty() && !annotate::parse_hotkey(options.annotate_hotkey, annotate_hotkey, error)) return false;
            annotate_overlay = std::make_unique<annotate::Overlay>();
        }
        annotate::set_service_available(options.development && !options.server);
        annotate_service_bound = true;
#else
        annotate::set_service_available(false);
        annotate_service_bound = true;
#endif
        configure_vfx();
        times.lap("renderer");
        std::string bind_error;
        // an embedded host's documents are scenes its owner may release (another document shown); an attached host's stay. Those of a run
        // that watches its project are scenes too, for a changed file replaces nothing that a caller holds
        const auto owner = embedded || watches_project() ? renderer::Renderer::AssetOwner::Scenes : renderer::Renderer::AssetOwner::Caller;
        // an embedded host's streamer awaits the document's meshes and materials, so it starts before the binding
        if (embedded && !start_streaming(error)) return false;
        times.lap("asset database");
        if (document != nullptr && !bind_assets(*document, bind_error, owner)) report.issues.push_back("assets of the play scene: " + bind_error);
        for (const auto& doc : embed_persistent) if (!bind_assets(*doc, bind_error, owner)) report.issues.push_back("assets of " + std::string(doc->name()) + ": " + bind_error);
        // the flow may own them: their files are not read once more
        if (document != nullptr) bound_scenes.insert(std::string(document->name()));
        for (const auto& doc : embed_persistent) bound_scenes.insert(std::string(doc->name()));
        times.lap("the scene's meshes and textures");
        bind_scene_assets();
        times.lap("script assets");
        if (embedded && !embed_waits) core::emit(core::Severity::Info, "player", "the game view's renderer starts in " + times.text());
        if (!embedded && !start_streaming(error)) return false;
        start_ns = last_frame_ns = platform::monotonic_ns();
        return true;
    }

    void handle_event(const platform::Event& e) {
        if (e.type == platform::EventType::Quit) { closed = true; return; }
        if (e.type == platform::EventType::Suspending) { on_suspending_event(); return; }
        if (e.type == platform::EventType::Resumed) { on_resumed(e); return; }
        if (embedded && embed_window == 0) return;  // no window: an embedded host takes no window's events
        if (e.window != services_window()) return;  // an offscreen run's are window 0's
        // an embedded host's size is the owner's resize(), its window the owner's
        if (embedded && (e.type == platform::EventType::WindowResize || e.type == platform::EventType::WindowDpiChanged || e.type == platform::EventType::WindowClose)) return;
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (!standalone && annotate_overlay) {
            if (!annotate_overlay->open()) {
                if (annotate::hotkey_matches(annotate_hotkey, e)) {
                    annotate_pending_open = true;
                    return;
                }
            } else {
                if (e.type == platform::EventType::WindowResize) { pending_width = e.width; pending_height = e.height; pending_scale = e.dpi_scale; return; }
                if (e.type == platform::EventType::WindowDpiChanged) { pending_width = e.width; pending_height = e.height; pending_scale = e.dpi_scale; return; }
                if (e.type == platform::EventType::WindowClose) { closed = true; return; }
                if (annotate::hotkey_matches(annotate_hotkey, e)) { annotate_overlay->trigger_cancel(); return; }
                annotate_overlay->handle_event(e);
                return;
            }
        }
#endif
        switch (e.type) {
            case platform::EventType::WindowClose: closed = true; break;
            case platform::EventType::TouchBegan:
                if (!options.ar_background.empty()) {
                    ar_marker.pending = true;
                    ar_marker.tap = {e.x * scale, e.y * scale};
                }
                break;
            case platform::EventType::WindowResize: pending_width = e.width; pending_height = e.height; pending_scale = e.dpi_scale; break;
            case platform::EventType::WindowFocus: focused = true; break;
            case platform::EventType::WindowBlur: focused = false; break;
            case platform::EventType::WindowMinimize: minimized = true; break;
            case platform::EventType::WindowRestore: minimized = false; break;
            case platform::EventType::LowMemory: low_memory_pending = true; break;
            default: break;
        }
    }

    // The system is short of memory: what no scene uses goes now and loads again when asked for. Under the services lock.
    void release_for_low_memory() {
        if (!low_memory_pending || world == nullptr) return;
        low_memory_pending = false;
        if (graph) graph->trim(0);
        if (renderer) renderer->trim_camera_graphs(0);
        const std::size_t released = scripting::bindings::release_unused_assets(*world);
        assets::KeptModels::Models models;
        for (renderer::StreamedAssets* s : {prefab_assets.get(), client_stream ? client_stream->assets() : nullptr})
            if (s != nullptr) std::ranges::move(s->take_kept_models(), std::back_inserter(models));
        ++report.low_memory;
        report.low_memory_released += released;
        jobs::run(jobs::JobDesc{.name = "release-heap", .subsystem = "player", .fn = [models = std::move(models)]() mutable { models.clear(); platform::release_free_heap(); }, .background = true});
        core::emit(core::Severity::Info, "player", "the system is short of memory: released " + std::to_string(released) + " assets no scene uses, the renderer's unused ones at its next frame");
    }

    // Applies a resize between frames: the render thread idle, the swapchain and the frame size follow the window.
    void apply_resize() {
        if (pending_width == 0 || pending_height == 0) return;
        if (pending_scale > 0) scale = pending_scale;  // with the size it came with: a move to a display of another scale
        pending_scale = 0;
        if (pending_width == width && pending_height == height) {
            pending_width = pending_height = 0;
            if (embedded) scripting::bindings::bind_window(embed_window, width, height, scale);
            return;
        }
        width = pending_width;
        height = pending_height;
        pending_width = pending_height = 0;
        if (graph) graph->trim(0);
        if (renderer) renderer->trim_camera_graphs(0);
        if (swapchain.valid()) device->resize_swapchain(swapchain, width, height);
        scripting::bindings::bind_window(services_window(), width, height, scale);
        std::string error;
        if (!swapchain.valid() && (offscreen.valid() || hidden) && !make_offscreen(error)) core::emit(core::Severity::Error, "player", error);
        if (!hidden) return;
        // the splash's swapchain follows while its thread is stopped
        stop_splash();
        stage->resize(width, height);
        ++report.splash_resizes;
        if (!present_splash()) core::emit(core::Severity::Error, "player", "the splash's thread could not start again");
    }

    // A game's or player's frame-class key at the frame boundary, over the same layers as start; a pending tier change goes first.
    void apply_quality() {
        const auto lock = scripting::bindings::lock_services();
        if (quality_change.pending() || quality->live_change_needed()) return;
        if (!quality->frame_boundary(renderer.get(), project.folder())) return;
        renderer::RenderSettings rs = quality->active().settings;
        rs.low_forms = render_settings.low_forms;
        rs.texture_mip_limit = render_settings.texture_mip_limit;
        rs.metal_quad_guard = quad_guard_for(quality->active());
        start_overlay(rs);
        render_settings = rs;
        scripting::bindings::set_render_settings(render_settings);
        if (audio_attached) audio::apply_quality_tier(project.settings(), quality->active().tier);
    }

#if JAGE_PLAYER_ANNOTATE_OVERLAY
    // The overlay whole, or over the frame already in `out` what it tells after a save.
    bool annotate_pass(rg::Graph& g, rg::TextureId out, r::LoadOp load) {
        if (!annotate_overlay->prepare(*device, target_format, width, height, scale > 0.0f ? scale : 1.0f)) return false;
        rg::PassDesc p;
        p.name = "player-annotate-overlay";
        rg::PassAttachment a;
        a.texture = out;
        a.load = load;
        a.store = r::StoreOp::Store;
        a.clear[3] = 1;
        p.colors = {a};
        p.side_effects = true;
        const std::uint32_t ow = width, oh = height;
        p.prologue = [this](rg::PassContext& ctx) { annotate_overlay->record_uploads(ctx.list); };
        p.execute = [this, ow, oh](rg::PassContext& ctx) { annotate_overlay->draw(ctx.list, ow, oh); };
        (void)g.add_pass(std::move(p));
        return true;
    }
#endif

    // A second picture of this presentation can use the instances the renderer already extracted.
    void repeat_draws() {
        renderer::PresentationDraws::repeat(*renderer);
        const auto origin = renderer->render_origin();
        const auto absolute = [&](schema::Vec3 p) {
            return schema::Vec3{p.x + origin.x, p.y + origin.y, p.z + origin.z};
        };
        for (const auto& x : renderer->extracted()) {
            if (!x.drawn) continue;
            renderer::DrawParams params;
            params.mesh = x.mesh_key;
            params.material = x.material_key;
            params.layers = x.layers;
            params.shadow_casting_mode = x.shadow_casting_mode;
            params.property_block = x.override_block;
            params.has_bounds = x.has_bounds;
            if (x.has_bounds) {
                params.bounds_min = absolute(x.bounds_min);
                params.bounds_max = absolute(x.bounds_max);
            }
            params.sorting_layer = x.sorting_layer;
            params.order_in_layer = x.order_in_layer;
            auto transform = x.world;
            transform.m[12] += origin.x;
            transform.m[13] += origin.y;
            transform.m[14] += origin.z;
            renderer->draw_mesh(params, transform, x.user_value);
        }
    }

    enum class Cover : std::uint8_t { None, Stage, Warm, Held };
    // The frame's passes: the scene with its present pass and the screen panels, and over them into `swap_target` the splash
    // or the loading screen (Stage) or the warm-up's stand-in for it (Warm); `scene_only` gets the frame without the panels.
    void record_passes(rg::Graph& g, rg::TextureId swap_target, Cover cover, rg::TextureId scene_only = {}, const FrameUploads* uploads = nullptr, bool window_frame = false) {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (annotate_is_open() && !annotate_capturing) {
            if (standalone) platform::set_cursor_shape(window, annotate_overlay->cursor_shape());
            if (!annotate_pass(g, swap_target, r::LoadOp::Clear)) clear_pass(g, swap_target);
            return;
        }
#endif
        rg::TextureId target = swap_target;
        if (cover != Cover::None) {
            r::TextureDesc fd;
            fd.width = width;
            fd.height = height;
            fd.format = target_format;
            fd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            fd.name = cover == Cover::Held ? "player-held" : "player-fade";
            target = g.create_texture(fd);
        }
        if (renderer) prepare_present_programs();
        ecs::World* drawn = current_presented_world();
        renderer::RenderSettings frame_settings = frame_render_settings();
        frame_settings.view_work = options.json && !options.pass_times.empty();
        if (renderer) renderer->time_camera_graphs(!options.pass_times.empty());
        frame_settings.opaque_overdraw = frame_settings.view_work && options.opaque_overdraw;
        if (uploads != nullptr) {
            if (uploads->unbounded) frame_settings.store_upload_budget = 0;
            if (!embedded || embed_playing) frame_settings.lighting_catch_up = scripting::bindings::begin_lighting_frame(uploads->unbounded);
        }
        // nobody sees a frame under the start's cover: an environment change bakes whole in one there, and the cover waits for its light
        if (hidden || cover == Cover::Held || (cover == Cover::Stage && stage->held())) {
            frame_settings.environment_amortised = false;
            frame_settings.reflection_probe_fade = 0;
        }
        if (renderer) renderer->set_sky_beside(sky_beside);
        compose_presented_world(drawn);
        report.presented_world = presented_world_name(drawn);
        report.presented_step = frame_settings.sim_step;
        // a screen camera with nothing to draw shows its clear colour under the panels without the renderer's frame (manual 26, "A frame")
        schema::Color clear_only{};
        const bool cameras = renderer && drawn != nullptr && (any_camera(*drawn) || frame_settings.view != nullptr);
        const std::uint64_t update = sim ? sim->stats().frames : 0;
        if (cameras && sim && drawn_world == drawn->id() && drawn_update == update && renderer->queued_draws() == 0)
            repeat_draws();
        const bool clearing = cameras && renderer->clear_only_frame(*drawn, frame_settings, clear_only);
        world_drawn = cameras && !clearing;
        world_drew = world_drew || world_drawn;
        const bool repeatable = cameras && !clearing && sim && cover != Cover::Warm;
        if (renderer) renderer::PresentationDraws::begin(*renderer, repeatable);
        const rg::TextureId frame = cameras && !clearing ? renderer->render_frame(*drawn, g, frame_settings) : rg::TextureId{};
        if (repeatable) renderer::PresentationDraws::end(*renderer);
        const bool scene = frame.valid();
        drawn_world = scene && cover != Cover::Warm ? drawn->id() : 0;
        drawn_update = update;
        if (window_frame && bench && scene && renderer->vegetation_source() != nullptr) bench_plants = renderer->plant_shadow_counts();
        if (uploads != nullptr && (!embedded || embed_playing)) scripting::bindings::end_lighting_frame(!scene || renderer->sky_light_settled(), scene && renderer->stats().scene_clipmap != renderer::SceneClipmapTier::Off);
        exposure_waits = scene && renderer->stats().exposure_waits;
        if (exposure_holds && scene && cover == Cover::None && renderer->stats().exposure_unmetered) {
            if (offscreen_state == r::ResourceState::Common) { clear_pass(g, swap_target); target_blank = true; }
            r::TextureDesc hd;
            hd.width = width;
            hd.height = height;
            hd.format = target_format;
            hd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            hd.name = "player-unmetered";
            target = g.create_texture(hd);
        } else {
            target_blank = false;
        }
        if (renderer && !scene) renderer->end_environment_wait();
        float under[3] = {};
        if (clearing) { under[0] = assets::linear_to_srgb(clear_only.r); under[1] = assets::linear_to_srgb(clear_only.g); under[2] = assets::linear_to_srgb(clear_only.b); }
        // under a hold without the splash, and before a world has its first light, it draws out of sight and the window shows the clear colour with the screen panels
        const bool unlit = cover == Cover::None && !hidden && captures_beside && scene && renderer->first_environment_comes();
        without_light = unlit && ui_hold(true, waited_ns(first_light_wait, true)) == UiHold::Hold;
        if (!unlit) first_light_wait = {};
        const bool held = cover == Cover::Held || without_light;
        bool ui_drawn = false;
        if (scene) {
            if (!hidden && !held) {
                const renderer::RenderStats& st = renderer->stats();
                const bool empty = !st.gpu_cull && st.cameras > 0 && st.instances > 0 && st.visible == 0 && st.draws == 0;
                if (st.cameras > 0 && (st.visible > 0 || st.draws > 0)) drew_instance = true;
                empty_draws = empty && !drew_instance ? std::min(empty_draws + 1, kEmptyDrawFrames + 1) : 0;
                if (empty_draws == kEmptyDrawFrames) core::emit(core::Severity::Warning, "player", renderer::zero_visible_instances_message(st.instances));
            }
            if (playing) {
                report.play_upscaler = renderer::upscaler_name(renderer->stats().upscaler);
                const std::uint32_t waiting = renderer->stats().store_waiting;
                report.play_store_waiting_peak = std::max(report.play_store_waiting_peak, waiting);
                report.play_store_waiting_frames += waiting != 0 ? 1u : 0u;
                report.play_environment_bake_frames += renderer->stats().environment_baked ? 1u : 0u;
                report.play_environment_bake_work_peak = std::max(report.play_environment_bake_work_peak, renderer->stats().environment_bake_work);
                report.play_environment_bakes += renderer->stats().environment_bake_started ? 1u : 0u;
                report.play_environment_bake_work_budget = renderer::kEnvironmentFrameWork;
            } else if (frame_class == 1) {
                report.fade_environment_bake_frames += renderer->stats().environment_baked ? 1u : 0u;
            }
            if (!options.frame_times.empty()) {
                const renderer::RenderStats& st = renderer->stats();
                const auto n = static_cast<std::size_t>(report.frames);
                if (frame_rows.size() <= n) frame_rows.resize(n + 1);
                frame_rows[n] = {st.store_bytes, st.store_entered, st.store_left, st.store_waiting, st.store_carried, st.store_remade, st.store_compacted};
            }
            // the screen panels go into the present's pass: the target is not stored and loaded again between the two
            present_scene(g, frame, target, held ? "player-held" : "player-present", frame_settings.render_scale_filter, !held, held);
            ui_drawn = !held;
            if (scene_only.valid()) present_scene(g, frame, scene_only, "player-composite", frame_settings.render_scale_filter, false);
        }
        if (!scene) {
            report.render_width = report.render_height = 0;
            if (scene_only.valid()) clear_pass(g, scene_only, under);
        }
        // the screen panels in a pass of their own where no present pass took them: over black, or a clear-only camera's colour
        if (!ui_drawn) {
            scripting::bindings::prepare_screen_panels(target_format);
            rg::PassDesc p;
            p.name = "player-ui";
            rg::PassAttachment a;
            a.texture = held ? swap_target : target;
            a.load = scene && !held ? r::LoadOp::Load : r::LoadOp::Clear;
            a.store = r::StoreOp::Store;
            for (int i = 0; i < 3; ++i) a.clear[i] = held ? hold_clear[i] : under[i];
            a.clear[3] = 1;
            p.colors = {a};
            p.side_effects = true;
            // without a camera no renderer graph waits for what was submitted outside the graphs (the target panels); a held frame waits twice, harmlessly
            if (renderer)
                for (int q = 0; q < 3; ++q)
                    if (const std::uint64_t v = renderer->ordered_after(static_cast<r::QueueType>(q)); v != 0) g.wait_for(static_cast<r::QueueType>(q), v);
            const std::uint32_t w = width, h = height;
            p.prologue = [](rg::PassContext& ctx) { scripting::bindings::record_screen_uploads(ctx.list); };
            p.execute = [w, h](rg::PassContext& ctx) { scripting::bindings::draw_screen_panels(ctx.list, w, h); };
            (void)g.add_pass(std::move(p));
        }
        if (cover == Cover::Stage) stage->record_fade(g, swap_target, target_format, target, width, height, first_input_ns.load());
        else if (cover == Cover::Warm) stage->warm_fade(g, swap_target, target_format, target, width, height);
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (cover == Cover::None && !annotate_capturing && annotate_overlay && annotate_overlay->telling()) annotate_pass(g, swap_target, r::LoadOp::Load);
#endif
    }

    // Every present program a frame can take, made each frame (a lookup after the first), so a scale or filter switch builds nothing.
    void prepare_present_programs() {
        make_present_programs(*renderer, target_format, false);
        if (swapchain.valid() && display_output.current.active != r::OutputMode::SDR) {
            make_present_programs(*renderer, target_format == r::Format::RGBA16Float ? player::target_format(*device) : r::Format::RGBA16Float, false);
            make_present_program(*renderer, "fsDisplay", surface_format, renderer::Renderer::Blend::None, false);
        }
    }

    // The renderer's frame into `out` at the window's size, upscaled, over a camera image the renderer left to it, and with `panels`
    // the screen panels at the window's size over it in the same pass (manual 26, "A frame").
    void present_scene(rg::Graph& g, rg::TextureId frame, rg::TextureId out, const char* name, renderer::RenderScaleFilter filter, bool panels, bool kept = false) {
        const r::TextureDesc fd = g.texture_desc(frame);
        report.render_width = fd.width;
        report.render_height = fd.height;
        report.gpu_cull = renderer->stats().gpu_cull;
        report.camera_cuts = renderer->stats().camera_cuts;
        report.exposure_ev100 = renderer->stats().exposure_ev100;
        report.exposure_target_ev100 = renderer->stats().exposure_target_ev100;
        report.exposure_auto = renderer->stats().exposure_auto;
        const bool bicubic = (fd.width != width || fd.height != height) && filter == renderer::RenderScaleFilter::Bicubic;
        rg::PassDesc p;
        p.name = name;
        std::function<void(rg::PassContext&)> background = renderer->frame_background_deferred() ? renderer->frame_background(p, target_format) : std::function<void(rg::PassContext&)>{};
        const bool over = static_cast<bool>(background);
        if (over && std::string_view(name) == "player-present") ++background_native_frames;
        std::string error;
        const renderer::Renderer::PostProgram* program = renderer->fullscreen_program("present.slang", over ? (bicubic ? "fsPresentBicubicOver" : "fsPresentOver") : (bicubic ? "fsPresentBicubic" : "fsPresent"),
                                                                                       target_format, 1, over ? renderer::Renderer::Blend::Premultiplied : renderer::Renderer::Blend::None, error);
        if (program == nullptr) { core::emit(core::Severity::Error, "player", "present pass: " + error); return; }
        rg::PassAttachment a;
        a.texture = out;
        const auto bars = renderer::letterbox_height(renderer->view_override(), width, height);
        bool black = false;
#if defined(JAGE_PLAYER_RENDER_TWINS)
        if (const auto* timeline = sequencer::Stage::find(frame_world_id)) black = timeline->black();
#endif
        a.load = black || over || bars ? r::LoadOp::Clear : r::LoadOp::DontCare;  // a camera image that fails to draw leaves black
        a.store = r::StoreOp::Store;
        p.colors = {a};
        // under a cover nobody sees this picture: it goes without its program until the worker made it
        const bool comes = (hidden || kept) && !renderer->program_ready_off_frame(*program);
        p.side_effects = panels || kept || comes;  // the panels' draws read what the graph does not track; a held frame's world is drawn for its pipelines
        p.reads.push_back(rg::ResourceUse{frame, rg::Access::ShaderRead});
        const r::PipelineHandle pipeline = comes ? r::PipelineHandle{} : renderer::Renderer::pipeline_of(*program);
        if (panels) {
            scripting::bindings::prepare_screen_panels(target_format);
            p.prologue = [](rg::PassContext& ctx) { scripting::bindings::record_screen_uploads(ctx.list); };
        }
        const std::uint32_t sampler = renderer->sampler_index(true, false), w = width, h = height;
        const float source[2] = {static_cast<float>(fd.width) * (frame_headroom > 1.0f ? -1.0f : 1.0f), static_cast<float>(fd.height)};
        rhi::Device* dev = device;
        p.execute = [dev, frame, pipeline, sampler, w, h, sw = source[0], sh = source[1], background, panels, bars, black](rg::PassContext& ctx) {
            if (black) return;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            if (bars) ctx.list.set_scissor(r::Rect{0, static_cast<std::int32_t>(bars), w, h - 2 * bars});
            if (background) background(ctx);
            if (pipeline.valid()) {
                ctx.list.set_pipeline(pipeline);
                std::uint32_t push[4] = {dev->bindless_index(ctx.texture(frame)), sampler, 0, 0};
                std::memcpy(&push[2], &sw, 4);
                std::memcpy(&push[3], &sh, 4);
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                ctx.list.draw(3, 1, 0, 0);
            }
            if (bars) ctx.list.set_scissor(r::Rect{0, 0, w, h});
            if (panels) scripting::bindings::draw_screen_panels(ctx.list, w, h);
        };
        (void)g.add_pass(std::move(p));
    }

    // The presentation half: renderer, present pass and screen panels into the graph, handed to the render thread.
    // The settings a game frame renders with: the tier's, at the frame's size and time.
    renderer::RenderSettings frame_render_settings() const { return frame_settings_of(render_settings); }
    renderer::RenderSettings frame_settings_of(const renderer::RenderSettings& base) const {
        renderer::RenderSettings rs = base;
        rs.output_headroom = frame_headroom;
        rs.encoded_float_target = target_format == r::Format::RGBA16Float && swapchain.valid() && display_output.current.active != r::OutputMode::SDR;
        rs.width = width;
        rs.height = height;
        if (quality->active().keys.find("environment.amortised") == nullptr) rs.environment_amortised = true;
        rs.fixed_frames = options.fixed_hz != 0 && !options.async_loads;
        rs.environment_beside = rs.reflection_probes_beside = (environment_beside || captures_beside) && !deterministic_run();
        rs.reflection_probe_fade = rs.reflection_probes_beside && !picture_waits ? renderer::kReflectionProbeFadeSeconds : 0;
        // a step of a world's worth of instances is spread over the frames somebody watches
        if (client_stream != nullptr || options.fixed_hz == 0 || options.async_loads) rs.store_upload_budget = options.store_upload_bytes;
        scripting::bindings::apply_script_settings(rs);
        if (embedded) rs.exposure_known = exposure_known;
        if (sim != nullptr) {
            // nobody has seen a frame of this play yet, or its clock stands between the frames of a session without a window
            rs.exposure_at_once = embedded && (picture_waits || (embed_waits && exposure_waits));
            detail::set_picture_clock(rs, *drawn_simulation(), *sim, owner_paused || deterministic_run() || pictures_by_frame() || capture::recording());
            if (pauses_itself()) rs.exposure_seconds = rs.exposure_since = paused_seconds;  // the camera's eye goes on
        } else if (embedded) {
            rs.exposure_at_once = exposure_seconds < 0;  // Edit Mode's time stands
            if (rs.exposure_at_once) rs.environment_amortised = false;  // a picture read back is lit by the sky it shows
            if (!rs.exposure_at_once) { rs.exposure_seconds = exposure_seconds; rs.exposure_since = exposure_since; }
        }
        if (hardware_flight) rs.view = &hardware_flight->view();
        if (options.recapture_mode && recapture_view_ready) rs.view = &recapture_view;
        return rs;
    }

    // A capture, a replay or a reference run is guarded in every tier and key it changes to, unless a layer names the setting.
    bool quad_guard_for(const renderer::QualityResolution& res) const {
        if (res.renderer.find("metal_quad_guard") != nullptr ||
            std::any_of(options.render_settings.begin(), options.render_settings.end(), [](const auto& kv) { return kv.first == "metal_quad_guard"; }))
            return res.settings.metal_quad_guard;
        return !options.shader_census && options.bench_record.empty() && !shipped_shaders() &&
               (options.metal_quad_guard || options.test_scene || !options.test_scene_image.empty() ||
                !options.record.empty() || !options.input.empty() || !options.ar_replay.empty());
    }

    // Start-up adds the quality level's lod_bias, the amortised environment and the test scene's atlas.
    void start_overlay(renderer::RenderSettings& rs) const {
        rs.lod_bias += lod_bias_extra;
        rs.mesh_lod_threshold *= mesh_lod_factor;
        if (quality->active().keys.find("environment.amortised") == nullptr) rs.environment_amortised = true;  // frames follow each other: a moving sun never waits for the GPU
        if (options.test_scene) rs.shadow_atlas = render_settings.shadow_atlas;
    }

    // What the run lays over a change's target as over its start: the quad guard and the CPU-decode mip-limit floor, unless a layer names them.
    void apply_run_settings(const renderer::QualityResolution& res, Value& json) const {
        if (json.type() != core::json::Type::Object) json = Value(core::json::Object{});
        json.set("metal_quad_guard", Value(quad_guard_for(res)));
        if (!textures_decode) return;
        const renderer::QualitySource mip_source = renderer::renderer_key_source(res, "texture_mip_limit");
        if (mip_source != renderer::QualitySource::Default && mip_source != renderer::QualitySource::Tier && mip_source != renderer::QualitySource::Family &&
            mip_source != renderer::QualitySource::EngineProfile) return;
        if (res.settings.texture_mip_limit >= 1) return;
        json.set("texture_mip_limit", Value(static_cast<std::int64_t>(1)));
    }

    // Whether the change asks for another size of the picture and for nothing else.
    bool change_of_size() const {
        const auto without = [](Value object, std::string_view key) {
            if (object.type() == core::json::Type::Object) object.erase(key);
            return core::json::write(object);
        };
        const renderer::QualityResolution& drawn = quality->active();
        return change_resolution.tier == drawn.tier && without(change_resolution.renderer, "render_scale") == without(drawn.renderer, "render_scale") &&
               without(change_resolution.keys, "render.scale") == without(drawn.keys, "render.scale");
    }

    // A measured or fixed-step run makes a change's whole list, where it makes one, before it draws, and so does one without the renderer's worker.
    bool list_before_change() const { return options.fixed_hz != 0 || options.hardware_test || hardware_flight || !renderer || !(renderer->threaded_pipelines() || worker_makes_programs()); }

    // What a change makes on a job before its hidden frame. The renderer's worker makes the materials on screen and the thread beside play the
    // asked tier's list, so that leaves its own passes nobody made yet, and for another size none.
    std::vector<std::uint8_t> change_pipelines() {
        if (makes_only_drawn() || (!list_before_change() && change_of_size())) return {};
        if (change_list.empty()) {
            // the build's list and this machine's, read once
            std::vector<std::uint8_t> built, last;
            (void)platform::read_file(platform::join(project_folder, built_list()), built);
            read_local_list(last, built);
            change_list = r::merge_pipeline_lists(built, last);
        }
        if (list_before_change()) return r::pipeline_list_of_tier(change_list, change_resolution.tier);
        const std::vector<std::uint8_t> made = r::recorded_pipelines();
        std::vector<std::uint8_t> own = r::subtract_pipeline_lists(r::merge_pipeline_lists(own_pipelines(change_list, device), made), made);
        return r::pipeline_list_size(own) != 0 ? own : std::vector<std::uint8_t>{};
    }

    // change_resolution is what the change draws with and, at its commit, what the quality settings report.
    void request_resolution() {
        renderer::QualityResolution asked = change_resolution;
        apply_run_settings(change_resolution, asked.renderer);
        if (quality_change.pending() && !report.quality_changes.empty()) report.quality_changes.back().replaced = true;
        quality_change.set_passes_later(makes_only_drawn());
        quality_change.request(std::move(asked), std::string(project.folder()), change_pipelines(), !list_before_change());
        quality->set_live_in_flight(true);
        change_base = quality_change.stats();
    }

    // A tier or key ("key=value") asked by --change-tier / --change-key; C# Quality.SetTier and live Quality.Set use request_live_quality.
    void request_change(const std::string& spec) {
        const Value* profile_settings = nullptr;
        for (const scene::Profile& p : project.profiles()) if (p.name == options.profile) profile_settings = &p.settings;
        const std::size_t eq = spec.find('=');
        std::string tier = eq == std::string::npos ? spec : change_tier.empty() ? quality_tier : change_tier;
        const std::vector<std::string> tiers = renderer::quality_tier_names(project.settings(), profile_settings);
        if (std::find(tiers.begin(), tiers.end(), tier) == tiers.end()) { report.issues.push_back("quality change: " + tier + " is not a tier of this profile"); return; }
        if (eq != std::string::npos) {
            const std::string key = spec.substr(0, eq);
            const renderer::RenderFeatureKey* k = renderer::find_render_feature_key(key);
            Value v;
            if (k == nullptr || k->setting.empty()) { report.issues.push_back("quality change: " + key + " is no registry key with a renderer setting"); return; }
            if (k->key != key) report.issues.push_back("quality change: " + renderer::former_render_feature_key_issue(key));
            std::string why;
            if (!renderer::quality_value(k->key, std::string_view(spec).substr(eq + 1), v, why)) { report.issues.push_back("quality change: " + why); return; }
            keys_over_tier.set(std::string(k->key), v);
        } else {
            keys_over_tier = Value(core::json::Object{});
        }
        // the target over the same layers as start: the tier's, game, player, command line with these keys, the capability gate
        change_resolution = quality->resolve_change(tier, keys_over_tier);
        request_resolution();
        change_from_cli = true;
        change_tier = tier;
        quality_live_submitted = quality->live_request_version();
        Report::QualityChangeRecord q;
        q.tier = spec;
        q.keys = keys_over_tier;
        q.asked_frame = report.frames;
        report.quality_changes.push_back(std::move(q));
    }

    void request_live_quality() {
        change_from_cli = false;
        change_resolution = quality->requested();
        change_tier = change_resolution.tier;
        quality_live_submitted = quality->live_request_version();
        request_resolution();
        Report::QualityChangeRecord q;
        q.tier = change_tier;
        Value diff(core::json::Object{});
        const auto& active_features = quality->active().features;
        for (std::size_t i = 0; i < change_resolution.features.size() && i < active_features.size(); ++i) {
            const auto& f = change_resolution.features[i];
            if (f.state.state == active_features[i].state.state) continue;
            if (const Value* v = change_resolution.keys.find(f.key->key)) diff.set(std::string(f.key->key), *v);
        }
        q.keys = std::move(diff);
        q.asked_frame = report.frames;
        report.quality_changes.push_back(std::move(q));
    }

    void cancel_live_quality() {
        quality_change.cancel(renderer.get());
        change_tier = quality_tier;
        if (!report.quality_changes.empty() && report.quality_changes.back().commit_frame == 0) report.quality_changes.back().replaced = true;
        quality_live_submitted = quality->live_request_version();
        quality->set_live_in_flight(false);
    }

    // At a frame's start: the asked tiers, the pending one's warm-up, and its commit; the device frame the gate opened stays open.
    void step_quality_change(bool in_frame = true) {
        if (!renderer || world == nullptr || !device) return;
        if (worker_makes_programs() && !renderer->threaded_pipelines()) return;  // it comes with the start's first frame and makes what the change waits for
        if (!report.quality_changes.empty() && report.quality_changes.back().commit_frame != 0 && report.frames <= report.quality_changes.back().commit_frame + 30)
            report.quality_changes.back().objects_after = r::compiled_objects() - change_objects;
        change_done.resize(options.change_tiers.size(), false);
        for (std::size_t k = 0; k < options.change_tiers.size(); ++k)
            if (!change_done[k] && options.change_tiers[k].first <= report.frames) { change_done[k] = true; request_change(options.change_tiers[k].second); }
        if (!change_from_cli || !quality_change.pending()) {
            const std::uint64_t live_version = quality->live_request_version();
            if (live_version != quality_live_submitted) {
                if (quality->live_change_needed()) request_live_quality();
                else if (quality_change.pending()) cancel_live_quality();
                else quality_live_submitted = live_version;
            }
        }
        if (!quality_change.pending()) return;
        // held while a load covers the frame, and while the window has no size or is minimised
        const bool loading = (stage && stage->covering()) || scripting::bindings::loading_screen_wanted() || minimized || width == 0 || height == 0;
        std::string error;
        const auto frame_of = [this](const renderer::RenderSettings& tier) {
            renderer::RenderSettings rs = tier;
            start_overlay(rs);
            return frame_settings_of(rs);
        };
        ecs::World* drawn = current_presented_world();
        if (drawn == nullptr) drawn = world;
        if (!quality_change.after_frame(*renderer, *drawn, render_settings, loading, error, in_frame, graph.get(), frame_of)) report.issues.push_back(error);
        if (in_frame && quality_change.frame_ended()) {
            // the hidden frame ended the device frame the gate opened
            frame_open = false;
            gate();
        }
        render_settings = quality_change.frame_settings(render_settings);
        if (!quality_change.committed()) return;
        for (const std::string& i : quality_change.issues()) report.issues.push_back("renderer: " + i);
        if (change_from_cli) quality->commit_change(change_tier, keys_over_tier, change_resolution);
        else quality->commit_live_change(change_resolution);
        change_from_cli = false;
        start_overlay(render_settings);
        scripting::bindings::set_render_settings(render_settings);
        quality_tier = change_tier;
        report.quality_tier = change_tier;
        report.quality_tier_base = resolve_budget_tier(project.settings(), quality_tier);
        apply_vfx_budget();
        change_objects = r::compiled_objects();
        Report::QualityChangeRecord& q = report.quality_changes.back();
        q.commit_frame = report.frames;
        const renderer::QualityChangeStats& st = quality_change.stats();
        q.replayed = st.replayed - change_base.replayed;
        q.hidden_objects = st.warm_objects - change_base.warm_objects;
        q.hidden_ms = st.warm_ms;
        q.textures_rebound = st.textures_rebound - change_base.textures_rebound;
        q.texture_bytes = renderer->textures().image_bytes();
    }

#if JAGE_PLAYER_ANNOTATE_OVERLAY
    // A save that worked closes the overlay and tells its name; one that failed stands in the bar with every mark kept.
    void annotate_take_action() {
        annotate::OverlaySaveRequest save;
        const annotate::OverlayAction act = annotate_overlay->take_action(save);
        if (act == annotate::OverlayAction::Cancel) annotate_close_overlay();
        if (act != annotate::OverlayAction::Save && act != annotate::OverlayAction::Share) return;
        const annotate::Draft& d = annotate_overlay->draft();
        annotate::Annotation a = d.info;
        a.category = d.category;
        a.summary = d.summary;
        a.strokes = d.marks.strokes();
        a.pins = d.marks.pins();
        std::string error;
        if (d.picture == nullptr || !annotate_finish_save(save, *d.picture, a, d.clip, error)) { annotate_overlay->show_failure(error); return; }
        const std::string text = a.summary.empty() ? a.id : a.summary + " (" + a.id + ")";
        annotate_overlay->drop_draft();
        annotate_close_overlay();
        annotate_overlay->show_saved(text, save.share);
    }
#endif

    // Every frame: the draft's copy on the disk, and into an opening without a draft the one an ended host left.
    void annotate_follow_draft() {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (!annotate_overlay || (annotate_copy == nullptr && !annotate_overlay->has_draft())) return;
        annotate::DraftCopy* copy = annotate_draft_copy();
        if (copy == nullptr) return;
        if (annotate_overlay->waits_for_draft())
            if (std::unique_ptr<annotate::DraftCopy::Left> left = copy->take_left()) {
                annotate_moved = true;
                annotate_overlay->restore(std::move(left->draft));
            }
        annotate_overlay->copy_to(*copy);
#endif
    }

#if JAGE_PLAYER_ANNOTATE_OVERLAY
    void take_annotation_requests() {
        if (device && !device->takes_work()) return;
        std::uint32_t abi_flags = 0;
        if (annotate::take_open_request(abi_flags)) annotate_pending_open = true;
        annotate::CaptureRequest request;
        while (annotate::take_capture_request(request)) {
            annotate_process_programmatic_capture(request);
            if (device && !device->takes_work()) return;
        }
        if (std::exchange(annotate_pending_open, false)) annotate_open_overlay();
    }
#endif

    void poll_annotate_requests() {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (!annotate_overlay || !device) return;
        if (!annotate_overlay->open()) {
            take_annotation_requests();
        } else {
            annotate_take_action();
        }
        annotate_follow_draft();
#endif
    }

    void apply_cover_ranges() {
        const auto apply = [this](const auto& range, bool& started, auto begin, auto end) {
            if (range.second == 0) return;
            if (!started && report.frames == range.first) {
                begin(600.0f);
                started = true;
            }
            if (started && report.frames == range.second) {
                end();
                started = false;
            }
        };
        apply(options.loading_screen, screen_started, scripting::bindings::show_loading_screen, scripting::bindings::hide_loading_screen);
        apply(options.cover, cover_started, scripting::bindings::begin_cover, scripting::bindings::end_cover);
    }

    void advance_covers() {
        apply_cover_ranges();  // also for a presentation without a simulation step
        scripting::bindings::advance_covers();
    }

    void present(float dt) {
        JAGE_PROFILE_ZONE("player.present", "player");
        (void)dt;
        // Attached Play Mode hosts never call frame(): pump annotation requests outside any open RHI frame; an embedded host's owner calls pump().
        if (!standalone && !embedded) poll_annotate_requests();
        if (standalone) annotate_follow_draft();
        struct FrameWorldReset {
            Impl* self;
            ~FrameWorldReset() { self->frame_world = nullptr; self->frame_world_id = 0; self->composed_world_id = 0; }
        } frame_world_reset{this};
        ecs::World* drawn_this_frame = current_presented_world();
        note_left_out_sets(drawn_this_frame);
        if (audio_attached) sync_audio_world(drawn_this_frame);
        if (standalone && !std::exchange(settings_reported, true)) scene::report_project_settings();
        if (derivation_use) derivation_use->tick();
        if (!device) {
            {
                const auto lock = scripting::bindings::lock_services();
                advance_covers();
                (void)scripting::bindings::loading_screen_wanted();
                scripting::bindings::end_lighting_frame(true);
                release_for_low_memory();
            }
            ++report.frames;  // headless: a frame is a simulated one, so --frames ends it
            frame_step(report.frames);
            emit_memory_counters(report.frames);
            if (report.frames == 1) { startup::mark("first_game_frame"); count_compiled(); }
            if (report.frames == kSettleSteps) count_derived();  // no picture says when play begins
            return;
        }
        const auto lock = scripting::bindings::lock_services_for_frame();
        gate();
        if (device_lost()) { drop_frame(); return; }
        if (pauses_itself()) paused_seconds += static_cast<double>(dt);
        bool rests = !device->takes_work();
        if (rests && standalone && (options.fixed_hz != 0 || capture_requested)) {
            r::wait_for_pause(*device);
            if (device_lost()) { drop_frame(); return; }
            rests = false;
        }
        if (!standalone && !rests) apply_quality();
        // the frame's draws without entities end here too when nothing renders (minimised, no size, no image, no camera)
        struct DrawsEnd { renderer::Renderer* drawn; ~DrawsEnd() { if (drawn != nullptr) drawn->clear_draws(); } } draws_end{renderer.get()};
        advance_covers();
        if (rests) {
            unshown = true;
            drop_frame();
            return;
        }
        // asked once a frame: the answer counts a load's first frame even when the load ended at once
        const bool screen_wanted = scripting::bindings::loading_screen_wanted();
        if (stage && stage->done() && !start_finished && first_input_ns.load() >= 0) {
            // the fade is over: the logos go, the frames are the game's alone until a scene load asks for the loading screen
            start_finished = true;
            stage->finish_start();
            startup::mark("splash_complete");
            jobs::run(jobs::JobDesc{.name = "release-heap", .subsystem = "player", .fn = [] { platform::release_free_heap(); }, .background = true});
            // a scene load that asked for the loading screen meanwhile keeps what it set
            if (!screen_wanted) scripting::bindings::reset_loading();
            fade_end_ns = platform::monotonic_ns();
            fade_end_frame = report.frames;
        }
        unshown = window != 0;
        apply_resize();
        release_for_low_memory();
        bind_scene_assets();
        capture_begin();
        if (vsync_applied != platform::vsync_count() && swapchain.valid()) {
            vsync_applied = platform::vsync_count();
            device->set_vsync_count(swapchain, static_cast<std::uint32_t>(std::max(0, vsync_applied)));
        }
        for (; renderer && cuts_done < options.cut_frames.size() && options.cut_frames[cuts_done] <= report.frames; ++cuts_done) renderer->cut_camera();
        if (!embedded) end_unseen_stencil_turn();  // a quality change waits for it
        if (!embedded && !quality_change.pending()) { late_stencil(); late_flipped(); }
        if (!embedded) step_quality_change();  // an embedded host's hidden frame runs in pump(), between the owner's frames
        const bool screen_up = start_finished && screen_held_for_images(screen_wanted);
        const bool covered_for_uploads = hidden || screen_wanted || screen_up;
        scripting::bindings::set_ui_unbounded_uploads(covered_for_uploads || scripting::bindings::cover_active());
        if (hidden) hidden_frame(screen_wanted || world_loading, r::compiled_objects());
        if (hidden && std::exchange(capture_requested, false)) splash_shot = true;
        // a window without a size yet (no resize event, or one of 0 x 0) takes it from the swapchain's first image where images have the surface's
        const FrameSize sizing = frame_size(minimized, width, height, window != 0 && !hidden, device->capabilities().backend == r::Backend::Vulkan);
        if (sizing == FrameSize::Skip) {
            drop_frame();
            return;
        }
        // under the splash the window is the splash's: the game's frames wait for their offscreen target
        const bool display_change = swapchain.valid() && display_output.needs_reopen(*device, swapchain, render_settings.output_mode);
        if (display_change) {
            device->wait_idle();
            device->destroy_swapchain(swapchain);
            swapchain = {};
            display_output = {};
        }
        if (window != 0 && !swapchain.valid() && !offscreen.valid() && (hidden || !reopen_swapchain(display_change))) {
            device->end_frame();
            frame_open = false;
            return;
        }
        r::TextureHandle image;
        r::ResourceState initial = r::ResourceState::Present;
        turns = 0;
        if (swapchain.valid()) {
            auto* sample = options.long_frames ? core::LongFrames::current() : nullptr;
            const auto cpu_start = sample ? platform::thread_cpu_ns() : 0;
            const std::int64_t acquire_start = platform::monotonic_ns();
            image = device->acquire_image(swapchain);
            drawable_wait_ns = platform::monotonic_ns() - acquire_start;
            if (sample) sample->present += std::max<std::int64_t>(0, drawable_wait_ns - (platform::thread_cpu_ns() - cpu_start));
            if (!image.valid()) {
                device->end_frame();
                frame_open = false;
                return;
            }
            follow_image(image);
        } else if (sizing == FrameSize::FromImage) {
            device->end_frame();
            frame_open = false;
            return;
        } else {
            image = offscreen;
            initial = offscreen_state;
        }
        unshown = false;
        const r::ResourceState final_state = swapchain.valid() ? r::ResourceState::Present : embedded ? r::ResourceState::ShaderRead : r::ResourceState::CopySource;
        rg::Graph& g = *graph;
        g.begin();
        const rg::TextureId swap_target = g.import_texture(image, initial, "player-target");
        // photos and the recording's frame when its slot is due (manual 26, "Photos and recordings")
        if (!frame_pictures_taken) take_frame_record();
        frame_pictures_taken = false;
        for (capture::PhotoRequest req; capture::take_photo(req);) {
            if (queued_photos.size() < kMaxDeferredPhotos) {
                queued_photos.push_back(std::move(req));
            } else {
                core::emit(core::Severity::Warning, "player", "photo deferred queue full (" + std::to_string(kMaxDeferredPhotos) + " pending): refusing " + req.path);
                capture::post_event({capture::EventKind::PhotoFailed, req.path, "too many deferred photo captures pending (limit 8)"});
            }
        }
        auto ask = picture_ask(true);
        const bool picture = detail::picture_frame(ask);
        std::int64_t clip_stamp = -1;
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        ask.clip_active = annotate_clips != nullptr;
        if (annotate_clips && !annotate_is_open() && !annotate_capturing && playing && !hidden) {
            const auto now = annotate_clips->time(capture_clock());
            annotate_clips->extent(now, width, height, frame_render_settings().render_scale);
            if (async_readbacks.size() < kMaxPendingCaptures && annotate_clips->due(now)) {
                clip_stamp = now;
                ask.photo = true;
            }
        }
#endif
        const auto& output = display_output.current;
        const bool hdr = output.active != r::OutputMode::SDR && swapchain.valid();
        const bool copy_sdr = hdr && detail::CaptureTarget::needed(ask);
        bool recording = false;
        if (hdr) {
            capture::RecorderLock recorder_lock;
            recording = recorder_lock.recorder.state() != capture::State::Idle;
        }
        frame_headroom = 1.0f;
        if (hdr) {
            const bool sdr = detail::DisplayOutput::use_sdr(ask, recording);
            target_format = sdr ? player::target_format(*device) : r::Format::RGBA16Float;
            const auto& caps = output.display;
            const float peak = caps.max_nits > 0 ? caps.max_nits : 1000.0f;
            if (!sdr) frame_headroom = std::max(1.0f, caps.headroom > 0 ? caps.headroom : peak / render_settings.paper_white);
        }
        const std::size_t async_avail = async_readbacks.size() < kMaxPendingCaptures ? kMaxPendingCaptures - async_readbacks.size() : 0;
        const bool photo_scene = async_avail > 0 && std::any_of(queued_photos.begin(), queued_photos.end(), [](const capture::PhotoRequest& p) { return !p.hud; });
        r::TextureHandle record_image;
        const std::int64_t record_pts = frame_record_pts;
        bool record_due = frame_record_due, record_stamped = false;
        const bool record_hud = frame_record_hud;
        frame_record_due = false;
        if (record_due && record_swapchain.valid()) {
            capture::RecorderLock l;
            record_image = device->acquire_image(record_swapchain);
            if (record_image.valid()) {
                record_stamped = device->set_present_time(record_swapchain, l.recorder.clock_base() + record_pts);
            } else {
                record_due = false;
                l.recorder.slot_dropped();  // the encoder had no image: the slot counts as missed
            }
        }
        rg::TextureId composite_id;
        if ((photo_scene || (record_due && !record_hud)) && ensure_composite()) composite_id = g.import_texture(composite, composite_state, "player-composite");
        // a scene load that asked for the loading screen brings it over the frames again
        if (start_finished) stage->play_wanted(screen_up);
        // under the splash or a loading screen the frame goes into a texture their composite blends over (manual 16)
        const bool fade = stage && stage->covering();
        const std::uint64_t objects = r::compiled_objects();
        if (objects_at_fade != 0 && !late_counted && objects != objects_seen && report.late_first_frame == 0) report.late_first_frame = report.frames;
        // a scene load that asked for the loading screen in the start's fade holds it again until the load is in and a frame built nothing
        if (restart_pending) restart_fade(objects);
        if (stage && ui_release_due && !hidden) {
            // the release shows the panels' images and texts: their decodes, glyphs and uploads first, kUiHoldCapMs at most
            if (screen_wanted) release_wait = {};
            else if (release_with_ui("the splash releases")) {
                stage->release();
                ui_release_due = false;
                report.ui_released_frame = report.frames + 1;
                startup::mark("splash_fade_started");
            }
        }
        if (stage && !hidden && !start_finished) {
            if (screen_wanted && stage->fading()) {
                stage->hold_fade();
                fade_held = true;
                fade_in_frames = fade_quiet = 0;
                ++report.fade_restarts;
                startup::mark("splash_fade_held");
            } else if (fade_held && !screen_wanted) {
                // from the third frame after the load is in, two in a row that built nothing; the tenth at the latest
                fade_quiet = objects == objects_seen ? fade_quiet + 1 : 0;
                if (++fade_in_frames > kSettleFrames || (fade_in_frames >= 3 && fade_quiet >= 2)) {
                    stage->release();
                    fade_held = false;
                    restart_pending = true;
                    startup::mark("splash_fade_restarted");
                }
            }
        }
        if (fade_held) ++report.fade_held_frames;
        if (start_programs && !hidden && !held_start) follow_start();
        objects_seen = objects;
        take_late();
        // the frames of the fade and of the second after it are timed: none of them waits for a pipeline
        frame_class = 0;
        if (fade && !start_finished && !stage->held()) {
            frame_class = 1;
        } else if (start_finished && !late_counted) {
            if (options.fixed_hz != 0 ? report.frames - fade_end_frame < options.fixed_hz : platform::monotonic_ns() - fade_end_ns < 1'000'000'000) {
                frame_class = 2;
            } else {
                late_counted = true;
                report.objects_late = objects - objects_at_fade;
                end_late();
                write_list();
                begin_play(objects);
            }
        }
        // without the splash, play begins once the game's first steps ran, or at the release of the game's hold
        if (!stage && !playing && sim != nullptr) start_without_splash(objects);
        held_frame = held_start;
        if (held_start) scripting::bindings::set_ui_unbounded_uploads(true);
        // a picture of the frame on the wall clock: its screen panels settle and paint on the fixed path
        scripting::bindings::set_ui_picture_frame(picture);
        take_play(objects);
        // the game's audio starts with the fade and waits again under a loading screen in play
        if (stage) hold_audio(hidden || ui_release_due || fade_held || stage->play_covering());
        // a loading screen in play fades out with what it showed last, and the next one starts clean
        if (fade && (!start_finished || stage->play_covering())) feed_loading();
        // a turned image: the frame upright at the window's size, then turned into the image by the last pass
        const bool retained = copy_sdr && ensure_capture_texture(capture_target, capture_state);
        const rg::TextureId upright = retained ? g.import_texture(capture_target, capture_state, "player-sdr") :
            (hdr || turns != 0 || (record_due && record_hud) ? upright_target(g) : swap_target);
        const bool moving_cover = !held_start && (!stage || stage->moving());
        const FrameUploads uploads = frame_uploads(covered_for_uploads || held_start, picture_waits, moving_cover);
        record_passes(g, upright, fade ? Cover::Stage : held_start ? Cover::Held : Cover::None, composite_id, &uploads, true);
        if (hardware_menu && hardware_menu->visible) hardware_menu->draw(g, upright, *device, target_format, width, height, scale);
        if (playing) account_play_texts();
        if (without_light) ++report.frames_without_light;
        if (!first_shown_taken && !hidden && !held_start && !ui_release_due) {
            // the first frame somebody sees: its texts complete after a release, by the counts of its paint
            first_shown_taken = true;
            const scripting::bindings::UiTexts texts = scripting::bindings::ui_texts();
            report.first_shown_frame = report.frames + 1;
            report.first_shown_texts = texts.painted;
            report.first_shown_texts_waiting = texts.waiting;
            report.first_shown_glyphs = texts.glyphs;
            report.first_shown_levels_later = renderer ? renderer->levels_left() : 0;
        }
        if (first_shown_taken && report.texts_whole_frame == 0 && !hidden && !held_start) {
            // the first shown frame whose texts are all drawn
            const scripting::bindings::UiTexts texts = scripting::bindings::ui_texts();
            if (texts.painted > 0 && texts.waiting == 0) report.texts_whole_frame = report.frames + 1;
        }
        turn_pass(g, upright, swap_target);
        if (record_image.valid()) record_pass(g, record_hud ? upright : composite_id, record_image);
        if (!hidden) scripting::bindings::set_loading_screen_shown(stage && stage->loading_up());
        const bool play_now = stage ? start_finished && stage->play_covering() : screen_wanted;
        if (play_was && !play_now) scripting::bindings::reset_loading();
        play_was = play_now;
        g.export_resource(swap_target, final_state);
        if (!swapchain.valid()) offscreen_state = final_state;
        constexpr auto reason = "SDR capture target allocation failed";
        if (copy_sdr && capture_status.report_failure(retained)) core::emit(core::Severity::Error, "player", reason);
        if (copy_sdr && !retained) {
            if (capture_requested) capture_ready = false;
            if (const auto batch = scripting::bindings::take_screen_capture_batch(); batch != 0)
                scripting::bindings::deliver_screen_capture(batch, 0, 0, {});
            for (const auto& req : queued_photos) capture::post_event({capture::EventKind::PhotoFailed, req.path, reason});
            queued_photos.clear();
        }
        const bool late = device->capabilities().backend == r::Backend::WebGpu;
        if (capture_requested && late) core::emit(core::Severity::Error, "player", "WebGPU requires an asynchronous screen capture");
        const bool host_capture = capture_requested && !late && (!hdr || retained);
        capture_requested = false;
        if (retained) {
            capture_state = r::ResourceState::ShaderRead;
            g.export_resource(upright, capture_state);
            image = capture_target;
        }
        const auto read_state = retained ? capture_state : final_state;
        if (host_capture) prepare_readback(readback, readback_size, retained ? 0u : turns);
        if (composite_id.valid()) {
            g.export_resource(composite_id, r::ResourceState::ShaderRead);
            composite_state = r::ResourceState::ShaderRead;
        }
        const std::uint32_t w = width, h = height;
        const std::uint32_t q = retained ? 0u : turns;
        const r::Format fmt = target_format;
        std::uint64_t sync_script_batch = 0;
        std::size_t slots_left = async_readbacks.size() < kMaxPendingCaptures ? kMaxPendingCaptures - async_readbacks.size() : 0;
        if (host_capture) {
            sync_script_batch = scripting::bindings::take_screen_capture_batch();
        }
        std::uint64_t async_script_batch = (!host_capture && slots_left > 0 && (!hdr || retained)) ? scripting::bindings::take_screen_capture_batch() : 0;
        std::vector<capture::PhotoRequest> hud_photos, scene_photos, remain_photos;
        const bool need_hud_slot = async_script_batch != 0 || std::any_of(queued_photos.begin(), queued_photos.end(), [](const capture::PhotoRequest& p) { return p.hud; });
        const bool take_hud_photos = need_hud_slot && slots_left > 0;
        if (take_hud_photos) --slots_left;
        const bool take_scene_photos = composite_id.valid() && slots_left > 0 && std::any_of(queued_photos.begin(), queued_photos.end(), [](const capture::PhotoRequest& p) { return !p.hud; });
        if (take_scene_photos) --slots_left;
        for (capture::PhotoRequest& req : queued_photos) {
            if (req.hud && take_hud_photos) hud_photos.push_back(std::move(req));
            else if (!req.hud && take_scene_photos) scene_photos.push_back(std::move(req));
            else if (!req.hud && photo_scene && !composite_id.valid())
                capture::post_event({capture::EventKind::PhotoFailed, req.path, "the frame has no scene composite to capture"});
            else remain_photos.push_back(std::move(req));
        }
        queued_photos = std::move(remain_photos);
        const bool sample_clip = clip_stamp >= 0 && (!hdr || retained) && (take_hud_photos || slots_left > 0);
        if (async_script_batch != 0 || !hud_photos.empty() || sample_clip) {
            AsyncReadback slot;
            slot.source = image;
            slot.state = read_state;
            slot.width = w;
            slot.height = h;
            slot.turns = q;
            slot.format = fmt;
            slot.buffer = acquire_readback_buffer(w, h, q);
            slot.screen_batch = async_script_batch;
#if JAGE_PLAYER_ANNOTATE_OVERLAY
            if (sample_clip) {
                slot.clip_stamp = clip_stamp;
                annotate_clips->sampled(clip_stamp);
            }
#endif
            slot.photos = std::move(hud_photos);
            frame_async_readbacks.push_back(std::move(slot));
        }
        if (!scene_photos.empty()) {
            AsyncReadback slot;
            slot.source = composite;
            slot.state = r::ResourceState::ShaderRead;
            slot.width = w;
            slot.height = h;
            slot.turns = 0;
            slot.format = fmt;
            slot.buffer = acquire_readback_buffer(w, h, 0);
            slot.photos = std::move(scene_photos);
            frame_async_readbacks.push_back(std::move(slot));
        }
        const std::int64_t input_ns = frame_input_ns;
        if (input_picture) input_picture->stalls_ns = frame_gate_wait_ns + drawable_wait_ns;
        const bool present_record = record_image.valid();
        ClientStreaming* streamed = client_stream.get();
        poll_prefab_assets();
        renderer::StreamedAssets* prefab_s = streamed == nullptr ? prefab_assets.get() : nullptr;
        if (std::string why; streamed != nullptr && streamed->assets() != nullptr && !streamed->assets()->poll(why)) core::emit(core::Severity::Warning, "player", why);
        if (renderer::StreamedAssets* s = active_streamer()) {
            s->register_graph_schemas();
            s->publish_models();
        }
        const std::int64_t upload_frame_start = render_thread.running() ? 0 : last_frame_ns;  // a thread of its own has a whole period
        const auto upload_period = static_cast<std::int64_t>(resolve_play_frame_budget_ms() * 1e6);
        const std::uint64_t frame_number = report.frames;
        const std::uint64_t device_frame = device->frame_index();
        renderer::StreamedAssets* arriving = playing && report.play_prefab_shown_frame == 0 ? active_streamer() : nullptr;
        if (playing) report.play_ui_images_uploaded = scripting::bindings::ui_image_stats().images_uploaded - play_ui_images_base;
        auto* work = options.long_frames ? core::LongFrames::current() : nullptr;
        // Inline recording ends before the work can move. A threaded submission retains the run's stable storage.
        const auto draw_sample = !work ? nullptr : work->draw ? work->draw :
            std::shared_ptr<core::FrameWork::Draw>(std::shared_ptr<core::FrameWork::Draw>{}, &work->inline_draw);
        render_thread.submit([this, image, final_state = read_state, host_capture, sync_script_batch, w, h, q, fmt, input_ns, picture = input_picture, present_record, streamed, prefab_s, arriving, uploads, upload_frame_start, upload_period, frame_number, device_frame, inactive = frame_inactive, play = playing, draw = draw_sample] {
            device->join_frame(device_frame);  // its waits count into the frame the main thread opened
            const std::int64_t recording_began = upload_frame_start != 0 ? upload_frame_start : platform::monotonic_ns();
            const std::int64_t cpu = options.frame_times.empty() ? 0 : platform::thread_cpu_ns();
            recording_frame = frame_number;
            readback_waits = 0;
            record(image, final_state, host_capture, sync_script_batch, w, h, q, fmt, input_ns, picture, present_record, inactive);
            const std::uint64_t groups_before = arriving != nullptr ? arriving->prefab_groups_uploaded() : 0;
            const renderer::FrameTime time = uploads.time(upload_period, platform::monotonic_ns() - recording_began);
            const auto* stream = draw ? (streamed ? streamed->assets() : prefab_s) : nullptr;
            const auto bound_before = stream ? stream->bound_count() : 0;
            std::uint64_t asset_bytes = 0;
            if (streamed != nullptr) {
                streamed->upload(time);
                asset_bytes = streamed->last_asset_bytes();
            } else if (prefab_s != nullptr) {
                prefab_s->upload(time);
                asset_bytes = prefab_s->counters().frame_bytes;
            } else if (renderer::ImpostorsBeside* beside = renderer ? renderer->impostors_beside() : nullptr; beside != nullptr) {
                beside->upload(time.until(), asset_bytes);
            }
            if (draw) {
                draw->cull = renderer ? renderer->stats().cull_compared : 0;
                draw->uploads = asset_bytes;
                if (stream) draw->binds = stream->bound_count() - bound_before;
            }
            if (arriving != nullptr && arriving->prefab_groups_uploaded() != groups_before) {
                report.play_prefab_shown_frame = frame_number - report.play_first_frame + 1;
                if (wait_at_prefab) r::inject_gpu_wait(*device);
            }
            // after the upload step: its waits (a store's staging, a create's batch cap) count into the frame this thread joined
            if (play && !embedded) account_gpu_waits(frame_number);  // an embedded host's device frame holds its owner's waits too
            else report.prelude_creates_with_data += device->frame_stats().creates_with_data;
            if (!options.frame_times.empty()) render_rows.push_back({frame_number, platform::thread_cpu_ns() - cpu, asset_bytes});
        });
        // what this frame's warm-up built belongs to this frame's time
        take_play(r::compiled_objects());
        if (record_due) {
            capture::RecorderLock l;
            l.recorder.frame_sent(record_pts, record_stamped);
        }
        if (window != 0 && shown_ns == 0 && standalone && !report.splash) show_game_window();
        if (world_loading) return;
        ++report.frames;
        frame_step(report.frames);
        emit_memory_counters(report.frames);
        if (report.frames == 1) note_timeline(report.drawables_first, report.system_shared_events_first);
        if (window != 0 && report.frames == 1 && !report.splash && !standalone) show_game_window();
    }

    // The window's surface came (Android's INIT_WINDOW) or came back: a new swapchain on it; false while there is none.
    bool reopen_swapchain(bool display_change) {
        if (platform::native_surface(window).layer_or_hwnd == nullptr) return false;
        std::string error;
        if (!open_swapchain(error)) {
            core::emit(core::Severity::Error, "player", error);
            return false;
        }
        core::emit(core::Severity::Info, "player", display_change ? "swapchain reopened for the current display" :
                   surface_was_lost ? "the window's surface is back: a new swapchain" : "the window's surface is there: the game's swapchain");
        return true;
    }

    // The acquired image's format, turn and size: a Vulkan image takes its size from the surface, and the frame follows it.
    void follow_image(r::TextureHandle image) {
        turns = device->swapchain_quarter_turns(swapchain) % 4;
        const r::TextureDesc td = device->texture_desc(image);
        if (td.format != r::Format::Unknown) surface_format = target_format = td.format;
        display_output.acquired(*device, swapchain);
        if (device->capabilities().backend != r::Backend::Vulkan || td.width == 0 || td.height == 0) return;
        const std::uint32_t w = turns % 2 == 1 ? td.height : td.width, h = turns % 2 == 1 ? td.width : td.height;
        if (w == width && h == height) return;
        width = w;
        height = h;
        scripting::bindings::bind_window(window, width, height, scale);
    }

    rg::TextureId upright_target(rg::Graph& g) const {
        r::TextureDesc d;
        d.width = width;
        d.height = height;
        d.format = target_format;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        d.name = "player-upright";
        return g.create_texture(d);
    }

    void clear_pass(rg::Graph& g, rg::TextureId target, const float* colour = nullptr) {
        rg::PassDesc p;
        p.name = "player-composite-clear";
        rg::PassAttachment a;
        a.texture = target;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        for (int i = 0; i < 3; ++i) a.clear[i] = colour != nullptr ? colour[i] : 0.0f;
        a.clear[3] = 1;
        p.colors = {a};
        p.side_effects = true;
        p.execute = [](rg::PassContext&) {};
        (void)g.add_pass(std::move(p));
    }

    // The frame into the encoder's image at its size, its aspect kept with black bars (present.slang fsFit).
    void record_pass(rg::Graph& g, rg::TextureId source, r::TextureHandle image) {
        if (!renderer || !source.valid()) return;
        const r::TextureDesc td = device->texture_desc(image);
        if (td.width == 0 || td.height == 0 || width == 0 || height == 0) return;
        std::string error;
        renderer::Renderer::PostProgram* program = renderer->fullscreen_program("present.slang", "fsFit", td.format, 1, renderer::Renderer::Blend::None, error);
        if (program == nullptr) {
            core::emit(core::Severity::Error, "player", "recording pass: " + error);
            return;
        }
        const double s = std::min(static_cast<double>(td.width) / width, static_cast<double>(td.height) / height);
        const float sx = static_cast<float>(width * s / td.width), sy = static_cast<float>(height * s / td.height);
        const rg::TextureId target = g.import_texture(image, r::ResourceState::Present, "player-record");
        renderer->add_fullscreen_pass(g, "player-record", program, {source}, target, td.width, td.height, [sx, sy](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
            const std::uint32_t p[2] = {idx[0], sampler};
            const float fit[2] = {sx, sy};
            std::memcpy(push, p, sizeof p);
            std::memcpy(push + sizeof p, fit, sizeof fit);
            return sizeof p + sizeof fit;
        });
        g.export_resource(target, r::ResourceState::Present);
    }

    // The frame without the screen panels at the frame's size and format, made again when either changes.
    bool ensure_composite() { return ensure_capture_texture(composite, composite_state); }
    bool ensure_capture_texture(r::TextureHandle& texture, r::ResourceState& state) {
        if (texture.valid()) {
            const r::TextureDesc d = device->texture_desc(texture);
            if (d.width == width && d.height == height && d.format == target_format) return true;
            device->destroy(texture);
            texture = {};
        }
        r::TextureDesc d;
        d.width = width;
        d.height = height;
        d.format = target_format;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
        d.name = "player-composite";
        texture = device->create_texture(d);
        state = r::ResourceState::Undefined;
        return texture.valid();
    }

    // The recording's due slot, decided once a frame before its update, so the update and the paint agree.
    void take_frame_record() {
        if (frame_record_due || !device || annotate_is_open()) return;
        capture::RecorderLock l;
        if (l.recorder.state() != capture::State::Recording) return;
        const auto rate = capture_rate_override();
        if (minimized && rate) return;
        const auto now = record_clock.frame(capture_clock(), rate);
        if (l.recorder.frame_due(now, frame_record_pts)) {
            frame_record_hud = l.recorder.taken().hud;
            frame_record_due = true;
        }
    }
    // A frame that makes a picture on the wall clock: its update and its paint both ask this.
    detail::PictureAsk picture_ask(bool check_slots = false) const {
        const bool async_slot = !check_slots || async_readbacks.size() < kMaxPendingCaptures;
        detail::PictureAsk ask;
        ask.wall = glyph_clock_wall;
        ask.capture = capture_requested;
        ask.script_capture = (capture_requested || async_slot) && scripting::bindings::screen_capture_requested();
        ask.screenshot_frame = !options.screenshot.empty() && options.frames != 0 && report.frames + 1 == options.frames;
        ask.photo = async_slot && (capture::photo_requested() || !queued_photos.empty());
        ask.record_due = frame_record_due;
        return ask;
    }
    // Annotation clips and pause durations use the host clock even when the game sets a capture rate.
    std::int64_t capture_clock() const { return host_clock_ns >= 0 ? host_clock_ns : platform::monotonic_ns(); }
    std::uint32_t capture_rate_override() const {
        const auto hz = sim ? sim->capture_framerate() : 0;
        return host_clock_ns >= 0 && hz == options.fixed_hz ? 0 : hz;
    }
    static constexpr const char* sound_clock_error =
        "Real-time sound follows the wall clock. With Simulation.CaptureFramerate or --fixed-hz use --audio-device offline, set audio: false or run without a capture rate.";

    bool recording_away() const {
        return platform::application_suspended() || minimized || annotate_is_open() || (window != 0 && platform::native_surface(window).layer_or_hwnd == nullptr);
    }

    // --record: asked at the first frame, stopped once --record-seconds of video went into the encoder.
    void record_option() {
        if (!record_requested) {
            record_requested = true;
            capture::RecordingDesc d;
            d.name = options.record;
            d.width = options.record_width;
            d.height = options.record_height;
            d.fps = options.record_fps;
            d.fps_den = options.record_fps_den;
            d.audio = options.record_audio;
            d.hud = options.record_hud;
            std::string rec_error;
            if (const capture::Status st = capture::start_recording(d, &rec_error); st != capture::Status::Ok) {
                report.issues.push_back(rec_error.empty() ? "--record " + options.record + ": " + std::string(capture::status_name(st)) : rec_error);
                core::emit(core::Severity::Error, "player", report.issues.back());
            }
            return;
        }
        if (options.record_seconds <= 0) return;
        capture::RecorderLock l;
        const capture::RecorderStats st = l.recorder.stats();
        const capture::RecordingDesc& d = l.recorder.taken();
        // the last frame's end is the next slot's start: its start plus one floored period falls 1 ns short of a whole second
        const std::int64_t end = st.last_pts_ns >= 0 ? capture::slot_time_ns(capture::slot_at(st.last_pts_ns, d.fps, d.fps_den) + 1, d.fps, d.fps_den) : 0;
        const auto want = core::saturate_cast<std::int64_t>(std::round(options.record_seconds * 1e9));
        if (l.recorder.state() != capture::State::Idle && st.last_pts_ns >= 0 && end >= want) (void)capture::stop_recording();
    }

    // Each frame, the render thread idle: completed async read-backs, the recording's start, stop, failure, pause and its sound.
    void capture_begin() {
        if (device) {
            if (device_lost()) return;
            const std::uint64_t refused = device->refused_submits();
            if (refused != seen_refused_submits) {
                seen_refused_submits = refused;
                fail_captures_and_release_buffers("the graphics device refused submissions");
            }
        }
        drain_async_readbacks(false);
        reap_finishing(false);
        if (capture::take_stop()) {
            held_recording.reset();
            close_recording();
        }
        if (tap_rate && !tap_offline && capture_rate_override() && !recording_away()) close_recording(sound_clock_error);
        if (capture::RecordingDesc want; !finishing && capture::take_start(want)) open_recording(want);
        else if (held_recording && !finishing && !audio::engine().opening()) open_recording(*std::exchange(held_recording, std::nullopt));
        std::string error;
        std::string path;
        capture::Status failed = capture::Status::Ok;
        {
            capture::RecorderLock l;
            if (l.recorder.state() == capture::State::Idle) return;
            path = l.recorder.path();
            failed = l.recorder.poll(error);
            if (failed == capture::Status::Ok) {
                // the frames stop reaching the screen: the recording pauses, and its timestamps leave that time out
                if (recording_away()) l.recorder.pause(capture_clock());
                else if (l.recorder.state() == capture::State::Paused) {
                    l.recorder.resume(capture_clock());
                    if (capture_rate_override()) frame_pictures_taken = false;
                }
                return;
            }
        }
        end_recording_device();
        core::emit(core::Severity::Error, "player", "recording " + path + " failed: " + error);
        capture::post_event({capture::EventKind::RecordingFailed, path, error});
    }

    void open_recording(const capture::RecordingDesc& want) {
        const std::string path = capture::resolve(want.name);
        const auto fail = [&](capture::Status st, const std::string& why) {
            core::emit(core::Severity::Error, "player", "recording " + path + " did not start (" + std::string(capture::status_name(st)) + "): " + why);
            capture::post_event({capture::EventKind::RecordingFailed, path, why});
        };
        if (!device) { fail(capture::Status::NoDevice, "the player has no graphics device"); return; }
        if (embedded) { fail(capture::Status::NoDevice, "an embedded host records nothing: its frame is the owner's"); return; }
        capture::AudioFormat af;
        if (want.audio) {
            std::string error;
            audio::Engine& e = audio::engine();
            const auto sink = [this](std::span<const float> samples) {
                if (tap_channels > 2) {
                    const std::size_t frames = samples.size() / tap_channels;
                    tap_pair.resize(frames * 2);
                    audio::fold_frames(tap_fold, samples.data(), tap_pair.data(), static_cast<std::uint32_t>(frames), 2);
                    tap_limiter.process(tap_pair.data(), static_cast<std::uint32_t>(frames), 2);
                    samples = tap_pair;
                }
                capture::RecorderLock l;
                l.recorder.audio(samples, tap_rate, std::min(tap_channels, 2u));
            };
            e.take_opened();
            // a recording with sound waits for a device that still opens beside the start
            if (!e.running() && e.opening()) { held_recording = want; return; }
            if (!e.running()) { fail(capture::Status::EncoderError, "the recording asks for sound and the audio engine does not run"); return; }
            tap_offline = e.device_info().backend == "offline";
            if ((options.fixed_hz || capture_rate_override()) && !tap_offline) { fail(capture::Status::EncoderError, sound_clock_error); return; }
            if (!e.start_tap(sink, tap_rate, tap_channels, error)) { fail(capture::Status::EncoderError, error); return; }
            tap_fold = audio::fold(audio::layout_mask(tap_channels), audio::layout_mask(2));
            tap_limiter = {};
            af = {tap_rate, std::min(tap_channels, 2u)};
        }
        std::string error;
        capture::RecorderLock l;
        record_clock = {.now = capture_clock()};
        const capture::Status st = l.recorder.start(capture::make_encoder(), path, want, af, record_clock.now, error);
        if (st != capture::Status::Ok) {
            stop_recording_tap();
            fail(st, error);
            return;
        }
        if (const platform::NativeSurface surface = l.recorder.encoder()->surface(); surface.layer_or_hwnd != nullptr || surface.sink != nullptr) {
            r::SwapchainDesc sd;
            sd.surface = surface;
            sd.width = l.recorder.taken().width;
            sd.height = l.recorder.taken().height;
            sd.format = r::Format::RGBA8Unorm;
            sd.vsync_count = 1;  // every frame reaches the encoder, none is replaced
            sd.pre_rotate = false;
            record_swapchain = device->create_swapchain(sd);
            if (!record_swapchain.valid()) {
                std::string ignored;
                (void)l.recorder.stop(ignored);
                l.recorder.release();
                stop_recording_tap();
                fail(capture::Status::NoDevice, "no swapchain on the encoder's surface");
                return;
            }
        }
        if (capture_rate_override()) frame_pictures_taken = false;
        capture::post_event({capture::EventKind::RecordingStarted, path, {}});
    }

    void stop_recording_tap() {
        if (tap_rate != 0) {
            audio::engine().stop_tap();
            tap_rate = tap_channels = 0;
        }
    }

    // The swapchain on the encoder's surface and the sound tap go, then the finished encoder.
    void end_recording_device() {
        stop_recording_tap();
        if (record_swapchain.valid()) {
            render_thread.wait();
            device->wait_idle();
            device->destroy_swapchain(record_swapchain);
            record_swapchain = {};
        }
        capture::RecorderLock l;
        l.recorder.release();
    }

    // The stop: the encoder finishes the file on its own thread, so the frames go on; reap_finishing ends it.
    void close_recording(std::string failure = {}) {
        render_thread.wait();
        auto f = std::make_unique<Finishing>();
        {
            capture::RecorderLock l;
            if (l.recorder.state() == capture::State::Idle) return;
            f->path = l.recorder.path();
            f->encoder = l.recorder.end();
        }
        stop_recording_tap();
        f->owner = device;
        f->swapchain = record_swapchain;
        f->error = std::move(failure);
        record_swapchain = {};
        finishing = std::move(f);
        finishing->threaded = platform::start_thread_with_stack(platform::ThreadKind::Work, 256 * 1024, &finish_encoder, finishing.get(), finishing->thread);
        if (!finishing->threaded) finish_encoder(finishing.get());
    }

    static void finish_encoder(void* arg) {
        Finishing& f = *static_cast<Finishing*>(arg);
        std::string error;
        f.status = f.encoder->finish(error);
        if (f.error.empty()) f.error = std::move(error);
        else f.status = capture::Status::EncoderError;
        if (f.swapchain.valid()) f.owner->destroy_swapchain(f.swapchain);  // waits for the device itself; the encoder took every frame
        f.encoder.reset();  // deleting the codecs takes tens of milliseconds
        f.done.store(true, std::memory_order_release);
    }

    // A finished file: its swapchain and encoder go and the game hears of it; `wait` blocks until the encoder is through.
    capture::Status reap_finishing(bool wait) {
        if (!finishing || (!wait && !finishing->done.load(std::memory_order_acquire))) return capture::Status::Ok;
        if (finishing->threaded) platform::join_thread(finishing->thread);
        const capture::Status st = finishing->status;
        const std::string& path = finishing->path;
        if (st == capture::Status::Ok) {
            core::emit(core::Severity::Info, "player", "recording finished: " + path);
            capture::post_event({capture::EventKind::RecordingFinished, path, {}});
        } else {
            core::emit(core::Severity::Error, "player", "recording " + path + " did not finish: " + finishing->error);
            capture::post_event({capture::EventKind::RecordingFailed, path, finishing->error});
        }
        finishing.reset();
        return st;
    }

    // The upright frame turned into the swapchain's image (present.slang fsTurn); made every frame so a census asks for it on any machine.
    void turn_pass(rg::Graph& g, rg::TextureId upright, rg::TextureId image) {
        if (!renderer) return;
        std::string error;
        const auto& output = display_output.current;
        const bool hdr = swapchain.valid() && output.active != r::OutputMode::SDR;
        renderer::Renderer::PostProgram* program = renderer->fullscreen_program("present.slang", hdr ? "fsDisplay" : "fsTurn", hdr ? surface_format : target_format, 1, renderer::Renderer::Blend::None, error);
        if (program == nullptr) {
            core::emit(core::Severity::Error, "player", "turn pass: " + error);
            return;
        }
        (void)renderer->program_ready_off_frame(*program);  // its pipeline too, before a turn needs it
        if (upright.index == image.index) return;
        const std::uint32_t q = turns, w = turns % 2 == 1 ? height : width, h = turns % 2 == 1 ? width : height;
        const auto limit = hdr ? static_cast<std::uint32_t>(std::clamp(frame_headroom, 1.0f, 125.0f) * 1024.0f) : 0u;
        const auto mode = (limit << 3) | (hdr && output.active == r::OutputMode::HDR10 ? 4u : 0u);
        const float white = output.display.headroom > 0 ? 80.0f : render_settings.paper_white;
        const auto scale_bits = hdr ? std::bit_cast<std::uint32_t>(white) : 0u;
        renderer->add_fullscreen_pass(g, "player-turn", program, {upright}, image, w, h, [q, mode, scale_bits](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
            const std::uint32_t p[4] = {idx[0], sampler, q | mode, scale_bits};
            std::memcpy(push, p, sizeof p);
            return sizeof p;
        });
    }

    void note_timeline(std::uint32_t& drawables, std::uint32_t& system_shared_events) const {
        const r::TimelineObjects t = device->timeline_objects();
        drawables = t.drawables;
        system_shared_events = t.system_shared_events;
    }

    // The drawable of the game window or the offscreen target into the report, with one log line; only an iOS window applies the drawable scale.
    void note_drawable(std::uint32_t w, std::uint32_t h, float pixels_per_point, bool in_window) {
        report.drawable_width = w;
        report.drawable_height = h;
        report.drawable_pixels_per_point = pixels_per_point;
        std::string screen;
#if JAGE_OS_IOS
        if (in_window) {
            const platform::ios::ScreenScales scales = platform::ios::screen_scales();
            report.screen_scale = scales.scale;
            report.screen_native_scale = scales.native_scale;
            screen = ", screen scale " + std::to_string(scales.scale).substr(0, 5) + " native " + std::to_string(scales.native_scale).substr(0, 5);
        }
#endif
        const bool applies = JAGE_OS_IOS != 0 && in_window;
        core::emit(core::Severity::Info, "player", "drawable " + std::to_string(w) + "x" + std::to_string(h) + " pixels at " + std::to_string(pixels_per_point).substr(0, 5) + " pixels per point, drawable scale " +
                                                      std::to_string(report.drawable_scale).substr(0, 5) + screen + (applies || report.drawable_scale == 1 ? "" : JAGE_OS_IOS != 0 ? " (a window only: no effect offscreen)" : " (iOS only: no effect here)"));
    }

    // --safe-insets: Screen.SafeArea is the window less these insets for the run, offscreen included, whatever the window system reports
    void simulate_safe_area() {
        if (!options.safe_insets) return;
        platform::WindowState s;
        const platform::ScreenOrientation orientation = window != 0 && platform::window_state(window, s) ? s.orientation : platform::ScreenOrientation::Unknown;
        const platform::SafeArea& a = *options.safe_insets;
        scripting::bindings::set_screen_geometry(a, orientation);
        safe_area_simulated = true;
        report.simulated_safe_area = options.safe_insets;
        const auto points = [](float v) { char t[32]; std::snprintf(t, sizeof t, "%g", static_cast<double>(v)); return std::string(t); };
        core::emit(core::Severity::Info, "player", "simulated safe area insets " + points(a.left) + ", " + points(a.top) + ", " + points(a.right) + ", " + points(a.bottom) +
                                                      " points (left, top, right, bottom)");
    }

    // The window appears in front and asks for the foreground (chapter 04), with one log line of what the window system says of it.
    void show_game_window() {
        platform::show_window(window, true);
        scripting::bindings::apply_window_mode_default(window);
        shown_ns = platform::monotonic_ns();
        startup::mark("window_shown");
        platform::WindowState s;
        if (!platform::window_state(window, s)) return;
        const core::RecentLineName display_name(s.display, "<display>");
        core::emit(core::Severity::Info, "player", "window shown: " + std::to_string(s.width) + "x" + std::to_string(s.height) + " points, scale " + std::to_string(s.scale).substr(0, 4) + ", display " + s.display);
        std::uint32_t w = 0, h = 0;
        platform::framebuffer_size(window, w, h);
        note_drawable(w, h, s.scale, true);
        const platform::SafeArea& a = s.safe_area;
        if (a.left == 0 && a.top == 0 && a.right == 0 && a.bottom == 0 && s.orientation == platform::ScreenOrientation::Unknown) return;
        static constexpr const char* kOrientations[] = {"unknown", "portrait", "portrait upside down", "landscape left", "landscape right"};
        const auto points = [](float v) { return std::to_string(core::saturate_cast<long long>(std::round(v))); };
        core::emit(core::Severity::Info, "player", "window safe area insets " + points(a.left) + ", " + points(a.top) + ", " + points(a.right) + ", " + points(a.bottom) + " points (left, top, right, bottom), orientation " +
                                                      kOrientations[static_cast<std::size_t>(s.orientation)]);
    }

    // X11 tells what stands around a window only after its show, so the first frames ask again.
    void fit_shown_window() {
        constexpr std::int64_t kFramedWithinNs = 2'000'000'000;
        if (!fit_pending || shown_ns == 0) return;
        // without the splash the game's code ran before the show and may have sized the window
        const bool own = report.splash;
        if (platform::fit_to_work_area(window, own ? fit_width : 0, own ? fit_height : 0, true) || platform::monotonic_ns() - shown_ns > kFramedWithinNs) fit_pending = false;
    }

    // Once the window is key in the active application, a second after its show or at the run's end: what this start reached.
    void note_window_state(bool last) {
        if (state_noted || shown_ns == 0 || (last && closed)) return;
        platform::WindowState s;
        if (!platform::window_state(window, s)) return;
        const bool foreground = s.key && s.app_active;
        if (!foreground && !last && platform::monotonic_ns() - shown_ns < 1'000'000'000LL) return;
        state_noted = true;
        report.window = s;
        report.window_known = true;
        std::string line = std::string("window state: ") + (s.visible ? "visible" : "not visible") + (s.key ? ", key" : ", not key") + (s.app_active ? ", application active" : ", application not active") +
                           (s.occluded ? ", occluded" : ", not occluded");
        if (!foreground) line += "; the system kept the foreground from this start (an alert of the system or another application holds it): a click on the window gives it the keys";
        core::emit(core::Severity::Info, "player", line);
    }

    ReadbackBuffer acquire_readback_buffer(std::uint32_t w, std::uint32_t h, std::uint32_t q) {
        const std::uint32_t iw = q % 2 == 1 ? h : w, ih = q % 2 == 1 ? w : h;
        const std::uint32_t pitch = r::texture_copy_pitch(iw * 4);
        const std::uint64_t size = static_cast<std::uint64_t>(pitch) * ih;
        for (auto it = free_readbacks.begin(); it != free_readbacks.end(); ++it) {
            if (it->handle.valid() && it->size >= size) {
                ReadbackBuffer out = *it;
                free_readbacks.erase(it);
                return out;
            }
        }
        if (!free_readbacks.empty()) {
            if (free_readbacks.back().handle.valid()) device->destroy(free_readbacks.back().handle);
            free_readbacks.pop_back();
        }
        r::BufferDesc bd;
        bd.size = size;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "player-async-capture";
        return ReadbackBuffer{device->create_buffer(bd), size};
    }

    void recycle_readback_buffer(ReadbackBuffer& rb) {
        if (!rb.handle.valid()) return;
        if (free_readbacks.size() < kMaxPendingCaptures) free_readbacks.push_back(rb);
        else device->destroy(rb.handle);
        rb = ReadbackBuffer{};
    }

    void fail_captures_and_release_buffers(const std::string& reason) {
        render_thread.wait();
        auto fail_list = [&](std::vector<AsyncReadback>& list) {
            for (AsyncReadback& slot : list) {
                if (device && slot.cmd != nullptr) { device->destroy_command_list(slot.cmd); slot.cmd = nullptr; }
                if (device && slot.buffer.handle.valid()) { device->destroy(slot.buffer.handle); slot.buffer = ReadbackBuffer{}; }
                if (slot.screen_batch != 0) scripting::bindings::deliver_screen_capture(slot.screen_batch, 0, 0, {});
                for (const capture::PhotoRequest& req : slot.photos)
                    capture::post_event({capture::EventKind::PhotoFailed, req.path, reason});
            }
            list.clear();
        };
        fail_list(frame_async_readbacks);
        fail_list(async_readbacks);
        if (device) {
            for (ReadbackBuffer& rb : free_readbacks) if (rb.handle.valid()) device->destroy(rb.handle);
        }
        free_readbacks.clear();
        for (capture::PhotoRequest req; capture::take_photo(req);) queued_photos.push_back(std::move(req));
        for (const capture::PhotoRequest& req : queued_photos)
            capture::post_event({capture::EventKind::PhotoFailed, req.path, reason});
        queued_photos.clear();
        scripting::bindings::set_frame_capture_available(false);
    }

    void submit_async_readback(AsyncReadback& slot) {
        if (!device->lost_reason().empty()) { slot.failed = true; return; }
        const std::uint32_t iw = slot.turns % 2 == 1 ? slot.height : slot.width;
        const std::uint32_t pitch = r::texture_copy_pitch(iw * 4);
        slot.cmd = device->create_command_list(r::QueueType::Graphics, "player-async-capture");
        if (slot.cmd == nullptr) { slot.failed = true; return; }
        slot.cmd->begin();
        const r::TextureBarrier to_copy[] = {{slot.source, slot.state, r::ResourceState::CopySource}};
        slot.cmd->barrier(to_copy, {});
        r::TextureRegion all;
        slot.cmd->copy_texture_to_buffer(slot.source, all, slot.buffer.handle, 0, pitch);
        const r::TextureBarrier back[] = {{slot.source, r::ResourceState::CopySource, slot.state}};
        slot.cmd->barrier(back, {});
        slot.cmd->end();
        r::CommandList* lists[] = {slot.cmd};
        const std::uint64_t refused_before = device->refused_submits();
        slot.gpu_errors_at_submit = device->gpu_errors();
        slot.fence = device->submit(r::QueueType::Graphics, lists);
        if (device->refused_submits() != refused_before || !device->lost_reason().empty()) slot.failed = true;
        else slot.capture.read.ask(*device, slot.buffer.handle);
    }

    void drain_async_readbacks(bool wait_all) {
        if (!device) return;
        if (const std::string lost = device->lost_reason(); !lost.empty()) {
            fail_captures_and_release_buffers("graphics device lost: " + lost);
            return;
        }
        if (const std::uint64_t refused = device->refused_submits(); refused != seen_refused_submits) {
            seen_refused_submits = refused;
            fail_captures_and_release_buffers("the graphics device refused submissions");
            return;
        }
        if (async_readbacks.empty()) return;
        std::uint64_t done = device->completed_value(r::QueueType::Graphics);
        for (auto it = async_readbacks.begin(); it != async_readbacks.end();) {
            AsyncReadback& slot = *it;
            if (!slot.failed && slot.fence != 0 && done < slot.fence) {
                if (!wait_all) { ++it; continue; }
                device->wait(r::QueueType::Graphics, slot.fence);
                if (const std::string lost = device->lost_reason(); !lost.empty()) {
                    fail_captures_and_release_buffers("graphics device lost: " + lost);
                    return;
                }
                done = device->completed_value(r::QueueType::Graphics);
            }
            if (!slot.failed && slot.capture.pending(*device)) {
                if (!wait_all) { ++it; continue; }
                slot.failed = true;
            }
            if (slot.cmd != nullptr) { device->destroy_command_list(slot.cmd); slot.cmd = nullptr; }
            if (device->gpu_errors() != slot.gpu_errors_at_submit) slot.failed = true;
            std::vector<std::uint8_t> pixels;
            if (!slot.failed && slot.buffer.handle.valid() && slot.capture.unpack(*device, slot.buffer.handle, slot.width, slot.height, slot.turns, slot.format, pixels)) {
                recycle_readback_buffer(slot.buffer);
#if JAGE_PLAYER_ANNOTATE_OVERLAY
                if (slot.clip_stamp >= 0 && annotate_clips) {
                    const bool shared = slot.screen_batch != 0 || !slot.photos.empty();
                    annotate_clips->submit(slot.clip_stamp, slot.width, slot.height, shared ? pixels : std::move(pixels));
                }
#endif
                if (slot.screen_batch != 0 && slot.photos.empty()) {
                    scripting::bindings::deliver_screen_capture(slot.screen_batch, slot.width, slot.height, std::move(pixels));
                } else {
                    if (slot.screen_batch != 0) scripting::bindings::deliver_screen_capture(slot.screen_batch, slot.width, slot.height, pixels);
                    for (std::size_t i = 0; i < slot.photos.size(); ++i)
                        capture::write_photo(slot.photos[i], i + 1 == slot.photos.size() ? std::move(pixels) : pixels, slot.width, slot.height);
                }
            } else {
                if (slot.capture.pending(*device)) device->destroy(slot.buffer.handle);
                else recycle_readback_buffer(slot.buffer);
                if (slot.screen_batch != 0) scripting::bindings::deliver_screen_capture(slot.screen_batch, 0, 0, {});
                for (const capture::PhotoRequest& req : slot.photos)
                    capture::post_event({capture::EventKind::PhotoFailed, req.path, "the frame was not read back"});
            }
            it = async_readbacks.erase(it);
        }
    }

    void prepare_readback(r::BufferHandle& buffer, std::uint64_t& buffer_size, std::uint32_t q) {
        const std::uint32_t iw = q % 2 == 1 ? height : width, ih = q % 2 == 1 ? width : height;
        const std::uint32_t pitch = r::texture_copy_pitch(iw * 4);
        const std::uint64_t size = static_cast<std::uint64_t>(pitch) * ih;
        if (buffer.valid() && buffer_size >= size) return;
        if (buffer.valid()) device->destroy(buffer);
        r::BufferDesc bd;
        bd.size = size;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "player-capture";
        buffer = device->create_buffer(bd);
        buffer_size = size;
    }

    void record_gpu_time(std::uint64_t frame, std::uint64_t ns) {
        const auto& drawn = drawn_frames[frame % drawn_frames.size()];
        if (!ns || drawn.graph != frame) return;  // captures and drain passes are outside the run
        last_gpu_frame_ns = ns;
        if (gpu_frame_requested || core::profiler_consumers() != 0)
            scripting::bindings::set_frame_gpu_ns(static_cast<std::int64_t>(ns));
        ++gpu_frame_hist[std::min<std::size_t>(gpu_frame_hist.size() - 1, static_cast<std::size_t>(ns / 50000u))];
        if (pass_summary) {
            if (!drawn.inactive) pass_summary->add_frame_gpu(drawn.index, ns);
        } else if (!options.pass_times.empty()) {
            pass_csv += std::to_string(drawn.index) + ",frame-gpu," + std::to_string(static_cast<double>(ns) / 1e3) + ",0\n";
        }
    }

    // On the render thread: compile, execute, the capture, present, the end of the device frame.
    void record(r::TextureHandle image, r::ResourceState state, bool host_capture, std::uint64_t sync_script_batch, std::uint32_t w, std::uint32_t h, std::uint32_t q, r::Format fmt, std::int64_t input_ns, const detail::InputPicture& picture, bool present_record, bool inactive) {
        const std::int64_t record_start = platform::monotonic_ns();
        const bool compiled = graph->compile();
        if (!compiled) {
            // nothing moved the image into its present layout: it stays acquired, and the next frame draws into it
            core::emit(core::Severity::Error, "player", "the frame graph did not compile");
            if (sync_script_batch != 0) scripting::bindings::deliver_screen_capture(sync_script_batch, 0, 0, {});
            for (AsyncReadback& slot : frame_async_readbacks) {
                slot.failed = true;
                async_readbacks.push_back(std::move(slot));
            }
            frame_async_readbacks.clear();
        } else {
            const std::int64_t exec_t0 = platform::monotonic_ns();
            graph->execute();
            scripting::bindings::set_frame_render_thread_ns(platform::monotonic_ns() - exec_t0);
            if (renderer && options.json && !options.pass_times.empty()) {
                auto row = renderer->take_view_work(recording_frame);
                if (!row.is_null()) report.view_work.push_back(std::move(row));
            }
            if (bench != nullptr) report_bench_gpu(recording_frame);
            if (wait_in_play_frame != 0 && recording_frame == wait_in_play_frame) r::inject_gpu_wait(*device);
            const auto& fd = graph->frame_data();
            if (gpu_frame_collected) {
                drawn_frames[fd.frame % drawn_frames.size()] = {fd.frame, pass_frame, inactive};
                record_gpu_time(fd.gpu_frame, fd.gpu_frame_ns);
            }
            if (!options.pass_times.empty()) {
                const std::uint32_t flight = device->frames_in_flight();
                const auto write = [&](std::uint64_t source, const std::string& name, std::uint64_t ns, std::uint64_t beside) {
                    if (pass_summary) pass_summary->add_pass(name, ns, beside);
                    else pass_csv += std::to_string(source) + "," + name + "," + std::to_string(static_cast<double>(ns) / 1e3) + "," + std::to_string(static_cast<double>(beside) / 1e3) + "\n";
                    const int k = name == "camera-background-upload" ? 0 : name.starts_with("forward") ? 1 : -1;
                    if (k >= 0) background_pass_us[k] += static_cast<double>(ns) / 1e3;
                    if (k == 0) ++background_pass_count[0];
                };
                frame_passes.collect(graph->frame_data(), flight, pass_frame, {}, write);
                if (renderer) {
                    const auto graphs = renderer->camera_graphs();
                    if (camera_passes.size() < graphs.size()) camera_passes.resize(graphs.size());
                    for (std::size_t g = 0; g < graphs.size(); ++g) {
                        const std::uint32_t place = renderer->camera_graph_place(g);
                        camera_passes[g].collect(graphs[g]->frame_data(), flight, pass_frame, place ? "camera-" + std::to_string(place) + "/" : "beside/", write);
                    }
                }
                ++pass_frame;
                ++background_pass_count[1];
            }
            if (host_capture && readback.valid()) {
                if (!read_back(image, state, w, h, q, fmt, readback, capture_pixels)) {
                    if (sync_script_batch != 0) scripting::bindings::deliver_screen_capture(sync_script_batch, 0, 0, {});
                } else {
                    capture_width = w;
                    capture_height = h;
                    capture_ready = true;
                    capture_of_splash = false;
                    if (sync_script_batch != 0) scripting::bindings::deliver_screen_capture(sync_script_batch, w, h, capture_pixels);
                }
            } else if (sync_script_batch != 0) {
                scripting::bindings::deliver_screen_capture(sync_script_batch, 0, 0, {});
            }
            for (AsyncReadback& slot : frame_async_readbacks) {
                if (!slot.source.valid() || !slot.buffer.handle.valid()) slot.failed = true;
                else submit_async_readback(slot);
                async_readbacks.push_back(std::move(slot));
            }
            frame_async_readbacks.clear();
        }
        const bool inline_present = !render_thread.on_thread();
        if (swapchain.valid() && compiled) {
            auto* sample = inline_present && options.long_frames ? core::LongFrames::current() : nullptr;
            const auto cpu_start = sample ? platform::thread_cpu_ns() : 0;
            const std::int64_t p0 = inline_present || picture ? platform::monotonic_ns() : 0;
            if (picture) {
                picture->submit(p0, static_cast<std::int64_t>(graph->frame_data().gpu_frame_ns));
                device->present_timed(swapchain, r::DisplayTime(picture, &picture->shown), picture->refresh_ns);
            } else device->present(swapchain);
            if (inline_present) serial_present_wait_ns += platform::monotonic_ns() - p0;
            if (sample) sample->present += std::max<std::int64_t>(0, platform::monotonic_ns() - p0 - (platform::thread_cpu_ns() - cpu_start));
            if (!options.present_times.empty()) {
                const auto returned = platform::monotonic_ns();
                if (time_input) present_rows.push_back({input_ns, returned, picture});
                else present_csv += std::to_string(input_ns) + "," + std::to_string(returned) + "\n";
            }
        }
        if (present_record && compiled) device->present(record_swapchain);
        if (!first_frame_marked.load(std::memory_order_relaxed)) {
            first_frame_reached();
            startup::mark("first_game_frame");
            count_compiled();
            first_frame_marked.store(true);
        }
        const std::int64_t d0 = inline_present ? platform::monotonic_ns() : 0;
        drop_frame();
        if (inline_present) serial_present_wait_ns += platform::monotonic_ns() - d0;
        if (pass_summary && compiled) pass_summary->end_gpu_frame(platform::monotonic_ns() - record_start, inactive);
    }

    // The presented image as the frame's upright RGBA rows: turned back where the image is turned, red and blue where the image keeps them swapped.
    bool read_back(r::TextureHandle image, r::ResourceState state, std::uint32_t w, std::uint32_t h, std::uint32_t q, r::Format fmt, r::BufferHandle buffer, std::vector<std::uint8_t>& out) {
        out.clear();
        if (device->capabilities().backend == r::Backend::WebGpu) {
            core::emit(core::Severity::Error, "player", "WebGPU cannot read a frame synchronously");
            return false;
        }
        const std::uint32_t iw = q % 2 == 1 ? h : w;
        const std::uint32_t pitch = r::texture_copy_pitch(iw * 4);
        r::CommandList* cl = device->create_command_list(r::QueueType::Graphics, "player-capture");
        cl->begin();
        const r::TextureBarrier to_copy[] = {{image, state, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        r::TextureRegion all;
        cl->copy_texture_to_buffer(image, all, buffer, 0, pitch);
        const r::TextureBarrier back[] = {{image, r::ResourceState::CopySource, state}};
        cl->barrier(back, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint32_t waits = device->frame_stats().gpu_waits;
        device->wait(r::QueueType::Graphics, device->submit(r::QueueType::Graphics, lists));
        readback_waits += device->frame_stats().gpu_waits - waits;
        device->destroy_command_list(cl);
        detail::CaptureReadback capture;
        capture.read.ask(*device, buffer);
        return capture.unpack(*device, buffer, w, h, q, fmt, out);
    }

    // The input script: [{"frame": N, "key": "Enter"} | {"system-key": "W"} | {"text": "..."} | {"click": [x, y]} | {"down": "W"} | {"up": "W"} | {"move": [x, y]} | {"resize": [w, h]} | {"press": {"id": 1, "position": [x, y]}} | {"blur": true} | {"close": true} | {"quit": true} | {"session-end": true} | {"terminate": true} | {"low-memory": true} | {"suspend": 30} | {"screenshot": "a.png"} | {"ui": "a.txt"}],
    // positions in window points, a key or click released the frame after.
    bool load_input(std::string& error) {
        if (options.input.empty()) return true;
        std::string text;
        core::json::Value doc;
        core::json::ParseError perr;
        if (!platform::read_text(options.input, text)) {
            error = "input script " + options.input + " cannot be read";
            return false;
        }
        if (!core::json::parse(text, doc, perr)) {
            error = "input script " + options.input + " is not JSON: " + perr.message + " at line " + std::to_string(perr.line) + ", column " + std::to_string(perr.column);
            return false;
        }
        if (doc.type() != core::json::Type::Array) {
            error = "input script " + options.input + " is not a JSON array";
            return false;
        }
        constexpr std::int64_t kMaxInputFrame = 1'000'000'000;
        std::size_t row = 0;
        for (const core::json::Value& v : doc.as_array()) {
            ++row;
            if (v.type() != core::json::Type::Object) {
                error = "input script: row " + std::to_string(row) + " must be a JSON object";
                return false;
            }
            if (KeyScript::recognizes(v) || v.find("gamepad") != nullptr) {
                const bool key = KeyScript::recognizes(v);
                const bool valid = key ? keys.append(v, error) : gamepads.append(v, error);
                if (!valid) { error += " at row " + std::to_string(row); return false; }
                if (key) {
                    Step s;
                    s.frame = static_cast<std::uint64_t>(v.find("frame")->as_int());
                    s.kind = "key-script";
                    steps.push_back(std::move(s));
                }
                continue;
            }
            if (ContactScript::recognizes(v)) {
                if (!contacts.append(v, options.fixed_hz, error)) return false;
                continue;
            }
            Step s;
            const core::json::Value* f = v.find("frame");
            if (f == nullptr || f->type() != core::json::Type::Int || f->as_int() < 1 || f->as_int() > kMaxInputFrame) {
                error = "input script: frame must be an integer from 1 to 1000000000 at row " + std::to_string(row);
                return false;
            }
            s.frame = static_cast<std::uint64_t>(f->as_int());
            auto take_kind = [&](std::string_view kind) -> bool {
                if (!s.kind.empty()) {
                    error = "input script: one step kind per row (" + s.kind + " and " + std::string(kind) + ") at row " + std::to_string(row);
                    return false;
                }
                s.kind = std::string(kind);
                return true;
            };
            for (const char* kind : {"text", "screenshot", "dump", "ui", "menu", "photo", "record"})
                if (const core::json::Value* x = v.find(kind)) {
                    if (!take_kind(kind)) return false;
                    if (x->type() != core::json::Type::String) {
                        error = "input script: " + std::string(kind) + " must be a string at row " + std::to_string(row);
                        return false;
                    }
                    s.value = x->as_string();
                }
            for (const char* kind : {"focus", "blur", "enter", "leave", "close", "quit", "session-end", "terminate", "low-memory", "record-stop"})
                if (v.find(kind) != nullptr) {
                    if (!take_kind(kind)) return false;
                }
            for (const char* kind : {"click", "move", "right-click", "resize"})
                if (const core::json::Value* x = v.find(kind)) {
                    if (!take_kind(kind)) return false;
                    if (x->type() != core::json::Type::Array || x->as_array().size() != 2 || !x->as_array()[0].is_number() || !x->as_array()[1].is_number()) {
                        error = "input script: " + std::string(kind) + " needs [x, y] at row " + std::to_string(row);
                        return false;
                    }
                    s.x = static_cast<float>(x->as_array()[0].as_double());
                    s.y = static_cast<float>(x->as_array()[1].as_double());
                }
            if (!script_mouse_button(v, s.button, error)) { error += " at row " + std::to_string(row); return false; }
            input_pictures = input_pictures || s.kind == "screenshot" || s.kind == "photo" || s.kind == "record";
            if (const core::json::Value* pc = v.find("pin-class")) {
                if (!take_kind("pin-class")) return false;
                if (pc->type() != core::json::Type::String) {
                    error = "pin-class at row " + std::to_string(row) + " must be a device class name or none";
                    return false;
                }
                const std::string& name = pc->as_string();
                platform::DeviceClass cls = platform::DeviceClass::None;
                if (name != "none" && !platform::device_class_named(name, cls)) {
                    error = "unknown device class " + name + " at row " + std::to_string(row);
                    return false;
                }
                s.value = name;
            }
            if (const core::json::Value* x = v.find("suspend")) {
                if (!take_kind("suspend")) return false;
                if (!x->is_number() || !(x->as_double() >= 0 && x->as_double() <= 86400)) { error = "the suspend step at frame " + std::to_string(s.frame) + " takes the seconds slept, 0 to 86400"; return false; }
                s.slept_ns = static_cast<std::int64_t>(x->as_double() * 1e9 + 0.5);
            }
            if (const core::json::Value* c = v.find("camera")) {
                if (!take_kind("camera")) return false;
                if (c->type() != core::json::Type::Array || c->as_array().size() != 3 || !c->as_array()[0].is_number() || !c->as_array()[1].is_number() || !c->as_array()[2].is_number()) { error = "the camera step at frame " + std::to_string(s.frame) + " needs [x, y, z]"; return false; }
                const core::json::Value* yaw = v.find("yaw");
                const core::json::Value* pitch = v.find("pitch");
                camera_keys.push_back({s.frame, c->as_array()[0].as_double(), c->as_array()[1].as_double(), c->as_array()[2].as_double(), yaw != nullptr ? yaw->as_double() : 0.0,
                                       pitch != nullptr ? pitch->as_double() : 0.0});
                continue;
            }
            if (s.kind == "photo" || s.kind == "record") {
                // a photo with the screen panels unless "hud" says no; a recording at 1920 x 1080 and 30 fps without them unless asked
                const core::json::Value* hud = v.find("hud");
                s.hud = hud != nullptr ? hud->as_bool() : s.kind == "photo";
                if (const core::json::Value* a = v.find("audio")) s.audio = a->as_bool();
                if (const core::json::Value* r = v.find("fps")) s.fps = static_cast<std::uint32_t>(r->as_int());
                if (const core::json::Value* r = v.find("fps_den")) s.fps_den = static_cast<std::uint32_t>(r->as_int());
                s.x = 1920;
                s.y = 1080;
                if (const core::json::Value* z = v.find("size"); z != nullptr && z->type() == core::json::Type::Array && z->as_array().size() == 2) {
                    s.x = static_cast<float>(z->as_array()[0].as_double());
                    s.y = static_cast<float>(z->as_array()[1].as_double());
                }
            }
            if (s.kind.empty()) { error = "an input step at frame " + std::to_string(s.frame) + " does nothing: it has none of the rows an input script knows, such as key, text, click, move, gamepad or a finger's press, drag and release (manual 26, \"Play a run from a script\")"; return false; }
            steps.push_back(std::move(s));
        }
        if (!contacts.finish(error) || !gamepads.finish(error)) return false;
        keys.finish();
        std::stable_sort(steps.begin(), steps.end(), [](const Step& a, const Step& b) { return a.frame < b.frame; });
        std::stable_sort(camera_keys.begin(), camera_keys.end(), [](const CameraKey& a, const CameraKey& b) { return a.frame < b.frame; });
        return true;
    }

    // The first camera at the script's pose of this frame: its Transform, and its LocalToWorld at once when it has no parent.
    void fly_camera(std::uint64_t frame_number) {
        if (camera_keys.empty() || frame_number < camera_keys.front().frame) return;
        ecs::World* drawn = current_presented_world();
        if (drawn == nullptr) return;
        if (flown_world_id != drawn->id() || !drawn->alive(flown)) {
            flown_world_id = drawn->id();
            const std::vector<renderer::CameraEntry> cameras = renderer::cameras_in_render_order(*drawn);
            if (cameras.empty()) { flown = {}; return; }
            flown = cameras.back().entity;
        }
        const auto next = std::upper_bound(camera_keys.begin(), camera_keys.end(), frame_number, [](std::uint64_t f, const CameraKey& k) { return f < k.frame; });
        CameraKey pose = *(next - 1);
        if (next != camera_keys.end()) {
            const CameraKey& a = *(next - 1);
            const double t = static_cast<double>(frame_number - a.frame) / static_cast<double>(next->frame - a.frame);
            pose.x = a.x + (next->x - a.x) * t;
            pose.y = a.y + (next->y - a.y) * t;
            pose.z = a.z + (next->z - a.z) * t;
            pose.yaw = a.yaw + (next->yaw - a.yaw) * t;
            pose.pitch = a.pitch + (next->pitch - a.pitch) * t;
        }
        scene::Transform* t = drawn->get<scene::Transform>(flown);
        if (t == nullptr) return;
        t->position = schema::Vec3{static_cast<float>(pose.x), static_cast<float>(pose.y), static_cast<float>(pose.z)};
        t->rotation = renderer::quat_from_euler_degrees(static_cast<float>(pose.pitch), static_cast<float>(pose.yaw), 0.0f);
        if (!drawn->has<ecs::Parent>(flown))
            if (scene::LocalToWorld* l = drawn->get<scene::LocalToWorld>(flown)) l->value = scene::local_matrix(*t);
    }

    // The game's code asks for the name before the first tick (manual 41, "The world a game stands in").
    bool name_streamed(const std::string& name, std::string& error) {
        if (name.empty() || world == nullptr) return true;
        named_world = world->id();
        if (tell_streamed(project, *world, name, error)) return true;
        error = "streamed world " + name + ": " + error;
        return false;
    }
    void forget_named() {
        if (named_world != 0) streaming::forget_streamed_world(std::exchange(named_world, 0));
    }

    // The world the run streams (manual 26, "Streamed worlds"), once the boot scenes are in; also binds the async prefab streamer.
    bool start_streaming(std::string& error) {
        JAGE_PROFILE_ZONE("player.start-streaming", "player");
        // an embedded host streams the played world only: its edit world is the owner's
        const std::string name = embedded && !embed_playing ? std::string() : options.recapture_mode ? options.stream_world : streamed_world(project, options.stream_world);
        if (!name.empty() && !options.server && !name_streamed(name, error)) return false;
        if (!name.empty() && stream_due) {
            // the world's streamer comes with its chunks: what the scene names and the game takes until then waits for it
            if (renderer && !embed_waits) {
                const auto lock = scripting::bindings::lock_services();
                close_prefab_assets();
                renderer->set_await_assets(!waits_for_loads(), true);
            }
            return true;
        }
        if (!name.empty()) {
            if (options.server) {
                const std::string source = options.stream_world.empty() ? "the setting streaming.client.world" : "--stream";
                core::emit(core::Severity::Info, "player", source + " names the world " + name + ": a server does not stream a client world, its zones load their own chunks");
            } else {
                if (!renderer || world == nullptr) { error = "a streamed world draws: it needs the graphics device a headless run has not (run with --offscreen)"; return false; }
                client_stream = std::make_unique<ClientStreaming>();
                ContentSource content;
                content.origin = options.content_origin;
                content.base = options.manifest.empty() ? std::string() : std::string(platform::parent_path(options.manifest));
                content.key = options.manifest_key;
                content.steps = sim;
                if (embedded && frames_wait()) client_stream->set_pack_wait_seconds(0);  // a start beside the frames waits for the pack that runs
                client_stream->set_waits(frames_wait());
                client_stream->set_asks(embedded);
                client_stream->set_follows_models(embedded || watches_project());
                client_stream->set_watches_project(watches_project());
                if (options.built_player && waits_for_loads())
                    core::emit(core::Severity::Warning, "player", "this run of a built game compares pictures by frame number, so its frames wait for loading; on the wall clock no frame does (manual 05)");
                client_stream->set_read_delay_ns(static_cast<std::int64_t>(options.stream_read_delay_ms) * 1'000'000);
                client_stream->set_spawn_hold_seconds(options.spawn_hold_seconds);
                if (!client_stream->start(*world, *renderer, project, name, options.profile, !options.manifest.empty(), content, [this] { gate(); }, error)) {
                    client_stream.reset();
                    forget_named();
                    error = "streamed world " + name + ": " + error;
                    if (embedded) start_prefab_assets();
                    return false;
                }
                scripting::bindings::set_world_loading(scripting::bindings::WorldLoading::Starting, 0);
                scripting::bindings::bind_world_loading(&Impl::world_loading_now, this);
                if (prefab_assets) {
                    const auto lock = scripting::bindings::lock_services();
                    gate();
                    close_prefab_assets();
                }
            }
        }
        start_prefab_assets();
        return true;
    }

    // A loose project under --watch: no editor tells this run what changed.
    [[nodiscard]] bool watches_project() const { return !embedded && options.watch && !options.built_player && options.manifest.empty() && !options.recapture_mode; }

    // The streamer that reads what no streamed world brings: a run without one has its own, and one whose world did not start.
    void start_prefab_assets() {
        if (!renderer || options.headless || options.server || project.folder().empty()) return;
        if (!client_stream && !prefab_assets) {
            prefab_assets = std::make_unique<renderer::StreamedAssets>(*renderer, project);
            prefab_assets->set_follows_scenes(embedded || watches_project());
            if (embedded || watches_project()) follow_models(*prefab_assets);
            std::string serr;
            if (!(embedded ? prefab_assets->start_beside(serr) : prefab_assets->start(serr))) {
                core::emit(core::Severity::Warning, "player", "async prefab streamer did not start: " + serr);
                prefab_assets.reset();
                renderer->set_levels_beside(false);  // nobody derives them
            }
        }
        if (!client_stream && !prefab_assets) return;
        if (watches_project() && prefab_assets) prefab_assets->watch_project();
        const auto lock = scripting::bindings::lock_services();
        bind_streamer();
        // Assets named by code follow the same load policy as prefabs.
        renderer->set_await_assets(!waits_for_loads(), true);
    }

    // A pointer step in window points: through the window system's own queue when asked and there is one, else the platform's event queue.
    void pointer_step(platform::EventType type, platform::MouseButton button) {
        if (options.native_input && button <= platform::MouseButton::Middle && !platform::cursor_captured(window) &&
            platform::post_native_pointer(window, type, button, script_x, script_y)) return;
        if (type == platform::EventType::MouseMove) platform::inject_mouse_move(window, script_x, script_y);
        else platform::inject_mouse_button(window, button, type == platform::EventType::MouseDown);
    }

    // the steps of the frame about to run, queued as platform events before its events are polled
    void apply_input(std::uint64_t frame_number) {
        fly_camera(frame_number);
        report.input_steps += contacts.apply(frame_number, window, options.native_input);
        keys.release(frame_number, window);
        report.input_steps += gamepads.apply(frame_number);
        if (options.fixed_hz != 0) platform::set_input_timestamp(static_cast<std::int64_t>(frame_number) * (1'000'000'000LL / options.fixed_hz));
        // offscreen the steps are window 0's events, in the points of a window of the run's size
        for (auto it = mouse_ups.begin(); it != mouse_ups.end();) {
            if (it->second <= frame_number) { pointer_step(platform::EventType::MouseUp, it->first); it = mouse_ups.erase(it); }
            else ++it;
        }
        for (; next_step < steps.size() && steps[next_step].frame <= frame_number; ++next_step) {
            const Step& s = steps[next_step];
            ++report.input_steps;
            if (s.kind == "key-script") keys.apply_next(window);
            else if (s.kind == "text") platform::inject_text(window, s.value);
            else if (s.kind == "screenshot") { pending_shots.push_back(s.value); capture_requested = true; }
            else if (s.kind == "photo") {
                if (const capture::Status st = capture::request_photo(s.value, s.hud); st != capture::Status::Ok) core::emit(core::Severity::Error, "player", "photo " + s.value + ": " + std::string(capture::status_name(st)));
            }
            else if (s.kind == "record") {
                capture::RecordingDesc d;
                d.name = s.value;
                d.width = static_cast<std::uint32_t>(s.x);
                d.height = static_cast<std::uint32_t>(s.y);
                d.fps = s.fps;
                d.fps_den = s.fps_den;
                d.audio = s.audio;
                d.hud = s.hud;
                std::string rec_error;
                if (const capture::Status st = capture::start_recording(d, &rec_error); st != capture::Status::Ok)
                    core::emit(core::Severity::Error, "player", rec_error.empty() ? "recording " + s.value + ": " + std::string(capture::status_name(st)) : rec_error);
            }
            else if (s.kind == "record-stop") (void)capture::stop_recording();
            else if (s.kind == "dump") dump_world(s.value);
            else if (s.kind == "menu") {
                if (!platform::write_text(s.value, scripting::bindings::menu_dump())) core::emit(core::Severity::Error, "player", "cannot write " + s.value);
            }
            else if (s.kind == "ui") {
                if (!platform::write_text(s.value, scripting::bindings::ui_dump())) core::emit(core::Severity::Error, "player", "cannot write " + s.value);
            }
            else if (s.kind == "resize") {
                // a window's size goes through the window system, an offscreen run's arrives as its resize event would
                if (window != 0) {
                    platform::set_window_size(window, static_cast<std::uint32_t>(s.x), static_cast<std::uint32_t>(s.y));
                } else {
                    platform::Event e;
                    e.type = platform::EventType::WindowResize;
                    e.width = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(s.x * scale)));
                    e.height = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(s.y * scale)));
                    e.dpi_scale = scale;
                    platform::backend::queue_event(e);
                }
            }
            else if (s.kind == "terminate") platform::request_termination();
            else if (s.kind == "low-memory") {
                // the system's warning as Android's activity passes it on
                platform::Event e;
                e.type = platform::EventType::LowMemory;
                e.window = window;
                platform::backend::queue_event(e);
            }
            else if (s.kind == "session-end") platform::announce_session_end();
            else if (s.kind == "pin-class") {
                platform::DeviceClass cls = platform::DeviceClass::None;
                if (s.value != "none") (void)platform::device_class_named(s.value, cls);
                platform::pin_device_class(cls);
                pinned_by_script = true;
            }
            else if (s.kind == "suspend") platform::inject_suspend(s.slept_ns);  // the handler runs now, the Resumed comes with this frame's poll
            else if (s.kind == "close" || s.kind == "quit") {
                // the window's close button and the system's quit, as the window system queues them
                platform::Event e;
                e.type = s.kind == "close" ? platform::EventType::WindowClose : platform::EventType::Quit;
                e.window = window;
                platform::backend::queue_event(e);
            }
            else if (s.kind == "focus" || s.kind == "blur" || s.kind == "enter" || s.kind == "leave") {
                // as the window system says them: the window gained or lost the focus, the pointer came into the window or left it
                platform::Event e;
                e.type = s.kind == "focus" ? platform::EventType::WindowFocus : s.kind == "blur" ? platform::EventType::WindowBlur
                       : s.kind == "enter" ? platform::EventType::MouseEnter : platform::EventType::MouseLeave;
                e.window = window;
                platform::backend::queue_event(e);
            }
            else if (s.kind == "move" || s.kind == "click" || s.kind == "right-click") {
                // a locked cursor: a move is relative motion and a click presses where the pointer stands
                if (s.kind == "move" || !platform::cursor_captured(window)) {
                    script_x = s.x;
                    script_y = s.y;
                    pointer_step(platform::EventType::MouseMove, s.button);
                }
                if (s.kind == "move") continue;
                pointer_step(platform::EventType::MouseDown, s.button);
                mouse_ups.emplace_back(s.button, frame_number + 1);
            }
        }
    }

    // the presented world as JSON lines, one entity each with its enabled flag and every component's values (an input script's "dump")
    void dump_world(const std::string& path) {
        ecs::World* drawn = current_presented_world();
        if (drawn == nullptr) return;
        std::string out;
        if (renderer) {
            // the renderer's view of the last frame first: what it extracted, saw and drew
            const renderer::RenderStats& st = renderer->stats();
            core::json::Object o;
            o.emplace_back("instances", core::json::Value(static_cast<std::int64_t>(st.instances)));
            o.emplace_back("visible", core::json::Value(static_cast<std::int64_t>(st.visible)));
            o.emplace_back("draws", core::json::Value(static_cast<std::int64_t>(st.draws)));
            o.emplace_back("triangles", core::json::Value(static_cast<std::int64_t>(st.triangles)));
            renderer::append_triangle_stats(o, st);
            o.emplace_back("lights", core::json::Value(static_cast<std::int64_t>(st.lights)));
            o.emplace_back("extracted", core::json::Value(static_cast<std::int64_t>(renderer->extracted().size())));
            core::json::Object top;
            top.emplace_back("renderer", core::json::Value(std::move(o)));
            out += core::json::write_line(core::json::Value(std::move(top)));
            if (out.back() != '\n') out += '\n';
        }
        for (const auto& a : drawn->archetypes()) {
            for (std::uint32_t c = 0; c < a->chunk_count(); ++c)
                for (std::uint32_t r = 0; r < a->chunk_rows(c); ++r) {
                    const ecs::Entity e = a->entity_at(c, r);
                    core::json::Object o;
                    o.emplace_back("entity", core::json::Value(std::to_string(e.index) + ":" + std::to_string(e.generation)));
                    o.emplace_back("enabled", core::json::Value(drawn->enabled(e)));
                    core::json::Object components;
                    for (const ecs::Archetype::Column& col : a->columns())
                        if (col.schema != nullptr)
                            if (const void* data = drawn->get_read(e, col.type)) components.emplace_back(col.schema->name, schema::to_json(*col.schema, data));
                    o.emplace_back("components", core::json::Value(std::move(components)));
                    out += core::json::write_line(core::json::Value(std::move(o)));
                    if (out.back() != '\n') out += '\n';
                }
        }
        if (!platform::write_text(path, out)) core::emit(core::Severity::Error, "player", "cannot write " + path);
        else core::emit(core::Severity::Info, "player", "dumped " + std::to_string(drawn->entity_count()) + " entities to " + path + " at frame " + std::to_string(report.frames));
    }

    // A picture of a hidden frame is what the screen shows in it: the splash, not the game's frame beneath.
    void take_splash_picture() {
        if (!std::exchange(splash_shot, false)) return;
        render_thread.wait();
        stop_splash();
        std::string error;
        capture_ready = capture_of_splash = stage->read_picture(capture_pixels, capture_width, capture_height, error);
        if (!capture_ready) core::emit(core::Severity::Error, "player", "the splash's picture was not read: " + error);
        if (!present_splash()) core::emit(core::Severity::Error, "player", "the splash's thread could not start again");
    }

    // a screenshot the script asked for once its frame was captured: a job encodes and writes the copied pixels, off the frame loop;
    // at the run's end the capture stays for Host::captured (a --screenshot of the same last frame)
    void write_pending_shot(bool at_end = false) {
        if (pending_shots.empty()) return;
        if (capture_requested) {
            if (at_end) unwritten_shot();
            return;
        }
        render_thread.wait();
        if (!capture_ready) {
            if (at_end) unwritten_shot();
            return;
        }
        std::vector<std::string> paths = std::move(pending_shots);
        pending_shots.clear();
        for (std::string& path : paths) {
            if (renderer && !capture_of_splash)
                if (const std::string lacks = detail::unfinished_picture(path, report.frames, renderer->off_frame_work().unfinished); !lacks.empty()) core::emit(core::Severity::Warning, "player", lacks);
            assets::Image img;
            img.width = capture_width;
            img.height = capture_height;
            img.format = assets::PixelFormat::RGBA8;
            img.pixels = capture_pixels;
            jobs::JobDesc job;
            job.name = "player.screenshot";
            job.subsystem = "player";
            job.signal = &shots_written;
            job.top_level = true;
            job.fn = [img = std::move(img), path = std::move(path), frame = report.frames] {
                if (!platform::write_file(path, assets::encode_png(img))) core::emit(core::Severity::Error, "player", "cannot write " + path);
                else core::emit(core::Severity::Info, "player", "wrote " + path + " at frame " + std::to_string(frame));
            };
            jobs::run(std::move(job));
        }
        if (!at_end) capture_ready = false;
    }

    // a screenshot step whose frame was never presented (the game quit in it, no graphics device): said once, an issue of the run
    void unwritten_shot() {
        for (const std::string& path : pending_shots)
            core::emit(core::Severity::Warning, "player", "screenshot " + path + " was not written: its frame was never captured (the run ended at frame " + std::to_string(report.frames) + ")");
        pending_shots.clear();
        capture_requested = false;
    }

    // What the frame presented last took, from its start to the start of the next, when it is one of the timed ones.
    void account_frame(std::int64_t took) {
        if (frame_class == 1) {
            ++report.fade_frames;
            report.fade_longest_frame_ns = std::max(report.fade_longest_frame_ns, took);
        } else if (frame_class == 2) {
            ++report.after_fade_frames;
            report.after_fade_longest_frame_ns = std::max(report.after_fade_longest_frame_ns, took);
        }
        frame_class = 0;
    }

    bool annotate_capture_held_frame(std::vector<std::uint8_t>& raw_rgba, annotate::Telemetry& tel_out, bool with_telemetry = true) {
        if (!device || !graph || width == 0 || height == 0) return false;
        detail::AnnotationOutput capture_output(target_format, frame_headroom);
        // Strictly outside any open RHI frame so wait_idle() never increments play_gpu_waits.
        render_thread.wait();
        if (frame_open) {
            device->end_frame();
            frame_open = false;
        }
        if (!device->takes_work() || device_lost()) return false;
        r::TextureDesc td;
        td.width = width;
        td.height = height;
        td.format = target_format;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
        td.name = "player-annotate-capture";
        const r::TextureHandle cap_tex = device->create_texture(td);
        if (!cap_tex.valid()) return false;

        const rg::GpuTiming prev_timing = graph->gpu_timing();
        annotate_capturing = true;
        if (with_telemetry) {
            annotate_timing_active = true;
            graph->set_gpu_timing(rg::GpuTiming::On);
            graph->set_frame_timer(true);
        }

        std::uint64_t timed_graph_frame = 0;
        bool compiled = false;
        {
            const auto lock = scripting::bindings::lock_services();
            device->begin_frame();
            frame_open = true;
            graph->begin();
            const rg::TextureId cap_id = graph->import_texture(cap_tex, r::ResourceState::Undefined, "player-annotate-target");
            record_passes(*graph, cap_id, Cover::None);
            graph->export_resource(cap_id, r::ResourceState::CopySource);
            compiled = graph->compile();
            if (compiled) {
                graph->execute();
                const auto& fd = graph->frame_data();
                timed_graph_frame = fd.frame;
                record_gpu_time(fd.gpu_frame, fd.gpu_frame_ns);
            }
            device->end_frame();
            frame_open = false;
        }
        annotate_capturing = false;
        device->wait_idle();

        if (compiled) {
            ReadbackBuffer rb = acquire_readback_buffer(width, height, 0);
            if (rb.handle.valid()) {
                read_back(cap_tex, r::ResourceState::CopySource, width, height, 0, target_format, rb.handle, raw_rgba);
                recycle_readback_buffer(rb);
            }
        }
        device->destroy(cap_tex);

        if (compiled) {
            for (const auto& t : graph->drain_frame_times()) {
                if (t.frame == timed_graph_frame) {
                    if (with_telemetry) tel_out.gpu_frame_ms = static_cast<double>(t.ns) / 1e6;
                } else record_gpu_time(t.frame, t.ns);
            }
        }
        if (with_telemetry && compiled && device->capabilities().timestamps) {
            graph->set_frame_timer(false);
            const std::uint32_t drain = std::max(1u, device->frames_in_flight());
            for (std::uint32_t d = 0; d < drain; ++d) {
                const auto lock = scripting::bindings::lock_services();
                frame_open = true;
                device->begin_frame();
                graph->begin();
                rg::PassDesc dp;
                dp.name = "annotate-drain";
                dp.side_effects = true;
                dp.execute = [](rg::PassContext&) {};
                (void)graph->add_pass(std::move(dp));
                if (graph->compile()) {
                    graph->execute();
                    const rg::FrameData& fd = graph->frame_data();
                    if (fd.timed_frame == timed_graph_frame && !fd.timed.empty()) {
                        tel_out.pass_times_us.clear();
                        for (const rg::PassTime& pt : fd.timed) {
                            if (tel_out.pass_times_us.size() >= annotate::kMaxPassTimes) break;
                            tel_out.pass_times_us.push_back(annotate::PassTimeEntry{pt.name, static_cast<double>(pt.gpu_ns) / 1e3});
                        }
                    }
                }
                device->end_frame();
                frame_open = false;
            }
            device->wait_idle();
        }

        if (with_telemetry) {
            annotate_timing_active = false;
            graph->set_gpu_timing(prev_timing);
            graph->set_frame_timer(gpu_frame_requested || core::profiler_consumers() != 0);
        }
        return compiled && !raw_rgba.empty();
    }

#if JAGE_PLAYER_ANNOTATE_OVERLAY
    std::string annotate_root_dir() const {
        if (!options.annotate_dir.empty()) return platform::normalize(options.annotate_dir);
        if (options.manifest.empty()) return annotate::project_root(project.folder());
        std::string env_dir;
        if (platform::get_fault_switch("JAGE_ANNOTATE_DIR", env_dir) && !env_dir.empty()) return platform::normalize(env_dir);
        return platform::normalize(platform::join(platform::shared_data_path(), "annotations/" + annotate::project_id_slug(project.name())));
    }

    // In the project's cache, or beside the inbox that was asked for or is a packaged game's.
    annotate::DraftCopy* annotate_draft_copy() {
        if (annotate_copy == nullptr) {
            std::string root, error;
            if (!options.annotate_dir.empty() || !options.manifest.empty()) root = platform::join(annotate_root_dir(), "drafts");
            else if (!project.cache_file(annotate::kGameDrafts, root, error)) {
                if (std::exchange(annotate_copy_error, error) != error) core::emit(core::Severity::Warning, "annotate", "the annotation's draft has no copy on the disk: " + error);
                return nullptr;
            }
            annotate_copy_error.clear();
            annotate_copy = std::make_unique<annotate::DraftCopy>(root);
        }
        return annotate_copy.get();
    }

    std::string annotate_scene(const std::vector<std::string>& loaded) const { return !loaded.empty() ? loaded.front() : !options.scene.empty() ? options.scene : embed_document; }

    void annotate_snapshot_metadata(annotate::Annotation& a, const annotate::Telemetry& tel, bool include_utc) {
        a = {};
        a.project_id = annotate::project_id_slug(project.name());
        a.source = "player";
        a.status = "inbox";
        a.category = "look";
        if (include_utc) {
            char buf[21];
            platform::format_utc(platform::wall_ns(), buf);
            a.created_utc = buf;
        }
        a.image.width = width;
        a.image.height = height;
        a.image.dpi_scale = scale > 0.0f ? scale : 1.0f;

        ecs::World* drawn = current_presented_world();
        if (drawn != nullptr) {
            const std::vector<renderer::CameraEntry> cams = renderer::cameras_in_render_order(*drawn);
            for (auto it = cams.rbegin(); it != cams.rend(); ++it) {
                if (it->camera.target_texture.id != 0) continue;
                const renderer::Mat4& wm = it->world;
                a.camera.eye = {wm.m[12], wm.m[13], wm.m[14]};
                a.camera.forward = {-wm.m[8], -wm.m[9], -wm.m[10]};
                a.camera.up = {wm.m[4], wm.m[5], wm.m[6]};
                a.camera.vfov = it->camera.fov;
                a.camera.near_plane = it->camera.near_plane;
                a.camera.far_plane = it->camera.far_plane;
                a.camera.orthographic = it->camera.orthographic;
                a.camera.ortho_size = it->camera.ortho_size;
                a.camera.aspect = height > 0 ? static_cast<float>(width) / static_cast<float>(height) : 16.0f / 9.0f;
                a.camera.exposure_ev100 = it->camera.ev100;
                a.camera.post_processing = it->camera.post_processing;
                break;
            }
            a.world.scenes = scripting::bindings::loaded_scenes(*drawn);
            a.world.scene = annotate_scene(a.world.scenes);
            const ecs::TypeId origin_cid = ecs::type_id<scene::SceneOrigin>();
            for (const auto& arch : drawn->archetypes()) {
                bool has_origin = false;
                for (const auto& col : arch->columns()) if (col.type == origin_cid) { has_origin = true; break; }
                if (!has_origin || arch->chunk_count() == 0 || arch->chunk_rows(0) == 0) continue;
                const ecs::Entity oe = arch->entity_at(0, 0);
                if (const scene::SceneOrigin* so = drawn->get<scene::SceneOrigin>(oe)) {
                    a.world.floating_origin_ecef = {so->ecef.x, so->ecef.y, so->ecef.z};
                    break;
                }
            }
        }
        a.world.streamed_world = options.stream_world;
        if (client_stream && client_stream->index() != nullptr && client_stream->residency() != nullptr)
            a.world.active_chunks = annotate::collect_active_chunks(*client_stream->index(), *client_stream->residency());

        a.environment.engine_version = std::string(core::version_string());
        a.environment.engine_commit = std::string(core::build_commit());
        a.environment.project_commit = embedded ? annotate::read_project_git_commit(project.folder()) : options.project_commit;
        a.environment.project_dirty = options.project_dirty;
        a.environment.game_build = core::game_identity().build;
        a.environment.profile = options.profile;
        a.environment.quality_tier = quality_tier;
        a.environment.backend = report.backend;
        a.environment.frame = report.frames;
        a.environment.sim_step = sim != nullptr ? drawn_simulation()->step() : 0;

        a.telemetry = tel;
        if (annotate::DiagnosticsRing* ring = annotate::active_diagnostics_ring())
            a.telemetry.diagnostics = ring->snapshot();
    }

    static void annotate_camera(const annotate::CameraPose& from, renderer::Camera& camera, renderer::Mat4& place) {
        const std::array<float, 3>&f = from.forward, &u = from.up;
        const float right[3] = {f[1] * u[2] - f[2] * u[1], f[2] * u[0] - f[0] * u[2], f[0] * u[1] - f[1] * u[0]};
        for (std::size_t i = 0; i < 3; ++i) {
            place.m[i] = right[i];
            place.m[4 + i] = u[i];
            place.m[8 + i] = -f[i];
            place.m[12 + i] = from.eye[i];
        }
        camera.fov = from.vfov;
        camera.near_plane = from.near_plane;
        camera.far_plane = from.far_plane;
        camera.orthographic = from.orthographic;
        camera.ortho_size = from.ortho_size;
    }
    // A pixel of the picture `of` was taken with. `moved`: the game went on since, so the ray starts at the picture's camera and no panel is asked.
    void annotate_pick_at(const annotate::Annotation& of, bool moved, float px, float py, std::optional<annotate::Pick3D>& p3d, std::optional<annotate::PickUI>& pui) {
        p3d.reset();
        pui.reset();
        ecs::World* drawn = current_presented_world();
        if (drawn != nullptr && (annotate_scene(scripting::bindings::loaded_scenes(*drawn)) != of.world.scene || options.stream_world != of.world.streamed_world)) return;
        if (drawn != nullptr) {
            std::vector<renderer::CameraEntry> cams = renderer::cameras_in_render_order(*drawn);
            for (auto it = cams.rbegin(); it != cams.rend(); ++it) {
                if (it->camera.target_texture.id != 0) continue;
                if (const auto* grid = drawn->get_read<scene::Camera2D>(it->entity)) (void)renderer::fit_camera_2d(*grid, width, height, it->camera, it->world);
                annotate::Pick3DContext pctx;
                const std::shared_ptr<const assets::Manifest> pick_manifest = own_assets ? own_assets->manifest_snapshot() : nullptr;
                pctx.world = drawn;
                pctx.renderer = renderer.get();
                pctx.stream_index = client_stream ? client_stream->index() : nullptr;
                pctx.stream_residency = client_stream ? client_stream->residency() : nullptr;
                pctx.manifest = pick_manifest.get();
                pctx.assets_db = own_assets.get();
                pctx.project_folder = project.folder();
                pctx.active_scene_name = of.world.scene;
                renderer::Camera camera = it->camera;
                renderer::Mat4 place = it->world;
                if (moved) annotate_camera(of.camera, camera, place);
                pctx.ray = renderer::screen_point_to_ray(camera, place, of.image.width, of.image.height, {px + 0.5f, py + 0.5f});
                pctx.far_plane = camera.far_plane;
                annotate::Pick3D hit;
                if (annotate::pick_3d(pctx, hit)) p3d = std::move(hit);
                break;
            }
        }
        if (moved || of.image.width == 0 || of.image.height == 0) return;
        const float sx = static_cast<float>(width) / static_cast<float>(of.image.width), sy = static_cast<float>(height) / static_cast<float>(of.image.height);
        scripting::bindings::UiPickInfo ui_info;
        if (scripting::bindings::pick_screen_ui(px * sx, py * sy, ui_info)) pui = annotate::pick_ui_from_binding(ui_info);
    }

    // Writes the package and gives `draft` its name; false with `error` when nothing was written.
    bool annotate_finish_save(const annotate::OverlaySaveRequest& req, const std::vector<std::uint8_t>& raw_rgba, annotate::Annotation& draft,
                              const std::shared_ptr<const annotate::ClipFrames>& clip, std::string& error) {
        if (!annotate::valid_category(draft.category)) draft.category = "look";
        std::vector<std::uint8_t> ann_rgba;
        annotate::composite_rgba8(raw_rgba, draft.image.width, draft.image.height, draft.image.dpi_scale, draft.strokes, draft.pins, ann_rgba);
        assets::Image raw_img;
        raw_img.width = draft.image.width;
        raw_img.height = draft.image.height;
        raw_img.format = assets::PixelFormat::RGBA8;
        raw_img.pixels = raw_rgba;
        assets::Image ann_img;
        ann_img.width = draft.image.width;
        ann_img.height = draft.image.height;
        ann_img.format = assets::PixelFormat::RGBA8;
        ann_img.pixels = ann_rgba;
        const std::vector<std::uint8_t> raw_png = assets::encode_png(raw_img);
        const std::vector<std::uint8_t> ann_png = assets::encode_png(ann_img);

        const std::string root = annotate_root_dir();
        std::string pkg_dir, err;
        const bool in_project = root == annotate::project_root(project.folder());
        std::vector<std::uint8_t> movie;
        if (req.include_clip) {
            std::string path;
            {
                capture::RecorderLock l;
                if (l.recorder.state() != capture::State::Idle) path = l.recorder.path();
            }
            if (!path.empty()) {
                close_recording();
                if (reap_finishing(true) == capture::Status::Ok && !platform::read_file(path, movie)) movie.clear();
            }
        }
        if (movie.empty() && clip) movie = annotate::clip_movie(*clip);
        if ((in_project && !platform::confinement_admits_write(platform::join(root, "inbox"), err)) ||
            !annotate::write_annotation(root, draft, raw_png, ann_png, pkg_dir, err, movie)) {
            core::emit(core::Severity::Error, "annotate", "failed to save annotation: " + err);
            annotate::post_service_event(JAGE_ANNOTATE_EVENT_FAILED, draft.id, err);
            error = err;
            return false;
        }
        if (req.share) {
            char utc[21];
            platform::format_utc(platform::wall_ns(), utc);
            if ((in_project && !platform::confinement_admits_write(platform::join(root, "latest.json"), err)) || !annotate::write_latest(root, draft, utc, err))
                core::emit(core::Severity::Warning, "annotate", "failed to update latest.json: " + err);
            platform::set_clipboard_text(pkg_dir);
        }
        core::emit(core::Severity::Info, "annotate", "saved " + draft.id + " to " + pkg_dir);
        annotate::post_service_event(JAGE_ANNOTATE_EVENT_SAVED, pkg_dir);
        if (on_annotate_saved) on_annotate_saved(pkg_dir);
        return true;
    }

    void annotate_open_overlay() {
        if (!annotate_overlay || annotate_overlay->open() || !device) return;
        if (sim != nullptr) sim->set_hold(true);
        if (audio_attached) {
            annotate_prev_audio_paused = audio::engine().paused();
            audio::engine().set_paused(true);
        }
        annotate_was_recording = false;
        {
            capture::RecorderLock l;
            if (l.recorder.state() != capture::State::Idle) {
                annotate_was_recording = true;
                l.recorder.pause(capture_clock());
            }
        }
        if (standalone) scripting::bindings::hold_cursor(true);
        annotate::OverlayCallbacks cbs;
        annotate_moved = annotate_overlay->has_draft();
        cbs.pick_at = [this](float px, float py, std::optional<annotate::Pick3D>& p3d, std::optional<annotate::PickUI>& pui) {
            annotate_pick_at(annotate_overlay->draft().info, annotate_moved, px, py, p3d, pui);
        };
        if (standalone || embedded) platform::backend::begin_modal_input();
        if (annotate_clips) annotate_clips->pause(capture_clock());
        if (annotate_moved) { annotate_overlay->reopen(annotate_was_recording, std::move(cbs)); return; }

        const auto clip = annotate_clips ? annotate_clips->snapshot(capture_clock()) : nullptr;
        std::vector<std::uint8_t> raw_rgba;
        annotate::Telemetry tel;
        if (!annotate_capture_held_frame(raw_rgba, tel)) {
            if (standalone || embedded) platform::backend::end_modal_input();
            if (annotate_clips) annotate_clips->resume(capture_clock());
            if (sim != nullptr) sim->set_hold(false);
            if (audio_attached) audio::engine().set_paused(annotate_prev_audio_paused);
            if (standalone) scripting::bindings::hold_cursor(false);
            annotate::post_service_event(JAGE_ANNOTATE_EVENT_FAILED, "", "failed to capture frame");
            return;
        }
        annotate::Draft fresh;
        fresh.clip = clip;
        annotate_snapshot_metadata(fresh.info, tel, options.fixed_hz == 0);
        fresh.picture = std::make_shared<const std::vector<std::uint8_t>>(std::move(raw_rgba));
        annotate_overlay->open_overlay(std::move(fresh), annotate_was_recording, std::move(cbs));
        if (annotate::DraftCopy* copy = annotate_draft_copy()) copy->look();
    }

    void annotate_close_overlay() {
        if (!annotate_overlay || !annotate_overlay->open()) return;
        annotate_overlay->close_overlay();
        if (annotate_clips) annotate_clips->resume(capture_clock());
        if (standalone || embedded) platform::backend::end_modal_input();
        if (standalone) platform::set_cursor_shape(window, platform::CursorShape::Arrow);
        if (audio_attached) audio::engine().set_paused(annotate_prev_audio_paused);
        {
            capture::RecorderLock l;
            if (l.recorder.state() == capture::State::Paused) l.recorder.resume(capture_clock());
        }
        if (standalone) scripting::bindings::hold_cursor(false);
        if (sim != nullptr) sim->set_hold(false);
    }

    void annotate_process_programmatic_capture(const annotate::CaptureRequest& req) {
        if (!device) {
            annotate::post_service_event(JAGE_ANNOTATE_EVENT_FAILED, "", "no graphics device");
            return;
        }
        const auto clip = annotate_clips ? annotate_clips->snapshot(capture_clock()) : nullptr;
        std::vector<std::uint8_t> raw_rgba;
        annotate::Telemetry tel;
        if (!annotate_capture_held_frame(raw_rgba, tel)) {
            annotate::post_service_event(JAGE_ANNOTATE_EVENT_FAILED, "", "failed to capture frame");
            return;
        }
        annotate::Annotation made;
        annotate_snapshot_metadata(made, tel, options.fixed_hz == 0);
        annotate::OverlaySaveRequest save;
        save.share = req.share;
        made.category = req.category;
        made.summary = req.summary;
        made.strokes = req.strokes;
        made.pins = req.pins;
        for (annotate::Pin& p : made.pins) {
            p.pixel = {
                core::saturate_cast<std::int32_t>(p.position[0] * static_cast<float>(width)),
                core::saturate_cast<std::int32_t>(p.position[1] * static_cast<float>(height)),
            };
            annotate_pick_at(made, false, static_cast<float>(p.pixel[0]), static_cast<float>(p.pixel[1]), p.pick_3d, p.pick_ui);
        }
        for (annotate::Stroke& s : made.strokes) {
            if (s.kind == "arrow")
                annotate_pick_at(made, false, s.from[0] * static_cast<float>(width), s.from[1] * static_cast<float>(height), s.pick_3d, s.pick_ui);
        }
        std::string error;
        (void)annotate_finish_save(save, raw_rgba, made, clip, error);
    }
#endif

    // One standalone frame.
    // A lost graphics device ends the run before the frame that would draw on it.
    bool device_lost() {
        if (!report.device_lost.empty()) return true;
        if (device == nullptr) return false;
        report.device_lost = device->lost_reason();
        if (report.device_lost.empty()) return false;
        report.exit_code = 3;
        fail_captures_and_release_buffers("graphics device lost: " + report.device_lost);
        return true;
    }
    void reset_frame_waits() {
        frame_gate_wait_ns = 0;
        drawable_wait_ns = 0;
        serial_present_wait_ns = 0;
        if (!options.frame_times.empty()) {
            csv_render_wait_ns.store(0, std::memory_order_relaxed);
            csv_open_ns.store(0, std::memory_order_relaxed);
        }
    }

    void end_flight() {
        hardware_flight.reset();
        if (world->alive(hardware_source)) world->destroy(hardware_source);
        hardware_source = {};
        if (!options.hardware_test) {
            gpu_frame_requested = options.gpu_frame_times || !options.pass_times.empty() || !options.zones.empty();
            scripting::bindings::set_gpu_timing_forced(gpu_frame_requested);
        }
    }

    bool hardware_error(std::string message) {
        if (hardware_flight) {
            end_flight();
            if (!options.hardware_test) request_change(hardware_original);
        }
        if (options.hardware_test) {
            report.failure = std::move(message);
            report.exit_code = 3;
            return false;
        }
        hardware_menu->show(std::move(message), true);
        return true;
    }

    bool start_flight() {
        auto flight = std::make_unique<hardware::Flight>();
        std::string error;
        ecs::World* drawn = current_presented_world();
        if (!drawn) return hardware_error("Hardware test needs a presented world");
        hardware_world = drawn->id();
        hardware_scene = scripting::api().scene_active(scripting::handle(*drawn));
        if (!flight->start(*drawn, hardware_scene, quality->tiers(), project.settings(), error)) return hardware_error(std::move(error));
        hardware_original = quality_tier;
        hardware_flight = std::move(flight);
        if (client_stream) {
            hardware_source = world->create<scene::LocalToWorld, streaming::StreamingSource>();
            if (!world->alive(hardware_source) || !world->set(hardware_source, client_streaming_source_defaults(project, options.profile)))
                return hardware_error("Hardware test could not attach the streaming source");
        }
        gpu_frame_requested = true;
        scripting::bindings::set_gpu_timing_forced(true);
        if (hardware_menu) hardware_menu->visible = false;
        if (quality_tier != hardware_flight->target()) request_change(hardware_flight->target());
        return true;
    }

    bool finish_flight() {
        double startup_ms = 0;
        for (const StartupEvent& e : startup::events()) if (e.name == "first_game_frame") startup_ms = static_cast<double>(e.ns) / 1e6;
        const auto period = window ? platform::display_period_ns(window) : 0;
        Value result = hardware_flight->result(device->capabilities(), width, height, period > 0 ? 1e9 / static_cast<double>(period) : 0, startup_ms);
        const std::string& advised = result.find("recommended")->as_string();
        const auto path = platform::join(platform::persistent_data_path(), "hardware-test.json");
        if (!platform::write_text(path, core::json::write(result))) return hardware_error("Could not save hardware-test.json");
        if (!quality->save_recommendation(advised)) return hardware_error("Could not save the recommended tier in graphics.json");
        end_flight();
        const std::string url = hardware::endpoint(project.settings());
        if (options.hardware_test) {
            if (options.hardware_test_consent && !url.empty() && !hardware::send(project.settings(), result))
                core::emit(core::Severity::Warning, "player", "Hardware test upload failed. The result is saved locally.");
        } else {
            if (quality_tier != advised) request_change(advised);
            hardware_menu->show("Recommended tier: " + advised + ". Saved on this device.", true, options.input.empty() ? url : "");
        }
        report.hardware_test = std::move(result);
        return !options.hardware_test;
    }

    bool scene_loaded() {
        return (!client_stream || client_stream->settled()) && assets_pending() == 0 && impostor_work().left == 0 && prefabs_pending() == 0 && !scripting::bindings::loading_screen_wanted() && !scripting::bindings::cover_active() &&
               renderer->stats().store_waiting == 0 && renderer->levels_left() == 0;
    }

    [[nodiscard]] std::uint64_t picture_pixels() const { return static_cast<std::uint64_t>(width) * height; }

    // A person's run on a desktop system where nobody chose the tier: on this machine's first start, and when the picture has grown by more than a
    // quarter since (manual 26, "The first start's tier").
    [[nodiscard]] bool first_start_due() const {
        const bool persons = detail::watched(options) && !platform::batch_mode();
        if (!hardware_settings.auto_tier || first_start || !standalone || !(persons || options.auto_tier) || options.hardware_test || !options.change_tiers.empty() || !quality->tier_is_default() ||
            (!options.family.empty() && options.family != "desktop") || (first_start_pixels != 0 && picture_pixels() * 4 <= first_start_pixels * 5)) return false;
        const renderer::QualitySettings::Advice& known = quality->advice();
        return known.tier.empty() || known.lowered_ms > 0 || (known.pixels != 0 && picture_pixels() * 4 > known.pixels * 5);
    }

    [[nodiscard]] std::unique_ptr<hardware::FirstStart> first_start_from(const std::string& from, double at) const {
        std::vector<hardware::FirstStart::Choice> tiers;
        for (const std::string& t : quality->tiers())
            if (quality->tier_is_free() || t == from) tiers.push_back(quality->tier_picture(t));
        return std::make_unique<hardware::FirstStart>(std::move(tiers), hardware::FirstStart::Choice{from, at}, hardware_settings.budget_ms());
    }

    void begin_first_start() {
        if (!first_start_due()) return;
        first_start_pixels = picture_pixels();
        if (detail::graphics_file(options, bench != nullptr).empty()) return;
        using Size = renderer::QualitySettings::Advice::Size;
        const renderer::QualitySettings::Advice& known = quality->advice();
        first_start_began = known;
        if (first_start_lowered && known.size == Size::Computed) first_start_began.size = Size::Shown;  // this run computed it for the next one
        // a computed size was never drawn, so it is measured and not compared
        const bool drawn = known.size != Size::Computed && known.pixels != 0 && picture_pixels() * 4 <= known.pixels * 5;
        first_start_before = drawn ? known.lowered_ms : 0;
        auto check = first_start_from(quality_tier, renderer::QualitySettings::picture_scale(quality->active().settings));
        if (first_start_before > 0 || check->possible()) {
            first_start = std::move(check);
            first_start_version = quality->generation();
            report.first_start = Value();
            scripting::bindings::set_first_start(R"({"ended":false})");
        }
    }

    void report_first_start(const std::string& tier, double fraction, double next_scale, bool lowered) {
        report.first_start = Value(core::json::Object{{"tier", Value(tier)}, {"render_scale", Value(fraction)}, {"width", Value(static_cast<std::int64_t>(width))}, {"height", Value(static_cast<std::int64_t>(height))},
                                          {"started_gpu_ms", Value(first_start->first_ms())}, {"gpu_ms", Value(first_start->last_ms())}, {"lowered", Value(lowered)},
                                          {"next_render_scale", Value(next_scale)}});
    }

    void end_first_start() {
        Value result = report.first_start.is_null() ? Value(core::json::Object{}) : report.first_start;
        result.set("ended", true);
        scripting::bindings::set_first_start(core::json::write_line(result));
        first_start.reset();
        gpu_frame_requested = options.gpu_frame_times || !options.pass_times.empty() || !options.zones.empty();
        scripting::bindings::set_gpu_timing_forced(gpu_frame_requested);
    }

    // Whether nothing was made, loaded or baked for the last frame and the window stood, so its time says what a frame costs on this machine.
    bool calm_frame() {
        const auto& drawn = renderer->stats();
        const bool bakes = drawn.environment_bake_passes != 0 || drawn.environment_bake_left != 0 || drawn.basemap_bakes != 0 || drawn.probe_faces != 0 || drawn.probe_blits != 0 || drawn.sky_map_baked;
        const r::LazyWork work = program_work();
        const FrameState now{r::compiled_objects(), work.asked, work.unfinished, renderer->texture_uploads_requested(), width, height};
        const bool calm = !hidden && !bakes && frame_state == now;
        frame_state = now;
        return calm;
    }

    void first_start_frame() {
        using Step = hardware::FirstStart::Step;
        if (!quality->tier_is_default() || hardware_flight) return end_first_start();  // the person or the game chose meanwhile
        if (!quality_change.pending() && first_start_version != quality->generation()) {
            first_start_version = quality->generation();
            const double fraction = renderer::QualitySettings::picture_scale(quality->active().settings);
            if (!first_start->matches(quality->tier_picture(quality_tier), fraction)) {
                first_start_before = 0;
                first_start = first_start_from(quality_tier, fraction);
            }
        }
        const auto choice = [&] {
            const auto c = first_start->choice();
            return renderer::QualitySettings::Advice{c.tier, first_start->scaled() ? c.scale : 0.0, picture_pixels()};
        };
        // what the frames from here on draw with, and no time says yet whether it fits
        const auto meanwhile = [&](const std::string& tier, double drawn_at) {
            return renderer::QualitySettings::Advice{tier, drawn_at, picture_pixels(), first_start->last_ms(), renderer::QualitySettings::Advice::Size::Computed};
        };
        const Step step = first_start->next(graph->frame_data(), !quality_change.pending(), scene_loaded(), calm_frame());
        if (first_start_before > 0 && step != Step::Measure) {
            if (!first_start->recovered(std::exchange(first_start_before, 0))) {
                if (first_start->last_ms() > 0) {
                    const double fraction = renderer::QualitySettings::picture_scale(quality->active().settings);
                    report_first_start(quality_tier, fraction, fraction, false);
                }
                return end_first_start();
            }
            // something else held this machine back then: it is measured again from the game's own quality
            quality->advise_meanwhile(meanwhile(quality->project_tier(), 0));
            request_change(quality->project_tier());
            first_start = first_start_from(quality->project_tier(), quality->tier_scale(quality->project_tier()));
            return;
        }
        switch (step) {
            case Step::Measure: return;
            case Step::Lower:
                quality->advise_meanwhile(meanwhile(choice().tier, choice().render_scale));
                request_change(first_start->choice().tier);
                return;
            case Step::Unknown:
                if (first_start->blind()) {
                    quality->advise(choice());  // no later start asks again
                    if (!quality->save()) core::emit(core::Severity::Warning, "player", quality->refusal());
                }
                return end_first_start();
            case Step::Done: break;
        }
        renderer::QualitySettings::Advice advice = hardware::advice_after(*first_start, first_start_began, quality->project_tier(), picture_pixels(), first_start_lowered);
        const auto shown = first_start->choice();
        const bool lowered = first_start->lowered();
        first_start_lowered = first_start_lowered || lowered;
        const double next_scale = advice.render_scale > 0 ? advice.render_scale : first_start->own_scale();
        report_first_start(shown.tier, shown.scale, next_scale, lowered);
        // the picture that runs keeps its size: a larger one that fits is the next start's
        quality->advise(std::move(advice), first_start->scaled() ? shown.scale : 0.0);
        if (!quality->save()) core::emit(core::Severity::Warning, "player", quality->refusal());
        if (lowered) {
            char text[320];
            std::snprintf(text, sizeof(text), "%s draws a picture of %u x %u in %.0f ms, too slow for this game: it runs at the quality tier %s with %.0f %% of that size here, %.0f ms; --tier or the game's settings choose another",
                          device->capabilities().device_name.c_str(), width, height, first_start->first_ms(), shown.tier.c_str(), shown.scale * 100, first_start->last_ms());
            core::emit(core::Severity::Info, "player", text);
        }
        end_first_start();
    }

    bool hardware_frame(std::span<const platform::Event> events, std::int64_t now) {
        using Action = hardware::Menu::Action;
        if (hardware_flight) {
            if (!options.hardware_test && platform::key_pressed(platform::Key::Escape)) return hardware_error("Hardware test cancelled");
            ecs::World* drawn = current_presented_world();
            if (!drawn || drawn->id() != hardware_world || scripting::api().scene_active(scripting::handle(*drawn)) != hardware_scene)
                return hardware_error("Hardware test interrupted by a scene change");
            const auto& data = graph->frame_data();
            const bool active = !quality_change.pending() && quality_tier == hardware_flight->target();
            // without a list made ahead a station stands once the programs of its picture are made
            const r::LazyWork programs = makes_only_drawn() ? program_work() : r::LazyWork{};
            const bool loaded = scene_loaded() && programs.unfinished == 0;
            const std::string previous = hardware_flight->target();
            std::string error;
            // a station whose impostors are still made is waited for while they get on
            const renderer::ImpostorWork impostors = impostor_work();
            if (!hardware_flight->next(now, data, active, loaded, error, impostors.steps + impostors.bound + (programs.asked - programs.unfinished)))
                return hardware_error(std::move(error));
            if (hardware_flight->complete()) return finish_flight();
            if (previous != hardware_flight->target()) request_change(hardware_flight->target());
        } else if (options.hardware_test) {
            return start_flight();
        } else if (hardware_menu && hardware_menu->visible) {
            switch (hardware_menu->input(events)) {
                case Action::Start: return start_flight();
                case Action::Close: hardware_menu->visible = false; break;
                case Action::Share: {
                    const bool sent = options.input.empty() && hardware::send(project.settings(), report.hardware_test);
                    hardware_menu->show(sent ? "Result sent." : "Upload failed. Your local result is saved.", true);
                    break;
                }
                case Action::None: break;
            }
        } else if (platform::key_pressed(platform::Key::F8) && !detail::graphics_file(options, bench != nullptr).empty()) {
            ecs::World* drawn = current_presented_world();
            if (drawn == nullptr) return true;
            ecs::Query stations(*drawn, ecs::QueryDesc{{ecs::type_id<spline::JageHardwareStation>()}, {}, {}, {}, false});
            if (stations.chunks().empty()) return true;
            if (!hardware_menu) hardware_menu = std::make_unique<hardware::Menu>();
            hardware_menu->show("Fly the route at every quality tier and save the recommendation. Esc cancels.", false);
        }
        return true;
    }

    double fatal_elapsed = 0;
    std::uint64_t notice_document = 0;
    bool notice_done = false, notice_fatal = false, fatal_explained = false;

    bool show_notice(std::string_view text, bool fatal) {
        const auto lock = scripting::bindings::lock_services();
        const auto& api = scripting::api();
        const auto id = api.ui_document_create(0, 0);
        if (!id) return false;
        constexpr std::string_view panel = R"(<UI>
<VisualElement style="flex-grow: 1; background-color: #121b29; justify-content: center; padding: 32px">
<Label name="notice" style="white-space: normal; font-size: 19px; color: #ffffff"/>
<Button name="ok" text="OK" style="height: 48px; margin-top: 20px; font-size: 22px"/>
</VisualElement></UI>)";
        auto* doc = scripting::bindings::ui_document(id);
        if (!doc || !api.ui_document_load(id, panel.data(), static_cast<std::uint32_t>(panel.size()))) {
            api.ui_document_destroy(id);
            return false;
        }
        JageUiPanel settings_panel{};
        settings_panel.scale_with_screen = JAGE_UI_SCALE_WITH_SCREEN_SHRINK;
        settings_panel.reference_width = 800;
        settings_panel.reference_height = 640;
        api.ui_document_set_panel(id, &settings_panel);
        (void)api.ui_document_sorting_order(id, 32000, 1);
        doc->set_modal(true);
        doc->set_name(fatal ? "jage-fatal-dialog" : "jage-previous-session");
        doc->find("notice")->set_text(text);
        auto* ok = doc->find("ok");
        ok->on_click = [this](ui::Element&) { notice_done = true; };
        doc->focus(ok);
        notice_document = id;
        notice_fatal = fatal;
        notice_done = false;
        return true;
    }

    bool notice_frame(std::span<const platform::Event> events, std::int64_t now) {
        if (!standalone || options.server || hidden) return false;
        if (!options.simulate_fatal.empty() && !fatal_explained) {
            fatal_elapsed += options.fixed_hz ? 1.0 / options.fixed_hz : static_cast<double>(now - last_frame_ns) / 1e9;
            if (fatal_elapsed >= options.simulate_fatal_after) (void)request_fatal(options.simulate_fatal);
        }
        const auto failure = pending_fatal();
        if (failure.code >= 0 && !fatal_explained) {
            fatal_explained = true;
            if (notice_document) scripting::api().ui_document_destroy(std::exchange(notice_document, 0));
            const bool dialog = failure.code && !options.headless && device && show_notice(failure.text, true);
            explain(failure, !dialog && detail::watched(options));
            if (!dialog) scripting::bindings::request_quit(scripting::bindings::QuitReason::Code, failure.code, false);
        } else if (!notice_document && !fatal_explained && options.window && !options.headless) {
            const auto previous = previous_notice();
            if (!previous.empty()) {
                dismiss_previous();
                if (show_notice(previous, false)) startup::mark("previous_notice");
                else if (fatal_box_allowed(detail::watched(options))) {
                    (void)platform::fatal_message_box(platform::application_name(), previous);
                    previous_notice_seen();
                }
            }
        }
        if (!notice_document) return false;
        for (const auto& event : events)
            if (event.type == platform::EventType::KeyDown && (event.key == platform::Key::Enter || event.key == platform::Key::KpEnter))
                notice_done = true;
        const auto pad = platform::active_gamepad();
        if (pad != platform::kNoGamepad && platform::gamepad_pressed(pad, platform::GamepadButton::A)) notice_done = true;
        if (notice_done || scripting::bindings::quit_pending()) {
            scripting::api().ui_document_destroy(std::exchange(notice_document, 0));
            if (!notice_fatal && notice_done) startup::mark("previous_notice_closed");
            if (notice_fatal) {
                if (options.window) halt_on_mobile();
                scripting::bindings::request_quit(scripting::bindings::QuitReason::Code, failure.code, false);
            }
            return false;
        }
        last_frame_ns = now;
        scripting::bindings::frame(0);
        present(0);
        if (!notice_fatal && !platform::batch_mode()) previous_notice_seen();
        if (!options.window || platform::batch_mode()) notice_done = true;
        return true;
    }

    void before_input(bool suspended, std::int64_t& frame_start) {
        const bool enabled = platform::late_input();
        if (!enabled && options.present_times.empty() && !input_picture) return;
        const int vsync = platform::vsync_count();
        const std::array<std::uint32_t, 4> size{width, height, report.render_width, report.render_height};
        const bool resized = std::exchange(input_size, size) != size;
        const bool clear = input_scene_changed.exchange(false, std::memory_order_relaxed) || resized || pending_width != 0 || frame_away_ns != 0;
        const bool live = (enabled || !options.present_times.empty()) && vsync > 0 && vsync_applied == vsync &&
                          rate_policy != detail::FrameRatePolicy::Adaptive && swapchain.valid() && !suspended && !minimized && focused &&
                          !unshown && !world_loading && !first_start && !(stage && stage->covering()) &&
                          !scripting::bindings::loading_for_input();
        const auto refresh = live ? platform::fixed_refresh_ns(window) : 0;
        if (clear || refresh <= 0) {
            if (input_picture) input_history.clear();
            input_picture.reset();
            return;
        }
        if (input_picture) input_history.pacer.main_work(input_picture->plan, last_work_ns);
        input_picture = input_history.begin(refresh, vsync, device->frames_in_flight());
        input_picture->plan = input_history.pacer.read(platform::monotonic_ns, [](std::int64_t ns) {
            JAGE_PROFILE_ZONE("Waiting for input time", "player");
            platform::sleep_ns(ns);
        }, enabled);
        frame_start = frame_input_ns = input_picture->plan.input_ns;
    }

    bool frame() {
        JAGE_PROFILE_ZONE("player.frame", "player");
        const core::FrameThread frames("the game's frame");
        const core::BlockingLoad waits(waits_for_loads() ? core::BlockingLoad::Why::FixedClockRun : core::BlockingLoad::Why::HeadlessCommand, frames_wait());
        if (options.server) telemetry::heartbeat();
        if constexpr (core::platform_descriptor::kName == "web") { if (device) device->poll_completions(); }
        frame_away_ns = 0;
        park_while_suspended();
        if (startup_state != State::Game) return startup_frame();
        if (options.census_forms_only) return false;  // what the materials ask for needs no frame
        if (options.shader_census && renderer && !census_read) renderer->set_content_forms(read_census());
        if (native_fault_frame != 0 && report.frames + 1 == native_fault_frame) platform::deliberate_native_fault();
        write_pending_shot();
        std::int64_t frame_start = platform::monotonic_ns();
        frame_input_ns = frame_start;
        reset_frame_waits();
        // until the splash lets the game show, its frames run without the window system's input
        const bool suspended = stage != nullptr && (hidden || ui_release_due || fade_held || stage->play_covering());
        const std::uint64_t pictures = hidden ? stage->pictures() : 0;
        if (standalone) platform::suspend_input(suspended);
        if (standalone) scripting::bindings::hold_cursor((hardware_menu && hardware_menu->visible) || (stage != nullptr && (hidden || stage->covering())));
        if (hidden) stage->set_paused(minimized);
        (void)begin_presented_frame();
        if (time_input) before_input(suspended, frame_start);
        apply_input(report.frames + 1);
        fit_shown_window();
        std::vector<platform::Event> events;
        // offscreen this only drains the input script's injected events into a new input frame
        (void)platform::poll_events(events);
        if (first_input_ns.load() < 0 && first_frame_marked.load() && !suspended) {
            // the first frame is out and this one takes the input
            startup::mark("input_handled");
            first_input_ns.store(platform::monotonic_ns());
            report.window_known = window != 0 && platform::window_state(window, report.window);
        }
        // without a window no window loop turns the main run loop that Apple's speech events arrive on
        if (window == 0 && platform::speech::speaking()) (void)platform::speech::wait(0);
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (annotate_overlay && !annotate_overlay->open()) {
            std::vector<platform::Event> pass_events;
            pass_events.reserve(events.size());
            for (const platform::Event& e : events) {
                if (annotate::hotkey_matches(annotate_hotkey, e)) annotate_pending_open = true;
                else pass_events.push_back(e);
            }
            for (const platform::Event& e : pass_events) if (!end_event(e)) handle_event(e);
            park_while_suspended();
            if (closed || device_lost()) return false;
            take_annotation_requests();
            if (annotate_is_open()) {
                last_frame_ns = frame_start;
                present(0.0f);
                return !closed && !device_lost() && (options.frames == 0 || report.frames < options.frames);
            }
        } else if (annotate_is_open()) {
            for (const platform::Event& e : events) {
                if (end_event(e)) continue;
                if (e.type == platform::EventType::WindowResize || e.type == platform::EventType::WindowDpiChanged) {
                    handle_event(e);
                    continue;
                }
                if (annotate::hotkey_matches(annotate_hotkey, e)) {
                    annotate_overlay->trigger_cancel();
                    continue;
                }
                annotate_overlay->handle_event(e);
            }
            park_while_suspended();
            if (closed || device_lost()) return false;
            annotate_take_action();
            if (!annotate_is_open()) events.clear();
            if (annotate_is_open()) {
                last_frame_ns = frame_start;
                present(0.0f);
                return !closed && !device_lost() && (options.frames == 0 || report.frames < options.frames);
            }
        } else {
            for (const platform::Event& e : events) if (!end_event(e)) handle_event(e);
            park_while_suspended();
            if (closed || device_lost()) return false;
        }
#else
        for (const platform::Event& e : events) if (!end_event(e)) handle_event(e);
        park_while_suspended();
        if (closed || device_lost()) return false;
#endif
        if (notice_frame(events, frame_start)) {
            if (notice_fatal && notice_done) core::emit(core::Severity::Info, "player", "jage-fatal-dialog presented offscreen");
            return !closed && !device_lost();
        }
        // the frame starts after the time away, which left the clocks
        if (frame_away_ns != 0) { frame_start = frame_input_ns = platform::monotonic_ns(); reset_frame_waits(); }
        // what the binds verified goes into the project's index once, off the frame (manual 10, "Textures at bind")
        if (!settle_queued && first_frame_marked.load() && assets_bound_by_host && own_assets != nullptr && jobs::started()) {
            settle_queued = true;
            settle_done = std::make_unique<jobs::Counter>();
            assets::Database* db = own_assets.get();
            jobs::run(jobs::JobDesc{.name = "settle-index", .subsystem = "assets", .fn = [db] { (void)db->save_settled(); }, .signal = settle_done.get(), .background = true});
        }
        note_window_state(false);
        scripting::bindings::bind_window(window, width, height, scale);
        scripting::bindings::set_focus(focused, settings.run_in_background);
        account_frame(frame_start - last_frame_ns);
        account_start(frame_start - last_frame_ns);
        account_play(frame_start - last_frame_ns);
        if (world_loading && loading_seen) loading_longest_ns = std::max(loading_longest_ns, frame_start - last_frame_ns);
        if (const std::int64_t recorded = render_thread.take_longest_ns(); world_loading && loading_seen) loading_render_longest_ns = std::max(loading_render_longest_ns, recorded);
        loading_seen = world_loading;
        // the game's first hidden steps come one a frame and unpaced: on the wall clock they would take 10 / hz seconds
        feeding = hidden && !prepared && !hold_was && !world_loading && options.fixed_hz == 0 && steps_hidden < kSettleSteps;
        const std::int64_t step_ns = feeding ? (1'000'000'000LL + sim->clock().base_hz - 1) / sim->clock().base_hz : 0;
        std::int64_t real = options.fixed_hz != 0 ? sim::nth_frame_ns(++fixed_frames, options.fixed_hz) : feeding ? step_ns : frame_start - last_frame_ns;
        const std::int64_t measured = real;
        if (options.fixed_hz == 0 && !feeding) {
            // the frame before waited at the platform's pace: a display tick, so the time counts in whole display periods
            const std::int64_t period = wait_until_ns < 0 ? platform::display_period_ns(window) : 0;
            real = period > 0 ? detail::snap_frame_time(real, period, snap_remainder_ns) : real + std::exchange(snap_remainder_ns, 0);
            if (period > 0) paced_period_ns = period;
            if (period > 0 && !adaptive.half()) full_period_ns = period;
            // the adaptive policy decides at this frame boundary: pace_frame and the swapchain take the new count from this frame on
            if (rate_policy == detail::FrameRatePolicy::Adaptive && period > 0 && full_period_ns > 0 && focused && !minimized &&
                adaptive.feed(report.frames + 1, frame_start - start_ns, measured, last_work_ns, full_period_ns))
                platform::set_vsync_count(adaptive.half() ? 2 * base_vsync : base_vsync);
        }
        last_frame_ns = frame_start;
        last_real_ns = real;
        if (resume_frames > 0) {
            --resume_frames;
            report.resume_frame_ns = std::max(report.resume_frame_ns, real);
        }
        if (!real_seen || real < report.shortest_frame_ns) report.shortest_frame_ns = real;
        if (!real_seen) {
            first_frame_mono_ns = frame_start;
        } else {
            report.frame_real_ns += real;
            report.frame_span_ns = frame_start - first_frame_mono_ns;
        }
        real_seen = true;
        const float dt = options.fixed_hz != 0 ? static_cast<float>(1.0 / options.fixed_hz) : static_cast<float>(static_cast<double>(real) / 1e9);
        if (options.fixed_hz != 0) {
            host_clock_ns = host_clock_ns < 0 ? platform::monotonic_ns() : host_clock_ns + real;
            scripting::set_host_clock(host_clock_ns);
        }
        apply_cover_ranges();
        // focus loss pauses a game that does not run in the background (Unity's Application.runInBackground), its sound with it
        const bool focus_hold = !focused && !settings.run_in_background && options.fixed_hz == 0;
        const bool hold = options.recapture_mode || focus_hold;
        frame_inactive = !focused || minimized;
        inactive_untimed = inactive_untimed || frame_inactive;
        if (audio_attached) audio::engine().hold(audio::HoldReason::Focus, focus_hold);
        // overlapped: the render thread still recorded the frame before when the simulation began, and no script had to wait for it
        const bool recording = render_thread.busy();
        gate_waited.store(false, std::memory_order_relaxed);
        if (hardware_flight && client_stream && world->alive(hardware_source))
            (void)world->set(hardware_source, scene::LocalToWorld{hardware_flight->view().world});
        if (std::string fatal; client_stream && !stream_frame(report.frames + 1, fatal)) {
            core::emit(core::Severity::Error, "player", "streamed world: " + fatal);
            report.failure = "streamed world: " + fatal;
            report.exit_code = 3;
            return false;
        }
        free_closed_streams();
        if (client_stream) {
            bind_streamer();
            tell_world_loading();
            world_loading = !client_stream->started();
        }
        sim->set_hold(hold || programs_held || (client_stream && client_stream->holds_steps()));
        if (options.watch && options.manifest.empty() && !options.recapture_mode) watch_particle_assets();
        const std::int64_t sim_start = platform::monotonic_ns();
        {
            JAGE_PROFILE_ZONE("player.simulate", "player");
            game_frame.begin(options.recapture_mode ? nullptr : scripts.get(), sim);
            steps_untimed += sim->frame(real).steps;
            report.steps = sim->step();
        }
        const std::int64_t sim_end = platform::monotonic_ns();
        report.simulate_ns += sim_end - sim_start;
        // after the first frame (the game's Start has run): a game without a screen camera says so once
        if (!camera_checked && !world_loading && renderer) {
            camera_checked = true;
            if (renderer::screen_cameras(*world) == 0) core::emit(core::Severity::Warning, "player", renderer::no_screen_camera_message(options.scene.empty() ? "the boot scene" : "scene " + options.scene));
        }
        if (recording && !gate_waited.load(std::memory_order_relaxed)) ++report.overlapped;
        gate(true);
        if (device_lost()) { drop_frame(); return false; }
        gate_wait_ns = platform::monotonic_ns() - sim_end;
        report.wait_ns += gate_wait_ns;
        if (const vfx::System* fx = vfx::system_of(*world)) {
            const vfx::Stats& st = fx->stats();
            report.particles_peak = std::max<std::uint64_t>(report.particles_peak, static_cast<std::uint64_t>(st.particles) + st.graph_particles);
            report.gpu_particles_peak = std::max<std::uint64_t>(report.gpu_particles_peak, static_cast<std::uint64_t>(st.gpu_particles) + st.graph_gpu_particles);
            report.emitters_peak = std::max<std::uint64_t>(report.emitters_peak, static_cast<std::uint64_t>(st.emitters) + st.graph_systems);
            report.particles_emitted += static_cast<std::uint64_t>(st.emitted) + st.graph_spawned;
            report.graph_effects_peak = std::max<std::uint64_t>(report.graph_effects_peak, st.graph_effects);
            report.graph_systems_peak = std::max<std::uint64_t>(report.graph_systems_peak, st.graph_systems);
            report.graph_gpu_systems_peak = std::max<std::uint64_t>(report.graph_gpu_systems_peak, st.graph_gpu_systems);
            report.graph_particles_peak = std::max<std::uint64_t>(report.graph_particles_peak, st.graph_particles);
        }
        apply_quality();
        // a frame known to take a picture lays out and paints its UI, render-texture panels included, on the fixed path
        take_frame_record();
        frame_pictures_taken = true;
        std::optional<ui::PictureScope> picture;
        const auto ask = picture_ask();
        if (detail::picture_frame(ask)) picture.emplace();
        scripting::bindings::set_ui_picture_frame(picture.has_value());
        if (device && (options.fixed_hz != 0 || ask.capture || ask.screenshot_frame) && !device->takes_work()) {
            r::wait_for_pause(*device);  // the update draws panels into textures before present
            if (device_lost()) { drop_frame(); return false; }
        }
        if (!options.recapture_mode) game_frame.services(dt, static_cast<double>(dt));
        picture.reset();
        if (!options.ar_background.empty()) place_ar_marker();
        if (!options.ar_capture.empty()) start_ar_capture();
        if (!options.ar_markers.empty()) watch_ar_markers();
        if (!options.ar_route.empty()) watch_ar_route();
        composed_world_id = 0;
        audio::ListenerPose listener;
        if (auto* drawn = current_presented_world(); drawn && renderer) {
            compose_presented_world(drawn);
            const auto frame = scripting::bindings::presented_frame(*drawn);
            if (frame.view || camera_viewer) {
                auto camera = renderer->upcoming_camera(*drawn, frame_render_settings());
                const auto next_frame_settings = frame_render_settings();
                const auto view = frame.view ? frame.view(*drawn, camera, renderer::camera_aspect(camera.camera, next_frame_settings.width, next_frame_settings.height), true, false)
                                             : renderer::ViewOverride{};
                renderer::apply_view_2d(*drawn, camera, view);
                const auto position = camera.world.transform_point({0, 0, 0});
                if (camera.valid) {
                    animation::set_viewer(position);
                    report.camera = {static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)};
                }
                report.camera_known = camera.valid;
                report.camera_virtual = view.active;
                if (view.listener_camera) listener = {drawn, position, renderer::rotation_of(camera.world), view.cut};
                camera_viewer = view.active;
            }
        }
        if (audio_attached && !options.recapture_mode) {
            ecs::World* drawn = current_presented_world();
            compose_presented_world(drawn);
            sync_audio_world(drawn);
            const auto rate = tap_rate && tap_offline ? capture_rate_override() : 0;
            const auto hz = rate ? rate : options.fixed_hz;
            const double seconds = hz != 0 ? 1.0 / hz : static_cast<double>(real) / 1e9;
            audio::host_frame(seconds, listener.world ? &listener : nullptr);
        }
        int code = 0;
        // a termination signal ends the game like Application.Quit, before the frame end that raises Ending
        if (persist::exit_requested(code)) scripting::bindings::request_quit(scripting::bindings::QuitReason::Signal, code);
        if (settings.quit_on_system_failure && scripting::script_faults().count != 0) {
            if (standalone && !options.server && options.window && !options.headless) (void)request_fatal("unexpected:game system failure");
            else scripting::bindings::request_quit(scripting::bindings::QuitReason::Code, kFaultExitCode);
        }
        game_frame.end(options.recapture_mode ? nullptr : scripts.get(), dt);
        if (scripting::bindings::take_quit_refusal()) (void)platform::refuse_quit();
        if (scripting::bindings::quit_requested(code)) {
            report.exit_code = code;
            report.game_quit = true;
            // before the frame of --screenshot: the one the game ended in is the picture
            if (!options.screenshot.empty() && !device_lost()) { capture_requested = true; present(dt); take_splash_picture(); }
            return false;
        }
        if (standalone && device && !suspended && !held_start && !minimized && !options.recapture_mode &&
            (options.hardware_test || hardware_menu || platform::key_pressed(platform::Key::F8))) {
            if (!hardware_frame(events, frame_start)) { drop_frame(); return false; }
        }
        if (!first_start && first_start_due()) {
            begin_first_start();
            if (first_start) scripting::bindings::set_gpu_timing_forced(gpu_frame_requested = true);
        }
        if (first_start && !suspended && !held_start && !minimized) first_start_frame();
        else frame_state.reset();
        if (!options.screenshot.empty() && options.frames != 0 && !world_loading && report.frames + 1 == options.frames) capture_requested = true;
        if (!options.record.empty()) record_option();
        const std::uint64_t previous_frames = report.frames;
        drawable_wait_ns = 0;
        present(dt);
        if (!report.device_lost.empty()) return false;
        note_picture();
        const std::int64_t cpu_busy_ns = std::max<std::int64_t>(0, platform::monotonic_ns() - frame_start - frame_gate_wait_ns - drawable_wait_ns - serial_present_wait_ns);
        if (hardware_flight && report.frames != previous_frames) hardware_flight->submitted(frame_start, cpu_busy_ns);
        last_work_ns = cpu_busy_ns;
        scripting::bindings::set_frame_cpu_busy_ns(cpu_busy_ns);
        core::counter("cpu-busy-ns", "host", cpu_busy_ns);
        if (!first_shown && report.frames != previous_frames) {
            first_shown = true;
            at_first_shown = r::compile_stats();
        }
        if (pass_summary && report.frames != previous_frames) {
            detail::PassTimeSummary::Cpu c;
            c.frame_ns = platform::monotonic_ns() - frame_start - gate_wait_ns - drawable_wait_ns;
            c.drawable_ns = drawable_wait_ns;
            c.gate_ns = gate_wait_ns;
            if (renderer) {
                const renderer::RenderStats& st = renderer->stats();
                c.draws = static_cast<std::uint64_t>(st.draws) + st.shadow_draws;
                c.triangles = st.triangles + st.shadow_triangles;
                c.shadow_atlas = st.shadow_atlas;
            }
            pass_summary->add_cpu_frame(c, frame_inactive);
        }
        if (protocol.active()) {
            const ar::Session* session = ar::session_of(*world);
            const bool running = session != nullptr && session->state() == ar::SessionState::Running;
            protocol.frame(real, report.frames != previous_frames, running ? session->frame().thermal : ar::platform_thermal(),
                           running ? std::optional(session->frame().tracking) : std::nullopt);
        }
        // a fixed-rate run's splash shows one frame for each hidden one
        if (hidden && options.fixed_hz != 0) stage->tick(window != 0 ? &Impl::pump : nullptr, this);
        take_splash_picture();
        if (hidden && platform::monotonic_ns() - frame_start > report.hidden_longest_frame_ns) {
            report.hidden_longest_frame_ns = platform::monotonic_ns() - frame_start;
            report.hidden_longest_frame_pictures = stage->pictures() - pictures;
        }
        core::mark_frame();
        if (options.frames != 0 && report.frames >= options.frames) return false;
        // a fixed-rate run and --max-speed wait for nothing; otherwise Application.targetFrameRate paces a run with no window as it does a window with vsync off
        const bool unpaced = options.fixed_hz != 0 || options.max_speed;
        if (options.headless) {
            wait_until_ns = unpaced ? 0 : platform::target_frame_rate() > 0 ? -1 : frame_start + kServerFrameNs;
        } else if (minimized || hold || (unshown && options.fixed_hz == 0)) {
            wait_until_ns = platform::monotonic_ns() + 16'000'000;
        } else if (hidden && options.fixed_hz == 0 && !feeding) {
            wait_until_ns = next_hidden_frame(startup_state == State::Logos || hidden_built || (renderer && renderer->reflection_probes_go_on()), frame_start, stage->present_interval_ns());
            hidden_wait = wait_until_ns != 0;
        } else {
            wait_until_ns = unpaced ? 0 : -1;
        }
        return true;
    }

    void add_zones(std::uint64_t end) {
        zones_complete = zone_table.collect(zones_first, end, &cpu_table) && zones_complete;
    }

    // The app is in the system's background (iOS), where GPU work ends it: every submission of any thread (the loader's uploads, the splash,
    // the render thread) waits at the device's gate, and the loop parks here in every state; the time away is no play time.
    std::int64_t hold_in_background() {
        if (!platform::gpu_hold_requested()) return 0;
        static constexpr const char* kStates[] = {"start", "window", "loading", "loaded", "logos", "handover", "first frame", "game", "end"};
        const auto at = [this] {
            std::string s = std::string(kStates[static_cast<int>(startup_state)]) + ", frame " + std::to_string(report.frames) + ", GPU submissions " + std::to_string(platform::gpu_submissions());
            // the loader owns the device until the game's frames: its frame count is read in the game only
            if (startup_state == State::Game) s += ", step " + std::to_string(sim != nullptr ? sim->step() : 0) + ", device frame " + std::to_string(device ? device->frame_index() : 0);
            return s;
        };
        core::emit(core::Severity::Info, "player", "the frame loop holds in the background at " + at());
        std::int64_t held = 0;
        holding_in_background = true;
        while (platform::gpu_hold_requested()) {
            held += platform::hold_gpu_work();
            if (!platform::gpu_hold_requested() || startup_state != State::Game) continue;
            // woken while held: a memory warning's release needs no GPU; with a frame at the render thread's gate it waits for that frame
            std::vector<platform::Event> events;
            (void)platform::poll_events(events);
            for (const platform::Event& e : events) handle_event(e);
            if (!low_memory_pending) continue;
            if (render_thread.busy()) { core::emit(core::Severity::Info, "player", "the system is short of memory in the background: the release follows the frame the render thread holds"); continue; }
            const auto lock = scripting::bindings::lock_services();
            release_for_low_memory();
        }
        holding_in_background = false;
        last_frame_ns += held;
        start_ns += held;
        if (real_seen) report.background_held_ns += held;
        core::emit(core::Severity::Info, "player", "the frame loop goes on after " + std::to_string(held / 1'000'000) + " ms in the background at " + at());
        return held;
    }

    // --frame-summary: every client world's clock this frame (manual 27, "Frame summary of a client")
    static void add_client_clocks(detail::ClientClockSummary& clocks) {
        for (replication::Session* session : replication::sessions()) {
            const replication::ClientReplication* c = session != nullptr ? session->client() : nullptr;
            if (c == nullptr) continue;
            const replication::ClientStats& st = c->stats();
            detail::ClientClockSample x;
            x.synchronised = c->synchronised();
            x.locked = st.clock_locked;
            x.step_pairs = st.step_pairs;
            x.unlocked_frames = st.clock_unlocked_frames;
            x.placements = st.clock_placements;
            x.skipped_ticks = st.skipped_ticks;
            x.input_groups = st.command_groups;
            x.margin_ticks = st.clock_margin_ticks;
            x.lead_ticks = st.lead_ticks;
            x.command_slack = st.command_slack;
            clocks.add(c, session->name().empty() ? std::string_view("client") : std::string_view(session->name()), x);
        }
    }

    void report_bench_gpu(std::uint64_t frame_number) noexcept {
        const rg::FrameData& d = graph->frame_data();
        if (!bench_first_graph_set && frame_number == 0) {
            bench_first_graph_frame = d.frame;
            bench_first_graph_set = true;
        }
        if (!bench_first_graph_set || d.timed.empty() || d.timed_frame < bench_first_graph_frame || d.timed_frame == bench_last_timed_frame) return;
        bench_last_timed_frame = d.timed_frame;
        const std::uint64_t step_index = d.timed_frame - bench_first_graph_frame;
        for (const rg::PassTime& p : d.timed) bench->gpu_pass(step_index, p.name, p.gpu_ns);
    }

    void prepare_bench() {
        if (bench_prepared || (!bench_external && options.bench_record.empty())) return;
        bench_prepared = true;
        if (!bench_external) {
            core::BenchSetup setup;
            setup.case_name = options.bench_case.empty() ? std::string("player/play") : options.bench_case;
            setup.scene = "player/play";
            setup.subsystem = "player";
            setup.product = options.test_scene || settings.product.empty() ? std::string("engine") : settings.product;
            setup.machine = core::bench_machine_name("");
            setup.steps = static_cast<std::uint32_t>(options.frames - options.bench_warmup);
            setup.warmup = options.bench_warmup;
            setup.width = options.headless ? 0 : width;
            setup.height = options.headless ? 0 : height;
            setup.tier = options.headless ? std::string() : quality_tier;
            setup.parameters = {
                {"scene", options.test_scene ? std::string() : options.scene},
                {"input", bench_input_hash},
                {"fixed_hz", std::to_string(options.fixed_hz)},
                {"test_scene", options.test_scene ? "on" : "off"},
            };
            if (options.json && !options.pass_times.empty()) setup.parameters.emplace_back("view_work", options.opaque_overdraw ? "overdraw" : "on");
            setup.cpu_zones = true;
            setup.mark_frames = false;
            setup.thermal = &detail::player_thermal_state;
            owned_bench = std::make_unique<core::BenchSession>(setup);
            bench = owned_bench.get();
        } else {
            bench->set_mark_frames(false);
            bench->set_thermal_source(&detail::player_thermal_state);
            if (bench->setup().scene == "scene/ride") {
                bench->backend(r::backend_name(device->capabilities().backend), device->capabilities().device_name, device->capabilities().timestamps, core::BenchSession::Surface::Offscreen);
                bench->fixed_hz(60);
                bench->loaded();
                return;
            }
            if (!options.json || options.pass_times.empty()) bench->omit_parameter("view_work");
            bench->omit_parameter("project");
            bench->omit_parameter("assembly");
            bench->set_parameter("scene", options.test_scene ? "" : options.scene);
            bench->set_parameter("input", bench_input_hash);
            bench->set_parameter("fixed_hz", std::to_string(options.fixed_hz));
            bench->set_parameter("test_scene", options.test_scene ? "on" : "off");
            if (!options.test_scene && !settings.product.empty()) bench->set_product(settings.product);
        }
        if (options.headless || !device) {
            bench->backend("none", "", false, core::BenchSession::Surface::None);
        } else {
            const r::Capabilities& caps = device->capabilities();
            const auto surface = window != 0 ? core::BenchSession::Surface::Window : core::BenchSession::Surface::Offscreen;
            bench->backend(r::backend_name(caps.backend), caps.device_name, caps.timestamps, surface);
        }
        bench->fixed_hz(options.fixed_hz);
        if (bench_external) bench->loaded();
    }

    void report_bench_counters() noexcept {
        if (bench == nullptr) return;
        bench->counter("entities", static_cast<std::int64_t>(world != nullptr ? world->entity_count() : 0));
        if (renderer) {
            if (bench_plants) {
                const auto& counts = *bench_plants;
                for (std::size_t i = 0; i < counts.size(); ++i) {
                    const std::string prefix = "plant_shadow_" + std::to_string(i);
                    bench->counter(prefix + "_plants", static_cast<std::int64_t>(counts[i].plants));
                    bench->counter(prefix + "_triangles", static_cast<std::int64_t>(counts[i].triangles));
                    bench->counter(prefix + "_bytes", static_cast<std::int64_t>(counts[i].bytes));
                }
            }
            const renderer::RenderStats st = renderer->published_stats();
            bench->counter("draws", static_cast<std::int64_t>(st.draws));
            bench->counter("visible", static_cast<std::int64_t>(st.visible));
            bench->counter("extracted_instances", static_cast<std::int64_t>(st.instances));
            bench->counter("triangles", static_cast<std::int64_t>(st.triangles));
            bench->counter("camera_triangles_asked", static_cast<std::int64_t>(st.camera_triangles_asked));
            bench->counter("camera_triangles_drawn", static_cast<std::int64_t>(st.camera_triangles_drawn));
            bench->counter("shadow_triangles_asked", static_cast<std::int64_t>(st.shadow_triangles_asked));
            bench->counter("shadow_triangles_drawn", static_cast<std::int64_t>(st.shadow_triangles_drawn));
            bench->counter("triangle_excess", static_cast<std::int64_t>(st.triangle_excess));
            bench->counter("triangle_error_1024", static_cast<std::int64_t>(st.triangle_error * 1024));
            bench->counter("shadow_draws", static_cast<std::int64_t>(st.shadow_draws));
            bench->counter("shadow_triangles", static_cast<std::int64_t>(st.shadow_triangles));
            bench->counter("shadow_casters", static_cast<std::int64_t>(st.shadow_casters));
            bench->counter("occlusion_tested", static_cast<std::int64_t>(st.occlusion_tested));
            bench->counter("occlusion_culled", static_cast<std::int64_t>(st.occlusion_culled));
            bench->counter("occlusion_tested_triangles", static_cast<std::int64_t>(st.occlusion_tested_triangles));
            bench->counter("occlusion_culled_triangles", static_cast<std::int64_t>(st.occlusion_culled_triangles));
        }
    }

    void finish_bench() {
        if (bench == nullptr || !bench_prepared) return;
        // drain frames in flight so the last measured steps resolve their GPU timestamps
        if (device && graph && !options.headless) {
            if (frame_open) { device->end_frame(); frame_open = false; }
            device->wait_idle();
            if (device->capabilities().timestamps) {
                const std::uint32_t drain = std::max(1u, device->frames_in_flight());
                for (std::uint32_t d = 0; d < drain; ++d) {
                    device->begin_frame();
                    graph->begin();
                    rg::PassDesc drain_pass;
                    drain_pass.name = "bench-drain";
                    drain_pass.side_effects = true;
                    drain_pass.execute = [](rg::PassContext&) {};
                    (void)graph->add_pass(std::move(drain_pass));
                    if (graph->compile()) {
                        graph->execute();
                        report_bench_gpu(~std::uint64_t{0});
                    }
                    device->end_frame();
                }
                device->wait_idle();
            }
            const std::vector<r::MemoryUse> uses = r::merge_kinds(device->memory_by_name());
            if (!uses.empty()) {
                std::uint64_t total = 0;
                for (const r::MemoryUse& u : uses) total += u.bytes;
                bench->memory(total);
                const std::size_t top = std::min<std::size_t>(uses.size(), 10);
                for (std::size_t i = 0; i < top; ++i) {
                    const std::string base_name = uses[i].name.empty() ? std::string("(unnamed)") : uses[i].name;
                    bench->memory_part(uses[i].deferred ? base_name + " (deferred)" : base_name, uses[i].bytes);
                }
            }
        }
        if (world != nullptr && bench->setup().scene != "scene/ride") bench->result("world_hash", ecs::hash_text(ecs::world_hash(*world)));
        if (!report.view_work.empty()) bench->fact("view_work", core::json::Value(report.view_work));
        if (!options.project_version.empty()) bench->fact("project_version", core::json::Value(options.project_version));
        if (!bench_external && owned_bench != nullptr) {
            std::int64_t main_ns = 0, first_ns = 0;
            bool has_main = false, has_first = false;
            for (const StartupEvent& e : startup::events()) {
                if (e.name == "main") { main_ns = e.ns; has_main = true; }
                else if (e.name == "first_game_frame") { first_ns = e.ns; has_first = true; }
            }
            const core::Nanoseconds load_ns = has_first ? std::max<std::int64_t>(0, first_ns - (has_main ? main_ns : 0)) : 0;
            owned_bench->load_time(load_ns, true);
            core::json::Value record;
            std::string bench_error;
            if (!owned_bench->finish(record, bench_error)) {
                core::emit(core::Severity::Error, "player", "bench record: " + bench_error);
                if (report.exit_code == 0) report.exit_code = 1;
            } else if (!platform::write_text(options.bench_record, core::json::write(record))) {
                core::emit(core::Severity::Error, "player", "bench record: cannot write " + options.bench_record);
                if (report.exit_code == 0) report.exit_code = 1;
            }
        }
    }

    int run() {
        struct Waits { std::int64_t render = 0, open = 0, drawable = 0, serial = 0, pace = 0; };
        Waits waits;
        std::vector<Waits> frame_waits;
        std::vector<std::int64_t> frame_ns, frame_cpu_ns;
        std::vector<startup::ContentChecks> frame_checks;
        std::unique_ptr<detail::FrameTimeRing> summary;
        if (options.frame_summary) summary = std::make_unique<detail::FrameTimeRing>();
        detail::ClientClockSummary clocks;
        const bool zones = !options.zones.empty();
        const bool timed = !options.frame_times.empty() || summary != nullptr || zones;
        std::optional<core::ZoneCpuScope> cpu_scope;
        if (zones || options.long_frames) cpu_scope.emplace(platform::thread_cpu_ns);
        std::unique_ptr<core::LongFrames> long_frames;
        if (options.long_frames && !bench_external) long_frames = std::make_unique<core::LongFrames>();
        std::shared_ptr<std::deque<core::FrameWork::Draw>> threaded_draws;
        if (options.long_frames && render_thread.running()) threaded_draws = std::make_shared<std::deque<core::FrameWork::Draw>>();
        std::unique_ptr<detail::Ride> ride;
        if (bench_external && bench->setup().scene == "scene/ride") ride = std::make_unique<detail::Ride>();
        bool ride_started = false;
        const bool time_cpu = zones || !options.frame_times.empty();
        detail::SlowFrames slow, slow_cpu;
        std::uint64_t interval_first = zones ? core::current_frame() : 0;
        std::int64_t last = platform::monotonic_ns(), cpu_sum = 0;
        std::uint64_t timed_frames = 0;
        for (bool more = true; more;) {
            last += hold_in_background();
            const bool game_step = startup_state == State::FirstFrame || startup_state == State::Game;
            const bool measure_waits = game_step && !options.frame_times.empty();
            if (game_step) prepare_bench();
            const bool bench_step = bench != nullptr && bench_prepared && game_step;
            if (ride && bench_step && world && !ride_started) { ride->start(*world); ride_started = true; }
            if (bench_step && !bench->begin_step()) break;
            if (long_frames && game_step && (!bench_step || bench->step() >= bench->setup().warmup)) long_frames->begin(report.frames);
            auto* work = options.long_frames ? core::LongFrames::current() : nullptr;
            if (work && threaded_draws) work->draw = std::shared_ptr<core::FrameWork::Draw>(threaded_draws, &threaded_draws->emplace_back());
            const auto starts = work ? platform::monotonic_ns() : 0;
            const auto pipelines = work ? r::compile_stats().pipelines : 0;
            const auto binds = work ? renderer::project_asset_bind_count() : 0;
            if (ride && bench_step && world) {
                const core::FrameThread on_frame("ride");
                ride->step(*world, bench->step(), bench->setup().warmup);
            }
            if (bench_step) bench_plants.reset();
            const std::int64_t cpu0 = time_cpu ? platform::thread_cpu_ns() : 0;
            more = frame();
            if (work) {
                work->pipelines = r::compile_stats().pipelines - pipelines;
                work->binds = renderer::project_asset_bind_count() - binds;
            }
            const std::uint64_t interval_end = zones ? core::current_frame() : 0;
            if (zones) add_zones(interval_end);
            if (bench_step) {
                bench->end_step();
                if (ride && world && renderer) ride->observe_probes(*world, *renderer);
                report_bench_counters();
            }
            if (time_cpu) cpu_sum += platform::thread_cpu_ns() - cpu0;
            last += frame_away_ns;
            if (measure_waits) {
                waits.render += csv_render_wait_ns.load(std::memory_order_relaxed);
                waits.open += csv_open_ns.load(std::memory_order_relaxed);
                waits.drawable += drawable_wait_ns;
                waits.serial += serial_present_wait_ns;
            }
            const bool measure_pace = (measure_waits || (long_frames && work)) && more && wait_until_ns != 0;
            const std::int64_t pace_start = measure_pace ? platform::monotonic_ns() : 0;
            if (more) {
                if (wait_until_ns < 0) {
                    if (platform::pace_frame(last_frame_ns, screensaver::paced_by_display(options, window)) > 0) ++report.paced_frames;
                } else {
                    platform::note_unpaced_frame();
                    if (std::exchange(hidden_wait, false)) wait_for_arrivals();
                    else if (wait_until_ns > 0) platform::sleep_ns(std::max<std::int64_t>(0, wait_until_ns - platform::monotonic_ns()));
                }
            }
            if (long_frames && work) {
                const auto end = platform::monotonic_ns();
                if (measure_pace && wait_until_ns < 0 && screensaver::paced_by_display(options, window)) work->present += end - pace_start;
                long_frames->end(end - starts - frame_away_ns);
            }
            if (timed) {
                const std::int64_t now = platform::monotonic_ns();
                if (measure_pace) waits.pace += now - pace_start;
                if (report.frames != timed_frames) {
                    if (zones && interval_first >= zones_first) {
                        const detail::SlowFrames::Frame sample{timed_frames, interval_first - zones_first, interval_end - zones_first, now - last, cpu_sum};
                        slow.add(sample);
                        slow_cpu.add(sample, &detail::SlowFrames::Frame::cpu_ns);
                    }
                    interval_first = interval_end;
                    if (!options.frame_times.empty()) {
                        frame_ns.push_back(now - last);
                        frame_cpu_ns.push_back(cpu_sum);
                        frame_checks.push_back(startup::content_checks());
                        frame_waits.push_back(waits);
                        waits = {};
                    }
                    if (summary != nullptr && !held_frame) summary->add(now - last, static_cast<std::uint32_t>(std::min<std::uint64_t>(steps_untimed, 0xFFFFFFFFu)), sim != nullptr ? sim->step() : 0, report.frames, inactive_untimed);
                    if (summary != nullptr && !held_frame) add_client_clocks(clocks);
                    cpu_sum = 0;
                    timed_frames = report.frames;
                    last = now;
                    steps_untimed = 0;
                    inactive_untimed = false;
                } else if (timed_frames == 0) {
                    waits = {};
                    interval_first = interval_end;
                    last = now;
                    cpu_sum = 0;
                    steps_untimed = 0;
                    inactive_untimed = false;
                }
            }
        }
        startup_state = State::Ended;
        render_thread.wait();
        if (options.hardware_test && report.hardware_test.is_null() && report.failure.empty() && report.exit_code == 0) {
            report.failure = "hardware test interrupted before all tiers completed";
            report.exit_code = 3;
        }
        if (ride && bench) {
            ride->finish(*bench);
            if (!ride_started || ride->failed()) { report.failure = "a ride section failed to load or missed its unload point"; report.exit_code = 1; }
        }
        if (long_frames) {
            report.long_frames = long_frames->report();
            if (bench) bench->fact("long_frames", report.long_frames);
        }
        if (gpu_frame_collected && graph && device && !device_lost()) {
            if (frame_open) { device->end_frame(); frame_open = false; }
            device->wait_idle();
            for (const auto& t : graph->drain_frame_times()) record_gpu_time(t.frame, t.ns);
        }
        finish_bench();
        capture_memory_report();
        if (!options.zones.empty()) {
            add_zones(core::current_frame() + 1);
            core::json::Object o;
            o.emplace_back("first_frame", core::json::Value(kZonesWarmup));
            o.emplace_back("frames", core::json::Value(zone_table.frames()));
            // a table of no zone is no result: the profiler recorded nothing or the run ended inside the warm-up
            const bool recorded = !zone_table.rows().empty();
            if (!recorded) core::emit(core::Severity::Warning, "player", "the zone table holds no zone: no frame after the first " + std::to_string(kZonesWarmup) + " recorded one");
            o.emplace_back("complete", core::json::Value(zones_complete && recorded));
            o.emplace_back("zones", zone_table.to_json());
            const auto ranked = [&](const detail::SlowFrames& list) {
                core::json::Array frames;
                for (std::size_t i = 0; recorded && i < list.count; ++i) {
                    const auto& f = list.frames[i];
                    core::json::Object row;
                    row.emplace_back("frame", core::json::Value(f.number));
                    row.emplace_back("ms", core::json::Value(static_cast<double>(f.ns) / 1e6));
                    row.emplace_back("frame_cpu_ms", core::json::Value(static_cast<double>(f.cpu_ns) / 1e6));
                    row.emplace_back("zones_ms", zone_table.totals_ms(f.first, f.end));
                    row.emplace_back("zones_cpu_ms", cpu_table.totals_ms(f.first, f.end));
                    frames.emplace_back(std::move(row));
                }
                return core::json::Value(std::move(frames));
            };
            o.emplace_back("slow_frames", ranked(slow));
            o.emplace_back("slow_cpu_frames", ranked(slow_cpu));
            if (!platform::write_text(options.zones, core::json::write(core::json::Value(std::move(o))) + "\n")) core::emit(core::Severity::Error, "player", "the zone table did not write to " + options.zones);
        }
        account_frame(platform::monotonic_ns() - last_frame_ns);
        account_start(platform::monotonic_ns() - last_frame_ns);
        account_play(platform::monotonic_ns() - last_frame_ns);
        std::vector<std::string> unlisted, features;
        bool census_named = false;  // the census ended at the names of its forms
        if (options.shader_census && renderer) {
            // the census: every material asset of the project and everything the renderer can draw them with, shown in the run or not
            gate();
            note_census_memory("the frames");
            // the census asks by the played scenes' records and layouts: their meshes leave before the project's materials come
            if (frame_open) { device->end_frame(); frame_open = false; }
            device->wait_idle();
            renderer->meshes().drop_payloads();
            // the device frees what was destroyed once the frames in flight have passed
            for (std::uint32_t f = 0; f <= device->frames_in_flight(); ++f) { device->begin_frame(); device->end_frame(); }
            platform::release_free_heap();
            note_census_memory("the played scenes' release");
            renderer::RenderSettings rs = render_settings;
            rs.width = width;
            rs.height = height;
            scripting::bindings::apply_script_settings(rs);
            std::string error;
            if (!renderer::bind_material_assets(*renderer, project, error, options.profile, scene::left_out_files())) {
                core::emit(core::Severity::Error, "player", "shader census: " + error);
                report.issues.push_back("shader census: " + error);
                if (report.exit_code == 0) report.exit_code = 1;
            }
            note_census_memory("the project's materials");
            // a set of a feature the content does not hold is neither asked nor listed; a built player asks what its build's list names
            renderer::ShaderCensus census = read_census();
            census.list_only = options.census_list_only;
            census.gives_back = true;
            census.ceiling = options.census_ceiling;
            census.forms_only = options.census_forms_only;
            if (shipped_shaders()) {
                std::vector<std::uint8_t> built;
                std::vector<std::string> named;
                if (platform::read_file(platform::join(project_folder, built_list()), built) && r::pipeline_list_features(built, named)) census.held_groups = std::move(named);
            }
            // what the run's own world holds counts too: a name built in code or read from a table is in no file the scan reads
            if (ecs::World* played = current_presented_world())
                for (const std::string& c : renderer::shader_census_components())
                    if (!held_component(*played, c).empty()) census.content_components.insert(c);
            std::string held;
            for (const std::string& c : census.content_components) held += (held.empty() ? "" : ", ") + c;
            std::string form_sets;
            for (const std::string& census_group : renderer::shader_census_set_groups())
                if (const std::string components = census_group.substr(census_group.find('|') + 1); renderer::census_set_asks_forms(components)) form_sets += (form_sets.empty() ? "" : "; ") + components;
            core::emit(core::Severity::Info, "player", census.content_known ? "shader census: the content holds the census components " + (held.empty() ? std::string("(none)") : held)
                                                                            : "shader census: the content is not known (" + census.content_unknown + "): every census set is asked and listed but those that give other surfaces more forms, which need a component of theirs named: " + form_sets);
            (void)renderer->census(rs, census);
            census_named = renderer->census_over_ceiling() || options.census_forms_only;
            // what the build's list and its message name the pipelines by
            if (!options.pipeline_list.empty()) {
                std::string forms;
                for (const auto& f : renderer->census_forms()) forms += f.shader + "\t" + f.pass + "\t" + f.reason + "\t" + f.detail + "\n";
                if (!platform::write_text(options.pipeline_list + ".forms", forms)) core::emit(core::Severity::Error, "player", "the census's forms did not write to " + options.pipeline_list + ".forms");
            }
            if (renderer->census_over_ceiling()) {
                core::emit(core::Severity::Error, "player", "shader census: the project's materials ask for " + std::to_string(renderer->census_forms().size()) + " pipelines, above --pipeline-ceiling " +
                                                                std::to_string(options.census_ceiling) + ": no shader is compiled for them and no pipeline listed");
                if (report.exit_code == 0) report.exit_code = 1;
            }
            // a pipeline the census could not create would go unlisted and be built in play: the census fails, naming it
            for (const std::string& failed : renderer->failed_pipelines()) core::emit(core::Severity::Error, "player", "shader census: the device did not create the pipeline of " + failed);
            unlisted = renderer->census_unlisted_groups();
            features = renderer->census_listed_features();
            // one line for the build's output: the sets this run left out, or why it asked every one
            if (!options.pipeline_list.empty()) {
                std::string left;
                for (const std::string& g : renderer::shader_census_set_groups())
                    if (std::find(features.begin(), features.end(), g) == features.end()) left += (left.empty() ? "" : "; ") + g.substr(g.find('|') + 1);
                const std::string note = !census.content_known ? "every set asked" + (left.empty() ? std::string() : " but those nothing read names a component of: " + left) + ", the project's content is not known: " + census.content_unknown
                                         : left.empty() ? std::string("every set asked, the content holds a component of each")
                                                        : "left out, the content holds none of their components: " + left;
                (void)platform::write_text(options.pipeline_list + ".sets", note + "\n");
            }
            if (!census_named) splash::census_stages(*device);
            note_census_memory("the census");
            // a recording draws into the encoder's RGBA8 image (BGRA8 on a frame sink): the build's shader pack holds that pass too
            for (const r::Format f : {r::Format::RGBA8Unorm, r::Format::BGRA8Unorm})
                if (!census_named && (f == r::Format::RGBA8Unorm || device->capabilities().backend == r::Backend::Metal) &&
                    renderer->fullscreen_program("present.slang", "fsFit", f, 1, renderer::Renderer::Blend::None, error) == nullptr)
                    report.issues.push_back("shader census: " + error);
            if ((!renderer->failed_pipelines().empty() || renderer->failed_post_programs()) && report.exit_code == 0) report.exit_code = 1;
        }
        if (!options.pipeline_list.empty() && !census_named) {
            const std::string parent(platform::parent_path(options.pipeline_list));
            // a census lists what its frames drew and every pipeline the renderer described, not the forms play makes off the frame
            const std::vector<std::uint8_t> list = options.shader_census ? r::pipeline_list_with_features(r::merge_pipeline_lists(r::recorded_pipelines_without(unlisted), r::described_pipelines_without(unlisted)), features)
                                                                         : r::recorded_pipelines();
            if (options.shader_census) {
                const std::vector<std::uint8_t> everything = r::merge_pipeline_lists(r::recorded_pipelines(), r::described_pipelines());
                core::emit(core::Severity::Info, "player", "shader census: the pipeline list holds " + std::to_string(r::pipeline_list_size(list)) + " pipelines and leaves out " +
                                                               std::to_string(r::pipeline_list_size(everything) - r::pipeline_list_size(list)) + " forms play makes off the frame");
            }
            if ((!parent.empty() && !platform::create_directories(parent)) || !platform::write_file(options.pipeline_list, list))
                core::emit(core::Severity::Error, "player", "the pipeline list did not write to " + options.pipeline_list);
            // what the driver took of it, for the check of the same build and the set an engine package brings
            if (options.shader_census && !shaders::write_made_pipelines(options.pipeline_list + ".made", {std::string(r::backend_name(device->capabilities().backend)), r::made_graphics_pipelines()}))
                core::emit(core::Severity::Error, "player", "the made pipelines did not write to " + options.pipeline_list + ".made");
        }
        r::record_pipelines(false);
        write_glyph_lists();
        const ui::GlyphStats run_glyphs = scripting::bindings::ui_glyph_stats();
        report.glyphs_from_sets = run_glyphs.glyphs_from_sets;
        report.glyphs_on_jobs = run_glyphs.rasterised_on_jobs;
        report.glyphs_inline = run_glyphs.rasterised_inline;
        report.faces_on_jobs = run_glyphs.faces_read_on_jobs;
        report.faces_inline = run_glyphs.faces_read_inline;
        const ui::GlyphPageBudget gbudget = ui::glyph_page_budget();
        report.glyph_page_bytes = static_cast<std::uint64_t>(ui::glyph_pages_adopted_bytes());
        report.glyph_page_face_budget = static_cast<std::uint64_t>(gbudget.face);
        report.glyph_page_process_budget = static_cast<std::uint64_t>(gbudget.process);
        report.glyphs_refused_budget = run_glyphs.glyphs_refused_budget;
        report.glyph_face_bytes.clear();
        for (const scripting::bindings::UiGlyphFaceBytes& fb : scripting::bindings::ui_glyph_face_bytes())
            report.glyph_face_bytes.emplace_back(fb.family, fb.bytes);
        if (playing) {
            const ui::GlyphStats now = run_glyphs;
            // the frame's own work on its thread; a picture's settle (a screenshot, a photo, a recording's frame) is counted apart
            report.play_glyphs_rasterised_on_frame = now.rasterised_inline - play_glyph_base.rasterised_inline;
            report.play_font_files_read_on_frame = now.faces_read_inline - play_glyph_base.faces_read_inline;
            report.play_picture_glyphs_rasterised = now.rasterised_for_pictures - play_glyph_base.rasterised_for_pictures;
            report.play_picture_font_files_read = now.faces_read_for_pictures - play_glyph_base.faces_read_for_pictures;
            report.play_glyphs_rasterised_on_jobs = now.rasterised_on_jobs - play_glyph_base.rasterised_on_jobs;
            report.play_font_files_read_on_jobs = now.faces_read_on_jobs - play_glyph_base.faces_read_on_jobs;
        }
        if (device) {
            if (!device_lost()) {
                gate();
                drain_async_readbacks(true);
                for (const capture::PhotoRequest& req : queued_photos)
                    capture::post_event({capture::EventKind::PhotoFailed, req.path, "the run ended before the photo frame rendered"});
                queued_photos.clear();
                capture_begin();
            }
            close_recording();
            reap_finishing(true);
        }
        // a screenshot step at the last frame: no next frame writes it
        write_pending_shot(true);
        jobs::wait(shots_written);
        capture::wait_photos();
        report.wall_ns = platform::monotonic_ns() - start_ns;
        if (!options.frame_times.empty()) {
            // wall ms, then the frame thread's and the render thread's CPU and the store's and assets' uploads of that frame (manual 26)
            render_thread.wait();
            std::vector<RenderRow> by_frame(frame_ns.size());
            for (const RenderRow& r : render_rows) if (r.frame < by_frame.size()) by_frame[static_cast<std::size_t>(r.frame)] = r;
            std::string csv = "frame,ms,frame_cpu_ms,render_cpu_ms,store_bytes,asset_bytes,store_entered,store_left,store_waiting,store_carried,store_remade,store_compacted,read_packages,background_chunks,"
                              "wait_render_ms,open_frame_ms,drawable_ms,serial_present_ms,pace_ms\n";
            for (std::size_t i = 0; i < frame_ns.size(); ++i) {
                const FrameRow f = i < frame_rows.size() ? frame_rows[i] : FrameRow{};
                const Waits& w = frame_waits[i];
                csv += std::to_string(i) + "," + std::to_string(static_cast<double>(frame_ns[i]) / 1e6) + "," + std::to_string(static_cast<double>(frame_cpu_ns[i]) / 1e6) + "," +
                       std::to_string(static_cast<double>(by_frame[i].cpu_ns) / 1e6) + "," + std::to_string(f.store_bytes) + "," + std::to_string(by_frame[i].asset_bytes) + "," +
                       std::to_string(f.entered) + "," + std::to_string(f.left) + "," + std::to_string(f.waiting) + "," + std::to_string(f.carried) + "," + (f.remade ? "1" : "0") + "," + (f.compacted ? "1" : "0") + "," +
                       std::to_string(frame_checks[i].packages) + "," + std::to_string(frame_checks[i].background_chunks) + "," +
                       std::to_string(static_cast<double>(w.render) / 1e6) + "," + std::to_string(static_cast<double>(w.open) / 1e6) + "," +
                       std::to_string(static_cast<double>(w.drawable) / 1e6) + "," + std::to_string(static_cast<double>(w.serial) / 1e6) + "," +
                       std::to_string(static_cast<double>(w.pace) / 1e6) + "\n";
            }
            if (!platform::write_text(options.frame_times, csv)) core::emit(core::Severity::Error, "player", "the frame times did not write to " + options.frame_times);
        }
        report.kept_pipelines = device ? device->kept_ahead() : 0;
        if (device) {
            const r::UploadStats u = device->upload_stats();
            report.upload_batches = u.batches;
            report.upload_in_flight_peak = u.in_flight_peak;
            report.upload_cap_waits = u.cap_waits;
            report.upload_creates = u.creates_with_data;
            report.upload_dropped = u.dropped_bytes;
        }
        if (renderer) {
            const renderer::RenderStats& camera_counts = renderer->stats();
            report.occlusion_tested = camera_counts.occlusion_tested;
            report.occlusion_culled = camera_counts.occlusion_culled;
            report.occlusion_tested_triangles = camera_counts.occlusion_tested_triangles;
            report.occlusion_culled_triangles = camera_counts.occlusion_culled_triangles;
            report.store_staging_peak = renderer->textures().staging_stats().peak;
            report.store_staging_waits = renderer->textures().staging_stats().waits;
            report.store_staging_uploads = renderer->textures().staging_stats().uploads;
        }
        if (summary != nullptr) {
            const detail::FrameStats stats = detail::frame_stats(*summary);
            report.frame_summary_line = detail::frame_summary_line(stats, report.drawable_width, report.drawable_height, report.drawable_pixels_per_point);
            report.frame_summary = detail::frame_summary_json(stats, report.drawable_width, report.drawable_height, report.drawable_pixels_per_point);
            detail::SummaryMore more;
            if (first_shown) {
                const r::CompileStats now = r::compile_stats();
                more.pipelines = now.pipelines - at_first_shown.pipelines;
                more.pipeline_ns = now.pipeline_ns - at_first_shown.pipeline_ns;
            }
            more.period_ns = paced_period_ns;
            more.kept_ahead = report.kept_pipelines;
#if defined(JAGE_PLAYER_RENDER_TWINS)
            if (renderer) {
                const weather::RenderStats sky = weather::render_stats(*renderer);
                more.sky = {sky.table_builds > 0, sky.table_builds, sky.table_blocking, sky.table_late, sky.table_late_frames, sky.table_yields, sky.table_hits, sky.table_wait_worst_ms};
            }
#endif
            report.frame_summary_line += detail::frame_summary_more(*summary, more);
            report.frame_summary_line += clocks.lines();
            if (rate_policy != detail::FrameRatePolicy::Display) report.frame_rate_line = detail::frame_rate_policy_line(rate_policy, adaptive);
            detail::frame_summary_more_json(report.frame_summary, *summary, more);
            clocks.json(report.frame_summary);
            if (renderer) {
                report.frame_summary_line += "\n" + renderer::occlusion_counts_text(report);
                renderer::append_occlusion_counts(report.frame_summary.as_object(), report);
            }
        }
        if (time_input && !options.present_times.empty()) present_csv = detail::present_times_csv(present_rows);
        if (!options.present_times.empty() && !platform::write_text(options.present_times, present_csv)) core::emit(core::Severity::Error, "player", "the present times did not write to " + options.present_times);
        if (pass_summary) report.pass_summary_lines = pass_summary->lines();
        else if (!options.pass_times.empty() && !platform::write_text(options.pass_times, pass_csv)) core::emit(core::Severity::Error, "player", "the pass times did not write to " + options.pass_times);
        if (!options.ar_capture.empty()) stop_ar_capture();
        if (!options.ar_markers.empty()) emit_ar_markers();
        if (!options.ar_route.empty()) emit_ar_route();
        if (!options.ar_background.empty()) emit_ar_background();
        return report.exit_code;
    }

    // --ar-background's marker (manual 26, "AR marker"): a tap's hit anchors it; every second the floor's hit at its screen point measures its drift.
    void place_ar_marker() {
        ar::Session* session = ar::session_of(*world);
        if (session == nullptr || session->state() != ar::SessionState::Running) return;
        const ar::Frame& f = session->frame();
        const auto apart = [](const ar::Vec3& p, const ar::Vec3& q) { return std::sqrt((p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z)); };
        char line[320];
        if (ar_marker.pending) {
            ar_marker.pending = false;
            std::vector<ar::Hit> hits;
            if (session->hit_test(ar_marker.tap, hits) != ar::Status::Ok || hits.empty()) {
                std::snprintf(line, sizeof line, "ar marker: tap (%.0f, %.0f) px hits nothing (tracking %s)", static_cast<double>(ar_marker.tap.x), static_cast<double>(ar_marker.tap.y),
                              f.tracking == ar::TrackingState::Tracking ? "on" : "off");
                core::emit(core::Severity::Info, "player", line);
                return;
            }
            const ar::Hit& h = hits[0];
            if (ar::anchor_entity(*world, ar_marker.anchor, h.pose, h.kind == ar::HitKind::Plane ? h.trackable : 0) != ar::Status::Ok) return;
            ar_marker.placed = true;
            ar_marker.camera_at_tap = f.camera.position;
            ar_marker.next_ns = platform::monotonic_ns() + 1'000'000'000;
            std::snprintf(line, sizeof line, "ar marker: tap (%.0f, %.0f) px anchors on %s %llu at (%.3f, %.3f, %.3f) m, %.2f m away", static_cast<double>(ar_marker.tap.x),
                          static_cast<double>(ar_marker.tap.y), h.kind == ar::HitKind::Plane ? "plane" : "point", static_cast<unsigned long long>(h.trackable),
                          static_cast<double>(h.pose.position.x), static_cast<double>(h.pose.position.y), static_cast<double>(h.pose.position.z), static_cast<double>(h.distance));
            core::emit(core::Severity::Info, "player", line);
            return;
        }
        if (!ar_marker.placed || platform::monotonic_ns() < ar_marker.next_ns) return;
        ar_marker.next_ns += 1'000'000'000;
        const ar::ArAnchor* a = world->get_read<ar::ArAnchor>(ar_marker.anchor);
        ar::AnchorInfo info;
        if (a == nullptr || session->anchor(a->anchor, info) != ar::Status::Ok) return;
        ar::Vec2 at;
        std::vector<ar::Hit> hits;
        const bool seen = f.tracking == ar::TrackingState::Tracking && ar::view_pixel(f, f.lens, info.pose.position, at) && at.x >= 0 && at.y >= 0 &&
                          at.x < static_cast<float>(f.view_width) && at.y < static_cast<float>(f.view_height);
        if (!seen || session->hit_test(at, hits) != ar::Status::Ok || hits.empty()) {
            std::snprintf(line, sizeof line, "ar marker: at (%.3f, %.3f, %.3f) m, not on screen or no floor under it, camera %.2f m from the tap", static_cast<double>(info.pose.position.x),
                          static_cast<double>(info.pose.position.y), static_cast<double>(info.pose.position.z), static_cast<double>(apart(f.camera.position, ar_marker.camera_at_tap)));
            core::emit(core::Severity::Info, "player", line);
            return;
        }
        const ar::Vec3 floor = hits[0].pose.position;
        std::snprintf(line, sizeof line, "ar marker: at (%.3f, %.3f, %.3f) m, screen (%.0f, %.0f) px, the floor there (%.3f, %.3f, %.3f) m, drift %.1f cm, camera %.2f m from the tap",
                      static_cast<double>(info.pose.position.x), static_cast<double>(info.pose.position.y), static_cast<double>(info.pose.position.z), static_cast<double>(at.x),
                      static_cast<double>(at.y), static_cast<double>(floor.x), static_cast<double>(floor.y), static_cast<double>(floor.z),
                      static_cast<double>(apart(info.pose.position, floor)) * 100.0, static_cast<double>(apart(f.camera.position, ar_marker.camera_at_tap)));
        core::emit(core::Severity::Info, "player", line);
    }

    // --ar-background's summary (manual 40, "Camera background"): the buffer, its conversion, the pass times and the buffer counters.
    void start_ar_capture() {
        if (ar_capture.started || ar_capture.done) return;
        ar::Session* session = ar::session_of(*world);
        if (session == nullptr || session->state() != ar::SessionState::Running) return;
        ar_capture.path = device_file(options.ar_capture);
        ar::CaptureOptions o;
        o.images = static_cast<ar::CaptureImages>(options.ar_capture_images);
        o.every = options.ar_capture_every;
        o.mapping = options.ar_capture_mapping;
        const ar::Status s = session->start_capture(ar_capture.path, o);
        if (s != ar::Status::Ok) {
            ar_capture.done = true;
            core::emit(core::Severity::Error, "player", "--ar-capture: " + ar_capture.path + " does not start: " + std::string(ar::status_name(s)));
            if (report.exit_code == 0) report.exit_code = 1;
            return;
        }
        ar_capture.started = true;
        ar_capture.start_ns = platform::monotonic_ns();
        core::emit(core::Severity::Info, "player", "ar capture: streaming into " + ar_capture.path);
    }

    // A file name of the run: relative ones below the working directory, on Android and iOS below shared_data_path() (chapter 04, "Files").
    static std::string device_file(const std::string& name) {
#if defined(__ANDROID__) || JAGE_OS_IOS
        return !name.empty() && name[0] == '/' ? name : platform::join(platform::shared_data_path(), name);
#else
        return name;
#endif
    }

    // --ar-markers: the test scene's world gets an ArMarkerTracker on its AR session; the list is the oracle's and the latency lines' truth.
    bool start_ar_markers(std::string& error) {
        ar::ArMarkerTracker t;
        t.detector = schema::intern(options.ar_markers);
        t.budget = options.ar_marker_budget;
        t.legacy_period_ms = options.ar_marker_legacy_ms;
        t.oracle_ns_per_pixel = options.ar_marker_cost;
        if (!options.ar_marker_list.empty()) {
            const std::string list = device_file(options.ar_marker_list);
            std::string text, why;
            std::vector<ar::MarkerPlacement> markers;
            if (!platform::read_text(list, text) || ar::parse_marker_list(text, markers, why) != ar::Status::Ok) {
                error = "--ar-marker-list: " + list + " does not read " + why;
                return false;
            }
            t.markers = schema::intern(list);
            ar_markers.latency = std::make_unique<ar::MarkerLatency>(std::move(markers));
        } else if (options.ar_markers == "oracle") {
            error = "--ar-markers oracle needs --ar-marker-list";
            return false;
        }
        if (!world->set(world->create<ar::ArMarkerTracker>(), t)) { error = "--ar-markers: the tracker's settings were refused"; return false; }
        if (options.ar_route.empty()) return true;
        const std::string map = device_file(options.ar_route);
        ar::MarkerMap parsed;
        std::string why;
        if (ar::read_marker_map(map, parsed, why) != ar::Status::Ok) {
            error = "--ar-route: " + map + " does not read: " + why;
            return false;
        }
        ar::ArRoute r;
        r.map = schema::intern(map);
        if (!world->set(world->create<ar::ArRoute>(), r)) { error = "--ar-route: the route's settings were refused"; return false; }
        return true;
    }

    // Rebinds modified .particles.json assets referenced by the live world before the frame's simulation step (--watch).
    void watch_particle_assets() {
        if (world == nullptr) return;
        assets::Database* db = scripting::bindings::bound_assets() != nullptr ? scripting::bindings::bound_assets() : own_assets.get();
        if (db == nullptr) return;
        std::vector<std::uint64_t> ids;
        ecs::Query q(*world, ecs::QueryDesc{{ecs::type_id<vfx::ParticleEffect>()}, {}, {}, {}, false});
        for (const ecs::ChunkView& v : q.chunks()) {
            const std::span<const vfx::ParticleEffect> fxs = v.get_read<vfx::ParticleEffect>();
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (fxs[r].asset.id != 0 && std::find(ids.begin(), ids.end(), fxs[r].asset.id) == ids.end()) ids.push_back(fxs[r].asset.id);
        }
        std::vector<std::uint64_t> changed;
        for (const std::uint64_t id : ids) {
            const std::shared_ptr<const assets::AssetRecord> rec = db->find(assets::AssetId{id});
            if (rec == nullptr || !rec->path.ends_with(".particles.json")) continue;
            const std::string file = db->checked_file(rec->path);
            platform::FileInfo info{};
            if (!platform::stat(file, info)) continue;
            const auto existing = watched_particles.find(id);
            if (existing != watched_particles.end() && existing->second.size == info.size && existing->second.modified_ns == info.modified_ns) continue;
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(file, bytes)) continue;
            const core::ContentHash h = core::content_hash(std::span<const std::uint8_t>(bytes));
            if (existing == watched_particles.end()) {
                watched_particles.emplace(id, WatchedParticle{info.size, info.modified_ns, h});
            } else {
                existing->second.size = info.size;
                existing->second.modified_ns = info.modified_ns;
                if (existing->second.hash != h) { existing->second.hash = h; changed.push_back(id); }
            }
        }
        if (changed.empty()) return;
        if (renderer) {
            gate(true);
            scene::Document doc;
            for (const std::uint64_t id : changed) {
                char hex[24];
                std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
                doc.create(hex, scene::LocalId{}).components["ParticleEffect"] = core::json::Value(core::json::Object{{"asset", core::json::Value(std::string(hex))}});
            }
            std::string berr;
            if (!bind_assets(doc, berr) && !berr.empty()) core::emit(core::Severity::Warning, "vfx", berr);
        } else {
            for (const std::uint64_t id : changed) {
                std::string berr;
                if (!vfx::bind_database_asset(*db, id, berr) && !berr.empty()) core::emit(core::Severity::Warning, "vfx", berr);
            }
        }
    }
    void watch_ar_route() {
        ar::Session* session = ar::session_of(*world);
        ar::RouteLocaliser* route = ar::route_of(*world);
        if (session == nullptr || route == nullptr) return;
        ar_route.ran = true;
        // the localiser latches both per simulation step, so a frame that ran two steps loses neither
        ar_route.first_observation_ns = route->stats().first_observation_ns;
        ar_route.first_content_ns = route->stats().first_visible_ns;
        ar_route.shown_untracked += route->visible() && session->frame().tracking != ar::TrackingState::Tracking ? 1u : 0u;
        ar_route.last = route->stats();
    }

    void emit_ar_route() {
        if (ar_route.reported || !ar_route.ran) return;
        ar_route.reported = true;
        const ar::RouteStats& s = ar_route.last;
        const double content = ar_route.first_observation_ns >= 0 && ar_route.first_content_ns >= 0 ? static_cast<double>(ar_route.first_content_ns - ar_route.first_observation_ns) / 1e6 : -1;
        char line[768];
        (void)std::snprintf(line, sizeof line,
                            "ar route: %s: %llu measurements (%llu acquisitions, %llu rejected, %llu searches, %llu snaps, %llu unmatched frames, %llu restarts), content %.0f ms after the first observation, "
                            "%llu steps shown while not tracking; solve mean %.1f us max %.1f us per step with sightings, filter mean %.2f us max %.1f us per measurement",
                            options.ar_route.c_str(), static_cast<unsigned long long>(s.measurements), static_cast<unsigned long long>(s.acquisitions),
                            static_cast<unsigned long long>(s.rejected), static_cast<unsigned long long>(s.searches), static_cast<unsigned long long>(s.snaps),
                            static_cast<unsigned long long>(s.unmatched), static_cast<unsigned long long>(s.restarts), content, static_cast<unsigned long long>(ar_route.shown_untracked),
                            s.solves > 0 ? static_cast<double>(s.solve_ns) / static_cast<double>(s.solves) / 1e3 : 0.0, static_cast<double>(s.solve_max_ns) / 1e3,
                            s.filters > 0 ? static_cast<double>(s.filter_ns) / static_cast<double>(s.filters) / 1e3 : 0.0, static_cast<double>(s.filter_max_ns) / 1e3);
        core::emit(core::Severity::Info, "player", line);
    }

    // Per new camera frame the listed markers' entries, per step the observations delivered.
    void watch_ar_markers() {
        ar::Session* session = ar::session_of(*world);
        ar::MarkerTracker* tracker = ar::marker_tracker_of(*world);
        if (session == nullptr || tracker == nullptr) return;
        if (ar_markers.latency != nullptr) {
            if (session->frame().index != ar_markers.last_frame) ar_markers.latency->frame(session->frame(), platform::monotonic_ns());
            ar_markers.latency->observations(tracker->observations());
        }
        ar_markers.last_frame = session->frame().index;
        ar_markers.last = tracker->stats();
    }

    // --ar-markers' summary: the tracker's counts and costs, then one line per listed marker that showed (manual 26, "AR marker detection").
    void emit_ar_markers() {
        if (ar_markers.reported) return;
        ar_markers.reported = true;
        const ar::TrackerStats& s = ar_markers.last;
        const double seconds = static_cast<double>(s.wall_ns) / 1e9, frames = static_cast<double>(std::max<std::uint64_t>(1, s.frames));
        char line[768];
        (void)std::snprintf(line, sizeof line,
                            "ar markers: %s: %llu frames in %.1f s, %llu handed over (%llu superseded), %llu scans (median %.2f ms), %llu regions (median %.3f ms, %llu found their marker), "
                            "%llu observations; detector busy %.1f%% of a core, %.3f ms per frame, cpu %.3f ms per frame; frame thread median %.1f us p99 %.1f us max %.1f us mean %.2f us%s",
                            options.ar_markers.c_str(), static_cast<unsigned long long>(s.frames), seconds, static_cast<unsigned long long>(s.requests),
                            static_cast<unsigned long long>(s.superseded), static_cast<unsigned long long>(s.scans), static_cast<double>(s.scan_median_ns) / 1e6,
                            static_cast<unsigned long long>(s.regions), static_cast<double>(s.region_median_ns) / 1e6, static_cast<unsigned long long>(s.region_hits),
                            static_cast<unsigned long long>(s.observations), s.wall_ns > 0 ? 100.0 * static_cast<double>(s.busy_ns) / static_cast<double>(s.wall_ns) : 0.0,
                            static_cast<double>(s.busy_ns) / 1e6 / frames, static_cast<double>(s.cpu_ns) / 1e6 / frames, static_cast<double>(s.frame_thread_median_ns) / 1e3,
                            static_cast<double>(s.frame_thread_p99_ns) / 1e3, static_cast<double>(s.frame_thread_max_ns) / 1e3,
                            static_cast<double>(s.frame_thread_ns) / 1e3 / frames, s.failed ? ", the detector refused to open" : "");
        core::emit(s.failed ? core::Severity::Error : core::Severity::Info, "player", line);
        if (ar_markers.latency == nullptr) return;
        std::vector<double> all;
        for (const ar::MarkerLatency::Marker& m : ar_markers.latency->markers()) {
            if (m.entries == 0) continue;
            all.insert(all.end(), m.latency_ms.begin(), m.latency_ms.end());
            std::uint64_t frames_max = 0;
            for (const std::uint64_t k : m.latency_frames) frames_max = std::max(frames_max, k);
            (void)std::snprintf(line, sizeof line, "ar markers: id %u entered above 16 px %llu times, observed %zu times: entering to delivery median %.1f ms, p95 %.1f ms, max %.1f ms (at most %llu frames)",
                                m.id, static_cast<unsigned long long>(m.entries), m.latency_ms.size(), ar::MarkerLatency::quantile(m.latency_ms, 0.5),
                                ar::MarkerLatency::quantile(m.latency_ms, 0.95), ar::MarkerLatency::quantile(m.latency_ms, 1.0), static_cast<unsigned long long>(frames_max));
            core::emit(core::Severity::Info, "player", line);
        }
        if (!all.empty()) {
            (void)std::snprintf(line, sizeof line, "ar markers: all %zu entries: entering to delivery median %.1f ms, p95 %.1f ms, max %.1f ms", all.size(),
                                ar::MarkerLatency::quantile(all, 0.5), ar::MarkerLatency::quantile(all, 0.95), ar::MarkerLatency::quantile(all, 1.0));
            core::emit(core::Severity::Info, "player", line);
        }
    }

    // --ar-capture's summary (manual 26, "AR ride recording"): what was written and dropped, the motion samples and the frame thread's share.
    void stop_ar_capture() {
        if (!ar_capture.started || ar_capture.done) return;
        ar_capture.done = true;
        ar::Session* session = ar::session_of(*world);
        if (session == nullptr || !session->capturing()) {
            core::emit(core::Severity::Error, "player", "ar capture: the capture stopped before the run ended (the session closed or the file could not be written)");
            if (report.exit_code == 0) report.exit_code = 1;
            return;
        }
        ar::CaptureStats c;
        const ar::Status s = session->stop_capture(&c);
        const double seconds = static_cast<double>(platform::monotonic_ns() - ar_capture.start_ns) / 1e9;
        const double rate = static_cast<double>(c.gyroscope) / (seconds > 0 ? seconds : 1);
        char line[768];
        (void)std::snprintf(line, sizeof line,
                            "ar capture: %s: %llu frames (%llu with images), %llu dropped, imu %llu samples (accelerometer %llu, gyroscope %llu, %.1f Hz, asked every %u us), %llu imu "
                            "dropped, %llu bytes in %.1f s (%.2f MB/s), frame thread median %.1f us p99 %.1f us max %.1f us mean %.2f us, %s",
                            ar_capture.path.c_str(), static_cast<unsigned long long>(c.frames), static_cast<unsigned long long>(c.images),
                            static_cast<unsigned long long>(c.frames_dropped), static_cast<unsigned long long>(c.imu), static_cast<unsigned long long>(c.accelerometer),
                            static_cast<unsigned long long>(c.gyroscope), rate, c.imu_period_us, static_cast<unsigned long long>(c.imu_dropped),
                            static_cast<unsigned long long>(c.bytes), seconds, seconds > 0 ? static_cast<double>(c.bytes) / 1e6 / seconds : 0.0,
                            static_cast<double>(c.frame_thread_median_ns) / 1e3, static_cast<double>(c.frame_thread_p99_ns) / 1e3, static_cast<double>(c.frame_thread_max_ns) / 1e3,
                            c.frames + c.frames_dropped > 0 ? static_cast<double>(c.frame_thread_ns) / 1e3 / static_cast<double>(c.frames + c.frames_dropped) : 0.0,
                            s == ar::Status::Ok ? "written" : "write failed");
        core::emit(s == ar::Status::Ok ? core::Severity::Info : core::Severity::Error, "player", line);
        if (s != ar::Status::Ok && report.exit_code == 0) report.exit_code = 1;
    }

    void emit_ar_background() {
        const renderer::BackgroundStats& b = renderer->background_stats();
        const r::ExternalImageStats d = device->external_image_stats();
        char line[512];
        const auto hex = [](std::uint64_t v) { char t[24]; (void)std::snprintf(t, sizeof t, "0x%llx", static_cast<unsigned long long>(v)); return std::string(t); };
        (void)std::snprintf(line, sizeof line, "ar background: %s, %llu frames drawn, image %ux%u format %s external format %s model %u range %u chroma offsets %u %u %s chroma",
                            options.ar_background.c_str(), static_cast<unsigned long long>(b.frames), b.width, b.height, hex(b.image.format).c_str(), hex(b.image.external_format).c_str(),
                            b.image.model, b.image.range, b.image.x_chroma, b.image.y_chroma, b.image.linear_chroma ? "linear" : "nearest");
        core::emit(core::Severity::Info, "player", line);
        const auto mean = [&](int k) { return background_pass_count[k] > 0 ? background_pass_us[k] / static_cast<double>(background_pass_count[k]) : 0.0; };
        (void)std::snprintf(line, sizeof line, "ar background: images drawn from the camera buffer %llu uploaded %llu, upload pass %.1f us over %llu uploads, forward passes %.1f us per frame over %llu frames",
                            static_cast<unsigned long long>(b.converted), static_cast<unsigned long long>(b.uploaded), mean(0), static_cast<unsigned long long>(background_pass_count[0]), mean(1),
                            static_cast<unsigned long long>(background_pass_count[1]));
        core::emit(core::Severity::Info, "player", line);
        (void)std::snprintf(line, sizeof line, "ar background: %llu frames drawn at the window's size under the scene at %ux%u", static_cast<unsigned long long>(background_native_frames), report.render_width, report.render_height);
        core::emit(core::Severity::Info, "player", line);
        ar::BufferStats a;
        if (ar::Session* s = ar::session_of(*world)) a = s->buffer_stats();
        (void)std::snprintf(line, sizeof line, "ar background: device imports %llu released %llu held %u conversions %u, releases %llu, session buffers acquired %llu released %llu held %u epoch %u",
                            static_cast<unsigned long long>(d.imported), static_cast<unsigned long long>(d.released), d.held, d.conversions, static_cast<unsigned long long>(b.releases),
                            static_cast<unsigned long long>(a.acquired), static_cast<unsigned long long>(a.released), a.held, a.epoch);
        core::emit(core::Severity::Info, "player", line);
    }

    // What a census run holds after `stage`, its largest owners first (manual 28, "Precompiled shaders").
    static void note_census_memory(std::string_view stage) {
        const core::MemoryReport m = core::memory_report();
        std::vector<const core::MemoryRow*> rows;
        for (const core::MemoryRow& r : m.rows) if (r.bytes >= (1u << 20)) rows.push_back(&r);
        std::sort(rows.begin(), rows.end(), [](const auto* a, const auto* b) { return a->bytes > b->bytes; });
        const auto mib = [](std::uint64_t bytes) { return std::to_string(bytes >> 20) + " MiB"; };
        std::string text = "shader census memory after " + std::string(stage) + ": resident " + mib(platform::resident_bytes()) + ", heap " + mib(m.heap_in_use) + ", device " + mib(m.device_allocated);
        for (std::size_t i = 0; i < rows.size() && i < 12; ++i) text += (i == 0 ? "; " : ", ") + rows[i]->name + " " + mib(rows[i]->bytes);
        core::emit(core::Severity::Info, "player", text);
    }

    void capture_memory_report() {
        if (memory_captured) return;
        memory_captured = true;
        {
            JAGE_PROFILE_ZONE("player.memory_report", "player");
            if (renderer) renderer->count_memory();
            report.memory = core::memory_report();
        }
        report.footprint_bytes = report.memory.footprint != 0 ? report.memory.footprint : platform::resident_bytes();
    }

    void finish_report() {
        join_replay();
        warn_unstreamed();
        if (!protocol.stop() && report.exit_code == 0) report.exit_code = 1;
        // game code that threw makes the run unclean, whatever code the game quit with; a collection first finds tasks nothing awaited
        if (scripting::managed_attached()) (void)scripting::managed_control(JAGE_CONTROL_COLLECT);
        if (const scripting::ScriptFaults faults = scripting::script_faults(); faults.count != 0) {
            report.issues.insert(report.issues.end(), faults.first.begin(), faults.first.end());
            if (faults.count > faults.first.size()) report.issues.push_back(std::to_string(faults.count - faults.first.size()) + " more faults of game code");
            if (report.exit_code == 0) report.exit_code = kFaultExitCode;
            core::emit(core::Severity::Info, "player", std::to_string(faults.count) + " faults of game code: the run ends with exit code " + std::to_string(report.exit_code));
        }
        startup::mark("run_ended");
        note_window_state(true);
        if (device) {
            render_thread.wait();  // the last frame is presented
            report.gpu_pause_line = rhi::pauses_text(device->gpu_pauses());
            note_timeline(report.drawables_last, report.system_shared_events_last);
        }
        capture_memory_report();
        if (sim != nullptr) {
            report.steps = sim->step();
            report.clamped_frames = sim->stats().clamped_frames;
        }
        report.pack_misses = shaders::cache_misses();
        report.clips_derived_at_load = audio::clips_derived_at_load();
        if (renderer) {
            report.threaded_pipelines = renderer->threaded_pipelines_made();
            report.threaded_pipelines_late = renderer->threaded_pipelines_late();
            report.threaded_stages = renderer->threaded_stages_made();
            report.play_worker_jobs_unfinished = renderer->threaded_jobs_unfinished();
            const renderer::Renderer::AssetCounts c = renderer->asset_counts();
            report.live_meshes = c.meshes;
            report.live_materials = c.materials;
            report.live_textures = c.textures;
        }
        report.collider_meshes = physics::bound_mesh_count();
        if (client_stream) client_stream->report(report.streaming);
        report.streaming.loading_longest_ns = loading_longest_ns;
        report.streaming.loading_render_longest_ns = loading_render_longest_ns;
        report.load_waits = core::frame_load_waits();
        if (playing) {
            const assets::MipBuildStats md = assets::mip_build_stats() - play_mips_base;
            report.play_mips_built = md.engine_total();
            report.play_mips_built_runtime = md.runtime_texture;
            report.play_mips_asset_bind = md.asset_bind;
            report.play_mips_derivation = md.derivation;
            report.play_mips_terrain = md.terrain;
            report.play_mips_water = md.water;
            report.play_mips_other = md.other;
            if (renderer) {
                const std::uint64_t rebound = renderer->asset_counts().rebound;
                report.play_rebound_assets = rebound >= play_rebound_base ? rebound - play_rebound_base : 0;
                const std::uint64_t asked = renderer->threaded_jobs_asked();
                report.play_worker_jobs = asked >= play_worker_base ? asked - play_worker_base : 0;
                const renderer::Renderer::AwaitCounts aw = renderer->await_counts();
                report.play_awaited_assets = aw.awaited >= play_awaited_base ? aw.awaited - play_awaited_base : 0;
                report.play_awaited_frames_peak = aw.frames_peak;
                const renderer::TextureStore::DerivedStats& ds = renderer->textures().derived_stats();
                report.play_textures_derived = ds.derived >= play_derived_base.derived ? ds.derived - play_derived_base.derived : 0;
                report.play_textures_decoded = ds.decoded >= play_derived_base.decoded ? ds.decoded - play_derived_base.decoded : 0;
                report.play_impostors_bound = renderer->impostor_count();
                const renderer::ImpostorWork impostors = impostor_work();
                report.play_impostors_made = impostors.baked;
                report.play_impostors_left = impostors.left;
            }
        }
        if (const renderer::StreamedAssets* s = active_streamer()) {
            const renderer::StreamedAssetCounters sc = s->counters();
            report.play_prefab_binds_async = sc.prefab_binds_async;
            report.play_prefab_upload_frames = sc.prefab_upload_frames;
            report.play_prefab_hurries = sc.prefab_hurries;
            report.play_prefab_hurry_ms = static_cast<double>(sc.prefab_hurry_ns) / 1e6;
            report.play_prefab_prepared_peak_bytes = sc.prefab_prepared_peak_bytes;
            report.play_bound_ahead_bytes = sc.ahead_bytes >= play_ahead_base ? sc.ahead_bytes - play_ahead_base : 0;
        }
        if (audio::engine().running()) report.audio = audio::engine().device_info().backend;
        {
            const std::lock_guard lock(opened_audio_mutex);
            if (report.audio == "none" && !opened_audio.empty()) report.audio = opened_audio;
            if (!opened_audio_error.empty()) report.issues.push_back("audio: " + opened_audio_error);
        }
        if (audio_attached) report.audio_sources = audio::source_report();
        if (world != nullptr) {
            report.entities = world->entity_count();
            report.world_hash = ecs::world_hash(*world);
            report.scenes = scripting::bindings::loaded_scenes(*world);
        }
        report.width = width;
        report.height = height;
        report.dynamic_gi = renderer && renderer->stats().scene_clipmap != renderer::SceneClipmapTier::Off;
        report.clipmap_bytes = 0;
        if (device) {
            report.gpu_memory_bytes = 0;
            report.transient_reserved = 0;
            report.transient_committed = 0;
            for (const rhi::MemoryUse& u : device->memory_by_name()) {
                if (u.deferred) continue;
                report.gpu_memory_bytes += u.bytes;
                report.transient_reserved += u.transient_reserved;
                if (u.transient_reserved != 0) report.transient_committed += u.bytes;
                if (u.name.starts_with("clipmap-")) report.clipmap_bytes += u.bytes;
            }
            report.transient_attachments = device->capabilities().transient_attachments;
            const auto mib = [](std::uint64_t b) { return std::to_string(b >> 20); };
            core::emit(core::Severity::Info, "player", "gpu memory: " + mib(report.gpu_memory_bytes) + " MiB by name; transient attachments " + (report.transient_attachments ? "on" : "off") + ", " +
                                                       mib(report.transient_reserved) + " MiB reserved, " + mib(report.transient_committed) + " MiB committed");
        }
        {
            std::uint64_t n = 0;
            if (gpu_frame_collected) {
                for (const std::uint32_t c : gpu_frame_hist) n += c;
            }
            report.gpu_frame_collected = gpu_frame_collected && n != 0;
            report.gpu_frames = n;
            const auto quantile = [&](std::uint64_t rank) { std::uint64_t seen = 0; for (std::size_t i = 0; i < gpu_frame_hist.size(); ++i) { seen += gpu_frame_hist[i]; if (seen > rank) return (static_cast<double>(i) + 0.5) * 0.05; } return 0.0; };
            if (report.gpu_frame_collected) {
                report.gpu_frame_median_ms = quantile(n / 2);
                report.gpu_frame_p95_ms = quantile(n * 95 / 100);
                core::emit(core::Severity::Info, "player", "frame gpu: median " + std::to_string(report.gpu_frame_median_ms) + " ms, p95 " + std::to_string(report.gpu_frame_p95_ms) + " ms over " + std::to_string(n) + " frames; scene " + std::to_string(report.render_width) + "x" + std::to_string(report.render_height) + " of " + std::to_string(width) + "x" + std::to_string(height));
            } else {
                core::emit(core::Severity::Info, "player", "frame gpu: not collected; scene " + std::to_string(report.render_width) + "x" + std::to_string(report.render_height) + " of " + std::to_string(width) + "x" + std::to_string(height));
            }
        }
        if (stage) {
            stop_splash();
            if (hidden) report.splash_pictures = stage->pictures() - pictures_at_load;
            take_stage_issues();
            const LoadingStats& l = stage->loading();
            report.loading_shown = l.shown;
            report.loading_frames = l.frames;
            report.loading_static_frames = l.static_frames;
            report.loading_longest_still_ns = l.longest_still_ns;
            report.loading_longest_still_words = l.longest_still_words;
            report.loading_play_frames = l.play_frames;
            report.loading_status_lines = l.status_lines;
            report.loading_engine_steps = progress.reached_steps();
            report.fade_largest_weight_step = l.largest_weight_step;
        }
        report.objects_shaders = progress.made(0);
        report.objects_warm = progress.made(1);
        if (!late_counted && objects_at_fade != 0) {
            report.objects_late = r::compiled_objects() - objects_at_fade;
            take_late();
            end_late();
        }
        if (objects_at_fade != 0) write_list();
        end_use();
        report.tier = std::string(renderer::water_weather_tier_name(render_settings.water_weather_tier));
    }

    void shutdown() {
        // the frames that answer a signal are over: the next one ends the process
        std::optional<platform::NextTerminationEnds> next_signal;
        if (termination_held) next_signal.emplace();
        if (bench_profiler_attached) {
            core::profiler_detach();
            bench_profiler_attached = false;
        }
        if (std::exchange(stencil_scans, false)) renderer::stop_stencil_scans();  // the job pool's stop waits for its jobs
        if (flipped_scan) std::exchange(flipped_scan, nullptr)->stop();
        if (termination_held) platform::set_session_end_handler(nullptr, nullptr);
        if (suspend_handler_set) {
            // an orderly end leaves no marker of a run that ended suspended
            platform::set_suspend_handler(nullptr, nullptr);
            platform::set_run_state_marker(nullptr, false);
            suspend_handler_set = false;
        }
        if (screen_before >= 0) (void)platform::set_keep_screen_on(screen_before != 0);
        screen_before = -1;
        if (settings_before) platform::set_late_input(previous_late_input);
        platform::set_back_default(true);
        if (controller_mappings_set) (void)platform::backend::set_controller_mappings(controller_mappings_before);
        controller_mappings_set = false;
        // the game's speech ends with its run: the thread joined, its last events taken, so a next run starts clean
        platform::speech::shutdown();
        std::vector<platform::speech::Event> spoken;
        (void)platform::speech::poll(spoken);
        if (speech_selected) platform::speech::select(platform::speech::Backend::System);
        speech_selected = false;
        // an orderly end before the first frame was no driver that killed the process
        note_indexed_failure();
        if (guard_open.exchange(false)) r::clear_guard(guard_dir);
        // a start that ended while the loader ran: it stops at its next step
        load_cancel.store(true);
        platform::join_thread(loader_thread);
        join_replay();
        scripting::bindings::set_input_loading(false);
        if (stage) stop_splash();
        if (loader_running) {
            jobs::adopt_main();
            schema::set_owner_thread();
            (void)scripting::managed_control(JAGE_CONTROL_RENDER_ADOPT);
        }
        render_thread.wait();
        {
            const core::BlockingLoad ends(core::BlockingLoad::Why::Teardown);
            unbind_streamer();
            prefab_assets.reset();
            close_client_stream();
            forget_named();
            closing_streams.clear();
            closing_assets.clear();
        }
        write_pending_shot(true);
        jobs::wait(shots_written);
        if (device) {
            close_recording();
            reap_finishing(true);
        }
        capture::wait_photos();
        if (device && !embedded) {
            if (frame_open) { device->end_frame(); frame_open = false; }
            device->wait_idle();
        }
        hardware_menu.reset();
#if JAGE_PLAYER_ANNOTATE_OVERLAY
        if (annotate_overlay) {
            if ((standalone || embedded) && annotate_overlay->open()) platform::backend::end_modal_input();
            annotate_overlay->close_overlay();
            annotate_follow_draft();
            annotate_copy.reset();
            annotate_overlay->release_device();
            annotate_overlay.reset();
        }
#endif
        if (annotate_service_bound) {
            annotate::set_service_available(false);
            annotate_service_bound = false;
        }
        render_thread.stop();
        if (class_chosen) {
            r::set_process_device_class(r::DeviceClass::None, {});
            r::set_process_facts_probe(r::FactsProbe::Full);
        }
        class_chosen = false;
        drain_destroyed_worlds();
        unbind_present_host();
        detail::unbind_protocol(&protocol);
        (void)protocol.stop();
        if (audio_attached) {
            game_frame.silence();
            audio::engine().stop();
            audio_attached = false;
        }
        // the settle job is done before its database goes; notes of later binds, kept ones and those of a run without the job are saved once here
        if (settle_done != nullptr) { jobs::wait(*settle_done); settle_done.reset(); }
        if (assets_bound_by_host && own_assets != nullptr && own_assets->verified_notes() > 0) (void)own_assets->save_settled();
        discard_prepared_gates();
        join_early_assets();
        end_use();
        if (standalone) {
            // the game's teardown starts no device; one a script started is stopped before the process's static destruction
            audio::set_run_without_audio(true);
            if (std::exchange(code_read, false)) scripting::forget_prepared_assemblies();  // a load given up took none of it
            scripts.reset();
            scripting::bindings::reset();
            if (settings_before) scripting::bindings::restore_run_settings(*settings_before);
            settings_before.reset();
            derivation_hold.reset();
            if (assets_bound_by_host) {
                if (scripting::bindings::bound_assets() == own_assets.get()) scripting::bindings::bind_assets(nullptr);
                assets_bound_by_host = false;
            }
            own_assets.reset();
            own_sim.reset();
            own_world.reset();
            audio::engine().stop();  // a device still opening beside a failed start too
            audio::engine().reset();  // the game's buses, groups, user volumes, music and pause go with the run
            audio::set_project_folder("");
            audio::set_run_without_audio(false);
        } else {
            derivation_hold.reset();
            embedded_hold.reset();
        }
        if (std::exchange(project_loaded, false)) scene::unload_project(this);  // the game's teardown still reads its settings
        if (device && frame_open && !embedded) {  // a script's last call into the renderer opened a frame through the gate
            device->end_frame();
            frame_open = false;
        }
        bool window_bound_here = false;
        if (renderer) {
            // a host another one bound over since leaves that one's binding and gate alone
            const auto lock = scripting::bindings::lock_services();
            if (scripting::bindings::bound_device() == device && services_host == this) {
                services_host = nullptr;
                window_bound_here = true;
                scripting::bindings::set_frame_capture_available(false);
                scripting::bindings::set_on_scene_bound(nullptr, nullptr);
                scripting::bindings::set_render_gate(nullptr, nullptr);
                scripting::bindings::bind_renderer(nullptr, nullptr);
            }
        }
        if (standalone || (embedded && window_bound_here)) scripting::bindings::bind_window(0, 0, 0);
        if (safe_area_simulated) { scripting::bindings::clear_screen_geometry(); safe_area_simulated = false; }
        if (stage && device && !embedded) device->wait_idle();
        stage.reset();
        quality_change.release();
        graph.reset();
        scripting::bindings::unbind_quality(&own_quality);
        scripting::bindings::reset_frame_metrics();
        renderer.reset();
        if (shader_profile_changed) { shaders::set_default_profile(previous_shader_profile); shader_profile_changed = false; }
        if (metal_quad_guard_changed) { shaders::set_metal_quad_guard(previous_metal_quad_guard); metal_quad_guard_changed = false; }
        if (device) {
            for (AsyncReadback& slot : async_readbacks) {
                if (slot.cmd != nullptr) device->destroy_command_list(slot.cmd);
                if (slot.buffer.handle.valid()) device->destroy(slot.buffer.handle);
            }
            async_readbacks.clear();
            for (AsyncReadback& slot : frame_async_readbacks) {
                if (slot.cmd != nullptr) device->destroy_command_list(slot.cmd);
                if (slot.buffer.handle.valid()) device->destroy(slot.buffer.handle);
            }
            frame_async_readbacks.clear();
            for (ReadbackBuffer& rb : free_readbacks) if (rb.handle.valid()) device->destroy(rb.handle);
            free_readbacks.clear();
            if (readback.valid()) device->destroy(readback);
            if (composite.valid()) device->destroy(composite);
            if (capture_target.valid()) device->destroy(capture_target);
            if (offscreen.valid()) device->destroy(offscreen);
            if (swapchain.valid()) device->destroy_swapchain(swapchain);
            // the owner's device draws on; what the host destroyed on it goes with the owner's frames
            if (!embedded) device->wait_idle();
            if (options.ends_process && options.shader_census && own_device != nullptr) {
                own_device->pipeline_cache_flush();
                (void)own_device.release();  // a software device takes minutes to free its pipelines one by one
            }
            own_device.reset();
            device = nullptr;
        }
        if (!embedded) platform::set_input_needs_focus(window, false);
        platform::set_ignore_unfocused_gamepads(true);
        if (standalone) platform::suspend_input(false);
        if (window != 0) platform::set_surface_lost_handler(nullptr, nullptr);
        contacts.cancel(window, options.native_input);
        keys.cancel(window);
        gamepads.cancel();
        if (hardware_class_disabled) { platform::set_class_from_hardware(true); hardware_class_disabled = false; }
        if (pinned_by_script) { platform::pin_device_class(platform::DeviceClass::None); pinned_by_script = false; }
        if (window != 0) platform::destroy_window(window);
        window = 0;
        if (owns_platform) platform::shutdown();
        owns_platform = false;
        if (termination_held) {
            // the host's end is complete: a Windows console close may end the process now
            platform::finish_termination();
            platform::restore_termination_handler();
            platform::set_termination_wait_ms(termination_wait_before);
        }
        termination_held = false;
    }
};

NamedCode read_named_code(std::string_view project) {
    NamedCode code;
    code.hashed = scripting::sources_hash(project, code.hash, code.why);
    return code;
}

void set_named_code(const NamedCode& code) {
    if (code.hashed) (void)scripting::set_running_code(code.hash, "the project's named assemblies");
    else (void)scripting::set_running_code("untrusted", code.why);
}

void set_named_code(std::string_view project) { set_named_code(read_named_code(project)); }

std::string game_name(const scene::Project& project) {
    return project.title();
}

// Of project.json alone, which every writer replaces whole: it waits for no step of the project's files and lists no folder.
GameCode project_game_code(std::string_view folder) {
    GameCode code;
    scene::Project project;
    std::string error;
    if (project.open(folder, error)) code = project_game_code(project);
    return code;
}

GameCode project_game_code(const scene::Project& project) {
    ProjectSettings s = read_settings(project);
    return {std::move(s.assemblies), std::move(s.modules)};
}

Host::Host(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Host::~Host() { assets::set_active_texture_table(""); }
void detail::attach_bench(Host& host, core::BenchSession* session) noexcept {
    host.impl_->bench = session;
    host.impl_->bench_external = session != nullptr;
}
bool Host::start(std::string& error) {
    if (impl_->embedded) { error = "the host runs already"; return false; }
    return impl_->start(error);
}
bool Host::attach(ecs::World& world, sim::Simulation& sim, std::string_view project, const scene::Document* document, std::string& error) { return impl_->attach(world, sim, project, document, error); }
bool Host::embed(const EmbedDesc& desc, std::string& error) { return impl_->embed(desc, error); }
bool Host::retarget(ecs::World& world, sim::Simulation* sim, const scene::Document* document, bool playing, std::string& error,
                    std::span<const std::shared_ptr<scene::Document>> persistent) {
    core::ProfileStep step("Game view and textures","Rendering");
    return impl_->retarget(world, sim, document, playing, error, persistent);
}
void Host::release_world() noexcept {
    if (impl_->embedded) impl_->forget_world();
}
void Host::set_window(platform::WindowId window) {
    if (!impl_->embedded) return;
    impl_->embed_window = window;
    scripting::bindings::bind_window(window, impl_->width, impl_->height, impl_->scale);
}
void Host::resize(std::uint32_t width, std::uint32_t height, float dpi_scale) {
    if (!impl_->embedded) return;
    impl_->pending_width = width;
    impl_->pending_height = height;
    impl_->pending_scale = dpi_scale;
}
void Host::pump() {
    if (impl_->embedded && !impl_->device_lost()) impl_->embedded_pump();
}
void Host::upload_without_picture() { impl_->upload_without_picture(); }
void Host::set_stream_world(std::string_view name) {
    if (impl_->embedded) impl_->options.stream_world = std::string(name);
}
StreamStart Host::stream_start() const {
    if (impl_->client_stream) return impl_->client_stream->start_state();
    return StreamStart{.stage = impl_->stream_due ? StreamStage::Reading : StreamStage::Running};
}
bool Host::start_drawn() const { return !impl_->client_stream || impl_->client_stream->start_drawn(); }
void Host::end_stream() { impl_->drop_stream(); }
void Host::start_anyway() { if (impl_->client_stream) impl_->client_stream->start_anyway(); }
void Host::set_change_asks(bool asks) { if (impl_->client_stream) impl_->client_stream->set_change_asks(asks); }
bool Host::streaming_settled() const { return !impl_->client_stream || impl_->client_stream->residency() == nullptr || impl_->client_stream->residency()->settled(); }
bool Host::stream_loading() const noexcept { return impl_->client_stream != nullptr && impl_->client_stream->holds_steps(); }
float Host::stream_progress() const noexcept { return impl_->client_stream == nullptr ? 1.0f : impl_->client_stream->progress(); }
bool Host::step_streaming(std::string& error) { return impl_->device_lost() || impl_->step_streaming(error); }
void Host::present_in_frame(float dt, bool whole_step) {
    if (impl_->embedded && !impl_->device_lost()) {
        impl_->owner_paused = whole_step;
        impl_->present_in_frame(dt);
    }
}
void Host::release_idle_transients() noexcept {
    if (impl_ == nullptr || !impl_->embedded) return;
    if (impl_->graph) impl_->graph->release_idle();
    if (impl_->renderer) impl_->renderer->release_idle_camera_graphs();
}
void Host::rest() noexcept {
    if (impl_->embedded && !impl_->device_lost()) impl_->rest();
}
rhi::TextureHandle Host::target() const noexcept { return impl_->embedded && !impl_->target_blank ? impl_->offscreen : rhi::TextureHandle{}; }
renderer::Renderer* Host::renderer() noexcept { return impl_->embedded ? impl_->renderer.get() : nullptr; }
bool Host::mirrored_scan_pending() const noexcept { return impl_->flipped_scan != nullptr; }
bool Host::stencil_pending() const noexcept { return impl_->stencil_pending || (impl_->renderer && impl_->renderer->stencil_turns()); }
std::size_t Host::prefabs_pending() const { return impl_->prefabs_pending(); }
std::size_t Host::assets_pending() const { return impl_->assets_pending(); }
bool Host::bind_document(scene::Project& project, assets::Database& db, const scene::Document& document, std::string& error, bool effects_now) {
    if (renderer() == nullptr) { error = "no embedded renderer to bind into"; return false; }
    return renderer::bind_project_assets(*impl_->renderer, project, db, document, error, &impl_->render_settings, renderer::Renderer::AssetOwner::Scenes, {}, effects_now ? renderer::BindReads::LeaveDrawn : renderer::BindReads::LeaveAwaited);
}
bool Host::index_under_way() const {
    const renderer::StreamedAssets* const s = impl_->active_streamer();
    return s != nullptr && s->index_under_way();
}
std::string Host::pending_names() const { const renderer::StreamedAssets* s = impl_->active_streamer(); return s != nullptr ? s->pending_names() : std::string(); }
std::string Host::late_chunks() const {
    const streaming::Residency* r = impl_->client_stream ? impl_->client_stream->residency() : nullptr;
    return r != nullptr ? r->queued_names(true) : std::string();
}
bool Host::refresh_streamed_assets(std::string& error) {
    renderer::StreamedAssets* const s = impl_->active_streamer();
    if (s == nullptr) return true;
    if (!impl_->embedded) return s->refresh(error);
    s->refresh_beside();
    return true;
}
Host::ReplacedAssets Host::replaced_assets() const {
    const renderer::StreamedAssets* const s = impl_->active_streamer();
    if (s == nullptr) return {};
    const renderer::StreamedAssetCounters c = s->counters();
    return {c.replaced, c.replacing};
}
double Host::last_gpu_frame_ms() const noexcept { return static_cast<double>(impl_->last_gpu_frame_ns) / 1e6; }
std::uint64_t Host::last_graph_waited(rhi::QueueType waiting, rhi::QueueType signaling) const noexcept {
    return impl_ != nullptr && impl_->graph ? impl_->graph->waited(waiting, signaling) : 0;
}
void Host::request_quality(std::string_view spec) {
    if (!impl_->renderer) return;
    const auto lock = scripting::bindings::lock_services();
    impl_->request_change(std::string(spec));
}
bool Host::frame() {
    if (impl_->embedded) return false;  // an embedded host's owner calls present_in_frame()
    if (platform::crash_run_note_due()) {
        jobs::JobDesc d;
        d.name = "crash-run-note";
        d.subsystem = "platform";
        d.background = true;
        d.fn = &platform::note_crash_run;
        jobs::run(std::move(d));
    }
    const bool more = impl_->frame();
    if (!more) {
        impl_->startup_state = Impl::State::Ended;
        impl_->finish_report();
    }
    return more;
}
void Host::present(float dt) {
    if (!impl_->device_lost()) impl_->present(dt);
}
void Host::handle_event(const platform::Event& e) { impl_->handle_event(e); }
int Host::run() {
    if (impl_->embedded) {
        impl_->report.failure = "an embedded host is presented by its owner, never run";
        return 3;
    }
    (void)impl_->run();
    impl_->finish_report();
    return impl_->report.exit_code;
}
void Host::set_exposure_seconds(double seconds, double since) noexcept { impl_->exposure_seconds = seconds; impl_->exposure_since = since; }
void Host::set_exposure_start(const renderer::MeteredExposure& known, bool holds) noexcept { impl_->exposure_known = known; impl_->exposure_holds = holds; }
bool Host::exposure_waits() const noexcept { return impl_->exposure_waits; }
void Host::set_picture_waits(bool on) { impl_->set_picture_waits(on); }
void Host::set_stand_in_surfaces(bool on) { impl_->set_stand_in_surfaces(on); }
void Host::set_environment_beside(bool on) { impl_->environment_beside = on; }
void Host::capture_next_frame() noexcept { impl_->capture_requested = true; }
bool Host::captured_splash() const noexcept {
    impl_->render_thread.wait();
    return impl_->capture_ready && impl_->capture_of_splash;
}
bool Host::captured(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height) {
    impl_->render_thread.wait();
    if (!impl_->capture_ready) return false;
    rgba = impl_->capture_pixels;
    width = impl_->capture_width;
    height = impl_->capture_height;
    return true;
}
std::uint32_t Host::async_capture_buffer_count() const noexcept {
    impl_->render_thread.wait();
    std::uint32_t n = 0;
    for (const Impl::AsyncReadback& a : impl_->async_readbacks) if (a.buffer.handle.valid()) ++n;
    for (const Impl::AsyncReadback& a : impl_->frame_async_readbacks) if (a.buffer.handle.valid()) ++n;
    for (const Impl::ReadbackBuffer& b : impl_->free_readbacks) if (b.handle.valid()) ++n;
    return n;
}
void Host::set_glyph_clock_wall(bool on) noexcept {
    impl_->glyph_clock_wall = on;
    impl_->report.glyph_clock_wall = on;
    scripting::bindings::set_ui_glyph_clock(on);
}
platform::WindowId Host::window() const noexcept { return impl_->window; }
bool Host::closed() const noexcept { return impl_->closed; }
const Report& Host::report() const noexcept JAGE_LIFETIMEBOUND { return impl_->report; }
ecs::World* Host::presented_world() const noexcept { return impl_->resolve_presented_world(); }
bool annotate_overlay_built() noexcept { return JAGE_PLAYER_ANNOTATE_OVERLAY != 0; }
bool Host::annotate_overlay_open() const noexcept { return impl_->annotate_is_open(); }
std::vector<std::array<float, 2>> Host::annotate_draft_pins() const {
    std::vector<std::array<float, 2>> out;
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    if (impl_->annotate_overlay) for (const annotate::Pin& p : impl_->annotate_overlay->pins()) out.push_back(p.position);
#endif
    return out;
}
std::shared_ptr<annotate::KeptDraft> Host::take_annotate_draft() {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    if (impl_->annotate_overlay && impl_->annotate_overlay->has_draft()) {
        if ((impl_->standalone || impl_->embedded) && impl_->annotate_overlay->open()) platform::backend::end_modal_input();
        impl_->annotate_overlay->close_overlay();
        if (impl_->annotate_clips) impl_->annotate_clips->resume(impl_->capture_clock());
        impl_->annotate_follow_draft();
        auto kept = std::make_shared<annotate::KeptDraft>();
        kept->desk = impl_->annotate_overlay->take_desk();
        kept->copy = std::move(impl_->annotate_copy);
        return kept;
    }
#endif
    return nullptr;
}
void Host::give_annotate_draft(std::shared_ptr<annotate::KeptDraft> draft) {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    if (draft && impl_->annotate_overlay && !impl_->annotate_overlay->open()) {
        impl_->annotate_overlay->keep(std::move(draft->desk));
        impl_->annotate_copy = std::move(draft->copy);
    }
#else
    (void)draft;
#endif
}
std::function<std::string()> Host::annotate_draft_keeper(std::uint64_t& state) {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    impl_->annotate_follow_draft();
    if (!impl_->annotate_overlay || !impl_->annotate_overlay->has_draft()) return {};
    if (impl_->annotate_copy) return impl_->annotate_copy->keeper(state);
    return [why = impl_->annotate_copy_error] { return why; };
#else
    (void)state;
    return {};
#endif
}
bool Host::discard_annotate_draft() {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    if (!impl_->annotate_overlay || !impl_->annotate_overlay->discard()) return false;
    impl_->annotate_follow_draft();
    return true;
#else
    return false;
#endif
}
platform::CursorShape Host::annotate_cursor() const noexcept {
#if JAGE_PLAYER_ANNOTATE_OVERLAY
    if (impl_->annotate_overlay) return impl_->annotate_overlay->cursor_shape();
#endif
    return platform::CursorShape::Arrow;
}
void Host::set_on_annotate_saved(std::function<void(const std::string&)> cb) { impl_->on_annotate_saved = std::move(cb); }

namespace detail {

bool recapture_settled(const Host& host) noexcept {
    if (!host.impl_) return true;
    return !host.impl_->client_stream || host.impl_->client_stream->settled();
}

bool recapture_capture_frame(Host& host, bool with_telemetry, std::vector<std::uint8_t>& rgba,
                             std::uint32_t& width, std::uint32_t& height,
                             annotate::Telemetry& telemetry_out, std::string& error) {
    if (!host.impl_ || !host.impl_->device) {
        error = "no graphics device available for capture";
        return false;
    }
    telemetry_out = {};
    rgba.clear();
    rhi::wait_for_pause(*host.impl_->device);
    if (!host.impl_->annotate_capture_held_frame(rgba, telemetry_out, with_telemetry)) {
        error = "failed to capture rendered frame";
        return false;
    }
    width = host.impl_->width;
    height = host.impl_->height;
    return true;
}

bool recapture_pick_3d(Host& host, float px, float py, annotate::Pick3D& out) {
    if (!host.impl_) return false;
    Host::Impl& m = *host.impl_;
    ecs::World* drawn = m.current_presented_world();
    if (drawn == nullptr || m.width == 0 || m.height == 0) return false;
    renderer::Camera cam{};
    scene::Mat4 cam_world{};
    bool has_cam = false;
    if (m.recapture_view_ready) {
        cam = m.recapture_view.camera;
        cam_world = m.recapture_view.world;
        has_cam = true;
    } else {
        const std::vector<renderer::CameraEntry> cams = renderer::cameras_in_render_order(*drawn);
        for (auto it = cams.rbegin(); it != cams.rend(); ++it) {
            if (it->camera.target_texture.id != 0) continue;
            cam = it->camera;
            cam_world = it->world;
            has_cam = true;
            if (const auto* grid = drawn->get_read<scene::Camera2D>(it->entity)) (void)renderer::fit_camera_2d(*grid, m.width, m.height, cam, cam_world);
            break;
        }
    }
    if (!has_cam) return false;
    annotate::Pick3DContext pctx;
    const std::shared_ptr<const assets::Manifest> pick_manifest = m.own_assets ? m.own_assets->manifest_snapshot() : nullptr;
    pctx.world = drawn;
    pctx.renderer = m.renderer.get();
    pctx.stream_index = m.client_stream ? m.client_stream->index() : nullptr;
    pctx.stream_residency = m.client_stream ? m.client_stream->residency() : nullptr;
    pctx.manifest = pick_manifest.get();
    pctx.assets_db = m.own_assets.get();
    pctx.project_folder = m.project.folder();
    if (!m.options.recapture_scenes.empty()) pctx.active_scene_name = m.options.recapture_scenes.front();
    else pctx.active_scene_name = m.options.scene;
    pctx.ray = renderer::screen_point_to_ray(cam, cam_world, m.width, m.height, {px + 0.5f, py + 0.5f});
    pctx.far_plane = cam.far_plane;
    return annotate::pick_3d(pctx, out);
}

annotate::WorldInfo recapture_world_info(const Host& host) {
    annotate::WorldInfo w;
    if (!host.impl_) return w;
    const Host::Impl& m = *host.impl_;
    if (m.world != nullptr) {
        w.scenes = scripting::bindings::loaded_scenes(*m.world);
        if (!w.scenes.empty()) w.scene = w.scenes.front();
        else if (!m.options.recapture_scenes.empty()) w.scene = m.options.recapture_scenes.front();
        else w.scene = m.options.scene;
        const ecs::TypeId origin_cid = ecs::type_id<scene::SceneOrigin>();
        for (const auto& arch : m.world->archetypes()) {
            bool has_origin = false;
            for (const auto& col : arch->columns()) if (col.type == origin_cid) { has_origin = true; break; }
            if (!has_origin || arch->chunk_count() == 0 || arch->chunk_rows(0) == 0) continue;
            const ecs::Entity oe = arch->entity_at(0, 0);
            if (const scene::SceneOrigin* so = m.world->get<scene::SceneOrigin>(oe)) {
                w.floating_origin_ecef = {so->ecef.x, so->ecef.y, so->ecef.z};
                break;
            }
        }
    }
    w.streamed_world = m.options.stream_world;
    if (m.client_stream && m.client_stream->index() != nullptr && m.client_stream->residency() != nullptr) {
        w.active_chunks = annotate::collect_active_chunks(*m.client_stream->index(), *m.client_stream->residency());
    }
    return w;
}

annotate::CameraPose recapture_effective_camera(const Host& host) {
    annotate::CameraPose pose;
    if (!host.impl_) return pose;
    const Host::Impl& m = *host.impl_;
    if (m.options.recapture_camera.has_value()) {
        pose = *m.options.recapture_camera;
        if (m.height > 0) pose.aspect = static_cast<float>(m.width) / static_cast<float>(m.height);
        return pose;
    }
    if (m.world != nullptr) {
        const std::vector<renderer::CameraEntry> cams = renderer::cameras_in_render_order(*m.world);
        for (auto it = cams.rbegin(); it != cams.rend(); ++it) {
            if (it->camera.target_texture.id != 0) continue;
            const float* mat = it->world.m;
            pose.eye = {mat[12], mat[13], mat[14]};
            pose.forward = {-mat[8], -mat[9], -mat[10]};
            pose.up = {mat[4], mat[5], mat[6]};
            pose.vfov = it->camera.fov;
            pose.near_plane = it->camera.near_plane;
            pose.far_plane = it->camera.far_plane;
            pose.orthographic = it->camera.orthographic;
            pose.ortho_size = it->camera.ortho_size;
            pose.aspect = m.height > 0 ? static_cast<float>(m.width) / static_cast<float>(m.height) : 1.0f;
            pose.exposure_ev100 = static_cast<float>(renderer::camera_ev100(it->camera));
            pose.post_processing = it->camera.post_processing;
            break;
        }
    }
    return pose;
}

std::string recapture_backend_name(const Host& host) {
    return host.impl_ ? host.impl_->report.backend : std::string{};
}

std::string recapture_quality_tier(const Host& host) {
    return host.impl_ ? host.impl_->quality_tier : std::string{};
}

}  // namespace detail

void present_world(ecs::World* world) noexcept {
    if (world != nullptr) scripting::bindings::keep_world(*world);  // a frame draws it under the services lock
    {
        const std::lock_guard lock(g_present_mutex);
        g_present_override = world;
    }
    g_present_generation.fetch_add(1, std::memory_order_release);
}

ecs::World& shown_world(ecs::World& host, std::uint64_t shown) {
    {
        const std::lock_guard lock(g_present_mutex);
        if (g_present_override != nullptr) return *g_present_override;
    }
    ecs::World* client = joined_world_with_camera(shown);
    return client != nullptr ? *client : host;
}

void advance_movies(double seconds) {
    void (*step)(void*, double) = nullptr;
    void* host = nullptr;
    {
        const std::lock_guard lock(g_present_mutex);
        step = g_active_movies_fn;
        host = g_active_destroyed_ctx;
    }
    if (step != nullptr) step(host, seconds);
}

ecs::World* presented_world() noexcept {
    const std::lock_guard lock(g_present_mutex);
    if (g_active_host_fn != nullptr) return g_active_host_fn(g_active_host_ctx, g_present_override);
    return g_present_override;
}

void Host::Impl::sync_audio_world(ecs::World* drawn) {
    drain_destroyed_worlds();
    if (audio_attached && drawn != nullptr) game_frame.follow(*drawn, project_folder);
}

}  // namespace jage::player
