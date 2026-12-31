#include "joystick_translate.hpp"

#include <algorithm>

namespace jage::platform::joystick {
namespace {

constexpr bool digit(char c) noexcept { return c >= '0' && c <= '9'; }

// -1, 0 or 1: the runs of digits at a and b by value, both moved past them
int compare_numbers(std::string_view a, std::size_t& i, std::string_view b, std::size_t& j) noexcept {
    while (i < a.size() && a[i] == '0') ++i;
    while (j < b.size() && b[j] == '0') ++j;
    const std::size_t a0 = i, b0 = j;
    while (i < a.size() && digit(a[i])) ++i;
    while (j < b.size() && digit(b[j])) ++j;
    const std::size_t a_len = i - a0, b_len = j - b0;
    if (a_len != b_len) return a_len < b_len ? -1 : 1;
    const int order = a.substr(a0, a_len).compare(b.substr(b0, b_len));
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

// the next of `count` names in natural order after the one at `last` (-1: the first), skipping what `skip` names; -1 when none is left
template <typename Name, typename Skip>
int next_in_order(std::size_t count, int last, Name&& name, Skip&& skip) noexcept {
    int best = -1;
    for (std::size_t n = 0; n < count; ++n) {
        const int i = static_cast<int>(n);
        if (skip(n) || i == last) continue;
        if (last >= 0) {
            const std::string_view previous = name(static_cast<std::size_t>(last));
            const bool after = natural_less(previous, name(n)) || (!natural_less(name(n), previous) && i > last);
            if (!after) continue;
        }
        if (best < 0 || natural_less(name(n), name(static_cast<std::size_t>(best)))) best = i;
    }
    return best;
}

float axis_value(const Win32Axis& a) noexcept {
    if (!a.present || a.maximum <= a.minimum) return 0.0f;
    const double span = static_cast<double>(a.maximum) - static_cast<double>(a.minimum);
    const double at = (static_cast<double>(a.value) - static_cast<double>(a.minimum)) / span;
    return std::clamp(static_cast<float>(at * 2.0 - 1.0), -1.0f, 1.0f);
}

}  // namespace

bool natural_less(std::string_view a, std::string_view b) noexcept {
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            if (const int order = compare_numbers(a, i, b, j); order != 0) return order < 0;
            continue;
        }
        if (a[i] != b[j]) return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]);
        ++i;
        ++j;
    }
    if (i == a.size() && j == b.size()) return a < b;  // equal but for leading zeros: the bytes decide
    return i == a.size();
}

std::uint32_t Slots::find(std::uint64_t key) const noexcept {
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) if (occupied[i] && keys[i] == key) return i;
    return kNoJoystick;
}

std::uint32_t Slots::take(std::uint64_t key) noexcept {
    if (const std::uint32_t slot = find(key); slot != kNoJoystick) return slot;
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        if (occupied[i]) continue;
        occupied[i] = true;
        keys[i] = key;
        return i;
    }
    return kNoJoystick;
}

std::uint32_t Slots::release(std::uint64_t key) noexcept {
    const std::uint32_t slot = find(key);
    if (slot != kNoJoystick) { occupied[slot] = false; keys[slot] = 0; }
    return slot;
}

AppleLayout apple_layout(std::span<const std::string_view> pads, std::span<const AppleElement> axes, std::span<const AppleElement> buttons) noexcept {
    AppleLayout layout;
    std::fill(std::begin(layout.buttons), std::end(layout.buttons), -1);
    const auto pad_name = [&](std::size_t i) { return pads[i]; };
    layout.stick = next_in_order(pads.size(), -1, pad_name, [](std::size_t) { return false; });
    if (layout.stick >= 0) layout.hat = next_in_order(pads.size(), layout.stick, pad_name, [](std::size_t) { return false; });
    const auto axis_name = [&](std::size_t i) { return axes[i].name; };
    const auto axis_skip = [&](std::size_t i) { return axes[i].part_of_pad; };
    int axis = -1;
    for (int* into : {&layout.stick_x, &layout.stick_y, &layout.z, &layout.twist}) {
        if (layout.stick >= 0 && (into == &layout.stick_x || into == &layout.stick_y)) continue;
        axis = next_in_order(axes.size(), axis, axis_name, axis_skip);
        if (axis < 0) break;
        *into = axis;
    }
    const auto button_name = [&](std::size_t i) { return buttons[i].name; };
    const auto button_skip = [&](std::size_t i) { return buttons[i].part_of_pad; };
    int button = -1;
    while (layout.button_count < kMaxJoystickButtons) {
        button = next_in_order(buttons.size(), button, button_name, button_skip);
        if (button < 0) break;
        layout.buttons[layout.button_count++] = button;
    }
    return layout;
}

bool win32_is_joystick(UsbId device, std::span<const UsbId> pads) noexcept {
    for (const UsbId& pad : pads) if (pad.vendor == device.vendor && pad.product == device.product) return false;
    return true;
}

JoystickState win32_translate(const Win32Sample& sample) noexcept {
    JoystickState s;
    s.connected = true;
    s.stick_x = axis_value(sample.x);
    s.stick_y = 0.0f - axis_value(sample.y);
    s.z = axis_value(sample.z);
    s.twist = axis_value(sample.r);
    if (sample.has_pov && sample.pov < kWin32PovTurn) {
        // eight directions clockwise from up, each 45 degrees wide around its own
        constexpr float kX[8] = {0, 1, 1, 1, 0, -1, -1, -1};
        constexpr float kY[8] = {1, 1, 0, -1, -1, -1, 0, 1};
        const std::uint32_t sector = ((sample.pov + 2250u) / 4500u) % 8u;
        s.hat_x = kX[sector];
        s.hat_y = kY[sector];
    }
    for (std::uint32_t b = 0; b < kMaxJoystickButtons; ++b) s.buttons[b] = (sample.buttons & (std::uint32_t{1} << b)) != 0;
    return s;
}

}  // namespace jage::platform::joystick
