#pragma once
#include <cstdint>

#include "jage/platform/window.hpp"

namespace jage::platform {

// Button bitmasks matching Windows XINPUT_GAMEPAD_* (static_asserted in window_win32.cpp).
inline constexpr std::uint16_t kXInputDpadUp = 0x0001u;
inline constexpr std::uint16_t kXInputDpadDown = 0x0002u;
inline constexpr std::uint16_t kXInputDpadLeft = 0x0004u;
inline constexpr std::uint16_t kXInputDpadRight = 0x0008u;
inline constexpr std::uint16_t kXInputStart = 0x0010u;
inline constexpr std::uint16_t kXInputBack = 0x0020u;
inline constexpr std::uint16_t kXInputLeftThumb = 0x0040u;
inline constexpr std::uint16_t kXInputRightThumb = 0x0080u;
inline constexpr std::uint16_t kXInputLeftShoulder = 0x0100u;
inline constexpr std::uint16_t kXInputRightShoulder = 0x0200u;
inline constexpr std::uint16_t kXInputA = 0x1000u;
inline constexpr std::uint16_t kXInputB = 0x2000u;
inline constexpr std::uint16_t kXInputX = 0x4000u;
inline constexpr std::uint16_t kXInputY = 0x8000u;

// Raw fields matching Windows XINPUT_GAMEPAD so XInput axis and button translation is tested on every host.
struct XInputPadSnapshot {
    std::uint16_t buttons = 0;
    std::uint8_t left_trigger = 0;
    std::uint8_t right_trigger = 0;
    std::int16_t thumb_lx = 0;
    std::int16_t thumb_ly = 0;
    std::int16_t thumb_rx = 0;
    std::int16_t thumb_ry = 0;
};

[[nodiscard]] constexpr float normalize_xinput_thumb(std::int16_t raw) noexcept {
    const float v = static_cast<float>(raw) / 32767.0f;
    return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
}

[[nodiscard]] constexpr GamepadState translate_xinput_gamepad(const XInputPadSnapshot& src) noexcept {
    GamepadState g;
    g.connected = true;
    const std::uint16_t b = src.buttons;
    g.buttons[static_cast<int>(GamepadButton::DpadUp)] = (b & kXInputDpadUp) != 0;
    g.buttons[static_cast<int>(GamepadButton::DpadDown)] = (b & kXInputDpadDown) != 0;
    g.buttons[static_cast<int>(GamepadButton::DpadLeft)] = (b & kXInputDpadLeft) != 0;
    g.buttons[static_cast<int>(GamepadButton::DpadRight)] = (b & kXInputDpadRight) != 0;
    g.buttons[static_cast<int>(GamepadButton::Start)] = (b & kXInputStart) != 0;
    g.buttons[static_cast<int>(GamepadButton::Back)] = (b & kXInputBack) != 0;
    g.buttons[static_cast<int>(GamepadButton::LeftStick)] = (b & kXInputLeftThumb) != 0;
    g.buttons[static_cast<int>(GamepadButton::RightStick)] = (b & kXInputRightThumb) != 0;
    g.buttons[static_cast<int>(GamepadButton::LeftBumper)] = (b & kXInputLeftShoulder) != 0;
    g.buttons[static_cast<int>(GamepadButton::RightBumper)] = (b & kXInputRightShoulder) != 0;
    g.buttons[static_cast<int>(GamepadButton::A)] = (b & kXInputA) != 0;
    g.buttons[static_cast<int>(GamepadButton::B)] = (b & kXInputB) != 0;
    g.buttons[static_cast<int>(GamepadButton::X)] = (b & kXInputX) != 0;
    g.buttons[static_cast<int>(GamepadButton::Y)] = (b & kXInputY) != 0;
    g.axes[static_cast<int>(GamepadAxis::LeftX)] = normalize_xinput_thumb(src.thumb_lx);
    g.axes[static_cast<int>(GamepadAxis::LeftY)] = normalize_xinput_thumb(src.thumb_ly);
    g.axes[static_cast<int>(GamepadAxis::RightX)] = normalize_xinput_thumb(src.thumb_rx);
    g.axes[static_cast<int>(GamepadAxis::RightY)] = normalize_xinput_thumb(src.thumb_ry);
    g.axes[static_cast<int>(GamepadAxis::LeftTrigger)] = static_cast<float>(src.left_trigger) / 255.0f;
    g.axes[static_cast<int>(GamepadAxis::RightTrigger)] = static_cast<float>(src.right_trigger) / 255.0f;
    return g;
}

}  // namespace jage::platform
