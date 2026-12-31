#include <pthread.h>
#include <sched.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <pthread/qos.h>
#include <sys/resource.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>

#if defined(__linux__)
#if defined(__GLIBC__)
#include <link.h>
#endif
#include <sys/resource.h>
#include <sys/syscall.h>

#include <cerrno>
#endif

#include "jage/platform/crash.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/thread.hpp"
#include "../common/start_kinds.hpp"
#include "jage/platform/confine.hpp"

namespace jage::platform {

unsigned hardware_threads() noexcept {
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

CpuAllowance cpu_allowance() noexcept {
    CpuAllowance a;
    a.hardware = hardware_threads();
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof set, &set) == 0 && CPU_COUNT(&set) > 0) a.affinity = static_cast<unsigned>(CPU_COUNT(&set));
    a.quota_millicpus = cgroup_quota_millicpus("/sys/fs/cgroup", "/proc/self/cgroup");
#endif
    return a;
}

std::uint64_t current_thread_id() noexcept {
#if defined(__APPLE__)
    std::uint64_t id = 0;
    ::pthread_threadid_np(nullptr, &id);
    return id;
#elif defined(__EMSCRIPTEN__)
    return static_cast<std::uint64_t>(::gettid());
#else
    return static_cast<std::uint64_t>(::syscall(SYS_gettid));
#endif
}

void set_current_thread_name(std::string_view name) noexcept {
    const std::string n(name.substr(0, 15));
#if defined(__APPLE__)
    ::pthread_setname_np(n.c_str());
#elif defined(__EMSCRIPTEN__)
    (void)n;  // Emscripten's pthreads have no name
#else
    ::pthread_setname_np(::pthread_self(), n.c_str());
#endif
}

bool set_current_thread_affinity(unsigned core) noexcept {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
#if defined(__ANDROID__)
    return ::sched_setaffinity(0, sizeof set, &set) == 0;  // Bionic has no pthread_setaffinity_np; 0 is the calling thread
#else
    return ::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) == 0;
#endif
#else
    (void)core;
    return false;  // macOS has no public affinity API; the scheduler owns placement
#endif
}

#if defined(__linux__)
namespace {
#if defined(__ANDROID__)
constexpr int g_start_nice = 0;  // the framework's THREAD_PRIORITY_* values, whatever the loading thread runs at
#else
// Normal: the nice the process started with, read on the loading thread
const int g_start_nice = [] {
    errno = 0;
    const int n = ::getpriority(PRIO_PROCESS, 0);
    return errno == 0 ? n : 0;
}();
#endif

int thread_priority_nice(ThreadPriority p) noexcept {
    int offset = 0;
    switch (p) {
        case ThreadPriority::Low: offset = 10; break;
        case ThreadPriority::Normal: offset = 0; break;
        case ThreadPriority::High: offset = -4; break;
        case ThreadPriority::TimeCritical: offset = -19; break;
    }
    return std::clamp(g_start_nice + offset, -20, 19);
}
}  // namespace

bool set_current_thread_priority(ThreadPriority p) noexcept {
    // a normal thread's priority is its own nice; a smaller nice than it has needs CAP_SYS_NICE or RLIMIT_NICE
    const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
    return ::setpriority(PRIO_PROCESS, tid, thread_priority_nice(p)) == 0;
}
#else
#if defined(__APPLE__)
namespace {
constexpr int kDefaultBasePriority = 31;  // the scheduler's base priority of a default-QoS thread
constexpr int kUtilityBasePriority = 20;  // the scheduler's base priority of a utility-QoS thread

bool read_thread_priorities(int& base, int& ceiling) noexcept {
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    const mach_port_t self = ::mach_thread_self();
    const kern_return_t kr = ::thread_info(self, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count);
    (void)::mach_port_deallocate(::mach_task_self(), self);
    if (kr != KERN_SUCCESS) return false;
    base = info.pth_priority;
    ceiling = info.pth_maxpriority;
    return true;
}

// High and TimeCritical are in effect only above a default thread: a QoS clamp (a launchd agent's default) holds every thread lower
bool above_default() noexcept {
    int base = 0, ceiling = 0;
    return read_thread_priorities(base, ceiling) && base > kDefaultBasePriority;
}

// Low is in effect unless a clamp holds the ceiling at or below utility
bool below_default() noexcept {
    int base = 0, ceiling = 0;
    return read_thread_priorities(base, ceiling) && ceiling > kUtilityBasePriority;
}
}  // namespace
#endif

bool set_current_thread_priority(ThreadPriority p) noexcept {
#if defined(__APPLE__)
    // nice lowers a policy priority but not a QoS class
    const bool niced = ::getpriority(PRIO_PROCESS, 0) > 0;
    if (p == ThreadPriority::Low) {
        if (::pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0) return below_default();
    } else if (p == ThreadPriority::Normal) {
        if (::pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0) == 0) return true;
        if (niced) return false;  // a thread on a policy priority takes no class, and its policy middle would fall below default
    } else if (p == ThreadPriority::High || (p == ThreadPriority::TimeCritical && niced)) {
        if (::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0) return above_default();
        if (niced) return false;  // a thread on a policy priority takes no class, and its policy level would fall to the default's
    }
#endif
    sched_param sp{};
    int policy = SCHED_OTHER;
    if (::pthread_getschedparam(::pthread_self(), &policy, &sp) != 0) return false;
    const int lo = ::sched_get_priority_min(policy), hi = ::sched_get_priority_max(policy);
    switch (p) {
        case ThreadPriority::Low: sp.sched_priority = lo; break;
        case ThreadPriority::Normal: sp.sched_priority = (lo + hi) / 2; break;
        case ThreadPriority::High: sp.sched_priority = (lo + 3 * hi) / 4; break;
        case ThreadPriority::TimeCritical: sp.sched_priority = hi; break;
    }
    if (::pthread_setschedparam(::pthread_self(), policy, &sp) != 0) return false;
#if defined(__APPLE__)
    if (p == ThreadPriority::Low) return below_default();
    if (p == ThreadPriority::High || p == ThreadPriority::TimeCritical) return above_default();
#endif
    return true;
}
#endif

void yield_thread() noexcept { ::sched_yield(); }

#if defined(__linux__)
int current_thread_level() noexcept { return -::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid))); }
std::uint64_t current_thread_ref() noexcept { return static_cast<std::uint64_t>(::syscall(SYS_gettid)); }
bool lend_priority(std::uint64_t ref, int level, PriorityLoan& loan) noexcept {
    errno = 0;
    const int nice = ::getpriority(PRIO_PROCESS, static_cast<id_t>(ref));
    if (errno != 0 || -nice >= level || ::setpriority(PRIO_PROCESS, static_cast<id_t>(ref), -level) != 0) return false;
    loan = PriorityLoan{0, nice, true};
    return true;
}
void return_priority(std::uint64_t ref, PriorityLoan& loan) noexcept {
    if (loan.held) (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(ref), loan.before);
    loan = PriorityLoan{};
}
#elif defined(__APPLE__)
int current_thread_level() noexcept {
    const qos_class_t c = ::qos_class_self();
    return static_cast<int>(c == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : c);
}
std::uint64_t current_thread_ref() noexcept { return reinterpret_cast<std::uintptr_t>(::pthread_self()); }
bool lend_priority(std::uint64_t ref, int level, PriorityLoan& loan) noexcept {
    const pthread_override_t o = ::pthread_override_qos_class_start_np(reinterpret_cast<pthread_t>(static_cast<std::uintptr_t>(ref)), static_cast<qos_class_t>(level), 0);
    if (o == nullptr) return false;
    loan = PriorityLoan{reinterpret_cast<std::uintptr_t>(o), 0, true};
    return true;
}
void return_priority(std::uint64_t, PriorityLoan& loan) noexcept {
    if (loan.held) (void)::pthread_override_qos_class_end_np(reinterpret_cast<pthread_override_t>(static_cast<std::uintptr_t>(loan.token)));
    loan = PriorityLoan{};
}
#else
int current_thread_level() noexcept { return 0; }
std::uint64_t current_thread_ref() noexcept { return 0; }
bool lend_priority(std::uint64_t, int, PriorityLoan&) noexcept { return false; }
void return_priority(std::uint64_t, PriorityLoan& loan) noexcept { loan = PriorityLoan{}; }
#endif

std::size_t current_thread_stack_remaining() noexcept {
#if defined(__APPLE__)
    // cheap: asked on every call, so a stack switched under the thread is seen
    const pthread_t self = ::pthread_self();
    const std::uintptr_t top = reinterpret_cast<std::uintptr_t>(::pthread_get_stackaddr_np(self));
    const std::size_t size = ::pthread_get_stacksize_np(self);
    const std::uintptr_t low = (top != 0 && size != 0 && size <= top) ? top - size : 0;
#else
    // pthread_getattr_np reads /proc for the main thread: asked once per thread
    thread_local std::uintptr_t low = 0;
    thread_local bool asked = false;
    if (!asked) {
        asked = true;
        pthread_attr_t attr;
        if (::pthread_getattr_np(::pthread_self(), &attr) == 0) {
            void* addr = nullptr;
            std::size_t size = 0;
            if (::pthread_attr_getstack(&attr, &addr, &size) == 0 && addr != nullptr) low = reinterpret_cast<std::uintptr_t>(addr);
            ::pthread_attr_destroy(&attr);
        }
    }
#endif
    if (low == 0) return SIZE_MAX;
    // the frame address is the real stack even when ASan keeps locals on its fake stack
    const std::uintptr_t here = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    return here > low ? static_cast<std::size_t>(here - low) : 0;
}

namespace {
struct Start { void (*fn)(void*); void* arg; CallMarks marks; };  // of the thread that starts a Work thread
void* thread_entry(void* p) {
    std::unique_ptr<Start> s(static_cast<Start*>(p));
    detail::crash_thread_started();
    const CallMarksScope as_started(std::move(s->marks));
    s->fn(s->arg);
    detail::crash_thread_ending();
    return nullptr;
}

// glibc takes a thread's thread-local storage out of the stack size asked for, and starts no thread it does not fit into
std::size_t storage_in_stack() noexcept {
#if defined(__GLIBC__)
    static const std::size_t bytes = [] {
        std::size_t sum = 0;
        const auto add = [](dl_phdr_info* loaded, std::size_t, void* out) {
            for (int i = 0; i < loaded->dlpi_phnum; ++i)
                if (const auto& part = loaded->dlpi_phdr[i]; part.p_type == PT_TLS) *static_cast<std::size_t*>(out) += part.p_memsz + part.p_align;
            return 0;
        };
        (void)::dl_iterate_phdr(add, &sum);
        return sum;
    }();
    return bytes;
#else
    return 0;
#endif
}
}  // namespace

bool start_thread_with_stack(ThreadKind kind, std::size_t stack_bytes, void (*fn)(void*), void* arg, ThreadHandle& out) noexcept {
    if (!detail::thread_stated(kind)) return false;
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) return false;
    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    std::size_t size = (stack_bytes + storage_in_stack() + page - 1) / page * page;
    if (size < static_cast<std::size_t>(PTHREAD_STACK_MIN)) size = static_cast<std::size_t>(PTHREAD_STACK_MIN);
    bool ok = ::pthread_attr_setstacksize(&attr, size) == 0;
    pthread_t t{};
    Start* start = new (std::nothrow) Start{fn, arg, kind == ThreadKind::Work ? CallMarks::current() : CallMarks{}};
    ok = ok && start != nullptr && ::pthread_create(&t, &attr, &thread_entry, start) == 0;
    ::pthread_attr_destroy(&attr);
    if (!ok) { delete start; return false; }
    std::memcpy(&out.native, &t, sizeof t < sizeof out.native ? sizeof t : sizeof out.native);
    out.joinable = true;
    return true;
}

namespace {
pthread_t native_of(const ThreadHandle& h) { pthread_t t{}; std::memcpy(&t, &h.native, sizeof t < sizeof h.native ? sizeof t : sizeof h.native); return t; }
}  // namespace

void join_thread(ThreadHandle& t) noexcept {
    if (!t.joinable) return;
    ::pthread_join(native_of(t), nullptr);
    t.joinable = false;
}

void detach_thread(ThreadHandle& t) noexcept {
    if (!t.joinable) return;
    ::pthread_detach(native_of(t));
    t.joinable = false;
}

bool run_on_thread_with_stack(std::size_t stack_bytes, void (*fn)(void*), void* arg) noexcept {
    ThreadHandle h;
    if (!start_thread_with_stack(ThreadKind::Work, stack_bytes, fn, arg, h)) return false;
    join_thread(h);
    return true;
}

}  // namespace jage::platform
