#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <realtimeapiset.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "../common/suspend_internal.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {
std::int64_t qpc_frequency() {
    static const std::int64_t f = [] { LARGE_INTEGER q{}; ::QueryPerformanceFrequency(&q); return static_cast<std::int64_t>(q.QuadPart); }();
    return f;
}
}  // namespace

std::int64_t monotonic_ns() noexcept {
    LARGE_INTEGER c{};
    ::QueryPerformanceCounter(&c);
    const std::int64_t f = qpc_frequency();
    return (c.QuadPart / f) * 1000000000LL + ((c.QuadPart % f) * 1000000000LL) / f;
}

std::int64_t wall_ns() noexcept {
    FILETIME ft{};
    ::GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (static_cast<std::int64_t>(u.QuadPart) - 116444736000000000LL) * 100;
}

std::int64_t thread_cpu_ns() noexcept {
    // the cycle counter of the thread, in nanoseconds by the rate it ran at while the process measured itself busy; GetThreadTimes only advances with the scheduler tick
    static const double ns_per_cycle = [] {
        double best = 0;  // a preempted trial counts fewer cycles for the same wall time: the largest rate is the true one
        for (int trial = 0; trial < 5; ++trial) {
            ULONG64 c0 = 0, c1 = 0;
            ::QueryThreadCycleTime(::GetCurrentThread(), &c0);
            const std::int64_t t0 = monotonic_ns();
            while (monotonic_ns() - t0 < 2000000) {}
            ::QueryThreadCycleTime(::GetCurrentThread(), &c1);
            const std::int64_t t1 = monotonic_ns();
            if (c1 > c0) best = std::max(best, static_cast<double>(c1 - c0) / static_cast<double>(t1 - t0));
        }
        return best > 0 ? 1.0 / best : 0.0;
    }();
    ULONG64 cycles = 0;
    ::QueryThreadCycleTime(::GetCurrentThread(), &cycles);
    return static_cast<std::int64_t>(static_cast<double>(cycles) * ns_per_cycle);
}

namespace {
// The interrupt time with and without sleep (100 ns units); the precise forms exist from Windows 10 on.
struct InterruptClocks {
    using Precise = VOID(WINAPI*)(PULONGLONG);
    Precise interrupt = nullptr, unbiased = nullptr;
};
const InterruptClocks& interrupt_clocks() {
    static const InterruptClocks c = [] {
        InterruptClocks out;
        // kernelbase.dll holds them (Wine exports them from there only), kernel32.dll forwards them on Windows
        for (const wchar_t* dll : {L"kernelbase.dll", L"kernel32.dll"}) {
            const HMODULE k = ::GetModuleHandleW(dll);
            if (k == nullptr) continue;
            if (out.interrupt == nullptr) out.interrupt = reinterpret_cast<InterruptClocks::Precise>(reinterpret_cast<void*>(::GetProcAddress(k, "QueryInterruptTimePrecise")));
            if (out.unbiased == nullptr) out.unbiased = reinterpret_cast<InterruptClocks::Precise>(reinterpret_cast<void*>(::GetProcAddress(k, "QueryUnbiasedInterruptTimePrecise")));
        }
        return out;
    }();
    return c;
}
}  // namespace

std::int64_t detail::system_continuous_ns() noexcept {
    const InterruptClocks& c = interrupt_clocks();
    if (c.interrupt == nullptr) return monotonic_ns();
    ULONGLONG t = 0;
    c.interrupt(&t);
    return static_cast<std::int64_t>(t) * 100;
}

std::int64_t detail::system_awake_ns() noexcept {
    const InterruptClocks& c = interrupt_clocks();
    if (c.interrupt == nullptr) return monotonic_ns();
    ULONGLONG t = 0;
    if (c.unbiased != nullptr) c.unbiased(&t);
    else if (!::QueryUnbiasedInterruptTime(&t)) return system_continuous_ns();
    return static_cast<std::int64_t>(t) * 100;
}

bool detail::system_sleep_clocks() noexcept { return interrupt_clocks().interrupt != nullptr; }
bool detail::system_monotonic_counts_sleep() noexcept { return true; }

namespace {
// One timer per thread: a shared auto-reset timer wakes only one of two concurrent sleepers.
struct ThreadTimer {
    HANDLE handle = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ThreadTimer() = default;
    ThreadTimer(const ThreadTimer&) = delete;
    ThreadTimer& operator=(const ThreadTimer&) = delete;
    ~ThreadTimer() { if (handle != nullptr) ::CloseHandle(handle); }
};
}  // namespace

void sleep_ns(std::int64_t ns) noexcept {
    if (ns <= 0) return;
    static thread_local ThreadTimer t;
    const HANDLE timer = t.handle;
    if (timer != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -(ns / 100);
        if (::SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) { ::WaitForSingleObject(timer, INFINITE); return; }
    }
    ::Sleep(static_cast<DWORD>(ns / 1000000));
}

void sleep_precise_ns(std::int64_t ns) noexcept {
    const std::int64_t target = monotonic_ns() + ns;
    const std::int64_t coarse = ns - 1500000;
    if (coarse > 0) sleep_ns(coarse);
    while (monotonic_ns() < target) { ::YieldProcessor(); }
}

void format_local(std::int64_t wall, char out[20]) noexcept {
    const __time64_t secs = static_cast<__time64_t>(wall / 1000000000LL);
    tm t{};
    ::_localtime64_s(&t, &secs);
    std::snprintf(out, 20, "%04d-%02d-%02dT%02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

void format_utc(std::int64_t wall, char out[21]) noexcept {
    const __time64_t secs = static_cast<__time64_t>(wall / 1000000000LL);
    tm t{};
    ::_gmtime64_s(&t, &secs);
    std::snprintf(out, 21, "%04d-%02d-%02dT%02d:%02d:%02dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

}  // namespace jage::platform
