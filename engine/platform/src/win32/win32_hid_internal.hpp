#pragma once
// The Raw Input gamepad backend's hooks, called by window_win32.cpp on the thread that polls the window events.

#include <cstddef>
#include <cstdint>
#include <span>

#include "../common/joystick_translate.hpp"

namespace jage::platform {

void win32_poll_hid_gamepads();
// The ids of the devices that are gamepads, XInput's and the ones claimed here, from the system's list; the count.
std::size_t win32_gamepad_ids(std::span<joystick::UsbId> out);
// Any thread: the strengths a pad of slots 4 to 7 is to play; the writer thread sends its report off the poll.
void win32_set_hid_rumble(std::uint32_t slot, float low, float high) noexcept;
void win32_shutdown_hid_gamepads() noexcept;

}  // namespace jage::platform
