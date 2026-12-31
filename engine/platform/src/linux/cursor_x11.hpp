#pragma once
#include <cstdint>

#include "jage/platform/window.hpp"

// Runtime-loaded libX11 / libXcursor cursor shape application for Linux X11 windows.
namespace jage::platform::x11 {

bool apply_cursor_shape(void* display, std::uintptr_t window, CursorShape shape) noexcept;
void forget_display_cursors(void* display) noexcept;

}  // namespace jage::platform::x11
