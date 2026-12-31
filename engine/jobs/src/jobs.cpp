#include "jage/jobs/jobs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/cpu_relax.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(disable : 4324)  // the cache-line alignment pads the deque and the worker on purpose
#endif

namespace jage::jobs {

// Where a queued job lies, which decides who may take it.
enum class Queue : std::uint8_t { Deque, Inject, Children, Top, Background };

struct Job {
    std::string_view name;
    std::string_view subsystem;
    std::function<void()> fn;
    Counter* signal = nullptr;
    Counter* wait_for = nullptr;
    const Counter* serves = nullptr;
    Queue queue = Queue::Deque;  // while it is queued
    bool counted = false;  // submitted to the running pool: part of outstanding()
    bool top_level = false;  // queued apart
    bool background = false;  // queued apart, for the workers the pool started
    bool ahead = false;  // before the queued background jobs
    bool background_child = false;  // submitted inside a background job: off worker 0 as well
    bool system = false;     // a scheduled system's job: only pool threads run it
    bool read_cover = false;  // its submitter could read schema definitions: the job may too
    std::uint32_t step_depth = 0;  // its submitter's simulation step depth: the job runs inside that step
    std::uint64_t owner = 0;  // the thread outside the pool that submitted it, 0 for a pool thread
    std::uint64_t id = 0;         // the profiler's ids of the job and of the counters it signals and waits for
    std::uint64_t signal_id = 0;
    std::uint64_t wait_id = 0;
    platform::CallMarks marks;  // of the MCP call its submitter serves, none for any other: the job runs as that one
    std::uint64_t folder_time = 0;  // when it was submitted, among the closings of projects
    Job* next_waiter = nullptr;  // the next job waiting for the same counter
    void acquire();
    Job* finish();
    bool join_waiters(std::unique_ptr<Job>& self);
    // a thread waits on the counter this job signals: it stays in that wait until the job ends
    [[nodiscard]] bool signal_waited() const noexcept { return signal != nullptr && signal->waiting_.load(std::memory_order_acquire) != 0; }
    void name_counters() {
        signal_id = signal != nullptr ? signal->id_ : 0;
        wait_id = wait_for != nullptr ? wait_for->id_ : 0;
        if (background && signal != nullptr) signal->loads_.store(true, std::memory_order_relaxed);
    }
};

namespace {

constexpr std::int64_t kShortLookNs = 5'000;     // how long a wait looks again before it blocks: about what a sleep and its wake cost
constexpr std::int64_t kStoppingNapNs = 50'000;  // a wait while the pool stops, when wakes may go to workers that end
constexpr int kNoLoan = INT_MIN;
constexpr std::size_t kLine = 128;  // keeps the owner's and the thieves' indices on separate cache lines

// Chase-Lev deque, orderings of Le, Pop, Cohen, Nardelli, "Correct and Efficient Work-Stealing for Weak Memory Models" (PPoPP 2013).
class Deque {
public:
    enum class Steal { Empty, Lost, Got };

    Deque() : array_(new Array(kInitialCapacity)) {}
    Deque(const Deque&) = delete;
    Deque& operator=(const Deque&) = delete;
    ~Deque() {
        const Array* a = array_.load(std::memory_order_relaxed);
        for (std::int64_t i = top_.load(std::memory_order_relaxed); i < bottom_.load(std::memory_order_relaxed); ++i) delete a->get(i);
        delete a;
        for (const Array* old : retired_) delete old;
    }

    [[nodiscard]] std::uint64_t grown() const noexcept { return grown_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool maybe_nonempty() const noexcept { return bottom_.load(std::memory_order_relaxed) > top_.load(std::memory_order_relaxed); }

    void push(Job* job) {
        const std::int64_t b = bottom_.load(std::memory_order_relaxed);
        const std::int64_t t = top_.load(std::memory_order_acquire);
        Array* a = array_.load(std::memory_order_relaxed);
        if (b - t > a->mask) a = grow(a, t, b);
        a->put(b, job);
        // a release store for the paper's release fence plus relaxed store: ThreadSanitizer takes no edge from fences
        bottom_.store(b + 1, std::memory_order_release);
    }

    [[nodiscard]] Job* pop() noexcept {
        const std::int64_t b = bottom_.load(std::memory_order_relaxed) - 1;
        const Array* a = array_.load(std::memory_order_relaxed);
        bottom_.store(b, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        std::int64_t t = top_.load(std::memory_order_relaxed);
        Job* job = nullptr;
        if (t <= b) {
            job = a->get(b);
            if (t == b) {  // the last job: race the thieves for it
                if (!top_.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) job = nullptr;
                bottom_.store(b + 1, std::memory_order_relaxed);
            }
        } else {
            bottom_.store(b + 1, std::memory_order_relaxed);
        }
        return job;
    }

    [[nodiscard]] Steal steal(Job*& out) noexcept {
        std::int64_t t = top_.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const std::int64_t b = bottom_.load(std::memory_order_acquire);
        if (t >= b) return Steal::Empty;
        const Array* a = array_.load(std::memory_order_acquire);
        Job* job = a->get(t);
        if (!top_.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) return Steal::Lost;
        out = job;
        return Steal::Got;
    }

private:
    static constexpr std::int64_t kInitialCapacity = 256;

    struct Array {
        explicit Array(std::int64_t capacity) : mask(capacity - 1), slots(new std::atomic<Job*>[static_cast<std::size_t>(capacity)]) {}
        std::int64_t mask;
        std::unique_ptr<std::atomic<Job*>[]> slots;
        [[nodiscard]] Job* get(std::int64_t i) const noexcept { return slots[static_cast<std::size_t>(i & mask)].load(std::memory_order_relaxed); }
        void put(std::int64_t i, Job* job) noexcept { slots[static_cast<std::size_t>(i & mask)].store(job, std::memory_order_relaxed); }
    };

    // the old array lives until the deque dies: a thief may still read it
    Array* grow(Array* old, std::int64_t t, std::int64_t b) {
        auto* a = new Array((old->mask + 1) * 2);
        for (std::int64_t i = t; i < b; ++i) a->put(i, old->get(i));
        retired_.push_back(old);
        array_.store(a, std::memory_order_release);
        grown_.store(grown_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        return a;
    }

    alignas(kLine) std::atomic<std::int64_t> top_{0};
    alignas(kLine) std::atomic<std::int64_t> bottom_{0};
    alignas(kLine) std::atomic<Array*> array_;
    std::vector<const Array*> retired_;  // owner only
    std::atomic<std::uint64_t> grown_{0};
};

struct alignas(kLine) Worker {
    Deque deque;
    unsigned index = 0;
    platform::ThreadHandle thread;  // started with platform::kJobWorkerStackBytes on every platform
    std::atomic<std::uint64_t> tid{0};
    std::atomic<std::uint64_t> taken{0};   // jobs this worker took, written by its own thread only
    std::atomic<std::uint64_t> stolen{0};  // of them taken from another worker's deque
    std::atomic<std::uint64_t> wakes{0};   // parks it left, written by its own thread only
    // the counters the jobs on its stack serve, outermost first; a job nested deeper than these is lent nothing
    std::array<std::atomic<const Counter*>, 16> running{};
    unsigned depth = 0;  // its own thread only
    std::atomic<std::uint64_t> ref{0};
    std::mutex loan_mutex;
    platform::PriorityLoan loan;    // under the loan mutex
    std::atomic<int> lent{kNoLoan};  // written under the loan mutex
};

struct Runnable {
    Queue queue = Queue::Deque;
    const Counter* signal = nullptr;
    std::uint64_t owner = 0;
    bool system = false;
    explicit Runnable(Queue q) noexcept : queue(q) {}
    explicit Runnable(const Job& job) noexcept : queue(job.queue), signal(job.signal), owner(job.owner), system(job.system) {}
    // the same threads may take both
    [[nodiscard]] bool like(const Runnable& r) const noexcept {
        return queue == r.queue && (queue != Queue::Inject || (owner == r.owner && system == r.system)) && (queue != Queue::Background || signal == r.signal);
    }
};

// A thread blocked in a wait: on its stack, listed under the wake mutex.
struct Blocked {
    const void* key = nullptr;   // wake(key) ends the block
    Counter* counter = nullptr;  // null for a condition no counter holds
    unsigned worker = ~0u;
    std::uint64_t thread = 0;
    bool helps = true;
    bool in_job = false;
    bool children = false;  // it may take what background jobs submit
    bool alone = false;     // the only running worker: it takes background jobs too
    bool key_woken = false;
    bool job_woken = false;
    Runnable job{Queue::Deque};  // what it was woken for
    std::condition_variable wake;
    Blocked* next = nullptr;
    [[nodiscard]] bool takes(const Runnable& r) const noexcept {
        if (!helps) return false;
        const bool signals = counter != nullptr && r.signal == counter;
        if (worker == ~0u) return (r.queue == Queue::Background && signals) || (r.queue == Queue::Inject && r.owner == thread && !r.system);
        switch (r.queue) {
            case Queue::Deque:
            case Queue::Inject: return true;
            case Queue::Children: return children;
            case Queue::Top: return !in_job;
            case Queue::Background: return !in_job && (signals || alone);
        }
        return false;
    }
};

// FIFO under a mutex for pushes from threads outside the pool and for top-level jobs
struct LockedQueue {
    std::mutex mutex;
    std::deque<std::unique_ptr<Job>> queue;
    std::atomic<std::size_t> size{0};  // for unlocked peeks
    void push(std::unique_ptr<Job> job) {
        const std::lock_guard lock(mutex);
        if (job->ahead) queue.push_front(std::move(job));
        else queue.push_back(std::move(job));
        size.store(queue.size(), std::memory_order_release);
    }
    std::unique_ptr<Job> take() {
        if (size.load(std::memory_order_acquire) == 0) return nullptr;
        const std::lock_guard lock(mutex);
        if (queue.empty()) return nullptr;
        auto job = std::move(queue.front());
        queue.pop_front();
        size.store(queue.size(), std::memory_order_release);
        return job;
    }
    // the oldest job a thread outside the pool submitted itself, never a system's
    std::unique_ptr<Job> take_owned(std::uint64_t owner) {
        if (size.load(std::memory_order_acquire) == 0) return nullptr;
        const std::lock_guard lock(mutex);
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            if ((*it)->owner != owner || (*it)->system) continue;
            auto job = std::move(*it);
            queue.erase(it);
            size.store(queue.size(), std::memory_order_release);
            return job;
        }
        return nullptr;
    }
    // the job that signals a counter, the oldest first
    std::unique_ptr<Job> take_signalling(const Counter* c) {
        if (size.load(std::memory_order_acquire) == 0) return nullptr;
        const std::lock_guard lock(mutex);
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            if ((*it)->signal != c) continue;
            auto job = std::move(*it);
            queue.erase(it);
            size.store(queue.size(), std::memory_order_release);
            return job;
        }
        return nullptr;
    }
    [[nodiscard]] bool has_signalling(const Counter* c) {
        if (c == nullptr || size.load(std::memory_order_acquire) == 0) return false;
        const std::lock_guard lock(mutex);
        for (const auto& j : queue) if (j->signal == c) return true;
        return false;
    }
    [[nodiscard]] bool has_owned(std::uint64_t owner) {
        if (size.load(std::memory_order_acquire) == 0) return false;
        const std::lock_guard lock(mutex);
        for (const auto& j : queue) if (j->owner == owner && !j->system) return true;
        return false;
    }
};

// never destroyed: a thread that outlives exit() may still touch the scheduler state
struct State {
    std::vector<std::unique_ptr<Worker>> workers;
    std::mutex pending_mutex;  // guards the waiters of every counter; a counter reaches zero under it
    std::mutex wake_mutex;
    std::condition_variable wake;
    LockedQueue top;     // top-level jobs wait where only a thread outside every job takes from
    LockedQueue background;  // background jobs: only a started worker outside every job takes them (any thread with one worker)
    LockedQueue background_children;  // the jobs background jobs submit: any thread but worker 0, unless it runs a background job itself
    LockedQueue inject;  // jobs pushed by foreign threads; any thread takes them
    Blocked* blocked = nullptr;  // under the wake mutex
    std::mutex lend_mutex;       // held to walk the workers for a loan; taken before the wake mutex
};
State& st() {
    static State* const s = new State;
    return *s;
}

std::atomic<bool> g_running{false};
std::atomic<std::uint64_t> g_queued{0};
std::atomic<std::uint64_t> g_outstanding{0};
std::atomic<unsigned> g_fail_worker_starts_from{~0u};  // tests: worker threads from this index are refused as by the system
std::atomic<unsigned> g_running_workers{0};  // workers with a thread, the main one included
std::atomic<unsigned> g_parked{0};  // workers blocked on the wake condition variable: a push notifies only when there is one
std::atomic<std::uint64_t> g_wake_epoch{0};  // moved when work becomes runnable; a worker blocks only while it is unchanged
unsigned g_wake_tokens = 0;  // under the wake mutex: wakes handed to parked workers, never more than are parked
std::atomic<unsigned> g_requested{0};  // --jobs
std::atomic<std::int64_t> g_idle_spin_ns{kDefaultIdleSpinNs};
// the thread is worker t_worker of the pool of generation t_pool; any other thread is foreign
constinit thread_local unsigned t_worker = ~0u;
constinit thread_local std::uint64_t t_pool = 0;
constinit thread_local bool t_beside = false;  // a BesidePool lives on this thread
std::atomic<std::uint64_t> g_pool{0};  // generation of the running pool, 0 when none runs
std::uint64_t g_generation = 0;
constinit thread_local const Job* t_current = nullptr;
constinit thread_local bool t_background = false;  // the thread runs a background job or one of its children
std::atomic<unsigned> g_background_running{0};  // background jobs running now (their children not counted)
constinit thread_local bool t_scheduling = false;  // schedule() is submitting system jobs
std::atomic<unsigned> g_blocked{0};  // threads in the list of blocked waits
std::atomic<std::uint64_t> g_blocks{0};
std::atomic<int> g_pool_level{INT_MAX};  // what the pool's own threads run at; a waiter above it lends
std::atomic<std::uint64_t> g_id_block{0};
std::atomic<bool> g_open{false};  // the workers stand: threads outside the pool may steal from them
std::atomic<unsigned> g_visitors{0};
std::atomic<unsigned> g_looping{0};  // spawned workers that have not left their loop

unsigned self() noexcept {
    const std::uint64_t gen = g_pool.load(std::memory_order_acquire);
    return gen != 0 && t_pool == gen ? t_worker : ~0u;
}

std::uint64_t next_id() noexcept {
    thread_local std::uint64_t next = 0, end = 0;
    if (next == end) {
        next = g_id_block.fetch_add(4096, std::memory_order_relaxed) + 1;
        end = next + 4096;
    }
    return next++;
}

// One thread for one runnable job, a parked worker before a blocked wait: either that thread sees the epoch move or this sees it asleep.
void wake_for(const Runnable& job) {
    g_wake_epoch.fetch_add(1, std::memory_order_seq_cst);
    if (g_parked.load(std::memory_order_seq_cst) == 0 && g_blocked.load(std::memory_order_seq_cst) == 0) return;
    {
        const std::lock_guard lock(st().wake_mutex);
        if (g_wake_tokens >= g_parked.load(std::memory_order_relaxed)) {
            for (Blocked* b = st().blocked; b != nullptr; b = b->next) {
                if (b->key_woken || b->job_woken || !b->takes(job)) continue;
                b->job = job;
                b->job_woken = true;
                b->wake.notify_one();
                return;
            }
            return;
        }
        ++g_wake_tokens;
    }
    st().wake.notify_one();
}

// the pool stops: every thread that sleeps looks again
void wake_all() {
    const std::lock_guard lock(st().wake_mutex);
    st().wake.notify_all();
    for (Blocked* b = st().blocked; b != nullptr; b = b->next) b->wake.notify_one();
}

void push(std::unique_ptr<Job> job) {
    g_queued.fetch_add(1, std::memory_order_seq_cst);
    const unsigned w = self();
    job->queue = job->background ? Queue::Background : job->background_child ? Queue::Children : job->top_level ? Queue::Top : w != ~0u ? Queue::Deque : Queue::Inject;
    const Runnable r(*job);
    switch (r.queue) {
        case Queue::Background: st().background.push(std::move(job)); break;
        case Queue::Children: st().background_children.push(std::move(job)); break;
        case Queue::Top: st().top.push(std::move(job)); break;
        case Queue::Deque: st().workers[w]->deque.push(job.release()); break;
        case Queue::Inject: st().inject.push(std::move(job)); break;
    }
    wake_for(r);
}

bool spin_for_work(std::int64_t spin_ns) noexcept {
    if (spin_ns <= 0) return false;
    const std::int64_t until = platform::monotonic_ns() + spin_ns;
    for (;;) {
        for (int i = 0; i < 64; ++i) {
            if (g_queued.load(std::memory_order_acquire) != 0) return true;
            core::cpu_relax();
        }
        if (!g_running.load(std::memory_order_acquire) || platform::monotonic_ns() >= until) return false;
    }
}

void count_taken(unsigned w, bool stolen) noexcept {
    if (w == ~0u) return;
    Worker& me = *st().workers[w];
    me.taken.store(me.taken.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (stolen) me.stolen.store(me.stolen.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

constinit thread_local unsigned t_victim = 0;  // the worker this thread last stole from

std::unique_ptr<Job> steal_from(unsigned victim, unsigned w) {
    Deque& d = st().workers[victim]->deque;
    if (!d.maybe_nonempty()) return nullptr;
    for (;;) {
        Job* j = nullptr;
        switch (d.steal(j)) {
            case Deque::Steal::Lost: continue;
            case Deque::Steal::Empty: return nullptr;
            case Deque::Steal::Got:
                g_queued.fetch_sub(1, std::memory_order_acq_rel);
                count_taken(w, true);
                t_victim = victim;
                return std::unique_ptr<Job>(j);
        }
    }
}

// the last victim first, then round from the right neighbour
std::unique_ptr<Job> steal(unsigned w) {
    const unsigned n = static_cast<unsigned>(st().workers.size());
    const unsigned last = t_victim < n ? t_victim : 0;
    if (last != w) {
        if (auto j = steal_from(last, w)) return j;
    }
    for (unsigned k = w == ~0u ? 0u : 1u; k < n; ++k) {
        const unsigned v = ((w == ~0u ? 0u : w) + k) % n;
        if (v == last) continue;
        if (auto j = steal_from(v, w)) return j;
    }
    return nullptr;
}

// A thread outside the pool reads the workers only within a visit: stop() lets no more in and waits for the last before it frees them.
struct Visit {
    const bool in = enter();
    Visit() = default;
    Visit(const Visit&) = delete;
    Visit& operator=(const Visit&) = delete;
    ~Visit() { if (in) g_visitors.fetch_sub(1, std::memory_order_seq_cst); }
    static bool enter() noexcept {
        g_visitors.fetch_add(1, std::memory_order_seq_cst);
        if (g_open.load(std::memory_order_seq_cst)) return true;
        g_visitors.fetch_sub(1, std::memory_order_seq_cst);
        return false;
    }
};

std::unique_ptr<Job> pop_or_steal() {
    const unsigned w = self();
    if (w != ~0u) {
        if (Worker& me = *st().workers[w]; me.deque.maybe_nonempty()) {
            if (Job* j = me.deque.pop()) {
                g_queued.fetch_sub(1, std::memory_order_acq_rel);
                count_taken(w, false);
                return std::unique_ptr<Job>(j);
            }
        }
    }
    if (auto j = st().inject.take()) {
        g_queued.fetch_sub(1, std::memory_order_acq_rel);
        count_taken(w, false);
        return j;
    }
    if (w != ~0u) {
        if (auto j = steal(w)) return j;
    } else if (const Visit visit; visit.in) {
        if (auto j = steal(w)) return j;
    }
    // background work stays off worker 0 (the frame's thread) unless it is the only running worker, the pool stops, or it runs such work itself
    const unsigned running = g_running_workers.load(std::memory_order_acquire);
    const bool off_frame = w != 0 || running <= 1 || !g_running.load(std::memory_order_acquire);
    if (off_frame || t_background) {
        if (auto j = st().background_children.take()) {
            g_queued.fetch_sub(1, std::memory_order_acq_rel);
            return j;
        }
    }
    if (t_current != nullptr) return nullptr;
    auto j = st().top.take();
    // at most half the other workers in background jobs at once, so the frame's jobs keep workers
    const unsigned cap = running <= 2 ? 1u : (running - 1) / 2;
    if (j == nullptr && off_frame && (g_background_running.load(std::memory_order_acquire) < cap || !g_running.load(std::memory_order_acquire))) j = st().background.take();
    if (j != nullptr) g_queued.fetch_sub(1, std::memory_order_acq_rel);
    return j;
}

// Under its loan mutex. `lent` is stored first: a worker whose job ends meanwhile sees it and takes the mutex; no `ref`, no thread.
void set_loan(Worker& w, int level) noexcept {
    if (w.lent.load(std::memory_order_relaxed) == level) return;
    w.lent.store(level, std::memory_order_seq_cst);
    const std::uint64_t ref = w.ref.load(std::memory_order_relaxed);
    if (ref == 0) return;
    if (w.loan.held) platform::return_priority(ref, w.loan);
    if (level != kNoLoan) (void)platform::lend_priority(ref, level, w.loan);
}

// the thread ends or leaves the pool: nobody lends it anything from here on
void end_loans(Worker& w) noexcept {
    const std::lock_guard lock(w.loan_mutex);
    set_loan(w, kNoLoan);
    w.ref.store(0, std::memory_order_relaxed);
}

void settle_loan(Worker& w) noexcept;

void execute(std::unique_ptr<Job> given) {
    const platform::FolderTimeScope submitted(given->folder_time);  // also around what the job's captures do as they go
    const std::unique_ptr<Job> job = std::move(given);
    const unsigned here = self();
    Worker* const worker = here != ~0u ? st().workers[here].get() : nullptr;
    const unsigned slot = worker != nullptr ? worker->depth++ : 0;
    if (worker != nullptr) {
        if (slot < worker->running.size()) worker->running[slot].store(job->serves, std::memory_order_seq_cst);
        settle_loan(*worker);
    }
    const Job* prev = t_current;
    const bool prev_background = t_background;
    t_current = job.get();
    t_background = prev_background || job->background || job->background_child;
    if (job->background) g_background_running.fetch_add(1, std::memory_order_acq_rel);
    {
        const core::ScopedZone zone(job->name, job->subsystem, job->id, job->signal_id, job->wait_id, self());
        const std::uint32_t prev_step_depth = core::thread_step_depth();
        schema::set_job_read_cover(job->read_cover);
        schema::set_job_waiter_cover(job->signal_waited());
        core::set_thread_step_depth(job->step_depth);
        const platform::CallMarksScope as_submitter(std::move(job->marks));
        if (t_background && core::on_frame_thread()) {
            const core::LoadWait held("ran the job " + std::string(job->name));
            job->fn();
        } else {
            job->fn();
        }
        core::set_thread_step_depth(prev_step_depth);
        schema::set_job_read_cover(prev != nullptr && prev->read_cover);
        schema::set_job_waiter_cover(prev != nullptr && prev->signal_waited());
    }
    if (job->background) {
        g_background_running.fetch_sub(1, std::memory_order_acq_rel);
        wake_for(Runnable(Queue::Background));  // a background job a parked worker passed over at the cap may run now
    }
    t_current = prev;
    t_background = prev_background;
    // leaves outstanding() before the signal: a wait that returns sees the job gone
    if (job->counted) g_outstanding.fetch_sub(1, std::memory_order_acq_rel);
    Job* released = job->finish();
    if (worker != nullptr) {
        --worker->depth;
        if (slot < worker->running.size()) worker->running[slot].store(nullptr, std::memory_order_seq_cst);
    }
    while (released != nullptr) {
        Job* next = released->next_waiter;
        released->next_waiter = nullptr;
        push(std::unique_ptr<Job>(released));
        released = next;
    }
}

bool run_one() {
    auto j = pop_or_steal();
    if (j == nullptr) return false;
    execute(std::move(j));
    return true;
}

void worker_main(unsigned index) {
    t_worker = index;
    t_pool = g_pool.load(std::memory_order_acquire);
    schema::set_worker_thread(true);
    st().workers[index]->tid.store(platform::current_thread_id(), std::memory_order_release);
    st().workers[index]->ref.store(platform::current_thread_ref(), std::memory_order_release);
    g_pool_level.store(platform::current_thread_level(), std::memory_order_relaxed);
    char name[16];
    std::snprintf(name, sizeof name, "jage-job-%02u", index);
    platform::set_current_thread_name(name);
    // spin only after a job (idle spin time, 0 by default); a wake without work parks again at once
    bool spin = false;
    Worker& me = *st().workers[index];
    while (g_running.load(std::memory_order_acquire)) {
        // read before the search: work that becomes runnable after it moves the epoch
        const std::uint64_t seen = g_wake_epoch.load(std::memory_order_seq_cst);
        if (run_one()) { spin = true; continue; }
        if (spin) {
            spin = false;
            if (spin_for_work(g_idle_spin_ns.load(std::memory_order_relaxed))) continue;
        }
        settle_loan(me);
        std::unique_lock lock(st().wake_mutex);
        g_parked.fetch_add(1, std::memory_order_seq_cst);
        // blocked, a worker leaves only with a token or at the stop, so a spurious wake sleeps on
        if (g_wake_epoch.load(std::memory_order_seq_cst) == seen) {
            while (g_wake_tokens == 0 && g_running.load(std::memory_order_acquire)) st().wake.wait(lock);
            if (g_wake_tokens != 0) --g_wake_tokens;
            me.wakes.store(me.wakes.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
        g_parked.fetch_sub(1, std::memory_order_seq_cst);
    }
    end_loans(me);
    schema::set_worker_thread(false);
    g_looping.fetch_sub(1, std::memory_order_seq_cst);
}

// No new job starts, workers finish their current job; a worker calling exit() is detached.
void stop_at_exit() noexcept {
    if (!g_running.load(std::memory_order_acquire)) return;
    g_running.store(false, std::memory_order_release);
    wake_all();  // under the wake mutex: a thread between its check and its sleep still wakes
    const std::uint64_t self_tid = platform::current_thread_id();
    for (auto& w : st().workers) {
        if (!w->thread.joinable) continue;
        if (w->tid.load(std::memory_order_acquire) == self_tid) platform::detach_thread(w->thread);
        else platform::join_thread(w->thread);
    }
}

}  // namespace

// The blocking wait and a Counter's side of a loan (manual 05, "How a wait blocks" and "Lent priority").
struct Waits {
    static int wanted(const Counter* c) noexcept { return c != nullptr ? c->lent_.load(std::memory_order_seq_cst) : kNoLoan; }

    // the workers that run its jobs now, and through one that waits itself those it waits for; a job that starts later reads `lent_`
    static void walk(Counter& c, int level, bool listed) {
        if (c.lent_.load(std::memory_order_relaxed) >= level) return;
        c.lent_.store(level, std::memory_order_seq_cst);
        for (const auto& w : st().workers) {
            if (c.done()) return;
            bool lent = false;
            for (const auto& running : w->running) {
                if (running.load(std::memory_order_seq_cst) != &c) continue;
                const std::lock_guard lock(w->loan_mutex);
                if (running.load(std::memory_order_seq_cst) == &c && w->lent.load(std::memory_order_relaxed) < level) {
                    const int before = w->lent.load(std::memory_order_relaxed);
                    set_loan(*w, level);
                    if (running.load(std::memory_order_seq_cst) != &c) set_loan(*w, before);  // it ended before it could see the loan
                }
                lent = true;
                break;
            }
            if (!lent) continue;
            std::unique_lock lock(st().wake_mutex, std::defer_lock);
            if (!listed) lock.lock();  // a listed wait keeps its counter alive
            for (Blocked* b = st().blocked; b != nullptr; b = b->next)
                if (b->worker == w->index && b->counter != nullptr) walk(*b->counter, level, true);
        }
    }

    static void lend(Counter& c) {
        int level = platform::current_thread_level();
        if (const unsigned w = self(); w != ~0u) level = std::max(level, st().workers[w]->lent.load(std::memory_order_seq_cst));
        if (level <= g_pool_level.load(std::memory_order_relaxed)) return;
        const std::lock_guard lock(st().lend_mutex);
        walk(c, level, false);
    }

    static void end(Counter& c) noexcept { c.lent_.store(kNoLoan, std::memory_order_seq_cst); }

    // one job this wait may run: a pool thread any it finds, a thread outside the pool its own, both the background job they wait for
    static bool help(const Counter* c, unsigned w, std::uint64_t me, bool running, std::optional<Runnable>& handed) {
        std::unique_ptr<Job> job;
        if (c != nullptr && (w == ~0u || t_current == nullptr)) job = st().background.take_signalling(c);
        if (job == nullptr && w == ~0u && running) job = st().inject.take_owned(me);
        if (job != nullptr) g_queued.fetch_sub(1, std::memory_order_acq_rel);
        else if (w != ~0u || !running) job = pop_or_steal();
        if (job == nullptr) return false;
        if (handed && !handed->like(Runnable(*job))) {  // who was woken for this one may not take that one, and this one may last
            wake_for(*handed);
            handed.reset();
        }
        execute(std::move(job));
        return true;
    }

    template <typename Ready> static void until(const void* key, Counter* counter, bool helps, const Ready& ready) {
        const unsigned w = self();
        const std::uint64_t me = w == ~0u ? platform::current_thread_id() : 0;
        std::optional<Runnable> handed;  // the job it was woken for, until it has found no more
        std::int64_t look_until = 0;
        while (!ready()) {
            const std::uint64_t seen = g_wake_epoch.load(std::memory_order_seq_cst);
            const bool running = g_running.load(std::memory_order_acquire);
            if (helps && help(counter, w, me, running, handed)) { look_until = 0; continue; }
            handed.reset();  // it looked for it and found nothing: another thread has it
            if (!running) { platform::sleep_ns(kStoppingNapNs); continue; }
            if (look_until == 0) look_until = platform::monotonic_ns() + kShortLookNs;
            bool moved = false;
            while (!moved && platform::monotonic_ns() < look_until) {
                for (int i = 0; i < 64; ++i) core::cpu_relax();
                if (ready()) return leave(w);
                moved = helps && g_wake_epoch.load(std::memory_order_seq_cst) != seen;
            }
            if (moved) continue;
            Blocked b;
            b.key = key;
            b.counter = counter;
            b.worker = w;
            b.thread = me;
            b.helps = helps;
            b.in_job = t_current != nullptr;
            b.alone = g_running_workers.load(std::memory_order_acquire) <= 1;
            b.children = w != 0 || b.alone || t_background;
            {
                const std::lock_guard lock(st().wake_mutex);
                b.next = st().blocked;
                st().blocked = &b;
                g_blocked.fetch_add(1, std::memory_order_seq_cst);
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const bool now = ready();
            const bool same = !helps || g_wake_epoch.load(std::memory_order_seq_cst) == seen || (w == ~0u && !st().inject.has_owned(me) && !st().background.has_signalling(counter));
            if (!now && same) {
                leave(w);  // a loan for a job it ran meanwhile is not its own to lend
                if (counter != nullptr) lend(*counter);
            }
            {
                std::unique_lock lock(st().wake_mutex);
                if (!now && same) {
                    g_blocks.fetch_add(1, std::memory_order_relaxed);
                    b.wake.wait(lock, [&b] { return b.key_woken || b.job_woken || !g_running.load(std::memory_order_acquire); });
                }
                Blocked** at = &st().blocked;
                while (*at != &b) at = &(*at)->next;
                *at = b.next;
                g_blocked.fetch_sub(1, std::memory_order_seq_cst);
            }
            if (b.job_woken) handed = b.job;
            if (now) break;
        }
        if (handed && g_queued.load(std::memory_order_seq_cst) != 0) wake_for(*handed);  // it may lie there still: another thread runs it
        leave(w);
    }

    static void leave(unsigned w) noexcept { if (w != ~0u) settle_loan(*st().workers[w]); }
};

namespace {
// brings a worker to what the jobs on its stack are lent: called where a job starts, a wait ends and before the park
void settle_loan(Worker& w) noexcept {
    const auto wanted = [&w] {
        int level = kNoLoan;
        for (std::size_t i = 0; i < std::min<std::size_t>(w.depth, w.running.size()); ++i) level = std::max(level, Waits::wanted(w.running[i].load(std::memory_order_relaxed)));
        return level;
    };
    if (w.lent.load(std::memory_order_seq_cst) == kNoLoan && wanted() == kNoLoan) return;
    const std::lock_guard lock(w.loan_mutex);
    set_loan(w, wanted());
}
}  // namespace

void Job::acquire() {
    if (signal == nullptr) return;
    std::int32_t v = signal->v_.load(std::memory_order_relaxed);
    for (;;) {
        if (v == 1) {  // the last job of the counter is releasing its waiters
            Waits::until(signal, nullptr, false, [this] { return signal->v_.load(std::memory_order_acquire) != 1; });
            v = signal->v_.load(std::memory_order_relaxed);
        } else if (signal->v_.compare_exchange_weak(v, v == 0 ? 2 : v + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

// the signal counter's waiters, oldest first, when this job brings it to zero; nothing touches the counter after that
Job* Job::finish() {
    if (signal == nullptr || signal->v_.fetch_sub(1, std::memory_order_acq_rel) > 2) return nullptr;
    Job* released = nullptr;
    const void* const key = signal;
    {
        const std::lock_guard lock(st().pending_mutex);
        for (Job* w = signal->waiters_; w != nullptr;) {
            Job* next = w->next_waiter;
            w->next_waiter = released;
            released = w;
            w = next;
        }
        signal->waiters_ = nullptr;
        signal->v_.store(0, std::memory_order_release);
    }
    wake(key);
    return released;
}

// under the pending lock a counter is either done or will release the job
bool Job::join_waiters(std::unique_ptr<Job>& self) {
    const std::lock_guard lock(st().pending_mutex);
    if (wait_for->done()) return false;
    next_waiter = wait_for->waiters_;
    wait_for->waiters_ = self.release();
    return true;
}

std::uint64_t detail::next_counter_id() noexcept { return next_id(); }

unsigned pool_size(const PoolInputs& in) noexcept {
    if (in.requested != 0) return in.requested < kMaxWorkers ? in.requested : kMaxWorkers;
    unsigned n = platform::usable_threads({in.hardware, in.affinity, in.quota_millicpus});
    if (n > kMaxWorkers) n = kMaxWorkers;
    // one worker beside the main thread, so background work stays off the frame
    return n < 2 ? 2 : n;
}

bool parse_worker_count(std::string_view text, unsigned& out) noexcept {
    if (text.empty() || text.size() > 4) return false;
    unsigned v = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<unsigned>(c - '0');
    }
    if (v == 0 || v > kMaxWorkers) return false;
    out = v;
    return true;
}

void request_workers(unsigned n) noexcept { g_requested.store(n, std::memory_order_relaxed); }

bool take_jobs_option(std::span<const std::string_view> args, std::size_t& i) {
    if (i >= args.size() || args[i] != "--jobs") return false;
    const bool value = i + 1 < args.size() && args[i + 1].substr(0, 2) != "--";
    unsigned n = 0;
    if (value && parse_worker_count(args[i + 1], n)) request_workers(n);
    else core::emit(core::Severity::Warning, "jobs", "--jobs takes a worker count from 1 to " + std::to_string(kMaxWorkers) + (value ? ", not " + std::string(args[i + 1]) : std::string()) + ": the pool keeps its default size");
    if (value) ++i;
    return true;
}

PoolInputs pool_inputs() {
    const platform::CpuAllowance a = platform::cpu_allowance();
    PoolInputs in;
    in.hardware = a.hardware;
    in.affinity = a.affinity;
    in.quota_millicpus = a.quota_millicpus;
    if (const unsigned r = g_requested.load(std::memory_order_relaxed); r != 0) {
        in.requested = r;
        in.requested_by = "--jobs";
        return in;
    }
    std::string text;
    if (!platform::get_env("JAGE_JOBS", text) || text.empty()) return in;
    unsigned n = 0;
    if (parse_worker_count(text, n)) {
        in.requested = n;
        in.requested_by = "JAGE_JOBS";
        return in;
    }
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) core::emit(core::Severity::Warning, "jobs", "JAGE_JOBS=" + text + " is not a worker count from 1 to " + std::to_string(kMaxWorkers) + ": the pool keeps its default size");
    return in;
}

std::string pool_text(const PoolInputs& in) {
    std::string t = "pool size " + std::to_string(pool_size(in)) + " from " + std::to_string(in.hardware) + " hardware threads, affinity ";
    t += in.affinity != 0 ? std::to_string(in.affinity) + " CPUs" : std::string("not read");
    if (in.quota_millicpus != 0) {
        char quota[32];
        std::snprintf(quota, sizeof quota, "%u.%03u", in.quota_millicpus / 1000, in.quota_millicpus % 1000);
        t += ", CPU quota " + std::string(quota) + " CPUs";
    } else {
        t += ", CPU quota none";
    }
    t += in.requested != 0 ? ", override " + std::to_string(in.requested) + " (" + std::string(in.requested_by) + ")" : std::string(", override none");
    return t;
}

void start(unsigned workers) {
    if (g_running.load()) return;
    if (workers == 0) workers = pool_size(pool_inputs());
    if (workers == 0) workers = 1;
    {
        const std::lock_guard lock(st().lend_mutex);
        st().workers.clear();
        for (unsigned i = 0; i < workers; ++i) {
            auto w = std::make_unique<Worker>();
            w->index = i;
            st().workers.push_back(std::move(w));
        }
    }
    g_open.store(true, std::memory_order_seq_cst);
    st().workers[0]->ref.store(platform::current_thread_ref(), std::memory_order_release);
    t_worker = 0;
    t_pool = ++g_generation;
    g_pool.store(t_pool, std::memory_order_release);
    // Registered after this file's statics so the workers stop before they are destroyed.
    static const bool registered = std::atexit(&stop_at_exit) == 0;
    (void)registered;
    g_running_workers.store(workers, std::memory_order_release);
    g_running.store(true, std::memory_order_release);
    unsigned running = workers;
    for (unsigned i = 1; i < workers; ++i) {
        g_looping.fetch_add(1, std::memory_order_seq_cst);
        // the argument is the worker index, carried in the pointer
        const bool started = i < g_fail_worker_starts_from.load(std::memory_order_relaxed) &&
            platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* arg) { worker_main(static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(arg))); }, reinterpret_cast<void*>(static_cast<std::uintptr_t>(i)), st().workers[i]->thread);
        // the slots from a refused one on keep no thread and an empty deque: the running workers steal past them
        if (!started) { g_looping.fetch_sub(1, std::memory_order_seq_cst); running = i; break; }
    }
    g_running_workers.store(running, std::memory_order_release);
    if (running < workers) core::emit(core::Severity::Warning, "jobs", "the system refused worker thread " + std::to_string(running) + " of " + std::to_string(workers - 1) + ": the pool runs with " + std::to_string(running) + " threads, the main one included");
}

void detail::fail_worker_starts_from(unsigned index) noexcept { g_fail_worker_starts_from.store(index, std::memory_order_relaxed); }

void stop() noexcept {
    if (!g_running.load()) return;
    // a job that ran inline before the pool stood holds no worker of it and may stop the pool it started
    if (const unsigned here = self(); here != ~0u && st().workers[here]->depth != 0) core::emit(core::Severity::Fatal, "jobs", "a job stops the pool it runs in");
    g_running.store(false, std::memory_order_release);
    wake_all();
    const auto left = [] {
        for (unsigned i = 0; i < st().workers.size(); ++i) {
            if (auto job = steal_from(i, self())) { execute(std::move(job)); return true; }
        }
        return run_one();
    };
    // a worker's last job may wait, unseen by the pool, for a job queued now or released later: until each has left its loop
    for (bool last = false; !last;) {
        last = g_looping.load(std::memory_order_seq_cst) == 0;  // before the look, which then finds what they released
        while (left()) {}
        if (!last) platform::sleep_ns(kStoppingNapNs);
    }
    for (auto& w : st().workers)
        platform::join_thread(w->thread);
    g_running_workers.store(0, std::memory_order_release);
    g_pool.store(0, std::memory_order_release);
    g_open.store(false, std::memory_order_seq_cst);
    while (g_visitors.load(std::memory_order_seq_cst) != 0) platform::sleep_ns(kStoppingNapNs);
    const std::lock_guard lock(st().lend_mutex);
    end_loans(*st().workers[0]);
    st().workers.clear();
    t_worker = ~0u;
    t_pool = 0;
}

unsigned worker_count() noexcept { return g_running_workers.load(std::memory_order_acquire); }
unsigned current_worker() noexcept { return self(); }
void release_main() noexcept {
    if (t_worker != 0) return;
    if (self() == 0) end_loans(*st().workers[0]);
    t_worker = ~0u;
    t_pool = 0;
}
void adopt_main() noexcept {
    if (!g_running.load(std::memory_order_acquire)) return;
    st().workers[0]->ref.store(platform::current_thread_ref(), std::memory_order_release);
    t_worker = 0;
    t_pool = g_pool.load(std::memory_order_acquire);
}
bool started() noexcept { return g_running.load(std::memory_order_acquire); }
BesidePool::BesidePool() noexcept : before_(t_beside) { t_beside = true; }
BesidePool::~BesidePool() { t_beside = before_; }
bool beside_pool() noexcept { return t_beside && self() == ~0u; }
std::uint64_t outstanding() noexcept { return g_outstanding.load(std::memory_order_acquire); }
void set_idle_spin_ns(std::int64_t ns) noexcept { g_idle_spin_ns.store(ns < 0 ? 0 : ns, std::memory_order_relaxed); }
std::int64_t idle_spin_ns() noexcept { return g_idle_spin_ns.load(std::memory_order_relaxed); }
unsigned parked_workers() noexcept { return g_parked.load(std::memory_order_acquire); }
ParkState park_state() noexcept {
    const std::lock_guard lock(st().wake_mutex);
    return ParkState{g_parked.load(std::memory_order_relaxed), g_wake_tokens, g_blocked.load(std::memory_order_relaxed)};
}

Stats stats() noexcept {
    Stats s;
    for (const auto& w : st().workers) {
        s.taken += w->taken.load(std::memory_order_relaxed);
        s.stolen += w->stolen.load(std::memory_order_relaxed);
        s.grown += w->deque.grown();
        s.wakes += w->wakes.load(std::memory_order_relaxed);
    }
    s.blocks = g_blocks.load(std::memory_order_relaxed);
    return s;
}

namespace {
void submit(JobDesc desc) {
    auto job = std::make_unique<Job>();
    job->name = desc.name;
    job->subsystem = desc.subsystem;
    job->fn = std::move(desc.fn);
    job->signal = desc.signal;
    job->wait_for = desc.wait_for;
    job->serves = desc.serves != nullptr ? desc.serves : desc.signal;
    job->top_level = desc.top_level || desc.background;
    job->background = desc.background;
    job->ahead = desc.background && desc.ahead;
    job->background_child = !desc.background && t_background;
    job->system = t_scheduling;
    job->read_cover = !job->top_level && (schema::read_cover_for_job() || (t_current != nullptr && t_current->read_cover));
    job->step_depth = job->top_level ? 0 : core::thread_step_depth();
    if (self() == ~0u) job->owner = platform::current_thread_id();
    job->marks = platform::CallMarks::current();
    job->folder_time = platform::folder_time();
    job->id = next_id();
    job->name_counters();
    job->acquire();
    if (!g_running.load(std::memory_order_acquire)) {
        if (job->wait_for != nullptr && !job->wait_for->done()) {
            core::emit(core::Severity::Error, "jobs", "run before start with an unsatisfied dependency");
        }
        execute(std::move(job));
        return;
    }
    job->counted = true;
    g_outstanding.fetch_add(1, std::memory_order_acq_rel);
    // With one running worker, a foreign thread runs its immediately runnable job inline unless it is a nested top-level job.
    if (g_running_workers.load(std::memory_order_acquire) <= 1 && self() == ~0u && (job->wait_for == nullptr || job->wait_for->done()) && !(job->top_level && t_current != nullptr)) {
        execute(std::move(job));
        return;
    }
    if (job->wait_for != nullptr && job->join_waiters(job)) return;
    push(std::move(job));
}
}  // namespace

void run(JobDesc desc) { submit(std::move(desc)); }

BackgroundScope::BackgroundScope() noexcept : outer_(t_background) { t_background = true; }
BackgroundScope::~BackgroundScope() { t_background = outer_; }

void parallel_for(ParallelForDesc desc) {
    if (desc.count == 0) return;
    std::size_t batch = desc.batch;
    if (batch == 0) {
        const std::size_t running = g_running_workers.load(std::memory_order_acquire);
        const std::size_t workers = running == 0 ? 1 : running;
        batch = desc.count / (4 * workers);
        if (batch == 0) batch = 1;
    }
    auto fn = std::make_shared<std::function<void(std::size_t, std::size_t)>>(std::move(desc.fn));
    for (std::size_t begin = 0; begin < desc.count; begin += batch) {
        const std::size_t end = begin + batch < desc.count ? begin + batch : desc.count;
        submit(JobDesc{desc.name, desc.subsystem, [fn, begin, end] { (*fn)(begin, end); }, desc.signal, desc.wait_for, desc.top_level});
    }
}

void wait(Counter& c) {
    const schema::FrameScope frame_scope;
    std::optional<core::LoadWait> held;
    if (!c.done() && c.loads_.load(std::memory_order_relaxed) && core::on_frame_thread()) held.emplace("waited for a background job");
    c.waiting_.fetch_add(1, std::memory_order_acq_rel);
    struct Waiting {
        Counter& counter;
        ~Waiting() { if (counter.waiting_.fetch_sub(1, std::memory_order_acq_rel) == 1) Waits::end(counter); }
    } const waiting{c};
    if (t_current != nullptr && t_current->signal == &c) {
        core::emit(core::Severity::Fatal, "jobs", "a job waits on its own signal counter");
    }
    Waits::until(&c, &c, true, [&c] { return c.done(); });
}

void wait_until(const void* key, const std::function<bool()>& ready) { Waits::until(key, nullptr, true, ready); }

// The caller made the condition true before: either the waiter sees that, or this sees the waiter listed. `key` is compared, never read.
void wake(const void* key) noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (g_blocked.load(std::memory_order_seq_cst) == 0) return;
    const std::lock_guard lock(st().wake_mutex);
    for (Blocked* b = st().blocked; b != nullptr; b = b->next) {
        if (b->key != key || b->key_woken) continue;
        b->key_woken = true;
        b->wake.notify_one();
    }
}

LendPriority::LendPriority(Counter& c) noexcept : c_(c) { Waits::lend(c); }
LendPriority::~LendPriority() { Waits::end(c_); }

bool help_once() {
    const bool ran = run_one();
    Waits::leave(self());
    return ran;
}

bool can_run_top_level() noexcept { return t_current == nullptr; }

void schedule(std::span<SystemDesc> systems, Counter& phase_done) {
    // A system with several predecessors waits on them through one relay job.
    struct Node {
        Counter done;
        std::vector<std::size_t> preds;
    };
    struct Phase {
        std::vector<std::unique_ptr<Node>> nodes;
    };
    const auto phase = std::make_shared<Phase>();
    std::vector<std::unique_ptr<Node>>& nodes = phase->nodes;
    nodes.reserve(systems.size());
    for (std::size_t i = 0; i < systems.size(); ++i) {
        auto n = std::make_unique<Node>();
        for (std::size_t j = 0; j < i; ++j) {
            const Access& a = systems[i].access;
            const Access& b = systems[j].access;
            bool conflict = false;
            for (const auto w : a.writes) {
                for (const auto r : b.reads) if (r == w) conflict = true;
                for (const auto w2 : b.writes) if (w2 == w) conflict = true;
            }
            for (const auto r : a.reads)
                for (const auto w2 : b.writes) if (w2 == r) conflict = true;
            if (conflict) n->preds.push_back(j);
        }
        nodes.push_back(std::move(n));
    }
    for (std::size_t i = 0; i < systems.size(); ++i) {
        Node* n = nodes[i].get();
        Counter* wait_for = nullptr;
        if (n->preds.size() == 1) {
            wait_for = &nodes[n->preds[0]]->done;
        } else if (n->preds.size() > 1) {
            // relay: a counter that reaches zero when every predecessor is done
            nodes.push_back(std::make_unique<Node>());
            Counter* rc = &nodes.back()->done;
            for (const std::size_t p : n->preds) {
                JobDesc relay{"relay", "jobs", [phase] {}, rc, &nodes[p]->done};
                relay.serves = &phase_done;
                run(std::move(relay));
            }
            wait_for = rc;
        }
        Counter* mine = &n->done;
        t_scheduling = true;
        JobDesc system{systems[i].name, systems[i].subsystem, [fn = std::move(systems[i].fn), phase] { fn(); }, mine, wait_for};
        system.serves = &phase_done;
        run(std::move(system));
        t_scheduling = false;
        // the phase counter follows each system's own counter
        run(JobDesc{"phase-join", "jobs", [phase] {}, &phase_done, mine});
    }
}

}  // namespace jage::jobs
