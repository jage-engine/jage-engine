#pragma once
// Internal Linux evdev gamepad lifecycle hooks called by window_null.cpp and backend_none.cpp under JAGE_PLATFORM_LINUX_EVDEV.
#include <cstdint>

#include "linux_gamepad_translate.hpp"
#include "jage/platform/adapter.hpp"

namespace jage::platform {

void linux_init_gamepads() noexcept;
void linux_poll_gamepads();
void linux_set_gamepad_rumble(std::uint32_t index, float low, float high) noexcept;
void linux_shutdown_gamepads() noexcept;
[[nodiscard]] CapabilityInfo linux_haptics_capability() noexcept;

// For the tests: a node whose descriptor is `fd` connects as if /dev/input listed it, and uploads of a force-feedback
// effect go to `upload` (nullptr: the kernel), which answers like ioctl: -1 with errno set, or 0.
namespace linux_testing {
[[nodiscard]] bool adopt(std::uint32_t node_id, int fd, const linux_evdev::DeviceDescriptor& desc) noexcept;
void forget(std::uint32_t node_id) noexcept;
void answer_uploads(int (*upload)(int fd, void* effect) noexcept) noexcept;
}  // namespace linux_testing

}  // namespace jage::platform
