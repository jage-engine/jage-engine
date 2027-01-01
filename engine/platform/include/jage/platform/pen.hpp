#pragma once
#include <cstdint>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform {

// The pen in the mouse's place, for an interface with one pointer: its events become MouseMove, MouseDown, MouseUp and MouseLeave
// that keep the pen's own values (manual 04, "The pen of an interface").
class PenPointer {
public:
    // Appends what `e` is there: an event of no pen as it came, every point of a pen, and TouchCancelled when the pen was lost while it pressed.
    // While the tip presses, the mouse and every other pen are left out. `captured`: the window holds the cursor and takes ways, not places.
    void take(const Event& e, bool captured, std::vector<Event>& out);
    [[nodiscard]] bool presses() const noexcept { return tip_; }

private:
    void side(const Event& e, const Event& moved, std::vector<Event>& out);
    bool tip_ = false;
    bool held_ = false;                     // a side button holds the right or the middle button
    bool barrel_ = false, upper_ = false;   // as the last event had them
    MouseButton button_ = MouseButton::Right;
    std::uint32_t id_ = 0;
    std::uint32_t mouse_ = 0;               // the mouse's own buttons, one bit each
    WindowId window_ = 0;
    float x_ = 0, y_ = 0;
};

[[nodiscard]] constexpr bool pen_event(const Event& e) noexcept {
    return e.pointer_kind == PointerKind::Pen && (e.type == EventType::PenHover || e.type == EventType::PenLeave || e.type == EventType::TouchBegan ||
                                                  e.type == EventType::TouchMoved || e.type == EventType::TouchEnded || e.type == EventType::TouchCancelled);
}

}  // namespace jage::platform
