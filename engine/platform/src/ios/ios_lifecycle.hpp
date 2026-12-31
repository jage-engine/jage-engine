#pragma once
// What the iOS backend makes of the scene's and the application's lifecycle calls; no UIKit header needed (manual 04, "iOS").
#include <cstdint>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform::ios {

// The UIKit calls the backend translates, in the order a launch makes them.
enum class SceneCall : std::uint8_t {
    Connect,              // scene:willConnectToSession:options:, the window and its view made
    WillEnterForeground,  // sceneWillEnterForeground:
    DidBecomeActive,      // sceneDidBecomeActive:
    WillResignActive,     // sceneWillResignActive:
    DidEnterBackground,   // sceneDidEnterBackground:
    Layout,               // the view's layoutSubviews: its size or its scale changed
    MemoryWarning,        // applicationDidReceiveMemoryWarning:
    Disconnect,           // sceneDidDisconnect:, applicationWillTerminate:
};

// The scene as the platform contract sees it: on screen in the foreground, active with the input.
struct Lifecycle {
    bool connected = false, foreground = false, active = false, ended = false;
    bool ended_in_background = false;  // the end came while the scene was not on screen
    std::uint32_t width = 0, height = 0;  // the view in pixels
    float scale = 1.0f;                   // pixels per point, the view's contentScaleFactor
    [[nodiscard]] bool suspended() const noexcept { return !active; }        // application_suspended
    [[nodiscard]] bool gpu_held() const noexcept { return connected && !foreground && !ended; }  // no GPU work: the background, not the end
    [[nodiscard]] bool gpu_refused() const noexcept { return ended && ended_in_background; }  // the end in the background: no GPU work, ever
};

// The application's idle timer is off while the game keeps the screen on and its scene is in the foreground (UIApplication.idleTimerDisabled).
[[nodiscard]] constexpr bool idle_timer_disabled(bool keep_screen_on, const Lifecycle& s) noexcept { return keep_screen_on && s.foreground && !s.ended; }
// The lifecycle calls after which the scene delegate sets the idle timer again.
[[nodiscard]] constexpr bool reapplies_idle_timer(SceneCall call) noexcept {
    return call == SceneCall::WillEnterForeground || call == SceneCall::DidBecomeActive || call == SceneCall::WillResignActive || call == SceneCall::DidEnterBackground ||
           call == SceneCall::Disconnect;
}

// The drawable of a view in points on a display of `display_scale` pixels per point at the player's drawable scale (1 where it is out of range).
struct DrawableSize {
    std::uint32_t width = 0, height = 0;  // pixels, rounded to the nearest
    float scale = 1.0f;                   // pixels per point: the view's contentScaleFactor and the layer's contentsScale
};
[[nodiscard]] DrawableSize drawable_size(double width_points, double height_points, double display_scale, float drawable_scale) noexcept;

// Applies one call; `width`, `height` and `scale` are the view's after it (0 where the call does not change them). Appends the window's events.
void apply_scene_call(Lifecycle& state, SceneCall call, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out);
// The events a window created after the scene connected starts with: its size, and the minimise and blur of a scene not in front.
void initial_events(const Lifecycle& state, WindowId window, std::vector<Event>& out);

}  // namespace jage::platform::ios
