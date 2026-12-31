// USB bus-id gamepad classification and DeviceClass names (manual 04, "Device classes").
#include <array>
#include <cstdint>
#include <string_view>

#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

struct GamepadClassRow {
    std::uint16_t vendor;
    std::uint16_t product;
    DeviceClass device_class;
};

constexpr GamepadClassRow kGamepadClasses[] = {
#include "gamepad_classes.inc"
};

constexpr std::array<std::string_view, static_cast<std::size_t>(DeviceClass::Count)> kClassNames = {
    "",
    "keyboard-mouse",
    "touch",
    "gamepad-generic",
    "gamepad-letters",
    "gamepad-shapes",
    "gamepad-mirrored",
    "handheld",
    "platform",
};
static_assert(kClassNames.size() == static_cast<std::size_t>(DeviceClass::Count));

}  // namespace

std::string_view device_class_name(DeviceClass cls) noexcept {
    const auto idx = static_cast<std::size_t>(cls);
    return idx < kClassNames.size() ? kClassNames[idx] : std::string_view{};
}

bool device_class_named(std::string_view name, DeviceClass& out) noexcept {
    if (name.empty()) return false;
    for (std::size_t i = 1; i < kClassNames.size(); ++i) {
        if (kClassNames[i] == name) {
            out = static_cast<DeviceClass>(i);
            return true;
        }
    }
    return false;
}

namespace backend {

DeviceClass classify_gamepad(std::uint16_t vendor, std::uint16_t product) noexcept {
    if (vendor == 0) return DeviceClass::GamepadGeneric;
    if (product != 0) {
        for (const GamepadClassRow& row : kGamepadClasses)
            if (row.vendor == vendor && row.product == product) return row.device_class;
    }
    for (const GamepadClassRow& row : kGamepadClasses)
        if (row.vendor == vendor && row.product == 0) return row.device_class;
    return DeviceClass::GamepadGeneric;
}

}  // namespace backend
}  // namespace jage::platform
