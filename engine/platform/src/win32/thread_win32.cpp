#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <jobapi2.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <thread>

#include "jage/platform/crash.hpp"
#include "jage/platform/thread.hpp"
#include "../common/start_kinds.hpp"
#include "jage/platform/confine.hpp"

namespace jage::platform {

// every group's processors: a process spans all groups by default on Windows 11 and Server 2022
unsigned hardware_threads() noexcept {
    const DWORD all = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (all != 0) return static_cast<unsigned>(all);
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

CpuAllowance cpu_allowance() noexcept {
    CpuAllowance a;
    a.hardware = hardware_threads();
    DWORD_PTR process = 0, system = 0;
    // the calling thread's primary group only; both 0 when a thread was moved out of it
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &process, &system) != 0) a.affinity = windows_affinity_cpus(process, system, a.hardware);
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION rate{};
    if (::QueryInformationJobObject(nullptr, JobObjectCpuRateControlInformation, &rate, static_cast<DWORD>(sizeof rate), nullptr) != 0 && (rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) != 0) {
        DWORD cycles = 0;
        if ((rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_MIN_MAX_RATE) != 0) cycles = rate.MaxRate;
        else if ((rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP) != 0 && (rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_WEIGHT_BASED) == 0) cycles = rate.CpuRate;
        a.quota_millicpus = job_cpu_rate_millicpus(static_cast<std::uint32_t>(cycles), a.hardware);
    }
    return a;
}

std::uint64_t current_thread_id() noexcept { return ::GetCurrentThreadId(); }

void set_current_thread_name(std::string_view name) noexcept {
    const std::string n(name.substr(0, 63));
    wchar_t w[64];
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, n.data(), static_cast<int>(n.size()), w, 63);
    w[len < 0 ? 0 : len] = L'\0';
    ::SetThreadDescription(::GetCurrentThread(), w);
    detail::crash_thread_named(name);
}

bool set_current_thread_affinity(unsigned core) noexcept {
    if (core >= 64) return false;
    return ::SetThreadAffinityMask(::GetCurrentThread(), DWORD_PTR{1} << core) != 0;
}

bool set_current_thread_priority(ThreadPriority p) noexcept {
    int pr = THREAD_PRIORITY_NORMAL;
    switch (p) {
        case ThreadPriority::Low: pr = THREAD_PRIORITY_BELOW_NORMAL; break;
        case ThreadPriority::Normal: pr = THREAD_PRIORITY_NORMAL; break;
        case ThreadPriority::High: pr = THREAD_PRIORITY_ABOVE_NORMAL; break;
        case ThreadPriority::TimeCritical: pr = THREAD_PRIORITY_TIME_CRITICAL; break;
    }
    return ::SetThreadPriority(::GetCurrentThread(), pr) != 0;
}

void yield_thread() noexcept { ::SwitchToThread(); }

int current_thread_level() noexcept {
    const int p = ::GetThreadPriority(::GetCurrentThread());
    return p == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : p;
}
std::uint64_t current_thread_ref() noexcept { return ::GetCurrentThreadId(); }
bool lend_priority(std::uint64_t ref, int level, PriorityLoan& loan) noexcept {
    const HANDLE h = ::OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(ref));
    if (h == nullptr) return false;
    const int before = ::GetThreadPriority(h);
    const bool lent = before != THREAD_PRIORITY_ERROR_RETURN && before < level && ::SetThreadPriority(h, level) != 0;
    ::CloseHandle(h);
    if (lent) loan = PriorityLoan{0, before, true};
    return lent;
}
void return_priority(std::uint64_t ref, PriorityLoan& loan) noexcept {
    if (loan.held) {
        if (const HANDLE h = ::OpenThread(THREAD_SET_INFORMATION, FALSE, static_cast<DWORD>(ref)); h != nullptr) {
            ::SetThreadPriority(h, loan.before);
            ::CloseHandle(h);
        }
    }
    loan = PriorityLoan{};
}

std::size_t current_thread_stack_remaining() noexcept {
    ULONG_PTR lo = 0, hi = 0;
    ::GetCurrentThreadStackLimits(&lo, &hi);  // cheap: asked on every call, so a stack switched under the thread (a fiber) is seen
    if (lo == 0) return SIZE_MAX;
#if defined(__clang__)
    const std::uintptr_t here = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
#else
    const std::uintptr_t here = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
#endif
    return here > lo ? static_cast<std::size_t>(here - lo) : 0;
}

namespace {
struct Start { void (*fn)(void*); void* arg; CallMarks marks; };  // of the thread that starts a Work thread
DWORD WINAPI thread_entry(LPVOID p) {
    std::unique_ptr<Start> s(static_cast<Start*>(p));
    detail::crash_thread_started();
    const CallMarksScope as_started(std::move(s->marks));
    s->fn(s->arg);
    detail::crash_thread_ending();
    return 0;
}
}  // namespace

bool start_thread_with_stack(ThreadKind kind, std::size_t stack_bytes, void (*fn)(void*), void* arg, ThreadHandle& out) noexcept {
    if (!detail::thread_stated(kind)) return false;
    Start* start = new (std::nothrow) Start{fn, arg, kind == ThreadKind::Work ? CallMarks::current() : CallMarks{}};
    if (start == nullptr) return false;
    // STACK_SIZE_PARAM_IS_A_RESERVATION: the size is the reserved stack, as on the other platforms, not the committed part
    const HANDLE h = ::CreateThread(nullptr, stack_bytes, &thread_entry, start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (h == nullptr) { delete start; return false; }
    out.native = reinterpret_cast<std::uint64_t>(h);
    out.joinable = true;
    return true;
}

void join_thread(ThreadHandle& t) noexcept {
    if (!t.joinable) return;
    const HANDLE h = reinterpret_cast<HANDLE>(t.native);
    ::WaitForSingleObject(h, INFINITE);
    ::CloseHandle(h);
    t.joinable = false;
}

void detach_thread(ThreadHandle& t) noexcept {
    if (!t.joinable) return;
    ::CloseHandle(reinterpret_cast<HANDLE>(t.native));
    t.joinable = false;
}

bool run_on_thread_with_stack(std::size_t stack_bytes, void (*fn)(void*), void* arg) noexcept {
    ThreadHandle h;
    if (!start_thread_with_stack(ThreadKind::Work, stack_bytes, fn, arg, h)) return false;
    join_thread(h);
    return true;
}

}  // namespace jage::platform
