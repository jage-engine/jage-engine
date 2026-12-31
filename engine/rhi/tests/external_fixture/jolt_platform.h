// The fixture's Jolt platform hook (rhi.external_platform): Jolt's platform macros on the C++ standard library, counting each lock made.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

#define JAGE_FIXTURE_JOLT_HOOK 1
inline std::atomic<int> g_jage_fixture_jolt_hook_locks{0};

struct JageFixtureJoltSemaphore {
    std::mutex lock;
    std::condition_variable wake;
    int count = 0;
};
inline bool jage_fixture_jolt_semaphore_init(JageFixtureJoltSemaphore&) {
    g_jage_fixture_jolt_hook_locks.fetch_add(1, std::memory_order_relaxed);
    return true;
}
inline void jage_fixture_jolt_semaphore_signal(JageFixtureJoltSemaphore& s, int n) {
    {
        const std::lock_guard guard(s.lock);
        s.count += n;
    }
    s.wake.notify_all();
}
inline void jage_fixture_jolt_semaphore_wait(JageFixtureJoltSemaphore& s, int n) {
    std::unique_lock guard(s.lock);
    s.wake.wait(guard, [&] { return s.count >= n; });
    s.count -= n;
}

#define JPH_BREAKPOINT __builtin_trap()
#define JPH_PLATFORM_BLUE_GET_TICKS() static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())
#define JPH_PLATFORM_BLUE_MUTEX std::mutex
#define JPH_PLATFORM_BLUE_MUTEX_INIT(m) g_jage_fixture_jolt_hook_locks.fetch_add(1, std::memory_order_relaxed)
#define JPH_PLATFORM_BLUE_MUTEX_DESTROY(m) static_cast<void>(0)
#define JPH_PLATFORM_BLUE_MUTEX_TRYLOCK(m) (m).try_lock()
#define JPH_PLATFORM_BLUE_MUTEX_LOCK(m) (m).lock()
#define JPH_PLATFORM_BLUE_MUTEX_UNLOCK(m) (m).unlock()
#define JPH_PLATFORM_BLUE_RWLOCK std::shared_mutex
#define JPH_PLATFORM_BLUE_RWLOCK_INIT(m) g_jage_fixture_jolt_hook_locks.fetch_add(1, std::memory_order_relaxed)
#define JPH_PLATFORM_BLUE_RWLOCK_DESTROY(m) static_cast<void>(0)
#define JPH_PLATFORM_BLUE_RWLOCK_TRYWLOCK(m) (m).try_lock()
#define JPH_PLATFORM_BLUE_RWLOCK_TRYRLOCK(m) (m).try_lock_shared()
#define JPH_PLATFORM_BLUE_RWLOCK_WLOCK(m) (m).lock()
#define JPH_PLATFORM_BLUE_RWLOCK_WUNLOCK(m) (m).unlock()
#define JPH_PLATFORM_BLUE_RWLOCK_RLOCK(m) (m).lock_shared()
#define JPH_PLATFORM_BLUE_RWLOCK_RUNLOCK(m) (m).unlock_shared()
#define JPH_PLATFORM_BLUE_SEMAPHORE JageFixtureJoltSemaphore
#define JPH_PLATFORM_BLUE_SEMAPHORE_INIT(s) jage_fixture_jolt_semaphore_init(s)
#define JPH_PLATFORM_BLUE_SEMAPHORE_DESTROY(s) static_cast<void>(0)
#define JPH_PLATFORM_BLUE_SEMAPHORE_SIGNAL(s, n) jage_fixture_jolt_semaphore_signal(s, n)
#define JPH_PLATFORM_BLUE_SEMAPHORE_WAIT(s, n) jage_fixture_jolt_semaphore_wait(s, n)
