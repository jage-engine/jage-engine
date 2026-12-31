// The sleep clocks of a platform whose sources replace the OS files (an external platform): monotonic_ns twice, so only announced
// suspensions report and the port may set its own clocks with backend::set_sleep_clocks.
#include "jage/platform/time.hpp"
#include "suspend_internal.hpp"

namespace jage::platform {

std::int64_t detail::system_continuous_ns() noexcept { return monotonic_ns(); }
std::int64_t detail::system_awake_ns() noexcept { return monotonic_ns(); }
bool detail::system_sleep_clocks() noexcept { return false; }
bool detail::system_monotonic_counts_sleep() noexcept { return false; }

}  // namespace jage::platform
