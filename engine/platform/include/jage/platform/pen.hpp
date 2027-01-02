#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/window.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// The pen in the mouse's place, for an interface with one pointer: its events become MouseMove, MouseDown, MouseUp and MouseLeave
// that keep the pen's own values (manual 04, "The pen of an interface").
class PenPointer {
public:
    // Appends what `e` is there: an event of no pen as it came, every point of a pen, and TouchCancelled when the pen was lost while it pressed.
    // While the tip presses, the mouse and every other pen are left out. `captured`: the window holds the cursor and takes ways, not places.
    void take(const Event& e, bool captured, std::vector<Event>& out);
    [[nodiscard]] bool presses() const noexcept { return tip_; }
    [[nodiscard]] WindowId window() const noexcept { return window_; }  // the one the pen was last in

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

// A tablet that sent something since the program began. The key is the same after it is plugged in again, and after a start of the program:
// "056a:0357", maker and model as USB has them, or the device's name where the system tells neither. Two tablets of one model share it.
struct PenTablet { std::uint32_t id = 0; std::string key, name; };
inline constexpr std::string_view kPenWithoutTablet = "pen";  // the key of id 0
[[nodiscard]] std::uint32_t pen_tablet(std::string_view key, std::string_view name);  // its id, a new one for a new key; 0 for an empty one
[[nodiscard]] PenTablet pen_tablet(std::uint32_t id);
[[nodiscard]] std::vector<PenTablet> pen_tablets();
[[nodiscard]] std::string usb_key(std::uint32_t maker, std::uint32_t model);  // empty when both are 0

// A pressure curve: what a pen's pressure stands for at some of its values, both 0 to 1 and the raw ones rising. No points: the pressure as it is.
struct PressurePoint { float raw = 0, curved = 0; bool operator==(const PressurePoint&) const = default; };
using PressureCurve = std::vector<PressurePoint>;
[[nodiscard]] float curved_pressure(std::span<const PressurePoint> curve, float raw) noexcept;
[[nodiscard]] bool pressure_curve_fits(std::span<const PressurePoint> curve, std::string& why);

// A recorded stroke: a text file with one line for each event, the same on every system (manual 04, "Recorded strokes").
struct PenSample { double ms = 0; Event event; };
[[nodiscard]] std::string pen_line(const PenSample& sample);  // "12.5 move 103.25 88 0.5 0.1 -0.2 1.57 eraser", without the line's end
[[nodiscard]] bool read_pen_stroke(std::string_view text, std::vector<PenSample>& out, std::string& error);

}  // namespace jage::platform

JAGE_FP_STRICT_END
