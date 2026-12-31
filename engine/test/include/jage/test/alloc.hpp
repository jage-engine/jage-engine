#pragma once
#include <atomic>
#include <cstdint>

// The allocation watch of the tests (manual 02, "Allocation watch"): every form of operator new, counted between start() and stop().
namespace jage::test_alloc {
extern std::atomic<bool> watch;             // counting while set
extern std::atomic<std::uint64_t> count;    // allocations while watched
extern std::atomic<std::uint64_t> bytes;    // their requested sizes
// thread_: the calling thread's share; thread_own_count: of those, the ones the executable's code asked for, not a shared library's
struct Allocations { std::uint64_t count = 0, bytes = 0, thread_count = 0, thread_bytes = 0, thread_own_count = 0; };
void start() noexcept;                      // zeroes the counters, the calling thread's too, and watches
[[nodiscard]] Allocations stop() noexcept;  // ends the watch: what came between the two marks
[[nodiscard]] bool counts() noexcept;
// Why nothing is counted here, empty where it counts: a test then skips its count assertion with this reason.
[[nodiscard]] const char* not_counted() noexcept;
}  // namespace jage::test_alloc
