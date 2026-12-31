#pragma once
#include <cstdint>
#include <string_view>

#include "jage/platform/window.hpp"

namespace jage::platform::x11 {

// The key at a position by its XKB name ("AC01", "LFSH"; up to four characters): the same position on every layout.
[[nodiscard]] Key key_from_xkb_name(std::string_view name) noexcept;
// What a dead key prints on its cap ("^"), by its keysym; empty for every other keysym.
[[nodiscard]] std::string_view dead_key_label(unsigned long keysym) noexcept;
// Keys a composing input method takes for itself: their press counts only once the method hands it back.
[[nodiscard]] bool editing_key(Key key) noexcept;

}  // namespace jage::platform::x11
