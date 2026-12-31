#pragma once
#include <cmath>
#include <cstdint>

#include "jage/platform/window.hpp"

namespace jage::ui {

// One clock per arrow or pad. A held direction belongs to the screen that received the press.
class NavigationHold {
public:
    using Key = platform::Key;
    [[nodiscard]] Key key() const noexcept { return key_; }

    [[nodiscard]] bool repeat(Key direction, std::uint64_t target, float dt, bool pressed = false) noexcept {
        if (direction == Key::Unknown || direction != key_ || pressed) {
            key_ = direction;
            document_ = target;
            remaining_ = 0.4;
            return false;
        }
        if (document_ != target) document_ = 0;
        if (document_ == 0 || !(dt > 0) || !std::isfinite(dt)) return false;
        remaining_ -= static_cast<double>(dt);
        constexpr double tolerance = 0.000001;
        if (remaining_ > tolerance) return false;
        // A slow frame sends one repeat, keeping the next beat on the same clock.
        remaining_ = 0.1 - std::fmod(tolerance - remaining_, 0.1) + tolerance;
        return true;
    }

private:
    Key key_ = Key::Unknown;
    std::uint64_t document_ = 0;
    double remaining_ = 0;
};

struct NavigationButtons {
    platform::GamepadButton submit = platform::GamepadButton::A;
    platform::GamepadButton cancel = platform::GamepadButton::B;
    platform::GamepadButton previous = platform::GamepadButton::LeftBumper;
    platform::GamepadButton next = platform::GamepadButton::RightBumper;
};

[[nodiscard]] inline platform::Key pad_direction(const platform::GamepadState& pad, platform::Key held) noexcept {
    using Button = platform::GamepadButton;
    using Axis = platform::GamepadAxis;
    using Key = platform::Key;
    if (!pad.connected) return Key::Unknown;
    const auto down = [&](Button b) { return pad.buttons[static_cast<int>(b)]; };
    if (down(Button::DpadLeft)) return Key::Left;
    if (down(Button::DpadRight)) return Key::Right;
    if (down(Button::DpadUp)) return Key::Up;
    if (down(Button::DpadDown)) return Key::Down;
    const float x = pad.axes[static_cast<int>(Axis::LeftX)], y = pad.axes[static_cast<int>(Axis::LeftY)];
    const float threshold = held == Key::Unknown ? 0.55f : 0.4f;
    if (std::abs(x) >= std::abs(y) && std::abs(x) >= threshold) return x < 0 ? Key::Left : Key::Right;
    if (std::abs(y) >= threshold) return y < 0 ? Key::Down : Key::Up;
    return Key::Unknown;
}

}  // namespace jage::ui
