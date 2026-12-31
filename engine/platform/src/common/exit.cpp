#include "jage/platform/exit.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "jage/core/diagnostics.hpp"

namespace jage::platform {
namespace {
constexpr std::size_t kMaxCleanups = 16;
std::array<ExitCleanup, kMaxCleanups> g_cleanups{};
std::atomic<std::size_t> g_count{0};
std::atomic<int> g_state{0};  // 1 once a caller runs the cleanups
constinit thread_local bool t_running = false;
std::mutex& add_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
}  // namespace

void add_exit_cleanup(ExitCleanup cleanup) noexcept {
    if (cleanup == nullptr) return;
    const std::lock_guard lock(add_mutex());
    const std::size_t n = g_count.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < n; ++i)
        if (g_cleanups[i] == cleanup) return;
    if (n == kMaxCleanups) {
        core::emit(core::Severity::Warning, "platform", "exit_now: no room for another exit cleanup; it does not run");
        return;
    }
    g_cleanups[n] = cleanup;
    g_count.store(n + 1, std::memory_order_release);
}

void exit_now(int code) noexcept {
    int none = 0;
    if (g_state.compare_exchange_strong(none, 1, std::memory_order_acq_rel)) {
        t_running = true;
        const std::size_t n = g_count.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) g_cleanups[i]();
        std::_Exit(code);
    }
    // the first caller's cleanups end in bounded time, then it ends the process with its code
    if (!t_running)
        for (;;) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::_Exit(code);
}

}  // namespace jage::platform
