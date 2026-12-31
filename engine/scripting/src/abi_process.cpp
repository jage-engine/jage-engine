// The application rows as the process itself answers them in a build without the engine services (manual 22, "The process's own answers").
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting {
namespace {

// What a value takes that this process has not, once per row and value.
void report_unserved(std::string_view row, std::uint32_t which, std::string_view needs) {
    static std::mutex mutex;
    static std::vector<std::pair<std::string_view, std::uint32_t>> reported;
    {
        const std::lock_guard lock(mutex);
        const std::pair<std::string_view, std::uint32_t> key{row, which};
        if (std::find(reported.begin(), reported.end(), key) != reported.end()) return;
        reported.push_back(key);
    }
    core::emit(core::Severity::Error, "scripting", std::string(row) + ": " + std::string(needs) + ", and this build carries no engine services");
}

std::string_view needs_of(std::uint32_t setting, std::string_view otherwise) {
    switch (setting) {
        case JAGE_APP_VSYNC_COUNT: return "Quality.VSyncCount needs a display";
        case JAGE_APP_PLAYING: return "Application.IsPlaying needs a player or play mode";
        case JAGE_APP_LOD_BIAS_PERCENT: return "Quality.LodBias needs the renderer";
        case JAGE_APP_WATER_WEATHER_TIER: return "Quality.WaterWeatherTier needs the renderer";
        case JAGE_APP_FREEZE_CULLING: return "RendererDebug.FreezeCulling needs the renderer";
        case JAGE_APP_WINDOW_MODE: return "Screen.FullScreenMode needs a window";
        case JAGE_APP_LOADING_SCREEN_MS: return "Application.ShowLoadingScreen needs a player";
        case JAGE_APP_WAIT_FOR_LIGHTING: return "Application.WaitForLighting needs a player";
        case JAGE_APP_COVER_MS: return "Application.BeginCover needs a player";
        case JAGE_APP_KEEP_SCREEN_ON: return "Screen.KeepScreenOn needs a display";
        case JAGE_APP_BACK_DEFAULT: return "Application.BackDefault needs the input service";
        case JAGE_APP_QUIT_STATE: case JAGE_APP_QUIT_WATCH: return "Application.CloseRequested and Ending need a host that ends the game";
        case JAGE_APP_QUIT_GRACE_MS: return "Application.QuitGraceSeconds needs a host that ends the game";
        default: return otherwise;
    }
}

std::int64_t get(std::uint32_t setting) {
    switch (setting) {
        case JAGE_APP_BATCH_MODE: return platform::batch_mode() ? 1 : 0;
        case JAGE_APP_HEADLESS: return 1;  // no renderer is linked
        case JAGE_APP_OFFSCREEN: case JAGE_APP_IN_START_GATE: case JAGE_APP_HOSTED: return 0;
        case JAGE_APP_ON_BATTERY: return platform::power_source() == platform::PowerSource::Battery ? 1 : 0;
        case JAGE_APP_SERVER: return platform::process_role() == platform::ProcessRole::Server ? 1 : 0;
        case JAGE_APP_DEBUG_BUILD:
#if defined(NDEBUG)
            return 0;  // a development run is the editor's or a player's
#else
            return 1;
#endif
        case JAGE_APP_LATE_INPUT: return platform::late_input() ? 1 : 0;
        case JAGE_APP_TARGET_FRAME_RATE: return platform::target_frame_rate();
        case JAGE_APP_PROCESSOR_COUNT: return platform::hardware_threads();
        case JAGE_APP_MEMORY_MB: return static_cast<std::int64_t>(platform::physical_memory_bytes() / (1024 * 1024));
        case JAGE_APP_PROFILER_ATTACH: return static_cast<std::int64_t>(core::profiler_consumers());
        // no host's frame ran, no display is kept lit
        case JAGE_APP_GPU_FRAME_NS: case JAGE_APP_CPU_BUSY_NS: case JAGE_APP_FRAME_NS: case JAGE_APP_RENDER_THREAD_NS: case JAGE_APP_KEEP_SCREEN_ON: return -1;
        // nothing is waited for: no presented world, no pipeline replay
        case JAGE_APP_WORLD_LOAD_PERMILLE: return 1000;
        case JAGE_APP_LIGHTING_SETTLED:
        case JAGE_APP_STARTUP_REPLAY_DONE: return 1;
        // 0 is what each says of a process without an editor, window, graphics device, start pose, first frame or end asked for
        case JAGE_APP_EDITOR: case JAGE_APP_FOCUSED: case JAGE_APP_SCREEN_WIDTH: case JAGE_APP_SCREEN_HEIGHT: case JAGE_APP_SCREEN_ORIENTATION:
        case JAGE_APP_SAFE_AREA_LEFT: case JAGE_APP_SAFE_AREA_TOP: case JAGE_APP_SAFE_AREA_RIGHT: case JAGE_APP_SAFE_AREA_BOTTOM:
        case JAGE_APP_ASYNC_COPY: case JAGE_APP_GRAPHICS_MEMORY_MB: case JAGE_APP_GRAPHICS_VENDOR_ID: case JAGE_APP_GRAPHICS_DEVICE_ID: case JAGE_APP_FREEZE_CULLING:
        case JAGE_APP_QUIT_STATE: case JAGE_APP_QUIT_REASON: case JAGE_APP_QUIT_WATCH: case JAGE_APP_QUIT_GRACE_MS: case JAGE_APP_WORLD_LOADING: case JAGE_APP_WAITS_FOR_GROUND:
        case JAGE_APP_STARTUP_READY: case JAGE_APP_STARTUP_FIRST_FRAME_NS: case JAGE_APP_STARTUP_FIRST_PIXEL_NS: case JAGE_APP_STARTUP_SHADERS_SOURCE:
        case JAGE_APP_STARTUP_SHADERS_LIBRARY: case JAGE_APP_STARTUP_PIPELINES: case JAGE_APP_STARTUP_SHADER_NS: case JAGE_APP_STARTUP_PIPELINE_NS:
        case JAGE_APP_STARTUP_REPLAY_NS: case JAGE_APP_STARTUP_REPLAYED_PIPELINES: case JAGE_APP_STARTUP_PIPELINE_HITS: case JAGE_APP_STARTUP_PIPELINE_MISSES:
        case JAGE_APP_STARTUP_REPLAY_IN_PLAY: case JAGE_APP_START_POSE: case JAGE_APP_START_X: case JAGE_APP_START_Y: case JAGE_APP_START_Z:
        case JAGE_APP_START_ROTATION_X: case JAGE_APP_START_ROTATION_Y: case JAGE_APP_START_ROTATION_Z: case JAGE_APP_START_ROTATION_W: case JAGE_APP_START_FOV:
        case JAGE_APP_START_YAW: case JAGE_APP_START_GROUND: case JAGE_APP_START_GROUND_X: case JAGE_APP_START_GROUND_Y: case JAGE_APP_START_GROUND_Z: return 0;
        default: report_unserved("app_get", setting, needs_of(setting, "an application value this process does not know")); return 0;
    }
}

std::atomic<std::uint32_t> g_script_consumers{0};  // the profiler consumers scripts attached: no script detaches another's

std::int32_t set(std::uint32_t setting, std::int64_t value) {
    switch (setting) {
        case JAGE_APP_LATE_INPUT:
            if (value != 0 && value != 1) return 0;
            platform::set_late_input(value == 1);
            return 1;
        case JAGE_APP_TARGET_FRAME_RATE: platform::set_target_frame_rate(static_cast<int>(value)); return 1;
        case JAGE_APP_PROFILER_ATTACH: {
            if (value != 0 && value != 1) return 0;
            if (value == 1) {
                g_script_consumers.fetch_add(1, std::memory_order_relaxed);
                core::profiler_attach();
                return 1;
            }
            std::uint32_t n = g_script_consumers.load(std::memory_order_relaxed);
            while (n != 0 && !g_script_consumers.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {}
            if (n != 0) core::profiler_detach();
            return 1;
        }
        default: report_unserved("app_set", setting, needs_of(setting, "an application value no script sets")); return 0;
    }
}

std::uint32_t text(TextOutput out, std::uint32_t which) {
    switch (which) {
        case JAGE_APP_DATA_PATH: return out.copy(platform::absolute_path(platform::data_path()));
        case JAGE_APP_PERSISTENT_PATH: return out.copy(platform::persistent_data_path());
        case JAGE_APP_CACHE_PATH: return out.copy(platform::temporary_cache_path());
        case JAGE_APP_NAME: return out.copy(platform::application_name());
        case JAGE_APP_ENGINE_VERSION: return out.copy(core::version_string());
        case JAGE_APP_PLATFORM: return out.copy(platform::platform_name(platform::adapter().platform));
        case JAGE_APP_PROCESSOR: return out.copy(platform::processor_name());
        case JAGE_APP_DEVICE_MODEL: return out.copy(platform::device_model());
        case JAGE_APP_DEVICE_NAME: return out.copy(platform::host_name());
        case JAGE_APP_GRAPHICS_DEVICE: case JAGE_APP_GRAPHICS_API: case JAGE_APP_GRAPHICS_DRIVER_VERSION: return 0;  // no device
        case JAGE_APP_VERSION: report_unserved("app_text", which, "Application.Version needs a bound project or a built game"); return 0;
        default: report_unserved("app_text", which, "an application text this process does not know"); return 0;
    }
}

std::uint32_t arguments(TextOutput out) {
    std::string all;
    for (const std::string& a : platform::process_arguments()) { all += a; all.push_back('\0'); }
    return out.copy(all);
}

std::uint32_t loose_data_path(TextOutput out) { return out.copy(platform::absolute_path(platform::loose_data_path())); }

}  // namespace

void fill_process_rows(JageApi& t) {
    t.app_get = &get;
    t.app_set = &set;
    t.app_text = &TextCalls<&text>::copy;
    t.app_text_snapshot = &TextCalls<&text>::snapshot;
    t.app_arguments = &TextCalls<&arguments>::copy;
    t.app_arguments_snapshot = &TextCalls<&arguments>::snapshot;
    t.app_loose_data_path_snapshot = &TextCalls<&loose_data_path>::snapshot;
}

}  // namespace jage::scripting
