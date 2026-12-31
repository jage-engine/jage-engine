#pragma once
#include <atomic>
#include <cstdint>

// The allocation counter of jage_platform_tests, its one operator new: counts while `watch` is set, the fake Java world's own allocations left out.
namespace jage::platform::alloc_hook {
extern std::atomic<bool> watch;
extern std::atomic<std::uint64_t> count;
// the calling thread's own count while its `thread_watch` is set, whatever other threads allocate
extern constinit thread_local bool thread_watch;
extern constinit thread_local std::uint64_t thread_count;
// false where the hook is not installed (the Linux thread sanitizer defines the operators itself)
[[nodiscard]] bool counts() noexcept;
}  // namespace jage::platform::alloc_hook
