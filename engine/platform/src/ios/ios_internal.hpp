#pragma once
// State the iOS backend's files share: the scene's lifecycle, its view's layer and the display link (manual 04, "iOS").
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "ios_lifecycle.hpp"

namespace jage::platform::ios {

constexpr WindowId kWindow = 1;

// Written on the main thread, read on any; a whole copy under the lock, so no reader sees one size with another state.
struct Shared {
    std::mutex lock;
    Lifecycle life;
    void* layer = nullptr;  // the view's CAMetalLayer, retained for the process
    bool surface_gone = false;   // the scene ended: native_surface answers null, the engine thread runs the surface lost handler
    bool surface_lost_run = false;
    bool window_created = false;
    bool catalyst_window = false;  // a resizable window on a Mac
    double max_hz = 60.0;
    std::string title;
    SafeArea safe_area;  // the view's safeAreaInsets in points
    double width_points = 0, height_points = 0;  // the view's bounds
    double display_scale = 1.0;                  // the display's pixels per point (the trait collection's displayScale)
    double screen_scale = 0, screen_native_scale = 0;  // the window screen's UIScreen scale and nativeScale (Display Zoom shows as a difference)
    bool high_dpi = true;                        // WindowDesc::high_dpi: false takes 1 for the display's scale
    float drawable_scale = 1.0f;                 // WindowDesc::drawable_scale
    [[nodiscard]] DrawableSize drawable() const noexcept { return drawable_size(width_points, height_points, high_dpi ? display_scale : 1.0, drawable_scale); }  // under the lock
    ScreenOrientation orientation = ScreenOrientation::Unknown;
    std::atomic<bool> haptics{false};  // a connected controller has haptics: read on the main thread at each display tick
    std::atomic<bool> focused{false};  // the window exists and the scene is active: read without the lock under the input core's
    void publish_focus() noexcept { focused.store(window_created && life.active, std::memory_order_release); }  // under the lock
};
[[nodiscard]] Shared& shared() noexcept;

// Waits for the display link's tick at the frame rate `vblanks` and `rate` ask for (pace_frame on iOS); the nanoseconds waited.
std::int64_t pace_to_display(std::int64_t frame_start_ns, int vblanks, int rate) noexcept;
[[nodiscard]] std::int64_t display_period_ns() noexcept;  // the running display link's tick period; 0 while it does not run
void request_link_rate(double hz);
// --pacing-trace and the console notes behind platform::set_pacing_trace, pacing_trace_lines and take_console_notes
void set_pacing_trace(std::uint32_t frames);
[[nodiscard]] std::vector<std::string> pacing_trace_lines();
void trace_unpaced_frame() noexcept;
[[nodiscard]] std::vector<std::string> take_console_notes();  // main thread: the display link's preferred rate
// Main thread work the engine thread asks for: the window's size on a Mac, its title.
void request_window_size(std::uint32_t width_points, std::uint32_t height_points);
void request_window_title(const std::string& title);
// Any thread: the keep-screen-on request, applied to the idle timer on the main thread and after each call of reapplies_idle_timer.
void request_idle_timer(bool keep_screen_on) noexcept;
// Any thread: tells the scene's view controller whether the focused field is a password field (UITextInputTraits secureTextEntry).
void request_secure_text_input(bool enabled) noexcept;
// Main thread: the scene window's root view controller (a UIViewController*), null before the scene connects or after it ended.
[[nodiscard]] void* root_view_controller() noexcept;
// Main thread: asks the game's scene for the bundle's orientations where it shows another one; `when` names the moment in the log.
void request_game_orientation(std::string_view when) noexcept;

}  // namespace jage::platform::ios
