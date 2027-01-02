// The application service: Application, QualitySettings, Screen, SystemInfo and preferences as JAGE calls (chapter 04).
#include "jage/platform/profile_recording.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/long_frames.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/deadline.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/localized_assets.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::scripting::bindings::detail {

// Past the grace the process ends with exit code 4, whatever an Ending handler does.
namespace {
struct QuitGrace {
    std::string log;
    std::mutex mutex;         // token and grace_ms, against the deadline's thread
    std::uint64_t token = 0;  // the armed deadline's token, 0 when none is held
    int grace_ms = 0;         // the grace the held token was armed with
    std::unique_ptr<platform::Deadline> deadline;  // from an arm to the stop that joins its thread; under the services' lock
};
QuitGrace& quit_grace() {
    static auto* g = new QuitGrace();
    return *g;
}
void quit_grace_passed(std::uint64_t token, std::int64_t, void* user) {
    QuitGrace& g = *static_cast<QuitGrace*>(user);
    const std::lock_guard lock(g.mutex);
    if (token != g.token) return;
    core::emit(core::Severity::Error, "app", "the game's Ending handlers did not finish within " + std::to_string(g.grace_ms) + " ms: the process ends. "
               "Error code 4 (SF-WD-1). The game stopped responding. Log: " + g.log +
               "\nFehlercode 4 (SF-WD-1). Das Spiel reagiert nicht mehr. Protokoll: " + g.log);
    (void)std::fflush(stdout);
    (void)std::fflush(stderr);
    assets::DerivationCache::remove_process_hold_files();  // _Exit runs no destructor, so no PinScope removes its file
    scripting::clr_forget_runtime_files();
    platform::exit_now(kQuitGraceExitCode);
}
}  // namespace

void quit_watchdog_start() noexcept {
    Host& h = host();
    if (h.editor || (h.quit_watch & 2u) == 0 || h.quit_grace_ms <= 0) return;
    QuitGrace& g = quit_grace();
    if (g.deadline != nullptr) return;
    auto d = std::make_unique<platform::Deadline>(&quit_grace_passed, &g);
    const std::int64_t limit_ns = std::int64_t{h.quit_grace_ms} * 1'000'000;
    std::uint64_t armed = 0;
    {
        const std::lock_guard lock(g.mutex);
        g.grace_ms = h.quit_grace_ms;
        armed = d->arm(limit_ns);
        g.token = armed;
    }
    if (armed != 0) g.deadline = std::move(d);
    else core::emit(core::Severity::Warning, "app", "no deadline thread: the game's Ending handlers run without a time limit");
}

bool quit_watchdog_running() noexcept {
    QuitGrace& g = quit_grace();
    const std::lock_guard lock(g.mutex);
    return g.token != 0;
}

void quit_watchdog_stop() noexcept {
    QuitGrace& g = quit_grace();
    {
        const std::lock_guard lock(g.mutex);
        g.token = 0;
    }
    g.deadline.reset();
}

void quit_request(int reason, int code, bool askable) noexcept {
    Host& h = host();
    if (reason == kQuitBySessionEnd && (h.quit_watch & 2u) == 0) {
        if (auto drain = menu_hooks().drain_storage) drain();
    }
    if (!askable || reason == kQuitByCode || reason >= kQuitBySessionEnd) {
        if (h.quit_state < 2) {
            h.quit_state = 2;
            h.quit_reason = reason;
            h.quit_code = code;
            quit_watchdog_start();
        } else if (reason == kQuitByCode) h.quit_code = code;
        return;
    }
    if (h.quit_state == 0) {
        h.quit_state = 1;
        h.quit_reason = reason;
        h.quit_code = code;
    }
}

bool quit_ready(int& code) noexcept {
    Host& h = host();
    if (h.quit_state == 1 && (h.quit_watch & 1u) == 0) {
        h.quit_state = 2;
        quit_watchdog_start();
    }
    if (h.quit_state == 2 && (h.quit_watch & 2u) == 0) {
        if (auto drain = menu_hooks().drain_storage) drain();
        h.quit_state = 3;
        quit_watchdog_stop();  // the handler left after the end was decided: nothing is due any more
    }
    if (h.quit_state != 3) return false;
    code = h.quit_code;
    return true;
}

void quit_reset() noexcept {
    Host& h = host();
    quit_watchdog_stop();
    h.quit_state = 0;
    h.quit_reason = 0;
    h.quit_watch = 0;
    h.quit_code = 0;
    h.quit_refused = false;
    h.quit_grace_ms = h.quit_grace_default_ms;
}

float g_lod_bias = 1.0f;  // Quality.LodBias, the LOD groups' bias; hosts pass it in RenderSettings
std::uint8_t g_water_weather_tier = 0;  // the water and weather tier a script chose, 0 the host's settings; hosts pass it in RenderSettings
std::atomic<bool> g_freeze_culling{false};  // the frozen-culling debug switch a script set; hosts pass it in RenderSettings
std::atomic<std::int64_t> g_last_frame_ns{-1};
std::atomic<std::int64_t> g_last_cpu_busy_ns{-1};
std::atomic<std::int64_t> g_last_render_thread_ns{-1};
std::atomic<std::int64_t> g_last_gpu_frame_ns{-1};
std::atomic<bool> g_gpu_timing_bound{false};
std::atomic<bool> g_gpu_timing_forced{false};
std::atomic<std::uint32_t> g_managed_profiler_consumers{0};
std::mutex g_startup_metrics_mutex;
StartupMetrics g_startup_metrics{};

renderer::QualitySettings* g_quality = nullptr;
float g_quality_lod_base = 0;
bool g_quality_missing_said = false;
std::string g_first_start;

namespace {

// A run nothing draws takes no graphics setting: its first refused call says so.
bool quality_taken(std::string_view call, std::string_view what) {
    if (g_quality != nullptr) return true;
    if (!std::exchange(g_quality_missing_said, true))
        core::emit(core::Severity::Info, "quality", "Quality." + std::string(call) + "(" + std::string(what) + ") has no effect: nothing draws this run (a server, a run without graphics or a test); said once a run");
    return false;
}
std::uint32_t quality_get(const char* key, std::uint32_t length, char* out, std::uint32_t capacity) {
    const auto* f = g_quality != nullptr ? g_quality->get(view(key, length)) : nullptr;
    return f != nullptr ? copy_out(f->state.state, out, capacity) : UINT32_MAX;
}
std::int32_t quality_set(const char* key, std::uint32_t length, const char* value, std::uint32_t n, std::uint32_t player_choice) {
    if (player_choice == 2 && !value && n == 0) {
        const auto name = view(key, length);
        const auto* feature = renderer::find_render_feature_key(name);
        return quality_taken("Unset", name) && feature && feature->sw != renderer::SwitchKind::None && g_quality->unset(name) ? 1 : 0;
    }
    return quality_taken("Set", view(key, length)) && player_choice <= 1 && g_quality->set(view(key, length), view(value, n), player_choice == 1 ? renderer::QualitySource::Player : renderer::QualitySource::Game) ? 1 : 0;
}
std::uint32_t quality_count() { return g_quality != nullptr ? static_cast<std::uint32_t>(g_quality->requested().features.size()) : 0; }
std::uint32_t quality_feature(std::uint32_t index, std::uint32_t field, char* out, std::uint32_t capacity) {
    if (index >= quality_count()) return UINT32_MAX;
    const auto& f = g_quality->requested().features[index];
    switch (field) {
        case 0: return copy_out(f.key->key, out, capacity);
        case 1: return copy_out(f.state.state, out, capacity);
        case 2: return copy_out(renderer::quality_source_name(f.state.source), out, capacity);
        case 3: return copy_out(f.state.reason, out, capacity);
        case 4: return copy_out(renderer::apply_class_name(f.key->apply), out, capacity);
        case 5: return copy_out(renderer::cost_class_name(f.key->cost), out, capacity);
        case 6: return copy_out(f.active_state, out, capacity);
        case 7: return copy_out(f.restart_required ? "true" : "false", out, capacity);
        case 8: return copy_out(f.key->group, out, capacity);
        case 9: return copy_out(f.key->label, out, capacity);
        case 10: return copy_out(f.key->description, out, capacity);
        case 11: return copy_out(f.key->states, out, capacity);
        default: return UINT32_MAX;
    }
}
std::int32_t quality_lock(const char* key, std::uint32_t length, std::int32_t locked) {
    return quality_taken("Lock", view(key, length)) && g_quality->lock(view(key, length), locked != 0) ? 1 : 0;
}
std::int32_t quality_save() { return quality_taken("Save", {}) && g_quality->save() ? 1 : 0; }
std::uint64_t quality_generation() { return g_quality != nullptr ? g_quality->generation() : 0; }
std::uint32_t quality_tier(char* out, std::uint32_t capacity) {
    return g_quality != nullptr ? copy_out(g_quality->active().tier, out, capacity) : 0;
}
std::uint32_t quality_tiers(char* out, std::uint32_t capacity) {
    if (g_quality == nullptr) return 0;
    std::string joined;
    for (const std::string& name : g_quality->tiers()) {
        if (!joined.empty()) joined.push_back('\n');
        joined += name;
    }
    return copy_out(joined, out, capacity);
}
std::int32_t quality_set_tier(const char* tier, std::uint32_t length) {
    return quality_taken("SetTier", view(tier, length)) && g_quality->set_tier(view(tier, length)) ? 1 : 0;
}
std::int32_t quality_change_pending() {
    return g_quality != nullptr && g_quality->live_change_pending() ? 1 : 0;
}

}  // namespace

namespace {
// a listed link below the project is followed only when it resolves inside it; a project without a bound root lists as before
bool inside_project(const std::string& relative) {
    const std::shared_ptr<const platform::ResolvedRoot> root = project_root();
    std::string full, error;
    return root == nullptr || root->inside(relative, full, error);
}
}  // namespace

std::string read_project_version() {
    // a built game's version is its manifest's (bind_built_version), never its packed project.json
    if (!platform::read_only_root(project_folder()).empty()) return {};
    std::string text;
    if (platform::read_text(platform::join(project_folder(), "project.json"), text)) {
        core::json::Value doc;
        core::json::ParseError error;
        if (core::json::parse(text, doc, error)) {
            const auto* settings = doc.find("settings");
            const auto* player = settings != nullptr ? settings->find("player") : nullptr;
            const auto* version = player != nullptr ? player->find("version") : nullptr;
            if (version != nullptr && version->type() == core::json::Type::String) return version->as_string();
        }
    }
    return {};
}

namespace {

std::string_view game_version() {
    return host().project_version.empty() ? core::kDefaultProductVersion : std::string_view(host().project_version);
}

std::uint32_t loose_data_path(scripting::TextOutput out) {
    return copy_out(host().built_project ? absolute_folder(platform::loose_data_path()) : project_folder(), out);
}

// The window's safe area (points) and orientation: the host's word where it gave one, else what the window system reports.
bool screen_geometry(platform::SafeArea& area, platform::ScreenOrientation& orientation) {
    if (host().geometry) {
        area = host().safe_area;
        orientation = host().orientation;
        return true;
    }
    platform::WindowState s;
    if (host().window == 0 || !platform::window_state(host().window, s)) return false;
    area = s.safe_area;
    orientation = s.orientation;
    return true;
}

// One inset of the safe area in the bound target's pixels: points times the pixels per point the host bound.
std::int64_t safe_area_inset(std::uint32_t setting) {
    platform::SafeArea a;
    platform::ScreenOrientation o = platform::ScreenOrientation::Unknown;
    if (!screen_geometry(a, o)) return 0;
    const float points = setting == JAGE_APP_SAFE_AREA_LEFT ? a.left : setting == JAGE_APP_SAFE_AREA_TOP ? a.top : setting == JAGE_APP_SAFE_AREA_RIGHT ? a.right : a.bottom;
    return core::saturate_cast<std::int64_t>(std::round(points * pointer_scale()));
}

// what the last frame said, for every thread; the frame thread itself asks the host
std::atomic<std::int32_t> g_world_loading{0}, g_world_permille{1000};
std::atomic<bool> g_waits_for_ground{false};
std::atomic<std::uint64_t> g_world_loading_thread{0};
bool (*g_world_loading_now)(void*) = nullptr;
void* g_world_loading_context = nullptr;
std::int64_t world_loading_state() {
    if (g_world_loading_now == nullptr || g_world_loading_thread.load(std::memory_order_relaxed) != platform::current_thread_id()) return g_world_loading.load(std::memory_order_relaxed);
    return g_world_loading_now(g_world_loading_context) ? std::max(g_world_loading.load(std::memory_order_relaxed), 1) : 0;
}

std::int64_t get(std::uint32_t setting) {
    switch (setting) {
        case JAGE_APP_LATE_INPUT: return platform::late_input() ? 1 : 0;
        case JAGE_APP_TARGET_FRAME_RATE: return platform::target_frame_rate();
        case JAGE_APP_VSYNC_COUNT: return platform::vsync_count();
        case JAGE_APP_BATCH_MODE: return platform::batch_mode() ? 1 : 0;
        case JAGE_APP_SERVER: return platform::process_role() == platform::ProcessRole::Server ? 1 : 0;
        case JAGE_APP_EDITOR: return host().editor ? 1 : 0;
        case JAGE_APP_PLAYING: return host().playing ? 1 : 0;
        case JAGE_APP_SCREEN_WIDTH: return host().width;
        case JAGE_APP_SCREEN_HEIGHT: return host().height;
        case JAGE_APP_PROCESSOR_COUNT: return platform::hardware_threads();
        case JAGE_APP_MEMORY_MB: return static_cast<std::int64_t>(platform::physical_memory_bytes() / (1024 * 1024));
        case JAGE_APP_DEBUG_BUILD: return is_development_build() ? 1 : 0;
        case JAGE_APP_LOD_BIAS_PERCENT: return static_cast<std::int64_t>(g_lod_bias * 100.0f + 0.5f);
        case JAGE_APP_GRAPHICS_MEMORY_MB: return host().device != nullptr ? static_cast<std::int64_t>(host().device->capabilities().device_memory / (1024 * 1024)) : 0;
        case JAGE_APP_ASYNC_COPY: return host().device != nullptr && host().device->capabilities().async_copy ? 1 : 0;
        case JAGE_APP_GRAPHICS_VENDOR_ID: return host().device != nullptr ? static_cast<std::int64_t>(host().device->capabilities().vendor_id) : 0;
        case JAGE_APP_GRAPHICS_DEVICE_ID: return host().device != nullptr ? static_cast<std::int64_t>(host().device->capabilities().device_id) : 0;
        case JAGE_APP_PROFILER_RECORD: return platform::play_recorder().busy() ? 1 : 0;
        case JAGE_APP_LONG_FRAMES: return core::LongFrames::recording() ? 1 : 0;
        case JAGE_APP_PROFILER_LOST: return static_cast<std::int64_t>(platform::play_recorder().lost());
        case JAGE_APP_PROFILER_ATTACH: return static_cast<std::int64_t>(core::profiler_consumers());
        case JAGE_APP_GPU_FRAME_NS: return g_gpu_timing_bound.load(std::memory_order_acquire) ? g_last_gpu_frame_ns.load(std::memory_order_relaxed) : -1;
        case JAGE_APP_WORLD_LOADING: return world_loading_state();
        case JAGE_APP_LIGHTING_SETTLED: return host().lighting.settled ? 1 : 0;
        case JAGE_APP_WAITS_FOR_GROUND: return g_waits_for_ground.load(std::memory_order_relaxed) ? 1 : 0;
        case JAGE_APP_WORLD_LOAD_PERMILLE: return world_loading_state() != 0 && g_world_loading.load(std::memory_order_relaxed) == 0 ? 0 : g_world_permille.load(std::memory_order_relaxed);
        case JAGE_APP_CPU_BUSY_NS: return g_last_cpu_busy_ns.load(std::memory_order_relaxed);
        case JAGE_APP_FRAME_NS: return g_last_frame_ns.load(std::memory_order_relaxed);
        case JAGE_APP_RENDER_THREAD_NS: return g_last_render_thread_ns.load(std::memory_order_relaxed);
        case JAGE_APP_STARTUP_READY: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.ready ? 1 : 0; }
        case JAGE_APP_STARTUP_FIRST_FRAME_NS: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.first_frame_ns; }
        case JAGE_APP_STARTUP_FIRST_PIXEL_NS: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.first_pixel_ns; }
        case JAGE_APP_STARTUP_SHADERS_SOURCE: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.shaders_from_source); }
        case JAGE_APP_STARTUP_SHADERS_LIBRARY: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.shaders_from_library); }
        case JAGE_APP_STARTUP_PIPELINES: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.pipelines); }
        case JAGE_APP_STARTUP_SHADER_NS: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.shader_ns; }
        case JAGE_APP_STARTUP_PIPELINE_NS: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.pipeline_ns; }
        case JAGE_APP_STARTUP_REPLAY_NS: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.replay_ns; }
        case JAGE_APP_STARTUP_REPLAYED_PIPELINES: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.replayed_pipelines); }
        case JAGE_APP_STARTUP_PIPELINE_HITS: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.pipeline_hits); }
        case JAGE_APP_STARTUP_PIPELINE_MISSES: { const std::lock_guard l(g_startup_metrics_mutex); return static_cast<std::int64_t>(g_startup_metrics.pipeline_misses); }
        case JAGE_APP_STARTUP_REPLAY_IN_PLAY: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.replay_in_play ? 1 : 0; }
        case JAGE_APP_STARTUP_REPLAY_DONE: { const std::lock_guard l(g_startup_metrics_mutex); return g_startup_metrics.replay_done ? 1 : 0; }
        case JAGE_APP_HEADLESS: return host().headless ? 1 : 0;
        case JAGE_APP_OFFSCREEN: return host().offscreen ? 1 : 0;
        case JAGE_APP_IN_START_GATE: return host().in_start_gate ? 1 : 0;
        case JAGE_APP_HOSTED: return host().window != 0 && platform::window_hosted(host().window) ? 1 : 0;
        case JAGE_APP_ON_BATTERY: return platform::power_source() == platform::PowerSource::Battery ? 1 : 0;
        case JAGE_APP_FOCUSED: return host().focused >= 0 ? host().focused : host().window == 0 || platform::window_focused(host().window) ? 1 : 0;
        case JAGE_APP_WINDOW_MODE: {
            if (host().window == 0) return host().window_mode >= 0 ? host().window_mode : 0;
            const auto live = static_cast<std::int64_t>(platform::window_mode(host().window));
            return live != 0 ? live : (host().window_mode >= 0 ? host().window_mode : 0);
        }
        case JAGE_APP_WATER_WEATHER_TIER: {
            if (g_quality == nullptr) return g_water_weather_tier;
            renderer::WaterWeatherTier tier = renderer::WaterWeatherTier::Auto;
            if (const auto* f = g_quality->get("water.tier")) (void)renderer::parse_water_weather_tier(f->state.state, tier);
            return static_cast<std::int64_t>(tier);
        }
        case JAGE_APP_FREEZE_CULLING: return g_freeze_culling.load(std::memory_order_relaxed) ? 1 : 0;
        case JAGE_APP_START_YAW: return std::bit_cast<std::int64_t>(static_cast<double>(host().start_pose.value_or(StartPose{}).yaw));
        case JAGE_APP_START_GROUND: return host().start_pose.has_value() && host().start_pose->ground.has_value() ? 1 : 0;
        case JAGE_APP_START_GROUND_X: case JAGE_APP_START_GROUND_Y: case JAGE_APP_START_GROUND_Z: {
            const schema::Vec3 g = host().start_pose.value_or(StartPose{}).ground.value_or(schema::Vec3{});
            return std::bit_cast<std::int64_t>(static_cast<double>(setting == JAGE_APP_START_GROUND_X ? g.x : setting == JAGE_APP_START_GROUND_Y ? g.y : g.z));
        }
        case JAGE_APP_START_POSE: return host().start_pose.has_value() ? 1 : 0;
        case JAGE_APP_START_X: case JAGE_APP_START_Y: case JAGE_APP_START_Z: case JAGE_APP_START_ROTATION_X: case JAGE_APP_START_ROTATION_Y: case JAGE_APP_START_ROTATION_Z:
        case JAGE_APP_START_ROTATION_W: case JAGE_APP_START_FOV: {
            const StartPose p = host().start_pose.value_or(StartPose{});
            const float v[8] = {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w, p.fov};
            return std::bit_cast<std::int64_t>(static_cast<double>(v[setting - JAGE_APP_START_X]));
        }
        case JAGE_APP_QUIT_STATE: return host().quit_state;
        case JAGE_APP_QUIT_REASON: return host().quit_reason;
        case JAGE_APP_QUIT_WATCH: return static_cast<std::int64_t>(host().quit_watch);
        case JAGE_APP_QUIT_GRACE_MS: return host().quit_grace_ms;
        case JAGE_APP_KEEP_SCREEN_ON: return !platform::keep_screen_on_supported() ? -1 : platform::keep_screen_on() ? 1 : 0;
        case JAGE_APP_BACK_DEFAULT: return platform::back_default() ? 1 : 0;
        case JAGE_APP_SAFE_AREA_LEFT: case JAGE_APP_SAFE_AREA_TOP: case JAGE_APP_SAFE_AREA_RIGHT: case JAGE_APP_SAFE_AREA_BOTTOM: return safe_area_inset(setting);
        case JAGE_APP_SCREEN_ORIENTATION: {
            platform::SafeArea a;
            platform::ScreenOrientation o = platform::ScreenOrientation::Unknown;
            return screen_geometry(a, o) ? static_cast<std::int64_t>(o) : 0;
        }
        default: return 0;
    }
}

std::int32_t set(std::uint32_t setting, std::int64_t value) {
    switch (setting) {
        case JAGE_APP_LATE_INPUT:
            if (value != 0 && value != 1) return 0;
            platform::set_late_input(value == 1);
            return 1;
        case JAGE_APP_TARGET_FRAME_RATE: platform::set_target_frame_rate(static_cast<int>(value)); return 1;
        case JAGE_APP_VSYNC_COUNT: platform::set_vsync_count(static_cast<int>(value)); return 1;
        case JAGE_APP_KEEP_SCREEN_ON:
            if (value != 0 && value != 1) return 0;
            return platform::set_keep_screen_on(value == 1) ? 1 : 0;
        case JAGE_APP_BACK_DEFAULT:
            if (value != 0 && value != 1) return 0;
            platform::set_back_default(value == 1);
            return 1;
        case JAGE_APP_STORE_OVERLAY:
            if (value != 0 && value != 1) return 0;
            input_overlay(value == 1);
            return 1;
        case JAGE_APP_WAIT_FOR_LIGHTING:
            if (value < 0 || value > kLightingFrameLimit) return 0;
            wait_for_lighting(static_cast<std::uint32_t>(value));
            return 1;
        case JAGE_APP_LOADING_SCREEN_MS:
        case JAGE_APP_COVER_MS:
            if (value < -1 || value > 600000) return 0;
            if (setting == JAGE_APP_LOADING_SCREEN_MS) {
                if (value < 0) hide_loading_screen();
                else show_loading_screen(static_cast<float>(value) / 1000.0f);
            } else {
                if (value < 0) end_cover();
                else begin_cover(static_cast<float>(value) / 1000.0f);
            }
            return 1;
        case JAGE_APP_STORE_CAPABILITIES:
            if (value < 0 || value > 31) return 0;
            platform::set_store_capabilities(host().storefront, static_cast<std::uint32_t>(value));
            return 1;
        case JAGE_APP_LOD_BIAS_PERCENT:
            g_lod_bias = std::max(0.0f, static_cast<float>(value) / 100.0f);
            if (g_quality != nullptr) return g_quality->set("lod.bias", core::json::write_line(core::json::Value(static_cast<double>(g_quality_lod_base + g_lod_bias - 1.0f)))) ? 1 : 0;
            return 1;
        case JAGE_APP_FREEZE_CULLING:
            if (value != 0 && value != 1) return 0;
            g_freeze_culling.store(value == 1, std::memory_order_relaxed);
            return 1;
        case JAGE_APP_WATER_WEATHER_TIER:
            if (value < 0 || value > 3) return 0;
            if (g_quality != nullptr && static_cast<renderer::WaterWeatherTier>(value) == renderer::WaterWeatherTier::Auto) return g_quality->unset("water.tier") ? 1 : 0;
            if (g_quality != nullptr) return g_quality->set("water.tier", renderer::water_weather_tier_name(static_cast<renderer::WaterWeatherTier>(value))) ? 1 : 0;
            g_water_weather_tier = static_cast<std::uint8_t>(value);
            return 1;
        case JAGE_APP_WINDOW_MODE:
            if (host().window == 0 || value < 0 || value > 3) return 0;
            host().window_mode = -1;
            platform::set_window_mode(host().window, static_cast<platform::WindowMode>(value));
            return 1;
        case JAGE_APP_QUIT_STATE:
            // 1 to 0 refuses, 1 to 2 allows, 2 to 3 reports that Ending ran
            if ((host().quit_state == 1 && (value == 0 || value == 2)) || (host().quit_state == 2 && value == 3)) {
                if (value == 0) { host().quit_reason = 0; host().quit_refused = true; }
                host().quit_state = static_cast<int>(value);
                if (value == 2) quit_watchdog_start();
                if (value == 3) {
                    if (auto drain = menu_hooks().drain_storage) drain();
                    quit_watchdog_stop();
                }
                return 1;
            }
            return 0;
        case JAGE_APP_QUIT_WATCH: host().quit_watch = static_cast<unsigned>(value & 3); return 1;
        case JAGE_APP_QUIT_GRACE_MS:
            if (value < 0 || value > 600'000) return 0;
            host().quit_grace_ms = static_cast<int>(value);
            return 1;
        case JAGE_APP_PROFILER_RECORD: {
            auto& recorder = platform::play_recorder();
            if (value == 1) return recorder.start_script(project_folder()) ? 1 : 0;
            if (value != 0 || !recorder.busy() || recorder.recording_play()) return 0;
            recorder.finish();
            return 1;
        }
        case JAGE_APP_PROFILER_ATTACH:
            if (value == 1) {
                g_managed_profiler_consumers.fetch_add(1, std::memory_order_relaxed);
                core::profiler_attach();
                return 1;
            }
            if (value == 0) {
                std::uint32_t n = g_managed_profiler_consumers.load(std::memory_order_relaxed);
                while (n != 0 && !g_managed_profiler_consumers.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {}
                if (n != 0) core::profiler_detach();
                if (core::profiler_consumers() == 0 && !g_gpu_timing_forced.load(std::memory_order_relaxed) && g_gpu_timing_bound.load(std::memory_order_acquire))
                    g_last_gpu_frame_ns.store(0, std::memory_order_relaxed);
                return 1;
            }
            return 0;
        default: return 0;
    }
}

std::uint8_t suspend_state(JageSuspendState* out) {
    if (out == nullptr || out->size < sizeof(std::uint32_t)) return 0;
    const platform::SuspendState st = platform::suspend_state();
    std::int64_t previous_wall = 0;
    const bool previous = platform::previous_run_ended_suspended(&previous_wall);
    const std::int64_t bound = static_cast<std::int64_t>(host().suspend_save_ms) * 1'000'000;
    JageSuspendState full{};
    full.size = static_cast<std::uint32_t>(sizeof(JageSuspendState));
    full.suspended = st.suspended ? 1 : 0;
    full.cause = static_cast<std::uint8_t>(st.cause);
    full.previous_run_suspended = previous ? 1 : 0;
    full.suspends = st.suspends;
    full.resumes = st.resumes;
    full.last_slept_ns = st.last_slept_ns;
    full.previous_suspend_unix = previous ? previous_wall / 1'000'000'000LL : 0;
    full.save_bound_ns = st.budget_ns > 0 ? std::min(bound, st.budget_ns) : bound;
    // a caller that knows a smaller struct gets that much of it, its own size kept
    const std::uint32_t size = std::min<std::uint32_t>(out->size, static_cast<std::uint32_t>(sizeof(JageSuspendState)));
    std::memcpy(reinterpret_cast<unsigned char*>(out) + sizeof(std::uint32_t), reinterpret_cast<const unsigned char*>(&full) + sizeof(std::uint32_t), size - sizeof(std::uint32_t));
    return 1;
}

std::uint32_t suspend_watch(std::uint32_t bits) {
    const std::uint32_t before = host().suspend_watch;
    host().suspend_watch = bits & 3u;
    return before;
}

std::uint32_t text(scripting::TextOutput out, std::uint32_t which) {
    switch (which) {
        case JAGE_APP_DATA_PATH: return copy_out(project_folder(), out);
        case JAGE_APP_PERSISTENT_PATH: return copy_out(platform::persistent_data_path(), out);
        case JAGE_APP_CACHE_PATH: return copy_out(platform::temporary_cache_path(), out);
        case JAGE_APP_NAME: return copy_out(platform::application_name(), out);
        case JAGE_APP_VERSION: return copy_out(game_version(), out);
        case JAGE_APP_ENGINE_VERSION: return copy_out(core::version_string(), out);
        case JAGE_APP_PLATFORM: return copy_out(platform::platform_name(platform::adapter().platform), out);
        case JAGE_APP_STOREFRONT: return copy_out(host().storefront, out);
        case JAGE_APP_FIRST_START: return copy_out(g_first_start, out);
        case JAGE_APP_STORE_SETTINGS: return copy_out(host().store_settings, out);
        case JAGE_APP_PROCESSOR: return copy_out(platform::processor_name(), out);
        case JAGE_APP_DEVICE_MODEL: return copy_out(platform::device_model(), out);
        case JAGE_APP_GRAPHICS_DEVICE: return host().device != nullptr ? copy_out(host().device->capabilities().device_name, out) : 0;
        case JAGE_APP_GRAPHICS_API: return host().device != nullptr ? copy_out(rhi::backend_name(host().device->capabilities().backend), out) : 0;
        case JAGE_APP_DEVICE_NAME: return copy_out(platform::host_name(), out);
        case JAGE_APP_GRAPHICS_DRIVER_VERSION: return host().device != nullptr ? copy_out(host().device->capabilities().driver_version, out) : 0;
        default: return 0;
    }
}

void quit(std::int32_t code) { quit_request(kQuitByCode, code); }
std::int32_t refuse_start(const char* title, std::uint32_t title_length, const char* text, std::uint32_t text_length, std::int32_t exit_code, std::int32_t show_box) {
    Host& h = host();
    if (!h.in_start_gate) {
        core::emit(core::Severity::Error, "app", "Application.RefuseStart may only be called from a [assembly: Jage.StartGate] BeforeWindow() method before any window opens");
        return 0;
    }
    h.start_refusal.refused = true;
    h.start_refusal.show_box = show_box != 0;
    h.start_refusal.exit_code = exit_code;
    h.start_refusal.title = std::string(view(title, title_length));
    h.start_refusal.text = std::string(view(text, text_length));
    return 1;
}
// the loading screen's state: a script sets it on the game's thread, the host's splash loop reads it on another
struct Loading {
    std::mutex mutex;
    LoadingState state;
    std::atomic<bool> shown{false};
    std::atomic<bool> hidden{false};
};
Loading& loading() {
    static Loading l;
    return l;
}
}  // namespace
void world_loading(WorldLoading state, float progress) noexcept {
    g_world_loading_thread.store(platform::current_thread_id(), std::memory_order_relaxed);
    g_world_loading.store(static_cast<std::int32_t>(state), std::memory_order_relaxed);
    g_world_permille.store(static_cast<std::int32_t>(std::clamp(progress, 0.0f, 1.0f) * 1000.0f), std::memory_order_relaxed);
}
void waits_for_ground(bool waits) noexcept { g_waits_for_ground.store(waits, std::memory_order_relaxed); }
void world_loading_source(bool (*now)(void*), void* context) noexcept {
    g_world_loading_now = now;
    g_world_loading_context = context;
}
void loading_hold(bool held) {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    l.state.held = held;
}
namespace {
void hold_splash(float timeout_seconds) {
    host().splash_held = true;
    host().splash_timeout = std::clamp(timeout_seconds, 0.0f, 600.0f);
    loading_hold(true);
}
void release_splash() {
    host().splash_held = false;
    loading_hold(false);
}

void set_loading_progress(float progress) {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    l.state.progress = progress >= 0 ? std::min(progress, 1.0f) : -1.0f;
    ++l.state.version;
}
float loading_progress() {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    return l.state.progress;
}
void set_loading_status(const char* text, std::uint32_t n) {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    l.state.status.assign(view(text, n));
    ++l.state.version;
}
std::uint32_t loading_status(scripting::TextOutput out) {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    return copy_out(l.state.status, out);
}
std::int32_t loading_screen_shown() { return loading().shown.load(std::memory_order_relaxed) ? 1 : 0; }
std::int32_t hidden() {
    const Host& h = host();
    return loading().hidden.load(std::memory_order_relaxed) || h.screen_end_ns >= 0 || h.cover_end_ns >= 0 || h.lighting.screen || h.lighting.cover ? 1 : 0;
}
std::int32_t open_url(const char* url, std::uint32_t n) { return platform::open_in_default_app(view(url, n)) ? 1 : 0; }

std::uint32_t arguments(scripting::TextOutput out) {
    std::string all;
    for (const std::string& a : platform::process_arguments()) { all += a; all.push_back('\0'); }
    return copy_out(all, out);
}

// The host's log files (set_log_paths); the C# listener of every diagnostic (diag_listen) is core's listener beside the host's sink.
struct Logs {
    std::mutex mutex;
    std::string current, previous;
};
Logs& logs() {
    static Logs l;
    return l;
}
using CsharpListener = void (*)(void*, std::int32_t, const char*, std::uint32_t, const char*, std::uint32_t);
constinit thread_local bool g_in_listener = false;

// context is the C# function, user its user, both from the one registration core loaded
void csharp_listener(const core::Diagnostic& d, void* user, void* context) {
    if (g_in_listener) return;
    g_in_listener = true;
    scripting::managed_call(reinterpret_cast<CsharpListener>(context), user, static_cast<std::int32_t>(d.severity), d.subsystem.data(), static_cast<std::uint32_t>(d.subsystem.size()),
                            d.message.data(), static_cast<std::uint32_t>(d.message.size()));
    g_in_listener = false;
}

std::uint32_t log_path(scripting::TextOutput out, std::int32_t previous) {
    Logs& l = logs();
    const std::lock_guard lock(l.mutex);
    return copy_out(previous != 0 ? l.previous : l.current, out);
}

// Neither the host's sink nor the counts change; outside a diagnostic call it returns once no call of the old listener runs.
void diag_listen(void* listener, void* user) { core::set_diagnostic_listener(listener != nullptr ? &csharp_listener : nullptr, user, listener); }

// The project's localisation (chapter 12): <project>/localization/source.json and every localization/<source>/source.json, the chosen language a preference.
struct Loc {
    bool loaded = false;
    bool chosen = false;  // the language was set by code or a saved choice, not picked
    bool marker_priority = false;
    std::uint64_t loads = 0;
    std::string device;
    text::LocalizationManager manager;
    std::optional<LocSources> read;  // read ahead of the first use (loc_take)
    bool awaited = false;  // a play reads them beside its frames: the terms from before serve until loc_take
    std::string folder;    // the project the manager's terms are of
    std::weak_ptr<const platform::MountedTree> tree;  // a built game's mount and the revision its tables were read at
    bool mounted = false;
    std::uint64_t revision = 0;
    std::map<std::uint64_t, text::TableLoadResult> retired_loads;
};
Loc& loc_state() {
    static Loc l;
    return l;
}
void retire_loc_loads(Loc& l, std::string_view reason) {
    for (text::TableLoadResult& r : l.manager.drain_cancelled_table_loads(reason)) l.retired_loads[r.id] = std::move(r);
}
std::uint64_t record_loc_load_refusal(Loc& l, std::string_view language, text::TableLoadStatus status, std::string reason) {
    core::emit(core::Severity::Warning, "localization", reason);
    const std::uint64_t id = text::LocalizationManager::next_table_load_id();
    l.retired_loads[id] = text::TableLoadResult{id, status, std::string(language), std::move(reason), false};
    return id;
}
// the project's sources into `m`; a source that does not load is a diagnostic of `severity` and left out: false
bool loc_sources_into(Loc& l, text::LocalizationManager& m, core::Severity severity) {
    m.plural_marker_priority = l.marker_priority;
    m.device_language = [&l] { return l.device; };
    m.load_preference = [] { return platform::preference("jage.language").value_or(""); };
    LocSources read;
    if (l.read) { read = std::move(*l.read); l.read.reset(); }
    else read = read_loc_sources(project_folder(), project_root().get());
    for (std::shared_ptr<text::LocalizationSource>& source : read.sources) m.add_source(std::move(source));
    for (const std::string& issue : read.issues) core::emit(severity, "localization", issue);
    return read.issues.empty();
}

// the mount the project folder lies below and its revision, read before its tables
void loc_note_tree(Loc& l, const platform::detail::MountHit& hit) {
    l.tree = hit.tree;
    l.mounted = static_cast<bool>(hit);
    l.revision = hit ? hit.tree->revision() : 0;
}

Loc& loc() {
    Loc& l = loc_state();
    if (l.awaited && l.folder == project_folder()) return l;
    if (l.folder != project_folder()) {
        l.folder = project_folder();
        if (l.awaited) {
            retire_loc_loads(l, "localization sources reset for another project");
            l.manager = text::LocalizationManager();
            ++l.loads;
            return l;
        }
    }
    const platform::detail::MountHit hit = platform::detail::mounted(platform::join(project_folder(), "localization"));
    if (l.loaded) {
        // a grown mount (an unlocked pack) or another one adds its tables; the language stays
        if (static_cast<bool>(hit) == l.mounted && (!hit || (hit.tree == l.tree.lock() && hit.tree->revision() == l.revision))) return l;
        const std::string language(l.manager.current_language());
        loc_note_tree(l, hit);
        ++l.loads;
        retire_loc_loads(l, "localization sources rebuilt after mount change");
        l.manager = text::LocalizationManager();
        (void)loc_sources_into(l, l.manager, core::Severity::Error);
        if (language.empty() || !l.manager.set_language(language)) {
            l.chosen = false;
            l.manager.select_initial_language();
        }
        return l;
    }
    l.loaded = true;
    l.chosen = false;
    ++l.loads;
    loc_note_tree(l, hit);
    retire_loc_loads(l, "localization sources rebuilt");
    l.manager = text::LocalizationManager();
    (void)loc_sources_into(l, l.manager, core::Severity::Error);
    l.manager.select_initial_language();
    return l;
}

std::uint32_t loc_languages(scripting::TextOutput out) {
    std::string lines;
    for (const auto& source : loc().manager.sources())  // lint: outlives-loop
        for (const text::LanguageDefinition& l : source->languages)
            if (l.enabled && lines.find("\"" + l.code + "\"") == std::string::npos) {
                core::json::Object o;
                o.emplace_back("code", core::json::Value(l.code));
                o.emplace_back("name", core::json::Value(l.name));
                o.emplace_back("native", core::json::Value(l.native_name));
                lines += core::json::write_line(core::json::Value(std::move(o))) + "\n";
            }
    return copy_out(lines, out);
}
std::uint32_t loc_language(scripting::TextOutput out) { return copy_out(std::string(loc().manager.current_language()), out); }
std::int32_t loc_set_language(const char* code, std::uint32_t n, std::int32_t persist) {
    text::LocalizationManager& m = loc().manager;
    if (m.sources().empty() || !m.set_language(view(code, n))) return 0;
    loc_state().chosen = true;
    if (persist != 0) platform::set_preference("jage.language", m.current_language());
    return 1;
}
void loc_initialize(const char* saved, std::uint32_t n) {
    Loc& l = loc();
    l.chosen = n != 0 && l.manager.set_language(view(saved, n));
    if (!l.chosen) l.manager.select_initial_language();
}
std::uint32_t loc_sources(scripting::TextOutput out) {
    std::string names;
    for (const auto& source : loc().manager.sources()) names += source->name + "\n";  // lint: outlives-loop
    return copy_out(names, out);
}
std::uint32_t loc_localize(scripting::TextOutput out, const char* key, std::uint32_t n) {
    const text::LocalizationManager& m = loc().manager;
    if (!m.has_term(view(key, n))) return 0xFFFFFFFFu;
    return copy_out(m.localize(view(key, n)), out);
}

// The parameter records of loc_localize_with (abi.h); false on a record that runs past the end or has an unknown kind.
bool loc_parameters(const std::uint8_t* data, std::uint32_t size, text::Parameters& out) {
    std::size_t at = 0;
    const auto take_u32 = [&](std::uint32_t& v) {
        if (size - at < 4) return false;
        std::memcpy(&v, data + at, 4);
        at += 4;
        return true;
    };
    while (at < size) {
        const std::uint8_t kind = data[at++];
        std::uint32_t name_length = 0;
        if (!take_u32(name_length) || size - at < name_length) return false;
        const std::string_view name(reinterpret_cast<const char*>(data + at), name_length);
        at += name_length;
        if (kind == 0 || kind == 1 || kind == 3) {
            if (size - at < 8) return false;
            if (kind == 0) {
                std::int64_t v = 0;
                std::memcpy(&v, data + at, 8);
                (void)out.set(name, v);
            } else {
                double v = 0;
                std::memcpy(&v, data + at, 8);
                if (kind == 3) (void)out.set(name, static_cast<float>(v));
                else (void)out.set(name, v);
            }
            at += 8;
        } else if (kind == 2) {
            std::uint32_t length = 0;
            if (!take_u32(length) || size - at < length) return false;
            (void)out.set(name, std::string(reinterpret_cast<const char*>(data + at), length));
            at += length;
        } else {
            return false;
        }
    }
    return true;
}
std::uint32_t loc_localize_with(scripting::TextOutput out, const char* key, std::uint32_t n, const std::uint8_t* data, std::uint32_t size, std::uint32_t mode, std::int64_t count) {
    const text::LocalizationManager& m = loc().manager;
    const std::string_view term = view(key, n);
    if (!m.has_term(term)) return 0xFFFFFFFFu;
    text::Parameters parameters;
    if (size != 0 && (data == nullptr || !loc_parameters(data, size, parameters))) {
        core::emit(core::Severity::Error, "localization", "the parameters of " + std::string(term) + " are malformed: the text is the term's without them");
        parameters = text::Parameters();
    }
    if (mode == 1) return copy_out(m.localize_plural(term, count, size != 0 ? &parameters : nullptr), out);
    if (mode == 2) return copy_out(m.localize_ordinal(term, count, size != 0 ? &parameters : nullptr), out);
    return copy_out(m.localize(term, parameters), out);
}
std::uint32_t loc_parameter_names(scripting::TextOutput out, const char* key, std::uint32_t n) {
    const text::LocalizationManager& m = loc().manager;
    if (!m.has_term(view(key, n))) return 0xFFFFFFFFu;
    std::string lines;
    for (const std::string& name : m.parameter_names(view(key, n))) lines += name + "\n";
    return copy_out(lines, out);
}
class BindingsLocalizedAssetResolver final : public ui::ProjectLocalizedAssetResolver {
public:
    explicit BindingsLocalizedAssetResolver(bool acquire_runtime_handles)
        : ProjectLocalizedAssetResolver(nullptr, {}, {}), acquire_runtime_handles_(acquire_runtime_handles) {}

    bool resolve(ui::LocalizedAssetKind kind, std::string_view raw, ui::ResolvedLocalizedAsset& out, std::string& reason) override {
        refresh_context(kind);
        if (!ui::ProjectLocalizedAssetResolver::resolve(kind, raw, out, reason)) return false;
        if (acquire_runtime_handles_ && kind == ui::LocalizedAssetKind::Audio && out.asset_id != 0) {
            const std::uint64_t clip = scripting::api().audio_clip_load != nullptr ? scripting::api().audio_clip_load(out.asset_id) : 0;
            if (clip == 0) {
                reason = "audio clip failed to load";
                out = {};
                return false;
            }
            out.handle = clip;
        }
        return true;
    }

    ui::LocalizedAssetResolveStatus resolve_nonblocking(ui::LocalizedAssetKind kind, std::string_view raw, ui::ResolvedLocalizedAsset& out, std::string& reason) override {
        if (kind != ui::LocalizedAssetKind::Font) {
            return resolve(kind, raw, out, reason) ? ui::LocalizedAssetResolveStatus::Ready : ui::LocalizedAssetResolveStatus::Failed;
        }
        refresh_context(kind);
        return ui::ProjectLocalizedAssetResolver::resolve_nonblocking(kind, raw, out, reason);
    }

    void release(ui::LocalizedAssetKind kind, std::uint64_t handle) override {
        if (handle == 0) return;
        if (kind == ui::LocalizedAssetKind::Font) {
            if (const std::shared_ptr<ui::FontSet> fs = ui_font_set_if_ready()) (void)fs->release_font(static_cast<std::size_t>(handle - 1u));
        } else if (kind == ui::LocalizedAssetKind::Audio) {
            if (scripting::api().audio_clip_release != nullptr) scripting::api().audio_clip_release(handle);
        }
    }

private:
    void refresh_context(ui::LocalizedAssetKind kind) {
        db_ = host().assets;
        manifest_ = db_ == nullptr ? current_asset_manifest() : std::shared_ptr<const assets::Manifest>();
        project_root_ = project_folder();
        loose_root_ = host().built_project ? platform::loose_data_path() : project_root_;
        fonts_ = (acquire_runtime_handles_ && kind == ui::LocalizedAssetKind::Font) ? ui_font_set() : std::shared_ptr<ui::FontSet>();
    }

    bool acquire_runtime_handles_ = true;
};

std::shared_ptr<BindingsLocalizedAssetResolver> shared_bindings_localized_asset_resolver() {
    static const auto shared = std::make_shared<BindingsLocalizedAssetResolver>(true);
    return shared;
}

std::uint32_t loc_resolve_asset_snapshot_impl(const char* key, std::uint32_t length, std::uint32_t kind_raw, std::uint64_t* asset_id, std::uint32_t* flags, char** text) {
    if (asset_id != nullptr) *asset_id = 0;
    if (flags != nullptr) *flags = 0;
    if (text != nullptr) *text = nullptr;
    const std::string_view term = view(key, length);
    if (term.empty()) {
        if (flags != nullptr) *flags = 2u;  // empty term
        return 0xFFFFFFFFu;
    }
    constexpr std::uint32_t kAsyncFontFlag = 0x100u;
    const bool async_font = (kind_raw & kAsyncFontFlag) != 0;
    const std::uint32_t kind_base = kind_raw & ~kAsyncFontFlag;
    if (kind_base > static_cast<std::uint32_t>(ui::LocalizedAssetKind::Video) || (async_font && kind_base != static_cast<std::uint32_t>(ui::LocalizedAssetKind::Font))) {
        core::emit(core::Severity::Warning, "localization", "localised asset term '" + std::string(term) + "': unknown asset kind " + std::to_string(kind_raw));
        return 0xFFFFFFFFu;
    }
    const auto kind = static_cast<ui::LocalizedAssetKind>(kind_base);
    ui::ResolvedLocalizedAsset resolved;
    if (async_font) {
        const auto resolver = shared_bindings_localized_asset_resolver();
        const ui::LocalizedAssetResolveStatus status =
            ui::resolve_localized_asset_term_nonblocking(loc().manager, *resolver, term, kind, resolved, nullptr, {}, nullptr, nullptr, true);
        if (status == ui::LocalizedAssetResolveStatus::Pending) {
            if (flags != nullptr) *flags = 4u;  // pending off-frame load
            return 0;
        }
        if (status != ui::LocalizedAssetResolveStatus::Ready) return 0xFFFFFFFFu;
        if (text != nullptr && !resolved.value.empty()) {
            void* buf = scripting::api().memory_alloc(resolved.value.size(), 1);
            if (buf == nullptr) {
                resolver->release(kind, resolved.handle);
                return 0xFFFFFFFFu;
            }
            std::memcpy(buf, resolved.value.data(), resolved.value.size());
            *text = static_cast<char*>(buf);
        }
        if (asset_id != nullptr) *asset_id = resolved.asset_id;
        if (flags != nullptr) *flags = (resolved.fallback ? 1u : 0u) | (static_cast<std::uint32_t>(resolved.handle) << 8);
        return static_cast<std::uint32_t>(resolved.value.size());
    }
    BindingsLocalizedAssetResolver resolver(false);
    if (!ui::resolve_localized_asset_term(loc().manager, resolver, term, kind, resolved, nullptr, true)) return 0xFFFFFFFFu;
    if (asset_id != nullptr) *asset_id = resolved.asset_id;
    if (flags != nullptr) *flags = resolved.fallback ? 1u : 0u;
    if (text != nullptr) {
        if (!resolved.value.empty()) {
            void* buf = scripting::api().memory_alloc(resolved.value.size(), 1);
            if (buf == nullptr) return 0xFFFFFFFFu;
            std::memcpy(buf, resolved.value.data(), resolved.value.size());
            *text = static_cast<char*>(buf);
        }
    }
    return static_cast<std::uint32_t>(resolved.value.size());
}

std::int32_t loc_reload_sources_impl() { return loc_reload() ? 1 : 0; }

std::uint64_t loc_version() {
    const Loc& l = loc();
    return (l.loads << 32) + l.manager.version();
}
std::int32_t loc_plural_marker_priority(std::int32_t value) {
    Loc& l = loc();
    if (value == 0 || value == 1) l.marker_priority = l.manager.plural_marker_priority = value == 1;
    return l.manager.plural_marker_priority ? 1 : 0;
}
void loc_set_device_language(const char* code, std::uint32_t n) {
    Loc& l = loc();
    l.device = std::string(view(code, n));
    if (!l.chosen) l.manager.select_initial_language();
}
std::uint32_t loc_steam_language(scripting::TextOutput out, const char* api, std::uint32_t n) { return copy_out(text::steam_to_language_code(view(api, n)), out); }
// The language the formatter takes for an empty language (text_format_language): the one in effect.
std::uint32_t loc_format_language(char* out, std::uint32_t capacity) {
    const std::string_view code = loc().manager.current_language();
    if (out != nullptr && code.size() <= capacity) std::memcpy(out, code.data(), code.size());
    return static_cast<std::uint32_t>(code.size());
}

std::uint64_t loc_load_table(const char* code, std::uint32_t code_n, const char* source_name, std::uint32_t source_n, const char* path, std::uint32_t path_n) {
    Loc& l = loc();
    const std::string_view code_view = view(code, code_n);
    const std::string_view source_view = view(source_name, source_n);
    const std::string_view path_view = view(path, path_n);
    if (code_view.empty()) return record_loc_load_refusal(l, {}, text::TableLoadStatus::Invalid, "empty language code");
    std::shared_ptr<text::LocalizationSource> target;
    if (!source_view.empty()) {
        for (const auto& s : l.manager.sources()) if (s->name == source_view) { target = s; break; }
        if (!target) return record_loc_load_refusal(l, code_view, text::TableLoadStatus::Failed, "unknown localization source '" + std::string(source_view) + "'");
    }
    std::string resolved;
    if (!path_view.empty()) {
        std::string folded, err;
        if (!platform::fold_relative(path_view, folded, err) || !inside_project(folded)) {
            return record_loc_load_refusal(l, code_view, text::TableLoadStatus::Invalid, "refused localization table path outside the project: " + std::string(path_view));
        }
        resolved = platform::join(project_folder(), folded);
    }
    std::string reason;
    const std::uint64_t id = l.manager.load_language_table_async(code_view, std::move(target), resolved, &reason);
    if (id != 0) return id;
    return record_loc_load_refusal(l, code_view, text::TableLoadStatus::Failed, reason.empty() ? std::string("language table load refused") : std::move(reason));
}
std::uint32_t loc_load_table_status(std::uint64_t handle, char* error_out, std::uint32_t error_cap) {
    Loc& s = loc_state();
    if (const auto it = s.retired_loads.find(handle); it != s.retired_loads.end()) {
        if (error_out != nullptr && error_cap > 0) {
            const std::size_t n = std::min<std::size_t>(it->second.error.size(), error_cap - 1);
            if (n > 0) std::memcpy(error_out, it->second.error.data(), n);
            error_out[n] = '\0';
        }
        return static_cast<std::uint32_t>(it->second.status);
    }
    if (!s.loaded) { if (error_out != nullptr && error_cap > 0) error_out[0] = '\0'; return 0; }
    Loc& l = loc();
    if (const auto it = l.retired_loads.find(handle); it != l.retired_loads.end()) {
        if (error_out != nullptr && error_cap > 0) {
            const std::size_t n = std::min<std::size_t>(it->second.error.size(), error_cap - 1);
            if (n > 0) std::memcpy(error_out, it->second.error.data(), n);
            error_out[n] = '\0';
        }
        return static_cast<std::uint32_t>(it->second.status);
    }
    (void)l.manager.poll_table_loads();
    const text::TableLoadResult r = l.manager.table_load_status(handle);
    if (error_out != nullptr && error_cap > 0) {
        const std::size_t n = std::min<std::size_t>(r.error.size(), error_cap - 1);
        if (n > 0) std::memcpy(error_out, r.error.data(), n);
        error_out[n] = '\0';
    }
    return static_cast<std::uint32_t>(r.status);
}
std::int32_t loc_load_table_cancel(std::uint64_t handle) {
    Loc& s = loc_state();
    if (s.retired_loads.contains(handle) || !s.loaded) return 0;
    return loc().manager.cancel_table_load(handle) ? 1 : 0;
}
void loc_load_table_release(std::uint64_t handle) {
    Loc& s = loc_state();
    s.retired_loads.erase(handle);
    if (s.loaded) s.manager.forget_table_load(handle);
}

std::uint32_t resolutions(std::uint32_t* out, std::uint32_t cap) {
    if (host().window == 0) return 0;
    const std::vector<platform::DisplayResolution> all = platform::display_resolutions(host().window);
    for (std::size_t i = 0; i < all.size() && (i + 1) * 3 <= cap && out != nullptr; ++i) {
        out[i * 3] = all[i].width;
        out[i * 3 + 1] = all[i].height;
        out[i * 3 + 2] = static_cast<std::uint32_t>(all[i].refresh_hz * 1000.0f + 0.5f);
    }
    return static_cast<std::uint32_t>(all.size());
}

std::uint32_t app_resolutions_snapshot(void** data) {
    std::vector<std::uint32_t> words;
    if (host().window != 0)
        for (const platform::DisplayResolution& r : platform::display_resolutions(host().window)) {
            words.push_back(r.width);
            words.push_back(r.height);
            words.push_back(static_cast<std::uint32_t>(r.refresh_hz * 1000.0f + 0.5f));
        }
    return static_cast<std::uint32_t>(owned_array<std::uint32_t>(words, data) / 3);
}

std::int32_t set_resolution(std::uint32_t width, std::uint32_t height, std::uint32_t mode) {
    if (host().window == 0 || mode > 3) return 0;
    host().window_mode = -1;
    platform::set_window_mode(host().window, static_cast<platform::WindowMode>(mode), width, height);
    return 1;
}

std::uint32_t prefs_get(scripting::TextOutput out, const char* key, std::uint32_t n) {
    const auto v = platform::preference(view(key, n));
    return v ? copy_out(*v, out) : 0xFFFFFFFFu;
}
void prefs_set(const char* key, std::uint32_t kn, const char* value, std::uint32_t vn) { platform::set_preference(view(key, kn), view(value, vn)); }
void prefs_delete(const char* key, std::uint32_t n) { platform::delete_preference(view(key, n)); }
std::int32_t prefs_save() { return platform::save_preferences() ? 1 : 0; }

}  // namespace

LocSources read_loc_sources(const std::string& project, const platform::ResolvedRoot* resolved) {
    JAGE_PROFILE_ZONE("localization.read", "localization");
    LocSources out;
    const std::string root = platform::join(project, "localization");
    const auto inside = [&](const std::string& relative) { std::string full, error; return resolved == nullptr || resolved->inside(relative, full, error); };
    std::vector<std::string> folders;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(root, entries)) out.issues.push_back(root + " cannot be read to its end: the terms of a language or a package may be missing");
    for (const platform::FileInfo& e : entries)
        if (e.directory && (!e.link || inside("localization/" + e.name)) && platform::exists(platform::join(platform::join(root, e.name), "source.json"))) folders.push_back(platform::join(root, e.name));
    std::sort(folders.begin(), folders.end());
    if (platform::exists(platform::join(root, "source.json"))) folders.insert(folders.begin(), root);
    for (const std::string& folder : folders) {
        auto source = std::make_shared<text::LocalizationSource>();
        std::string error;
        if (source->load(folder, error)) out.sources.push_back(std::move(source));
        else out.issues.push_back(folder + ": " + error);
    }
    return out;
}
void loc_await() { loc_state().awaited = true; }
void loc_take(LocSources read) {
    Loc& l = loc_state();
    l.awaited = false;
    if (!l.loaded) l.read = std::move(read);
}
void loc_reset() {
    Loc& l = loc_state();
    retire_loc_loads(l, "localization sources reset");
    shared_bindings_localized_asset_resolver()->clear_async_cache();
    l.loaded = l.awaited = false;
    l.read.reset();
}
void loc_frame() {
    if (loc_state().loaded) (void)loc_state().manager.poll_table_loads();
}
bool loc_reload() {
    Loc& l = loc();
    text::LocalizationManager fresh;
    if (!loc_sources_into(l, fresh, core::Severity::Warning)) {
        core::emit(core::Severity::Warning, "localization", "the project's terms keep their last state until the file loads");
        return false;
    }
    const std::string language(l.manager.current_language());
    retire_loc_loads(l, "localization sources reloaded");
    l.manager = std::move(fresh);
    ++l.loads;
    if (!(l.chosen && l.manager.set_language(language))) {
        l.chosen = false;
        l.manager.select_initial_language();
    }
    return true;
}
renderer::QualitySettings* game_quality() { return g_quality; }
void quality_run_end() noexcept { g_quality_missing_said = false; g_first_start.clear(); }
std::shared_ptr<ui::LocalizedAssetResolver> bindings_localized_asset_resolver() {
    return shared_bindings_localized_asset_resolver();
}
std::shared_ptr<text::LocalizationManager> project_localization() { return std::shared_ptr<text::LocalizationManager>(std::shared_ptr<text::LocalizationManager>(), &loc().manager); }
std::uint64_t project_localization_loads() { return loc().loads; }
bool inside_project_folder(const std::string& relative) { return inside_project(relative); }

void log_paths(std::string_view current, std::string_view previous) {
    {
        QuitGrace& g = quit_grace();
        const std::lock_guard lock(g.mutex);
        g.log = current;
    }
    Logs& l = logs();
    const std::lock_guard lock(l.mutex);
    l.current = std::string(current);
    l.previous = std::string(previous);
}

void loading_reset() {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    l.state.progress = -1;
    l.state.status.clear();
    ++l.state.version;
}
LoadingState loading_snapshot() {
    Loading& l = loading();
    const std::lock_guard lock(l.mutex);
    return l.state;
}
void record_frame_interval_ns(std::int64_t ns) noexcept { g_last_frame_ns.store(ns, std::memory_order_relaxed); }
void loading_shown(bool shown) noexcept { loading().shown.store(shown, std::memory_order_relaxed); }
void frames_hidden(bool on) noexcept { loading().hidden.store(on, std::memory_order_relaxed); }

void fill_app(JageApi& t) {
    t.quality_get = serialized<&quality_get>();
    t.quality_set = serialized<&quality_set>();
    t.quality_count = serialized<&quality_count>();
    t.quality_feature = serialized<&quality_feature>();
    t.quality_lock = serialized<&quality_lock>();
    t.quality_save = serialized<&quality_save>();
    t.quality_generation = serialized<&quality_generation>();
    t.quality_tier = serialized<&quality_tier>();
    t.quality_tiers = serialized<&quality_tiers>();
    t.quality_set_tier = serialized<&quality_set_tier>();
    t.quality_change_pending = serialized<&quality_change_pending>();
    t.app_get = serialized<&get>();
    t.app_suspend_state = serialized<&suspend_state>();
    t.app_suspend_watch = serialized<&suspend_watch>();
    t.app_set = serialized<&set>();
    t.app_text = serialized<&scripting::TextCalls<&text>::copy>();
    t.app_text_snapshot = serialized<&scripting::TextCalls<&text>::snapshot>();
    t.app_loose_data_path_snapshot = serialized<&scripting::TextCalls<&loose_data_path>::snapshot>();
    t.app_quit = serialized<&quit>();
    t.app_refuse_start = serialized<&refuse_start>();
    t.app_hold_splash = serialized<&hold_splash>();
    t.app_release_splash = serialized<&release_splash>();
    t.app_set_loading_progress = serialized<&set_loading_progress>();
    t.app_loading_progress = serialized<&loading_progress>();
    t.app_set_loading_status = serialized<&set_loading_status>();
    t.app_loading_status = serialized<&scripting::TextCalls<&loading_status>::copy>();
    t.app_loading_status_snapshot = serialized<&scripting::TextCalls<&loading_status>::snapshot>();
    t.app_loading_screen_shown = serialized<&loading_screen_shown>();
    t.app_hidden = serialized<&hidden>();
    t.app_open_url = serialized<&open_url>();
    t.app_arguments = serialized<&scripting::TextCalls<&arguments>::copy>();
    t.app_arguments_snapshot = serialized<&scripting::TextCalls<&arguments>::snapshot>();
    t.app_resolutions = serialized<&resolutions>();
    t.app_resolutions_snapshot = serialized<&app_resolutions_snapshot>();
    // a line said by its term speaks the language the game runs in
    audio::set_line_source([](std::string_view term, audio::SpokenLine& line) {
        const auto lock = lock_services();
        return audio::spoken_line(loc().manager, term, line);
    });
    t.loc_languages = serialized<&scripting::TextCalls<&loc_languages>::copy>();
    t.loc_languages_snapshot = serialized<&scripting::TextCalls<&loc_languages>::snapshot>();
    t.loc_language = serialized<&scripting::TextCalls<&loc_language>::copy>();
    t.loc_language_snapshot = serialized<&scripting::TextCalls<&loc_language>::snapshot>();
    t.loc_set_language = serialized<&loc_set_language>();
    t.loc_sources = serialized<&scripting::TextCalls<&loc_sources>::copy>();
    t.loc_sources_snapshot = serialized<&scripting::TextCalls<&loc_sources>::snapshot>();
    t.loc_initialize = serialized<&loc_initialize>();
    t.loc_localize = serialized<&scripting::TextCalls<&loc_localize>::copy>();
    t.loc_localize_snapshot = serialized<&scripting::TextCalls<&loc_localize>::snapshot>();
    t.loc_localize_with_snapshot = serialized<&scripting::TextCalls<&loc_localize_with>::snapshot>();
    t.loc_parameter_names_snapshot = serialized<&scripting::TextCalls<&loc_parameter_names>::snapshot>();
    t.loc_version = serialized<&loc_version>();
    t.loc_plural_marker_priority = serialized<&loc_plural_marker_priority>();
    t.loc_set_device_language = serialized<&loc_set_device_language>();
    t.loc_steam_language_snapshot = serialized<&scripting::TextCalls<&loc_steam_language>::snapshot>();
    t.text_format_language = serialized<&loc_format_language>();
    t.loc_resolve_asset_snapshot = serialized<&loc_resolve_asset_snapshot_impl>();
    t.loc_reload_sources = serialized<&loc_reload_sources_impl>();
    t.loc_load_table = serialized<&loc_load_table>();
    t.loc_load_table_status = serialized<&loc_load_table_status>();
    t.loc_load_table_cancel = serialized<&loc_load_table_cancel>();
    t.loc_load_table_release = serialized<&loc_load_table_release>();
    t.app_log_path_snapshot = &scripting::TextCalls<&log_path>::snapshot;
    t.diag_listen = &diag_listen;
    t.app_set_resolution = serialized<&set_resolution>();
    t.prefs_get = serialized<&scripting::TextCalls<&prefs_get>::copy>();
    t.prefs_get_snapshot = serialized<&scripting::TextCalls<&prefs_get>::snapshot>();
    t.prefs_set = serialized<&prefs_set>();
    t.prefs_delete = serialized<&prefs_delete>();
    t.prefs_save = serialized<&prefs_save>();
}

}  // namespace jage::scripting::bindings::detail

namespace jage::scripting::bindings {

text::LocalizationManager& current_localization() { return *detail::project_localization(); }
void bind_quality(renderer::QualitySettings* settings, float lod_base) {
    const auto lock = lock_services();
    if (settings != nullptr && detail::g_quality == settings) return;  // the next host of a run that goes on
    detail::g_quality = settings;
    detail::g_quality_lod_base = lod_base;
    detail::g_lod_bias = 1;
    detail::g_water_weather_tier = 0;
}
void unbind_quality(renderer::QualitySettings* settings) {
    const auto lock = lock_services();
    if (detail::g_quality == settings) detail::g_quality = nullptr;
}
bool quality_bound() noexcept { return detail::g_quality != nullptr; }
}  // namespace jage::scripting::bindings

namespace jage::scripting::bindings {

void set_log_paths(std::string_view current, std::string_view previous) { detail::log_paths(current, previous); }
void set_first_start(std::string_view result) {
    const auto lock = lock_services();
    detail::g_first_start = result;
}
void set_gpu_timing_forced(bool forced) noexcept { detail::g_gpu_timing_forced.store(forced, std::memory_order_relaxed); }
void set_frame_gpu_ns(std::int64_t ns) noexcept {
    detail::g_last_gpu_frame_ns.store(ns, std::memory_order_relaxed);
    detail::g_gpu_timing_bound.store(true, std::memory_order_release);
}
void set_frame_cpu_busy_ns(std::int64_t ns) noexcept { detail::g_last_cpu_busy_ns.store(ns, std::memory_order_relaxed); }
void set_frame_render_thread_ns(std::int64_t ns) noexcept { detail::g_last_render_thread_ns.store(ns, std::memory_order_relaxed); }
void set_startup_metrics(const StartupMetrics& metrics) {
    const std::lock_guard l(detail::g_startup_metrics_mutex);
    const StartupMetrics prev = detail::g_startup_metrics;
    const bool preserve_replay = prev.replay_in_play && prev.replay_done && metrics.replay_in_play && !metrics.replay_done;
    detail::g_startup_metrics = metrics;
    if (preserve_replay) {
        detail::g_startup_metrics.replay_done = true;
        detail::g_startup_metrics.replay_ns = prev.replay_ns;
        detail::g_startup_metrics.replayed_pipelines = prev.replayed_pipelines;
        detail::g_startup_metrics.pipeline_hits = prev.pipeline_hits;
        detail::g_startup_metrics.pipeline_misses = prev.pipeline_misses;
    }
}
void set_pipeline_replay_state(bool replay_in_play, bool replay_done) {
    const std::lock_guard l(detail::g_startup_metrics_mutex);
    detail::g_startup_metrics.replay_in_play = replay_in_play;
    detail::g_startup_metrics.replay_done = replay_done;
}
void finish_pipeline_replay(std::int64_t replay_ns, std::uint64_t replayed_pipelines,
                            std::uint64_t pipeline_hits, std::uint64_t pipeline_misses) {
    const std::lock_guard l(detail::g_startup_metrics_mutex);
    detail::g_startup_metrics.replay_in_play = true;
    detail::g_startup_metrics.replay_done = true;
    detail::g_startup_metrics.replay_ns = replay_ns;
    detail::g_startup_metrics.replayed_pipelines = replayed_pipelines;
    detail::g_startup_metrics.pipeline_hits = pipeline_hits;
    detail::g_startup_metrics.pipeline_misses = pipeline_misses;
}
void reset_frame_metrics() noexcept {
    detail::g_gpu_timing_bound.store(false, std::memory_order_release);
    detail::g_gpu_timing_forced.store(false, std::memory_order_relaxed);
    detail::g_last_gpu_frame_ns.store(-1, std::memory_order_relaxed);
    detail::g_last_cpu_busy_ns.store(-1, std::memory_order_relaxed);
    detail::g_last_render_thread_ns.store(-1, std::memory_order_relaxed);
    detail::g_last_frame_ns.store(-1, std::memory_order_relaxed);
    const std::lock_guard l(detail::g_startup_metrics_mutex);
    detail::g_startup_metrics = StartupMetrics{};
}

}  // namespace jage::scripting::bindings
