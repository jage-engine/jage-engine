#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace jage::platform {

// Hardware thread count, names for profilers and debuggers, affinity, priorities and the calling thread id.
[[nodiscard]] unsigned hardware_threads() noexcept;
[[nodiscard]] std::uint64_t current_thread_id() noexcept;
void set_current_thread_name(std::string_view name) noexcept;        // truncated to the platform limit
[[nodiscard]] bool set_current_thread_affinity(unsigned core) noexcept;  // false where the platform refuses (macOS)
enum class ThreadPriority { Low, Normal, High, TimeCritical };
// false when the system refused the level: the thread keeps its priority (Linux and Android: its nice; manual 04)
[[nodiscard]] bool set_current_thread_priority(ThreadPriority p) noexcept;
void yield_thread() noexcept;  // on macOS the thread falls to the lowest priority for up to 10 ms: never in a wait

// Lent priority (manual 04): a thread that waits for another lifts it to its own level until the loan is returned.
[[nodiscard]] int current_thread_level() noexcept;            // higher runs first; compared within one process and platform only
[[nodiscard]] std::uint64_t current_thread_ref() noexcept;    // names this thread for a loan while it runs
struct PriorityLoan {
    std::uint64_t token = 0;
    int before = 0;
    bool held = false;
};
// False when nothing is lent: the system refuses, or it sees that the borrower stands there. `ref` runs until the loan is returned; it may
// be the caller's own, and another thread may return the loan. The pool calls both under a lock: they never wait, emit or run jobs.
[[nodiscard]] bool lend_priority(std::uint64_t ref, int level, PriorityLoan& loan) noexcept;
void return_priority(std::uint64_t ref, PriorityLoan& loan) noexcept;
// Bytes of stack left below this call, SIZE_MAX where unknown; Linux asks once per thread (not from a switched stack).
[[nodiscard]] std::size_t current_thread_stack_remaining() noexcept;

// What the process may run on (manual 05, "Pool size"); 0 marks a limit that is not set or not read.
struct CpuAllowance {
    unsigned hardware = 1;               // hardware threads
    unsigned affinity = 0;               // CPUs in the affinity mask (Linux, Windows)
    std::uint32_t quota_millicpus = 0;   // the CPU quota in thousandths of a CPU (Linux cgroup, Windows job object)
};
[[nodiscard]] CpuAllowance cpu_allowance() noexcept;
// The CPUs an allowance leaves: the smallest of the hardware threads, the mask and the quota rounded up, one at least.
[[nodiscard]] unsigned usable_threads(const CpuAllowance& a = cpu_allowance()) noexcept;

// Readers of the Linux cgroup files, pure so every platform tests them; a quota of 0 is none or unreadable.
[[nodiscard]] std::uint32_t cgroup_cpu_max_millicpus(std::string_view cpu_max) noexcept;  // v2 "max 100000", "150000 100000"
[[nodiscard]] std::uint32_t cgroup_cfs_millicpus(std::string_view quota_us, std::string_view period_us) noexcept;  // v1, -1 is none
// A Windows job object's hard cap in cycles per 10 000 of every processor of the system, as thousandths of a CPU.
[[nodiscard]] std::uint32_t job_cpu_rate_millicpus(std::uint32_t rate, unsigned system_cpus) noexcept;
// The cgroup path of the process from /proc/self/cgroup: the unified hierarchy ("0::/a") or the v1 one holding the cpu controller.
[[nodiscard]] std::string_view cgroup_unified_path(std::string_view proc_self_cgroup) noexcept;
[[nodiscard]] std::string_view cgroup_cpu_controller_path(std::string_view proc_self_cgroup) noexcept;
// The quota under a cgroup root ("/sys/fs/cgroup"): v2 the smallest cpu.max of the cgroup and its ancestors, else v1 under cpu,cpuacct or cpu.
[[nodiscard]] std::uint32_t cgroup_quota_millicpus(std::string_view root, std::string_view proc_self_cgroup_file);
// The memory limit under the same root: v2 the smallest memory.max of the cgroup and its ancestors, v1 memory.limit_in_bytes under memory; 0 is none.
[[nodiscard]] std::uint64_t cgroup_memory_limit_bytes(std::string_view root, std::string_view proc_self_cgroup_file);
// What the cgroup and its ancestors leave of their limits, pages of files that can go counted as left; none without a limit.
[[nodiscard]] std::optional<std::uint64_t> cgroup_memory_left_bytes(std::string_view root, std::string_view proc_self_cgroup_file);
// GetProcessAffinityMask's masks of the primary group: the CPUs they leave the process, 0 where they restrict nothing they can see.
[[nodiscard]] unsigned windows_affinity_cpus(std::uint64_t process_mask, std::uint64_t system_mask, unsigned system_cpus) noexcept;

// The stack every job-system worker gets on every platform, equal to the 8 MiB of the main thread.
inline constexpr std::size_t kJobWorkerStackBytes = std::size_t{8} << 20;

// A joinable thread whose stack size the caller chooses (rounded up to the platform minimum, the program's thread-local storage not counted in). `fn(arg)` must not throw.
struct ThreadHandle {
    std::uint64_t native = 0;
    bool joinable = false;
};
// Whose work a thread does (manual 04, "Thread kinds"): Work serves the caller that starts it, Service outlives calls and serves many.
enum class ThreadKind : std::uint8_t { Unstated = 0, Work, Service };
// False for an Unstated kind, with an Error, and when the system starts no thread.
[[nodiscard]] bool start_thread_with_stack(ThreadKind kind, std::size_t stack_bytes, void (*fn)(void*), void* arg, ThreadHandle& out) noexcept;
void join_thread(ThreadHandle& t) noexcept;
void detach_thread(ThreadHandle& t) noexcept;  // for a thread that ends the process or cannot join itself
// Runs `fn(arg)` on a new thread with that stack and waits for it; false when the thread could not be created.
[[nodiscard]] bool run_on_thread_with_stack(std::size_t stack_bytes, void (*fn)(void*), void* arg) noexcept;

}  // namespace jage::platform
