#pragma once
// Joysticks of the backends as plain data: which device is one (manual 04, "Joysticks") and what its elements read as; no system header needed.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/platform/window.hpp"

namespace jage::platform::joystick {

// Names in the order a person counts them: runs of digits compare by value, so "Button 2" stands before "Button 10".
[[nodiscard]] bool natural_less(std::string_view a, std::string_view b) noexcept;

// Slots by device: a device keeps the lowest free slot from its first sight until it is forgotten.
struct Slots {
    std::uint64_t keys[kMaxJoysticks] = {};
    bool occupied[kMaxJoysticks] = {};
    [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept;  // kNoJoystick when the device has none
    [[nodiscard]] std::uint32_t take(std::uint64_t key) noexcept;        // its slot, a new one for a new device; kNoJoystick when all are taken
    [[nodiscard]] std::uint32_t release(std::uint64_t key) noexcept;     // the slot it had, kNoJoystick when it had none
};

// A controller of Apple's GameController that has no extended gamepad profile, by its element names.
struct AppleElement {
    std::string_view name;
    bool part_of_pad = false;  // an axis or a button of one of the direction pads
};
// Indices into the lists given, -1 where the controller has none: pads and elements in natural name order.
struct AppleLayout {
    int stick = -1, hat = -1;              // direction pads
    int stick_x = -1, stick_y = -1;        // lone axes, when no direction pad is the stick
    int z = -1, twist = -1;                // the next two lone axes
    int buttons[kMaxJoystickButtons] = {};
    std::uint32_t button_count = 0;
};
[[nodiscard]] AppleLayout apple_layout(std::span<const std::string_view> pads, std::span<const AppleElement> axes,
                                       std::span<const AppleElement> buttons) noexcept;

// Windows: a device of the multimedia joystick list, which names its vendor and product only.
struct UsbId {
    std::uint16_t vendor = 0, product = 0;
};
// False for what a gamepad backend claims: a device whose ids are those of one of its pads (win32_gamepad_ids).
[[nodiscard]] bool win32_is_joystick(UsbId device, std::span<const UsbId> pads) noexcept;

// JOYINFOEX and JOYCAPS as numbers: positions with their ranges, the point of view in hundredths of a degree.
struct Win32Axis {
    std::uint32_t value = 0, minimum = 0, maximum = 0;
    bool present = false;
};
inline constexpr std::uint32_t kWin32PovTurn = 36000;  // a point of view at or past a full turn is centred
struct Win32Sample {
    Win32Axis x, y, z, r;
    std::uint32_t buttons = 0;
    std::uint32_t pov = 0xFFFFu;
    bool has_pov = false;
};
[[nodiscard]] JoystickState win32_translate(const Win32Sample& sample) noexcept;

}  // namespace jage::platform::joystick
