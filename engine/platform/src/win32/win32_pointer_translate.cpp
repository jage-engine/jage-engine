// Pure Win32 WM_POINTER* touch and pen packet translation, compiled and tested on every host (manual 04).
#include "win32_pointer_translate.hpp"

#include <algorithm>
#include <cmath>

namespace jage::platform::win32 {
namespace {

float safe_scale(float scale) noexcept {
    return (std::isfinite(scale) && scale > 0.0f) ? scale : 1.0f;
}

float touch_radius_points(const TouchPacket& p, float scale) noexcept {
    if ((p.touch_mask & kTouchMaskContactArea) == 0) return 0.0f;
    const float w = static_cast<float>(std::max<std::int64_t>(0, static_cast<std::int64_t>(p.contact_right) - static_cast<std::int64_t>(p.contact_left)));
    const float h = static_cast<float>(std::max<std::int64_t>(0, static_cast<std::int64_t>(p.contact_bottom) - static_cast<std::int64_t>(p.contact_top)));
    return (0.5f * std::max(w, h)) / scale;
}

float pen_tilt(std::int32_t degrees) noexcept {
    return std::clamp(static_cast<float>(degrees) / 90.0f, -1.0f, 1.0f);
}

}  // namespace

PointerTranslator::Slot* PointerTranslator::find(std::uint32_t pointer_id) noexcept {
    for (Slot& s : slots_) if (s.used && s.pointer_id == pointer_id) return &s;
    return nullptr;
}

PointerTranslator::Slot* PointerTranslator::allocate(std::uint32_t pointer_id, bool pen) noexcept {
    if (Slot* existing = find(pointer_id)) return existing;
    for (Slot& s : slots_) {
        if (s.used) continue;
        s = Slot{pointer_id, true, pen, false, 0.0f, 0.0f, false, false, 0};
        return &s;
    }
    return nullptr;
}

bool PointerTranslator::tracks(std::uint32_t pointer_id) const noexcept {
    for (const Slot& s : slots_) if (s.used && s.pointer_id == pointer_id) return true;
    return false;
}

void PointerTranslator::blur() noexcept {
    for (Slot& s : slots_) if (!s.pen || !s.in_contact) s = Slot{};
}

void PointerTranslator::translate_touch(PointerMessage msg, std::span<const TouchPacket> packets, float scale, WindowId window, std::vector<Event>& out) {
    if (packets.empty()) return;
    const float inv = 1.0f / safe_scale(scale);
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const TouchPacket& p = packets[i];
        const bool last = (i + 1 == packets.size());
        const float px = p.client_x * inv, py = p.client_y * inv;
        if (msg == PointerMessage::Down && last) {
            Slot* s = allocate(p.pointer_id, false);
            if (s == nullptr) continue;
            s->in_contact = true;
            s->x = px;
            s->y = py;
            Event e;
            e.type = EventType::TouchBegan;
            e.window = window;
            e.touch = p.pointer_id;
            e.x = px;
            e.y = py;
            e.pointer_kind = PointerKind::Touch;
            e.pressure = (p.touch_mask & kTouchMaskPressure) != 0 ? std::clamp(static_cast<float>(p.pressure) / 1024.0f, 0.0f, 1.0f) : 1.0f;
            e.radius = touch_radius_points(p, safe_scale(scale));
            e.mods = p.mods;
            out.push_back(e);
        } else if (msg == PointerMessage::Up && last) {
            Slot* s = find(p.pointer_id);
            if (s == nullptr || s->pen) continue;
            *s = Slot{};
            Event e;
            e.type = EventType::TouchEnded;
            e.window = window;
            e.touch = p.pointer_id;
            e.x = px;
            e.y = py;
            e.pointer_kind = PointerKind::Touch;
            e.pressure = 0.0f;
            e.radius = 0.0f;
            e.mods = p.mods;
            out.push_back(e);
        } else if (msg == PointerMessage::Update || !last) {
            Slot* s = find(p.pointer_id);
            if (s == nullptr || s->pen || !s->in_contact) continue;
            s->x = px;
            s->y = py;
            Event e;
            e.type = EventType::TouchMoved;
            e.window = window;
            e.touch = p.pointer_id;
            e.x = px;
            e.y = py;
            e.pointer_kind = PointerKind::Touch;
            e.pressure = (p.touch_mask & kTouchMaskPressure) != 0 ? std::clamp(static_cast<float>(p.pressure) / 1024.0f, 0.0f, 1.0f) : 1.0f;
            e.radius = touch_radius_points(p, safe_scale(scale));
            e.mods = p.mods;
            out.push_back(e);
        }
    }
}

void PointerTranslator::translate_pen(PointerMessage msg, std::span<const PenPacket> packets, float scale, WindowId window, std::vector<Event>& out) {
    if (packets.empty()) return;
    const float inv = 1.0f / safe_scale(scale);
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const PenPacket& p = packets[i];
        const bool last = (i + 1 == packets.size());
        const float px = p.client_x * inv, py = p.client_y * inv;
        const bool eraser = (p.pen_flags & (kPenFlagEraser | kPenFlagInverted)) != 0;
        const bool barrel = (p.pen_flags & kPenFlagBarrel) != 0;
        const float tx = (p.pen_mask & kPenMaskTiltX) != 0 ? pen_tilt(p.tilt_x) : 0.0f;
        const float ty = (p.pen_mask & kPenMaskTiltY) != 0 ? pen_tilt(p.tilt_y) : 0.0f;
        const float turn = (p.pen_mask & kPenMaskTurn) != 0 ? static_cast<float>(p.turn % 360u) * 0.0174532925f : 0.0f;
        const float pressure = (p.pen_mask & kPenMaskPressure) != 0 ? std::clamp(static_cast<float>(p.pressure) / 1024.0f, 0.0f, 1.0f) : 1.0f;

        if (msg == PointerMessage::Leave && last) {
            Slot* s = find(p.pointer_id);
            if (s != nullptr && s->pen && s->in_contact) {
                Event cancel;
                cancel.type = EventType::TouchCancelled;
                cancel.window = window;
                cancel.touch = p.pointer_id;
                cancel.x = px;
                cancel.y = py;
                cancel.pointer_kind = PointerKind::Pen;
                cancel.tablet = p.tablet;
                cancel.pressure = 0.0f;
                cancel.tilt_x = tx;
                cancel.tilt_y = ty;
                cancel.turn = turn;
                cancel.eraser = eraser;
                cancel.barrel = barrel;
                cancel.mods = p.mods;
                out.push_back(cancel);
            }
            if (s != nullptr && s->pen) *s = Slot{};
            Event leave;
            leave.type = EventType::PenLeave;
            leave.window = window;
            leave.touch = p.pointer_id;
            leave.x = px;
            leave.y = py;
            leave.pointer_kind = PointerKind::Pen;
            leave.tablet = p.tablet;
            leave.pressure = 0.0f;
            leave.mods = p.mods;
            out.push_back(leave);
            continue;
        }

        Slot* s = allocate(p.pointer_id, true);
        if (s == nullptr) continue;
        const Slot was = *s;
        s->x = px;
        s->y = py;
        s->eraser = eraser;
        s->barrel = barrel;
        s->tablet = p.tablet;

        if (msg == PointerMessage::Down && last) {
            s->in_contact = true;
            Event e;
            e.type = EventType::TouchBegan;
            e.window = window;
            e.touch = p.pointer_id;
            e.x = px;
            e.y = py;
            e.pointer_kind = PointerKind::Pen;
            e.tablet = p.tablet;
            e.pressure = pressure;
            e.tilt_x = tx;
            e.tilt_y = ty;
            e.turn = turn;
            e.eraser = eraser;
            e.barrel = barrel;
            e.mods = p.mods;
            out.push_back(e);
        } else if (msg == PointerMessage::Up && last) {
            const bool was_down = s->in_contact;
            s->in_contact = false;
            if (!was_down) continue;
            Event e;
            e.type = (p.pointer_flags & kPointerFlagCanceled) != 0 ? EventType::TouchCancelled : EventType::TouchEnded;  // cancelled: the device went, or the system refused it
            e.window = window;
            e.touch = p.pointer_id;
            e.x = px;
            e.y = py;
            e.pointer_kind = PointerKind::Pen;
            e.tablet = p.tablet;
            e.pressure = 0.0f;
            e.tilt_x = tx;
            e.tilt_y = ty;
            e.turn = turn;
            e.eraser = eraser;
            e.barrel = barrel;
            e.mods = p.mods;
            out.push_back(e);
        } else {
            if (s->in_contact && (p.pointer_flags & kPointerFlagInContact) == 0) {
                // the lift got lost: the contact ends where it was
                Event end;
                end.type = EventType::TouchEnded;
                end.window = window;
                end.touch = p.pointer_id;
                end.x = was.x;
                end.y = was.y;
                end.pointer_kind = PointerKind::Pen;
                end.tablet = p.tablet;
                end.pressure = 0.0f;
                end.eraser = was.eraser;
                end.barrel = was.barrel;
                end.mods = p.mods;
                out.push_back(end);
                s->in_contact = false;
            }
            if (s->in_contact) {
                Event e;
                e.type = EventType::TouchMoved;
                e.window = window;
                e.touch = p.pointer_id;
                e.x = px;
                e.y = py;
                e.pointer_kind = PointerKind::Pen;
                e.tablet = p.tablet;
                e.pressure = pressure;
                e.tilt_x = tx;
                e.tilt_y = ty;
                e.turn = turn;
                e.eraser = eraser;
                e.barrel = barrel;
                e.mods = p.mods;
                out.push_back(e);
            } else {
                Event e;
                e.type = EventType::PenHover;
                e.window = window;
                e.touch = p.pointer_id;
                e.x = px;
                e.y = py;
                e.pointer_kind = PointerKind::Pen;
                e.tablet = p.tablet;
                e.pressure = 0.0f;
                e.tilt_x = tx;
                e.tilt_y = ty;
                e.turn = turn;
                e.eraser = eraser;
                e.barrel = barrel;
                e.mods = p.mods;
                out.push_back(e);
            }
        }
    }
}

bool PointerTranslator::capture_changed(std::uint32_t pointer_id, WindowId window, std::vector<Event>& out) {
    Slot* s = find(pointer_id);
    if (s == nullptr) return false;
    const Slot snap = *s;
    *s = Slot{};
    if (snap.in_contact) {
        Event cancel;
        cancel.type = EventType::TouchCancelled;
        cancel.window = window;
        cancel.touch = snap.pointer_id;
        cancel.x = snap.x;
        cancel.y = snap.y;
        cancel.pointer_kind = snap.pen ? PointerKind::Pen : PointerKind::Touch;
        cancel.tablet = snap.tablet;
        cancel.pressure = 0.0f;
        cancel.eraser = snap.eraser;
        cancel.barrel = snap.barrel;
        out.push_back(cancel);
    }
    if (snap.pen) {
        Event leave;
        leave.type = EventType::PenLeave;
        leave.window = window;
        leave.touch = snap.pointer_id;
        leave.x = snap.x;
        leave.y = snap.y;
        leave.pointer_kind = PointerKind::Pen;
        leave.tablet = snap.tablet;
        leave.pressure = 0.0f;
        out.push_back(leave);
    }
    return true;
}

}  // namespace jage::platform::win32
