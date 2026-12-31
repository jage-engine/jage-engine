#pragma once
// iOS only (manual 04, "iOS"): the UIKit application an executable's main hands the process to, and what the main thread read of the display.
#include <cstdint>

#include "jage/core/apple_system.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

#if JAGE_OS_IOS
namespace jage::platform::ios {

// Runs UIApplicationMain with the engine's delegates on the calling (main) thread and never returns: the engine thread calls the
// executable's jage_ios_main once the window's view has its layer, at once for a run without a window, and ends the process with its code.
int run_application(int argc, char** argv);
// The maximum refresh rate of the window's screen, read on the main thread and kept for any thread; 60 before the scene connects.
[[nodiscard]] double display_max_hz() noexcept;
// The window screen's UIScreen scale and nativeScale, read on the main thread; 0 before the scene connects.
struct ScreenScales {
    double scale = 0, native_scale = 0;
};
[[nodiscard]] ScreenScales screen_scales() noexcept;
// Active connected scene display rotation (0..3) and drawable pixel size under the shared lock; false before connection or on Unknown orientation.
[[nodiscard]] bool active_display(std::uint32_t& rotation, std::uint32_t& width, std::uint32_t& height) noexcept;
// The Metal swapchain's reports for the frame pacing (manual 04, "A late frame"): a drawable taken from `layer`, true for the window's
// layer, whose drawables then report their presentation: the host time in seconds from the presented handler, 0 for a dropped one.
[[nodiscard]] bool note_drawable_taken(const void* layer) noexcept;
void note_drawable_presented(double presented_s) noexcept;
// --pacing-trace (manual 04, "Pacing trace"): nextDrawable called with `out` drawables taken answers the traced frame's serial, -1 when no
// trace runs; then the drawable's arrival, its present's commit and its presented handler's presentedTime for that serial.
[[nodiscard]] std::int64_t trace_next_drawable(const void* layer, int out) noexcept;
void trace_got_drawable(std::int64_t serial) noexcept;
void trace_commit(std::int64_t serial) noexcept;
void trace_presented(std::int64_t serial, double presented_s) noexcept;

}  // namespace jage::platform::ios
#endif

JAGE_FP_STRICT_END
