// The pen in the mouse's place (pen.hpp).
#include "jage/platform/pen.hpp"

#include <utility>

namespace jage::platform {
namespace {
Event as(const Event& e, EventType type, MouseButton button = MouseButton::Left) {
    Event m = e;
    m.type = type;
    m.button = button;
    return m;
}
bool mouse_event(EventType t) noexcept {
    return t == EventType::MouseMove || t == EventType::MouseDown || t == EventType::MouseUp || t == EventType::MouseEnter || t == EventType::MouseLeave;
}
}  // namespace

void PenPointer::side(const Event& e, const Event& moved, std::vector<Event>& out) {
    const bool had_barrel = std::exchange(barrel_, e.barrel), had_upper = std::exchange(upper_, e.upper);
    const bool barrel = e.barrel && !had_barrel, upper = e.upper && !had_upper;
    if (held_ && !(button_ == MouseButton::Right ? barrel_ : upper_)) { held_ = false; out.push_back(as(moved, EventType::MouseUp, button_)); }
    if (held_ || tip_ || mouse_ != 0 || (!barrel && !upper)) return;
    held_ = true;
    button_ = barrel ? MouseButton::Right : MouseButton::Middle;
    out.push_back(as(moved, EventType::MouseDown, button_));
}

void PenPointer::take(const Event& e, bool captured, std::vector<Event>& out) {
    if (!pen_event(e)) {
        if (mouse_event(e.type)) {
            const std::uint32_t bit = 1u << static_cast<unsigned>(e.button);
            if (e.type == EventType::MouseDown && !tip_) mouse_ |= bit;
            const bool ours = (mouse_ & bit) != 0;
            if (e.type == EventType::MouseUp) mouse_ &= ~bit;
            if (tip_ && !(e.type == EventType::MouseUp && ours)) return;
        }
        if (e.type == EventType::WindowBlur) mouse_ = 0;
        out.push_back(e);
        return;
    }
    if ((tip_ || held_) && e.touch != id_) return;
    Event moved = e;
    if (captured && window_ == e.window && id_ == e.touch) { moved.x = e.x - x_; moved.y = e.y - y_; moved.relative = true; }
    id_ = e.touch;
    window_ = e.window;
    x_ = e.x;
    y_ = e.y;
    switch (e.type) {
        case EventType::TouchBegan:
            side(e, moved, out);
            // a button that is held has the hand already
            if (held_ || mouse_ != 0) { out.push_back(as(moved, EventType::MouseMove)); return; }
            tip_ = true;
            out.push_back(as(moved, EventType::MouseDown));
            return;
        case EventType::TouchEnded:
            if (std::exchange(tip_, false)) out.push_back(as(moved, EventType::MouseUp));
            side(e, moved, out);
            return;
        case EventType::TouchCancelled:
        case EventType::PenLeave:
            if (std::exchange(tip_, false)) out.push_back(as(e, EventType::TouchCancelled));
            if (std::exchange(held_, false)) out.push_back(as(moved, EventType::MouseUp, button_));
            barrel_ = upper_ = false;
            if (e.type == EventType::PenLeave) out.push_back(as(moved, EventType::MouseLeave));
            return;
        case EventType::PenHover:
            if (std::exchange(tip_, false)) out.push_back(as(moved, EventType::MouseUp));  // the lift got lost
            [[fallthrough]];
        default:
            out.push_back(as(moved, EventType::MouseMove));
            side(e, moved, out);
            return;
    }
}

}  // namespace jage::platform
