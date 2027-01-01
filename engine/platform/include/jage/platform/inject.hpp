#pragma once
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// Synthetic input (AddDevice and QueueStateEvent of the Input System): no display needed, visible after the next `poll_events`.
void inject_key(WindowId window, Key key, bool down, bool repeat = false);  // modifiers follow the modifier keys held
void inject_keyboard_state(WindowId window, std::span<const Key> pressed);  // key events for the difference to the injected keys held
void inject_text(WindowId window, std::string_view utf8);                   // one Text event per code point
void inject_mouse_move(WindowId window, float x, float y);                  // points; relative motion while the cursor is captured
void inject_pointer_place(WindowId window, float x, float y);               // a place in points, captured or not: the motion is the way from the last one
void restart_injected_pointer() noexcept;                                   // another hand injects from here on: no motion leads to its first place
void inject_mouse_button(WindowId window, MouseButton button, bool down);   // at the position of the last injected move
void inject_scroll(WindowId window, float dx, float dy);
void inject_touch(WindowId window, TouchPhase phase, std::uint32_t finger, float x, float y, float pressure = 1.0f, float radius = 0.0f);
struct PenInput {
    TouchPhase phase = TouchPhase::Stationary;  // Began, Moved, Ended, Cancelled; Stationary = hover (PenHover)
    std::uint32_t id = 0;
    float x = 0.0f, y = 0.0f;                   // window points
    float pressure = 0.0f;                      // 0 to 1
    float radius = 0.0f;                        // contact radius in window points
    float tilt_x = 0.0f, tilt_y = 0.0f;         // -1 to 1 (+x right, +y down)
    bool eraser = false;
    bool barrel = false;
    bool upper = false;                         // the second side button
    float turn = 0.0f;                          // radians around its own axis, 0 to 2 pi
    bool in_range = true;                       // false emits PenLeave
    std::uint32_t tablet = 0;                   // a pen_tablet() of pen.hpp
};
void inject_pen(WindowId window, const PenInput& input);
void inject_motion(const MotionState& sample);
// While one made with true lives on a thread, the events that thread injects are marked `contained`.
class ContainedInput {
public:
    explicit ContainedInput(bool contained) noexcept;
    ~ContainedInput();
    ContainedInput(const ContainedInput&) = delete;
    ContainedInput& operator=(const ContainedInput&) = delete;

private:
    bool outer_;
};

[[nodiscard]] std::uint32_t add_virtual_gamepad() noexcept;  // a gamepad no hardware stands behind; kNoGamepad when every slot is taken
[[nodiscard]] std::uint32_t add_virtual_gamepad(DeviceClass cls) noexcept;  // a virtual gamepad reporting cls with source Injected
void remove_virtual_gamepad(std::uint32_t index) noexcept;
[[nodiscard]] bool inject_gamepad_state(std::uint32_t index, const GamepadState& state);  // false unless `index` is virtual

[[nodiscard]] std::uint32_t add_virtual_joystick() noexcept;  // a joystick no hardware stands behind; kNoJoystick when every slot is taken
void remove_virtual_joystick(std::uint32_t index) noexcept;
[[nodiscard]] bool inject_joystick_state(std::uint32_t index, const JoystickState& state);  // false unless `index` is virtual

// Posts a mouse move or button at a position in points to the window system's own queue of this process (an NSEvent, a window
// message), so the backend's translation of it runs at the next poll; false without a window system or for a window it does not know.
[[nodiscard]] bool post_native_pointer(WindowId window, EventType type, MouseButton button, float x, float y);

// A whole suspension with no waiting: the handler runs, then Resumed with slept_ns is queued for the same poll.
void inject_suspend(std::int64_t slept_ns);

// Releases the injected keys, buttons and fingers, forgets the injected pointer and motion, removes the virtual gamepads and joysticks.
void reset_injected_input();

}  // namespace jage::platform

JAGE_FP_STRICT_END
