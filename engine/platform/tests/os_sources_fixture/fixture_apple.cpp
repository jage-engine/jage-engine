// What the engine's POSIX files ask of macOS beside them, answered as a system without a desktop does.
#include <cstdint>

#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/large_blocks.hpp"

namespace jage::platform {

LargeBlocks large_blocks() noexcept { return {}; }
core::ThermalState thermal_state() noexcept { return {}; }
std::int64_t macos_display_period_ns(std::uint32_t window) noexcept;
std::int64_t macos_display_period_ns(std::uint32_t) noexcept { return 0; }

namespace detail {
void leave_dock() noexcept;
void leave_dock() noexcept {}
void leave_working_folder_out() noexcept {}
}  // namespace detail
}  // namespace jage::platform
