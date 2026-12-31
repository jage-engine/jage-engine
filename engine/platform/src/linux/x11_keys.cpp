#include "x11_keys.hpp"

#include <algorithm>
#include <iterator>

namespace jage::platform::x11 {
namespace {

struct Named {
    std::string_view name;
    Key key;
};

// sorted by name
constexpr Named kNames[] = {
    {"AB01", Key::Z}, {"AB02", Key::X}, {"AB03", Key::C}, {"AB04", Key::V}, {"AB05", Key::B}, {"AB06", Key::N}, {"AB07", Key::M}, {"AB08", Key::Comma},
    {"AB09", Key::Period}, {"AB10", Key::Slash},
    {"AC01", Key::A}, {"AC02", Key::S}, {"AC03", Key::D}, {"AC04", Key::F}, {"AC05", Key::G}, {"AC06", Key::H}, {"AC07", Key::J}, {"AC08", Key::K},
    {"AC09", Key::L}, {"AC10", Key::Semicolon}, {"AC11", Key::Apostrophe}, {"AC12", Key::Backslash},
    {"AD01", Key::Q}, {"AD02", Key::W}, {"AD03", Key::E}, {"AD04", Key::R}, {"AD05", Key::T}, {"AD06", Key::Y}, {"AD07", Key::U}, {"AD08", Key::I},
    {"AD09", Key::O}, {"AD10", Key::P}, {"AD11", Key::LeftBracket}, {"AD12", Key::RightBracket},
    {"AE01", Key::D1}, {"AE02", Key::D2}, {"AE03", Key::D3}, {"AE04", Key::D4}, {"AE05", Key::D5}, {"AE06", Key::D6}, {"AE07", Key::D7}, {"AE08", Key::D8},
    {"AE09", Key::D9}, {"AE10", Key::D0}, {"AE11", Key::Minus}, {"AE12", Key::Equal},
    {"BKSL", Key::Backslash}, {"BKSP", Key::Backspace}, {"CAPS", Key::CapsLock}, {"COMP", Key::Menu}, {"DELE", Key::Delete}, {"DOWN", Key::Down},
    {"END", Key::End}, {"ESC", Key::Escape},
    {"FK01", Key::F1}, {"FK02", Key::F2}, {"FK03", Key::F3}, {"FK04", Key::F4}, {"FK05", Key::F5}, {"FK06", Key::F6}, {"FK07", Key::F7}, {"FK08", Key::F8},
    {"FK09", Key::F9}, {"FK10", Key::F10}, {"FK11", Key::F11}, {"FK12", Key::F12}, {"FK13", Key::F13}, {"FK14", Key::F14}, {"FK15", Key::F15}, {"FK16", Key::F16},
    {"FK17", Key::F17}, {"FK18", Key::F18}, {"FK19", Key::F19}, {"FK20", Key::F20},
    {"HOME", Key::Home}, {"INS", Key::Insert},
    {"KP0", Key::Kp0}, {"KP1", Key::Kp1}, {"KP2", Key::Kp2}, {"KP3", Key::Kp3}, {"KP4", Key::Kp4}, {"KP5", Key::Kp5}, {"KP6", Key::Kp6}, {"KP7", Key::Kp7},
    {"KP8", Key::Kp8}, {"KP9", Key::Kp9}, {"KPAD", Key::KpAdd}, {"KPDL", Key::KpDecimal}, {"KPDV", Key::KpDivide}, {"KPEN", Key::KpEnter}, {"KPEQ", Key::KpEqual},
    {"KPMU", Key::KpMultiply}, {"KPSU", Key::KpSubtract},
    {"LALT", Key::LeftAlt}, {"LCTL", Key::LeftControl}, {"LEFT", Key::Left}, {"LFSH", Key::LeftShift}, {"LVL3", Key::RightAlt}, {"LWIN", Key::LeftSuper},
    {"MENU", Key::Menu}, {"NMLK", Key::NumLock}, {"PAUS", Key::Pause}, {"PGDN", Key::PageDown}, {"PGUP", Key::PageUp}, {"PRSC", Key::PrintScreen},
    {"RALT", Key::RightAlt}, {"RCTL", Key::RightControl}, {"RGHT", Key::Right}, {"RTRN", Key::Enter}, {"RTSH", Key::RightShift}, {"RWIN", Key::RightSuper},
    {"SCLK", Key::ScrollLock}, {"SPCE", Key::Space}, {"TAB", Key::Tab}, {"TLDE", Key::GraveAccent}, {"UP", Key::Up},
};
constexpr bool by_name(const Named& a, const Named& b) noexcept { return a.name < b.name; }
static_assert(std::is_sorted(std::begin(kNames), std::end(kNames), by_name));

}  // namespace

Key key_from_xkb_name(std::string_view name) noexcept {
    const Named* at = std::lower_bound(std::begin(kNames), std::end(kNames), Named{name, Key::Unknown}, by_name);
    return at != std::end(kNames) && at->name == name ? at->key : Key::Unknown;
}

std::string_view dead_key_label(unsigned long keysym) noexcept {
    constexpr unsigned long kFirst = 0xfe50;
    constexpr std::string_view kLabels[] = {"`", "´", "^", "~", "¯", "˘", "˙", "¨", "°", "˝", "ˇ", "¸", "˛"};
    return keysym >= kFirst && keysym - kFirst < std::size(kLabels) ? kLabels[keysym - kFirst] : std::string_view();
}

bool editing_key(Key key) noexcept {
    switch (key) {
        case Key::Backspace: case Key::Delete: case Key::Enter: case Key::KpEnter: case Key::Escape: case Key::Tab: case Key::Left: case Key::Right:
        case Key::Up: case Key::Down: case Key::Home: case Key::End: case Key::PageUp: case Key::PageDown: return true;
        default: return false;
    }
}

}  // namespace jage::platform::x11
