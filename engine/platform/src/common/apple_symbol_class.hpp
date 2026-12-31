#pragma once
#include <string_view>

#include "jage/platform/window.hpp"

namespace jage::platform {

// Maps the south button's unmapped system symbol name to its label family (manual 04, "Device classes").
[[nodiscard]] constexpr DeviceClass class_from_south_symbol(std::string_view symbol) noexcept {
    if (symbol.starts_with("a.")) return DeviceClass::GamepadLetters;
    if (symbol.starts_with("b.")) return DeviceClass::GamepadLettersMirrored;
    if (symbol.starts_with("xmark")) return DeviceClass::GamepadShapes;
    return DeviceClass::GamepadGeneric;
}

}  // namespace jage::platform
