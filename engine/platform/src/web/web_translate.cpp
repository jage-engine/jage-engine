#include "web_translate.hpp"

#include <algorithm>
#include <cmath>

namespace jage::platform::web {
namespace {

struct CodeKey {
    std::string_view code;
    Key key;
};

constexpr CodeKey kNamedCodes[] = {
    {"Space", Key::Space}, {"Quote", Key::Apostrophe}, {"Comma", Key::Comma}, {"Minus", Key::Minus}, {"Period", Key::Period},
    {"Slash", Key::Slash}, {"Semicolon", Key::Semicolon}, {"Equal", Key::Equal}, {"BracketLeft", Key::LeftBracket},
    {"Backslash", Key::Backslash}, {"IntlBackslash", Key::Backslash}, {"BracketRight", Key::RightBracket}, {"Backquote", Key::GraveAccent},
    {"Escape", Key::Escape}, {"Enter", Key::Enter}, {"Tab", Key::Tab}, {"Backspace", Key::Backspace}, {"Insert", Key::Insert},
    {"Delete", Key::Delete}, {"ArrowRight", Key::Right}, {"ArrowLeft", Key::Left}, {"ArrowDown", Key::Down}, {"ArrowUp", Key::Up},
    {"PageUp", Key::PageUp}, {"PageDown", Key::PageDown}, {"Home", Key::Home}, {"End", Key::End}, {"CapsLock", Key::CapsLock},
    {"ScrollLock", Key::ScrollLock}, {"NumLock", Key::NumLock}, {"PrintScreen", Key::PrintScreen}, {"Pause", Key::Pause},
    {"NumpadDecimal", Key::KpDecimal}, {"NumpadDivide", Key::KpDivide}, {"NumpadMultiply", Key::KpMultiply},
    {"NumpadSubtract", Key::KpSubtract}, {"NumpadAdd", Key::KpAdd}, {"NumpadEnter", Key::KpEnter}, {"NumpadEqual", Key::KpEqual},
    {"ShiftLeft", Key::LeftShift}, {"ControlLeft", Key::LeftControl}, {"AltLeft", Key::LeftAlt}, {"MetaLeft", Key::LeftSuper},
    {"OSLeft", Key::LeftSuper}, {"ShiftRight", Key::RightShift}, {"ControlRight", Key::RightControl}, {"AltRight", Key::RightAlt},
    {"MetaRight", Key::RightSuper}, {"OSRight", Key::RightSuper}, {"ContextMenu", Key::Menu},
};

bool digit_suffix(std::string_view code, std::string_view prefix, int& value) noexcept {
    if (code.size() <= prefix.size() || code.substr(0, prefix.size()) != prefix) return false;
    value = 0;
    for (const char c : code.substr(prefix.size())) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
        if (value > 99) return false;
    }
    return true;
}

Key offset(Key first, int by) noexcept { return static_cast<Key>(static_cast<int>(first) + by); }

bool hex4(std::string_view s, std::uint16_t& out) noexcept {
    if (s.size() < 4) return false;
    std::uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
        const char c = s[static_cast<std::size_t>(i)];
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) return false;
        v = static_cast<std::uint16_t>((v << 4) | d);
    }
    out = v;
    return true;
}

float clamp_axis(double v) noexcept { return std::isfinite(v) ? static_cast<float>(std::clamp(v, -1.0, 1.0)) : 0.0f; }

}  // namespace

Key key_from_code(std::string_view code) noexcept {
    if (code.size() == 4 && code.substr(0, 3) == "Key" && code[3] >= 'A' && code[3] <= 'Z') return offset(Key::A, code[3] - 'A');
    int n = 0;
    if (code.size() == 6 && digit_suffix(code, "Digit", n)) return offset(Key::D0, n);
    if (code.size() == 7 && digit_suffix(code, "Numpad", n)) return offset(Key::Kp0, n);
    if (code.size() >= 2 && code[0] == 'F' && digit_suffix(code, "F", n)) return n >= 1 && n <= 20 ? offset(Key::F1, n - 1) : Key::Unknown;
    for (const CodeKey& c : kNamedCodes)
        if (c.code == code) return c.key;
    return Key::Unknown;
}

std::uint32_t text_from_key(std::string_view key, bool control, bool meta) noexcept {
    if (control || meta || key.empty()) return 0;
    const auto b = [&](std::size_t i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(key[i])); };
    std::uint32_t cp = 0;
    std::size_t length = 0;
    if (b(0) < 0x80) { cp = b(0); length = 1; }
    else if ((b(0) & 0xE0) == 0xC0) { cp = b(0) & 0x1F; length = 2; }
    else if ((b(0) & 0xF0) == 0xE0) { cp = b(0) & 0x0F; length = 3; }
    else if ((b(0) & 0xF8) == 0xF0) { cp = b(0) & 0x07; length = 4; }
    else return 0;
    if (key.size() != length) return 0;
    for (std::size_t i = 1; i < length; ++i) {
        if ((b(i) & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b(i) & 0x3F);
    }
    if (cp < 0x20 || cp == 0x7F || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0;
    return cp;
}

bool mouse_button_from_dom(int button, MouseButton& out) noexcept {
    switch (button) {
        case 0: out = MouseButton::Left; return true;
        case 1: out = MouseButton::Middle; return true;
        case 2: out = MouseButton::Right; return true;
        case 3: out = MouseButton::Button4; return true;
        case 4: out = MouseButton::Button5; return true;
        default: return false;
    }
}

Scroll scroll_from_wheel(double delta_x, double delta_y, int delta_mode) noexcept {
    // a notch is 100 pixels in Chrome and Safari, 3 lines in Firefox
    const double per_notch = delta_mode == 0 ? 100.0 : delta_mode == 1 ? 3.0 : 1.0;
    Scroll s;
    if (std::isfinite(delta_x)) s.x = static_cast<float>(-delta_x / per_notch);
    if (std::isfinite(delta_y)) s.y = static_cast<float>(-delta_y / per_notch);
    return s;
}

void framebuffer_from_css(double css_width, double css_height, double device_pixel_ratio, std::uint32_t& width, std::uint32_t& height) noexcept {
    const double ratio = std::isfinite(device_pixel_ratio) && device_pixel_ratio > 0.0 ? device_pixel_ratio : 1.0;
    const auto side = [&](double css) {
        const double px = std::isfinite(css) && css > 0.0 ? std::round(css * ratio) : 1.0;
        return static_cast<std::uint32_t>(std::clamp(px, 1.0, 16384.0));
    };
    width = side(css_width);
    height = side(css_height);
}

GamepadState gamepad_from_standard(const StandardPad& pad) noexcept {
    GamepadState s;
    s.connected = pad.connected;
    if (!pad.connected) return s;
    const auto button = [&](int i) { return i < pad.button_count && i < kStandardButtons && pad.pressed[i]; };
    const auto value = [&](int i) { return i < pad.button_count && i < kStandardButtons ? clamp_axis(pad.buttons[i]) : 0.0f; };
    const auto axis = [&](int i) { return i < pad.axis_count && i < kStandardAxes ? clamp_axis(pad.axes[i]) : 0.0f; };
    using B = GamepadButton;
    constexpr struct { int dom; B engine; } kButtons[] = {
        {0, B::A}, {1, B::B}, {2, B::X}, {3, B::Y}, {4, B::LeftBumper}, {5, B::RightBumper}, {8, B::Back}, {9, B::Start},
        {10, B::LeftStick}, {11, B::RightStick}, {12, B::DpadUp}, {13, B::DpadDown}, {14, B::DpadLeft}, {15, B::DpadRight}, {16, B::Guide},
    };
    for (const auto& m : kButtons) s.buttons[static_cast<int>(m.engine)] = button(m.dom);
    s.axes[static_cast<int>(GamepadAxis::LeftX)] = axis(0);
    s.axes[static_cast<int>(GamepadAxis::LeftY)] = -axis(1);
    s.axes[static_cast<int>(GamepadAxis::RightX)] = axis(2);
    s.axes[static_cast<int>(GamepadAxis::RightY)] = -axis(3);
    s.axes[static_cast<int>(GamepadAxis::LeftTrigger)] = std::max(0.0f, value(6));
    s.axes[static_cast<int>(GamepadAxis::RightTrigger)] = std::max(0.0f, value(7));
    return s;
}

bool gamepad_ids_from_name(std::string_view id, std::uint16_t& vendor, std::uint16_t& product) noexcept {
    const std::size_t v = id.find("Vendor: ");
    const std::size_t p = id.find("Product: ");
    if (v != std::string_view::npos && p != std::string_view::npos)
        return hex4(id.substr(v + 8), vendor) && hex4(id.substr(p + 9), product);
    if (id.size() >= 10 && id[4] == '-' && id[9] == '-') return hex4(id, vendor) && hex4(id.substr(5), product);
    return false;
}

}  // namespace jage::platform::web
