#pragma once
#include <cstdint>
#include <span>

#include "jage/platform/window.hpp"

// What the platform layer's own files share about suspension (src/common/suspend.cpp).
namespace jage::platform::detail {

// The system's clocks behind continuous_ns and awake_ns (time_posix.cpp, time_win32.cpp, sleep_clock_none.cpp); false: both are monotonic_ns.
[[nodiscard]] std::int64_t system_continuous_ns() noexcept;
[[nodiscard]] std::int64_t system_awake_ns() noexcept;
[[nodiscard]] bool system_sleep_clocks() noexcept;
[[nodiscard]] bool system_monotonic_counts_sleep() noexcept;

// The start of every drain on the polling thread, before the queue is taken: a pending notice's handler, a pending Resumed, the clock floor.
void suspend_drain() noexcept;
// The end of every drain (back.cpp): the Back of the drain before that no consumer took runs its action, then the drained events' Back is due.
void back_drain(std::span<const Event> drained) noexcept;
// The wait of wait_while_suspended (input_core.cpp): true when an event or a wake ended it before the timeout.
[[nodiscard]] bool wait_events_woken(double timeout_seconds) noexcept;
// The ladder's part of the inactive state (application.cpp): inactive while the platform says so or the process is suspended.
void set_suspended_inactive(bool suspended) noexcept;

}  // namespace jage::platform::detail
