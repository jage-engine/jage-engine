#pragma once
#include <cstdint>

namespace jage::platform {

// Monotonic time for the frame loop and profiler, wall time for logs and files, sleep at the best platform resolution.
[[nodiscard]] std::int64_t monotonic_ns() noexcept;
[[nodiscard]] std::int64_t wall_ns() noexcept;  // nanoseconds since the Unix epoch
// The CPU time the calling thread has run (user and kernel): what its work costs, whatever else the machine does meanwhile.
[[nodiscard]] std::int64_t thread_cpu_ns() noexcept;
// Nanoseconds since an arbitrary start that count while the system sleeps, and nanoseconds that do not; their difference is the time slept.
[[nodiscard]] std::int64_t continuous_ns() noexcept;
[[nodiscard]] std::int64_t awake_ns() noexcept;
// Whether monotonic_ns counts a system sleep on this platform (macOS, iOS, Windows: true; Linux, Android: false).
[[nodiscard]] bool monotonic_counts_sleep() noexcept;
// Whether the system gives both clocks; false: both are monotonic_ns and only announced suspensions report.
[[nodiscard]] bool sleep_clocks_available() noexcept;
void sleep_ns(std::int64_t ns) noexcept;
void sleep_precise_ns(std::int64_t ns) noexcept;  // sleeps most of it, spins the last fraction: frame pacing

// 2026-10-13T18:05:04Z form of a wall time, 21 characters, for logs and captures.
void format_utc(std::int64_t wall, char out[21]) noexcept;
// 2026-10-13T20:05:04 in the time zone of this machine, 20 characters, for what a person reads on the screen.
void format_local(std::int64_t wall, char out[20]) noexcept;

}  // namespace jage::platform
