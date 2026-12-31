#include <time.h>

#include <cstdio>
#include <limits>
#if defined(__APPLE__)
#include <errno.h>
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>
#endif

#include "../common/suspend_internal.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
#if defined(__APPLE__)
namespace {
// One kqueue per thread: nanosleep is coalesced by up to 75 to 100 ms in non-foreground macOS processes,
// while EVFILT_TIMER with NOTE_CRITICAL and zero NOTE_LEEWAY wakes on time without sharing a descriptor.
struct ThreadKqueue {
    int fd = -1;
    pid_t pid = -1;
    ThreadKqueue() = default;
    ThreadKqueue(const ThreadKqueue&) = delete;
    ThreadKqueue& operator=(const ThreadKqueue&) = delete;
    ~ThreadKqueue() {
        if (fd >= 0 && pid == ::getpid()) ::close(fd);
    }
    int get() noexcept {
        const pid_t self = ::getpid();
        if (fd >= 0 && pid == self) return fd;
        // kqueue descriptors are not inherited across fork: never close an fd number the child reused
        fd = ::kqueue();
        pid = self;
        if (fd >= 0) (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
        return fd;
    }
};
}  // namespace
#endif

std::int64_t monotonic_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

std::int64_t wall_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

std::int64_t thread_cpu_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

#if defined(__APPLE__)
// mach_continuous_time and mach_absolute_time in nanoseconds: one timebase, the second stopped while the system sleeps
std::int64_t detail::system_continuous_ns() noexcept { return static_cast<std::int64_t>(::clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)); }
std::int64_t detail::system_awake_ns() noexcept { return static_cast<std::int64_t>(::clock_gettime_nsec_np(CLOCK_UPTIME_RAW)); }
bool detail::system_sleep_clocks() noexcept { return ::clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) != 0 && ::clock_gettime_nsec_np(CLOCK_UPTIME_RAW) != 0; }
bool detail::system_monotonic_counts_sleep() noexcept { return true; }
#else
std::int64_t detail::system_continuous_ns() noexcept {
    timespec ts{};
    if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return monotonic_ns();
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
std::int64_t detail::system_awake_ns() noexcept { return monotonic_ns(); }
bool detail::system_sleep_clocks() noexcept {
    timespec ts{};
    return ::clock_gettime(CLOCK_BOOTTIME, &ts) == 0;
}
bool detail::system_monotonic_counts_sleep() noexcept { return false; }
#endif

void sleep_ns(std::int64_t ns) noexcept {
    if (ns <= 0) return;
#if defined(__APPLE__)
    static thread_local ThreadKqueue timer;
    if (const int kq = timer.get(); kq >= 0) {
        const std::int64_t now = monotonic_ns();
        const std::int64_t target = ns > std::numeric_limits<std::int64_t>::max() - now ? std::numeric_limits<std::int64_t>::max() : now + ns;
        for (;;) {
            const std::int64_t rem = target - monotonic_ns();
            if (rem <= 0) return;
            struct kevent64_s ev{};
            ev.ident = 1;
            ev.filter = EVFILT_TIMER;
            ev.flags = EV_ADD | EV_ONESHOT;
            ev.fflags = NOTE_NSECONDS | NOTE_CRITICAL | NOTE_LEEWAY;
            ev.data = rem;
            struct kevent64_s out{};
            const int rc = ::kevent64(kq, &ev, 1, &out, 1, 0, nullptr);
            if (rc >= 0) {
                if (rc > 0 && (out.flags & EV_ERROR) != 0) {
                    ns = target - monotonic_ns();
                    if (ns <= 0) return;
                    break;
                }
                if (monotonic_ns() >= target) return;
                continue;
            }
            if (errno == EINTR) continue;
            ns = rem;
            break;
        }
    }
#endif
    timespec ts{static_cast<time_t>(ns / 1000000000LL), static_cast<long>(ns % 1000000000LL)};
    while (::nanosleep(&ts, &ts) != 0) {}
}

void sleep_precise_ns(std::int64_t ns) noexcept {
    const std::int64_t target = monotonic_ns() + ns;
    const std::int64_t coarse = ns - 1500000;  // the last 1.5 ms are spun; scheduler jitter is below that
    if (coarse > 0) sleep_ns(coarse);
    while (monotonic_ns() < target) {}
}

void format_local(std::int64_t wall, char out[20]) noexcept {
    const time_t secs = static_cast<time_t>(wall / 1000000000LL);
    tm t{};
    ::localtime_r(&secs, &t);
    std::snprintf(out, 20, "%04d-%02d-%02dT%02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

void format_utc(std::int64_t wall, char out[21]) noexcept {
    const time_t secs = static_cast<time_t>(wall / 1000000000LL);
    tm t{};
    ::gmtime_r(&secs, &t);
    std::snprintf(out, 21, "%04d-%02d-%02dT%02d:%02d:%02dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

}  // namespace jage::platform
