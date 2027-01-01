// Pure macOS AppKit tablet proximity and point event translation, compiled and tested on every host (manual 04).
#include "macos_tablet_translate.hpp"

#include <algorithm>
#include <cmath>

namespace jage::platform::macos {
namespace {

float clamp_pressure(float v) noexcept {
    return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
}

float clamp_tilt(float v) noexcept {
    return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
}

}  // namespace

std::uint32_t TabletTranslator::contact_id(std::uint32_t device_id) const noexcept {
    return kPenContactIdBase + (device_id & 0xFFFFu);
}

void TabletTranslator::forget() noexcept {
    in_proximity_ = false;
    in_contact_ = false;
    eraser_ = false;
    barrel_ = upper_ = false;
    turn_ = 0.0f;
    device_id_ = tablet_ = 0;
    x_ = y_ = tilt_x_ = tilt_y_ = 0.0f;
}

void TabletTranslator::proximity(const TabletProximitySample& sample, WindowId window, std::vector<Event>& out) {
    if (sample.entering) {
        if (sample.pointing_device_type == kPointingDeviceCursor) {
            // puck/cursor device on a tablet stays on the mouse path
            return;
        }
        in_proximity_ = true;
        device_id_ = sample.device_id;
        tablet_ = sample.tablet;
        eraser_ = (sample.pointing_device_type == kPointingDeviceEraser);
        if (sample.has_position) {
            x_ = sample.x;
            y_ = sample.y;
            Event e;
            e.type = EventType::PenHover;
            e.window = window;
            e.touch = contact_id(device_id_);
            e.x = x_;
            e.y = y_;
            e.pointer_kind = PointerKind::Pen;
            e.tablet = tablet_;
            e.pressure = 0.0f;
            e.tilt_x = tilt_x_;
            e.tilt_y = tilt_y_;
            e.eraser = eraser_;
            e.barrel = barrel_;
            e.upper = upper_;
            e.turn = turn_;
            e.mods = sample.mods;
            out.push_back(e);
        }
        return;
    }
    if (!in_proximity_ && !in_contact_) return;
    if (in_contact_) {
        Event cancel;
        cancel.type = EventType::TouchCancelled;
        cancel.window = window;
        cancel.touch = contact_id(device_id_);
        cancel.x = sample.has_position ? sample.x : x_;
        cancel.y = sample.has_position ? sample.y : y_;
        cancel.pointer_kind = PointerKind::Pen;
        cancel.tablet = tablet_;
        cancel.pressure = 0.0f;
        cancel.tilt_x = tilt_x_;
        cancel.tilt_y = tilt_y_;
        cancel.eraser = eraser_;
        cancel.barrel = barrel_;
        cancel.upper = upper_;
        cancel.turn = turn_;
        cancel.mods = sample.mods;
        out.push_back(cancel);
    }
    Event leave;
    leave.type = EventType::PenLeave;
    leave.window = window;
    leave.touch = contact_id(device_id_);
    leave.x = sample.has_position ? sample.x : x_;
    leave.y = sample.has_position ? sample.y : y_;
    leave.pointer_kind = PointerKind::Pen;
    leave.tablet = tablet_;
    leave.pressure = 0.0f;
    leave.mods = sample.mods;
    out.push_back(leave);
    forget();
}

void TabletTranslator::lose(WindowId window, std::vector<Event>& out) { proximity(TabletProximitySample{}, window, out); }

void TabletTranslator::point(const TabletPointSample& sample, WindowId window, std::vector<Event>& out) {
    in_proximity_ = true;
    if (sample.device_id != 0) device_id_ = sample.device_id;
    if (sample.tablet != 0) tablet_ = sample.tablet;
    x_ = sample.x;
    y_ = sample.y;
    tilt_x_ = clamp_tilt(sample.tilt_x);
    // AppKit NSEvent.tilt.y is bottom-up (+1 toward top); negate to match JAGE screen +y down
    tilt_y_ = clamp_tilt(-sample.tilt_y);
    barrel_ = ((sample.button_mask & 2u) != 0) || sample.barrel_hint;
    upper_ = ((sample.button_mask & 4u) != 0) || sample.upper_hint;
    constexpr float kDegree = 0.0174532925f;
    turn_ = std::isfinite(sample.turn) ? (sample.turn - 360.0f * std::floor(sample.turn / 360.0f)) * kDegree : 0.0f;
    const float pressure = clamp_pressure(sample.pressure);

    Event e;
    e.window = window;
    e.touch = contact_id(device_id_);
    e.x = x_;
    e.y = y_;
    e.pointer_kind = PointerKind::Pen;
    e.tablet = tablet_;
    e.tilt_x = tilt_x_;
    e.tilt_y = tilt_y_;
    e.eraser = eraser_;
    e.barrel = barrel_;
    e.upper = upper_;
    e.turn = turn_;
    e.mods = sample.mods;

    if (sample.action == TabletAction::Down) {
        in_contact_ = true;
        e.type = EventType::TouchBegan;
        e.pressure = sample.has_pressure ? pressure : 1.0f;
        out.push_back(e);
    } else if (sample.action == TabletAction::Up) {
        const bool was = in_contact_;
        in_contact_ = false;
        if (!was) return;
        e.type = EventType::TouchEnded;
        e.pressure = 0.0f;
        out.push_back(e);
    } else if (in_contact_) {
        e.type = EventType::TouchMoved;
        e.pressure = pressure;
        out.push_back(e);
    } else {
        e.type = EventType::PenHover;
        e.pressure = 0.0f;
        out.push_back(e);
    }
}

}  // namespace jage::platform::macos
