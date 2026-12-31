// The iOS lifecycle table as plain functions: compiled on every platform, so platform.ios runs it on the host (manual 04, "iOS").
#include "ios_lifecycle.hpp"

#include <cmath>

#include "jage/core/saturate.hpp"

namespace jage::platform::ios {
namespace {

Event window_event(EventType type, WindowId window) {
    Event e;
    e.type = type;
    e.window = window;
    return e;
}

Event resize_event(WindowId window, std::uint32_t width, std::uint32_t height, float scale) {
    Event e = window_event(EventType::WindowResize, window);
    e.width = width;
    e.height = height;
    e.dpi_scale = scale;
    return e;
}

void resign(Lifecycle& s, WindowId window, std::vector<Event>& out) {
    if (!s.active) return;
    s.active = false;
    out.push_back(window_event(EventType::WindowBlur, window));
}

void background(Lifecycle& s, WindowId window, std::vector<Event>& out) {
    resign(s, window, out);
    if (!s.foreground) return;
    s.foreground = false;
    out.push_back(window_event(EventType::WindowMinimize, window));
}

}  // namespace

void apply_scene_call(Lifecycle& s, SceneCall call, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out) {
    if (s.ended) return;
    switch (call) {
        case SceneCall::Connect:
            s.connected = true;
            if (scale > 0.0f) s.scale = scale;
            s.width = width;
            s.height = height;
            if (width != 0 && height != 0) out.push_back(resize_event(window, width, height, s.scale));
            break;
        case SceneCall::WillEnterForeground:
            if (!s.foreground) {
                s.foreground = true;
                out.push_back(window_event(EventType::WindowRestore, window));
            }
            break;
        case SceneCall::DidBecomeActive:
            if (!s.foreground) {
                s.foreground = true;
                out.push_back(window_event(EventType::WindowRestore, window));
            }
            if (!s.active) {
                s.active = true;
                out.push_back(window_event(EventType::WindowFocus, window));
            }
            break;
        case SceneCall::WillResignActive: resign(s, window, out); break;
        case SceneCall::DidEnterBackground: background(s, window, out); break;
        case SceneCall::Layout: {
            const bool rescaled = scale > 0.0f && scale != s.scale;
            if (rescaled) {
                s.scale = scale;
                Event d = window_event(EventType::WindowDpiChanged, window);
                d.dpi_scale = s.scale;
                out.push_back(d);
            }
            if (width != 0 && height != 0 && (rescaled || width != s.width || height != s.height)) {
                s.width = width;
                s.height = height;
                out.push_back(resize_event(window, width, height, s.scale));
            }
            break;
        }
        case SceneCall::MemoryWarning: out.push_back(window_event(EventType::LowMemory, window)); break;
        case SceneCall::Disconnect: {
            s.ended_in_background = !s.foreground;
            background(s, window, out);
            s.ended = true;
            Event q = window_event(EventType::Quit, window);
            q.session_end = true;
            out.push_back(q);
            break;
        }
    }
}

DrawableSize drawable_size(double width_points, double height_points, double display_scale, float drawable_scale) noexcept {
    const double share = valid_drawable_scale(drawable_scale) ? static_cast<double>(drawable_scale) : 1.0;
    const double scale = (display_scale > 0.0 ? display_scale : 1.0) * share;
    DrawableSize d;
    d.scale = static_cast<float>(scale);
    d.width = width_points > 0.0 ? core::saturate_cast<std::uint32_t>(std::round(width_points * scale)) : 0;
    d.height = height_points > 0.0 ? core::saturate_cast<std::uint32_t>(std::round(height_points * scale)) : 0;
    return d;
}

void initial_events(const Lifecycle& s, WindowId window, std::vector<Event>& out) {
    if (s.width != 0 && s.height != 0) out.push_back(resize_event(window, s.width, s.height, s.scale));
    if (!s.foreground) out.push_back(window_event(EventType::WindowMinimize, window));
    if (!s.active) out.push_back(window_event(EventType::WindowBlur, window));
}

}  // namespace jage::platform::ios
