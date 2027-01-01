#pragma once
// Pure translation of macOS AppKit tablet proximity and point events into platform::Event; no Cocoa header needed.
#include <cstdint>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform::macos {

// AppKit NSPointingDeviceType and NSEventSubtype values (NSEvent.h); asserted in window_macos.mm.
constexpr std::uint32_t kPointingDeviceUnknown = 0u;
constexpr std::uint32_t kPointingDevicePen = 1u;
constexpr std::uint32_t kPointingDeviceCursor = 2u;
constexpr std::uint32_t kPointingDeviceEraser = 3u;
constexpr std::int16_t kSubtypeTabletPoint = 1;
constexpr std::int16_t kSubtypeTabletProximity = 2;
constexpr std::uint32_t kPenContactIdBase = 0x10000u;  // separated from NSTouch trackpad finger ids 0..N

enum class TabletAction : std::uint8_t { Hover, Down, Drag, Up, ButtonChange };

struct TabletProximitySample {
    std::uint32_t device_id = 0;
    std::uint32_t pointing_device_type = kPointingDeviceUnknown;
    bool entering = false;
    float x = 0.0f, y = 0.0f;
    bool has_position = false;
    Modifiers mods;
    std::uint32_t tablet = 0;       // a pen_tablet() of pen.hpp
};

struct TabletPointSample {
    TabletAction action = TabletAction::Hover;
    std::uint32_t device_id = 0;
    float x = 0.0f, y = 0.0f;       // view points (origin top-left)
    float pressure = 0.0f;          // 0 to 1
    float tilt_x = 0.0f;            // AppKit NSEvent.tilt.x: -1 left to +1 right
    float tilt_y = 0.0f;            // AppKit NSEvent.tilt.y: bottom-up (+1 top, -1 bottom); negated to screen +y down
    std::uint32_t button_mask = 0;  // bit 0 tip, bit 1 lower side (barrel), bit 2 upper side
    float turn = 0.0f;              // AppKit NSEvent.rotation, degrees
    bool has_pressure = true;       // false when initial mouseDown carried proximity subtype only
    bool barrel_hint = false;       // secondary button state from rightMouseDown/Up
    bool upper_hint = false;        // the same from otherMouseDown/Up
    Modifiers mods;
    std::uint32_t tablet = 0;       // a pen_tablet() of pen.hpp; 0 keeps the one the pen came with
};

// Tracks active tablet proximity and eraser state per device id; pointingDeviceType is read from proximity events only.
class TabletTranslator {
public:
    void proximity(const TabletProximitySample& sample, WindowId window, std::vector<Event>& out);
    void point(const TabletPointSample& sample, WindowId window, std::vector<Event>& out);
    // The tablet went without a last word: the contact ends where it was, and the pen is gone.
    void lose(WindowId window, std::vector<Event>& out);
    [[nodiscard]] bool in_proximity() const noexcept { return in_proximity_; }
    [[nodiscard]] bool in_contact() const noexcept { return in_contact_; }
    [[nodiscard]] bool is_eraser() const noexcept { return eraser_; }
    void forget() noexcept;
    // The window lost the focus: a pen that is down goes on, AppKit sends its drags and its lift to the window of the press.
    void blur() noexcept { if (!in_contact_) forget(); }

private:
    std::uint32_t contact_id(std::uint32_t device_id) const noexcept;
    bool in_proximity_ = false;
    bool in_contact_ = false;
    bool eraser_ = false;
    bool barrel_ = false, upper_ = false;
    float turn_ = 0.0f;
    std::uint32_t device_id_ = 0, tablet_ = 0;
    float x_ = 0.0f, y_ = 0.0f;
    float tilt_x_ = 0.0f, tilt_y_ = 0.0f;
};

}  // namespace jage::platform::macos
