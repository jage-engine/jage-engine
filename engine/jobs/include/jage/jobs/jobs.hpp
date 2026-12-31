#pragma once
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace jage::jobs {

struct Job;

namespace detail {
[[nodiscard]] std::uint64_t next_counter_id() noexcept;  // the profiler's name for a counter, from the sequence of the job ids
void fail_worker_starts_from(unsigned index) noexcept;  // tests: start() is refused every worker thread from this index on
}

// Job system: workers per CPU the process may use, work-stealing deques, jobs that never block; manual 05.

class Counter {
public:
    Counter() : id_(detail::next_counter_id()) {}
    Counter(const Counter&) = delete;
    Counter& operator=(const Counter&) = delete;
    [[nodiscard]] std::int32_t value() const noexcept { const std::int32_t v = v_.load(std::memory_order_acquire); return v <= 1 ? v : v - 1; }
    [[nodiscard]] bool done() const noexcept { return v_.load(std::memory_order_acquire) == 0; }
private:
    friend class Scheduler;
    friend struct Job;
    friend struct Waits;
    friend void wait(Counter& c);
    std::atomic<std::int32_t> v_{0};  // 0 done; signalling jobs plus one while any runs; 1 while the last releases the waiters
    std::atomic<bool> loads_{false};  // a background job signals it
    std::atomic<std::uint32_t> waiting_{0};  // threads inside wait() on this counter: its jobs read under their cover
    std::atomic<int> lent_{INT_MIN};  // the highest level a blocked waiter lends its jobs
    std::uint64_t id_;
    Job* waiters_ = nullptr;  // jobs waiting for zero, under the pending lock
};

// The job runs with the MCP marks of the thread that submits it, whichever thread takes it (platform::CallMarks), and writes nothing into a
// project that closed after that (platform::OpenFolder).
struct JobDesc {
    std::string_view name = "job";
    std::string_view subsystem = "jobs";
    std::function<void()> fn;
    Counter* signal = nullptr;     // decremented when the job finishes (incremented at submission)
    Counter* wait_for = nullptr;   // the job runs only once this counter is zero
    // runs only on a thread outside every job, so it never nests inside a phase wait
    bool top_level = false;
    // a long job off the frame (a top-level job): never run by the thread that started the pool, unless the pool has no other worker
    bool background = false;
    bool ahead = false;  // a background job a person waits for: before the queued ones
    // the counter whose waiter this job holds up where it is not `signal`: the waiter lends its priority through it; it outlives the job
    const Counter* serves = nullptr;
};

// While one lives, the jobs this thread submits are a background job's children: the thread that started the pool runs none of them.
class BackgroundScope {
public:
    BackgroundScope() noexcept;
    ~BackgroundScope();
    BackgroundScope(const BackgroundScope&) = delete;
    BackgroundScope& operator=(const BackgroundScope&) = delete;

private:
    bool outer_;
};

struct ParallelForDesc {
    std::string_view name = "parallel-for";
    std::string_view subsystem = "jobs";
    std::size_t count = 0;
    std::size_t batch = 0;         // 0: count / (4 * workers), at least 1
    std::function<void(std::size_t begin, std::size_t end)> fn;
    Counter* signal = nullptr;
    Counter* wait_for = nullptr;
    bool top_level = false;        // every batch a top-level job (JobDesc::top_level)
};

// Read and write sets of a scheduled system; `schedule` infers the dependencies in a phase from them.
struct Access {
    std::span<const std::uint64_t> reads;
    std::span<const std::uint64_t> writes;
};

// What the default pool size is chosen from (manual 05, "Pool size"); 0 marks an input that is not set.
struct PoolInputs {
    unsigned hardware = 1;
    unsigned affinity = 0;
    std::uint32_t quota_millicpus = 0;
    unsigned requested = 0;               // --jobs or JAGE_JOBS
    std::string_view requested_by = {};   // "--jobs", "JAGE_JOBS" or empty
};
inline constexpr unsigned kMaxWorkers = 1024;
// The request if any, else the smallest of hardware, affinity and quota rounded up, never below two threads.
[[nodiscard]] unsigned pool_size(const PoolInputs& in) noexcept;
[[nodiscard]] PoolInputs pool_inputs();  // the platform's allowance now, --jobs, then JAGE_JOBS
// "pool size 2 from 28 hardware threads, affinity 28 CPUs, CPU quota 2.000 CPUs, override none"
[[nodiscard]] std::string pool_text(const PoolInputs& in);
[[nodiscard]] bool parse_worker_count(std::string_view text, unsigned& out) noexcept;  // 1 to kMaxWorkers
void request_workers(unsigned n) noexcept;  // --jobs for this process; 0 withdraws it
// The global option `--jobs N` at args[i]: consumed with its value, an invalid value is a Warning and no request.
[[nodiscard]] bool take_jobs_option(std::span<const std::string_view> args, std::size_t& i);

// Process-wide scheduler; calls before start run inline, exit with the pool running stops it. 0 workers: pool_size(pool_inputs()).
void start(unsigned workers = 0);
void stop() noexcept;
[[nodiscard]] unsigned worker_count() noexcept;      // workers with a thread, the main one included
[[nodiscard]] unsigned current_worker() noexcept;    // 0 for the main thread, ~0u for foreign threads

// The pool's main thread moves (manual 05): the holder gives worker 0 up and is a foreign thread from then on, then one other
// thread adopts it. Never two holders at once.
void release_main() noexcept;
void adopt_main() noexcept;

// While one lives, its thread works beside the pool in worlds no other thread touches: a pool that starts meanwhile changes nothing for it.
class BesidePool {
public:
    BesidePool() noexcept;
    ~BesidePool();
    BesidePool(const BesidePool&) = delete;
    BesidePool& operator=(const BesidePool&) = delete;
private:
    bool before_ = false;
};
[[nodiscard]] bool beside_pool() noexcept;  // the calling thread holds a BesidePool and is no worker of the running pool
[[nodiscard]] bool started() noexcept;
[[nodiscard]] std::uint64_t outstanding() noexcept;

// Starts the pool if it is not running and stops it on destruction if it started it.
class ScopedStart {
public:
    explicit ScopedStart(unsigned workers = 0) : started_(!started()) {
        if (started_) start(workers);
    }
    ~ScopedStart() {
        if (started_ && started()) stop();
    }
    ScopedStart(const ScopedStart&) = delete;
    ScopedStart& operator=(const ScopedStart&) = delete;
    [[nodiscard]] bool owned() const noexcept { return started_; }
private:
    bool started_ = false;
};

// Idle spin before parking, in ns; 0 parks at once (manual 05, "Idle workers and wakes").
inline constexpr std::int64_t kDefaultIdleSpinNs = 0;
void set_idle_spin_ns(std::int64_t ns) noexcept;
[[nodiscard]] std::int64_t idle_spin_ns() noexcept;
[[nodiscard]] unsigned parked_workers() noexcept;  // workers parked on the condition variable right now, one passing through park included
// The park as one hold of the wake mutex sees it (a diagnostic): with pending 0, every worker in parked sleeps until the next push.
struct ParkState {
    unsigned parked = 0;   // workers in the park
    unsigned pending = 0;  // wakes handed to parked workers and not taken yet
    unsigned blocked = 0;  // threads blocked in a wait
};
[[nodiscard]] ParkState park_state() noexcept;

struct Stats {
    std::uint64_t taken = 0;   // jobs the workers took from a queue since `start`
    std::uint64_t stolen = 0;  // of them from another worker's deque
    std::uint64_t grown = 0;   // times a worker's deque doubled its array
    std::uint64_t wakes = 0;   // times a parked worker woke because work was pushed or the pool stopped
    std::uint64_t blocks = 0;  // times a wait of any thread blocked, of the process
};
[[nodiscard]] Stats stats() noexcept;

void run(JobDesc desc);
// Submits the batches and returns at once; wait on `signal` before reading what they wrote.
void parallel_for(ParallelForDesc desc);

// Helps run jobs until c is zero, looks again for 5 us and then blocks until c is zero or a job it can run is queued (manual 05, "How a
// wait blocks"); waiting on your own signal counter deadlocks.
void wait(Counter& c);
// The same for a condition no counter holds: whatever makes `ready` true calls wake(key) after. `ready` is not asked again once true.
void wait_until(const void* key, const std::function<bool()>& ready);
void wake(const void* key) noexcept;

// Around a wait the pool does not see (a library's barrier): jobs that signal the counter run at this thread's priority where it is higher.
class LendPriority {
public:
    explicit LendPriority(Counter& c) noexcept;
    ~LendPriority();
    LendPriority(const LendPriority&) = delete;
    LendPriority& operator=(const LendPriority&) = delete;

private:
    Counter& c_;
};

// Runs one queued job if any, false when the queues are empty; for callers with their own loop.
bool help_once();

[[nodiscard]] bool can_run_top_level() noexcept;

// Builds the dependency graph from access sets in submission order; returns the phase counter.
struct SystemDesc {
    std::string_view name;
    std::string_view subsystem = "ecs";
    Access access;
    std::function<void()> fn;
};
void schedule(std::span<SystemDesc> systems, Counter& phase_done);

}  // namespace jage::jobs
