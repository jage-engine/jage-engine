#pragma once
#include <cstdint>
#include <string_view>

#include "jage/platform/window.hpp"

// Pure X11 cursorfont glyph and Xcursor theme-name mapping, testable on every platform without X11 headers.
namespace jage::platform::x11 {

struct CursorMapping {
    std::uint32_t glyph = 68;         // X11 cursorfont.h glyph id (XC_left_ptr)
    std::string_view theme_name = "default";
    std::string_view fallback_name = "left_ptr";
};

[[nodiscard]] CursorMapping cursor_mapping(CursorShape shape) noexcept;

}  // namespace jage::platform::x11
