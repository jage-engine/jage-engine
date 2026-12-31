// Suspension: the ladder's Suspended state, the handler's handshake, the clock floor, the fake and the run state marker (manual 04, "Suspend and resume").
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "suspend_internal.hpp"

namespace jage::platform {
namespace {

constexpr std::int64_t kFloorNs = 250'000'000;          // manual 17's hitch bound: a shorter sleep is already harmless
constexpr std::int64_t kUnendedNs = 10'000'000'000LL;   // awake time after which a system sleep nobody ended is ended
constexpr std::int64_t kUnnamedBudgetNs = 30'000'000'000LL;  // the notifier's wait when the system names no budget

using Clock = std::int64_t (*)() noexcept;
std::atomic<Clock> g_continuous{nullptr}, g_awake{nullptr};
std::atomic<int> g_counts_sleep{-1};  // set_monotonic_counts_sleep: -1 the platform's answer
const std::int64_t g_start_ns = monotonic_ns();
std::atomic<std::int64_t> g_counted_total{0};  // what monotonic_ns counted of the suspensions: realtime_since_startup leaves it out

struct Suspension {
    std::mutex mutex;
    std::condition_variable handled;  // a notifier on another thread waits on it
    std::atomic<SuspendHandler> handler{nullptr};
    std::atomic<void*> user{nullptr};
    std::atomic<bool> work{false};       // a notice or a Resumed waits for the polling thread
    std::atomic<bool> suspended{false};  // state.suspended, readable without the lock
    std::atomic<bool> seeded{false};     // sleep_seen holds a reading of the current clocks
    std::atomic<std::thread::id> poller{};
    // under the mutex
    SuspendState state;
    SuspendNotice notice;
    bool notice_pending = false, handler_done = true;
    bool resume_pending = false;
    std::int64_t resume_slept = 0, resume_counted = 0;
    std::int64_t sleep_at_suspend = 0, continuous_at_suspend = 0, wall_at_suspend = 0, awake_at_handled = 0;
    // the polling thread's
    std::int64_t sleep_seen = 0;
};

Suspension& suspension() {
    static Suspension s;
    return s;
}

std::int64_t sleep_total() noexcept { return continuous_ns() - awake_ns(); }
bool clocks_real() noexcept { return g_continuous.load(std::memory_order_relaxed) != nullptr || detail::system_sleep_clocks(); }

const char* cause_name(SuspendCause c) noexcept {
    switch (c) {
        case SuspendCause::SystemSleep: return "system-sleep";
        case SuspendCause::Background: return "background";
        case SuspendCause::Injected: return "injected";
    }
    return "system-sleep";
}

std::string seconds_text(std::int64_t ns) {
    char text[32];
    std::snprintf(text, sizeof text, "%.3f", static_cast<double>(ns) / 1e9);
    return text;
}

// The marker of a run that ends while suspended: read once per start, written by the host's handler, removed at Resumed and every orderly end.
struct Marker {
    std::mutex mutex;
    bool read = false, ended = false, written = false;
    std::int64_t wall_ns = 0;
};

Marker& marker() {
    static Marker m;
    return m;
}

std::string marker_path() { return join(persistent_data_path(), "run-state.json"); }

// The strict reader: the six keys of version 1 with their types, a known cause, nothing else.
bool parse_marker(std::string_view text, std::int64_t& wall_ns) {
    core::json::Value doc;
    core::json::ParseError error;
    if (!core::json::parse(text, doc, error) || doc.type() != core::json::Type::Object || doc.as_object().size() != 6) return false;
    const core::json::Value* format = doc.find("format");
    const core::json::Value* version = doc.find("version");
    const core::json::Value* cause = doc.find("cause");
    const core::json::Value* serial = doc.find("serial");
    const core::json::Value* at = doc.find("suspended_unix");
    const core::json::Value* saved = doc.find("saved");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != "jage-run-state") return false;
    if (version == nullptr || version->type() != core::json::Type::Int || version->as_int() != 1) return false;
    if (cause == nullptr || cause->type() != core::json::Type::String) return false;
    const std::string& c = cause->as_string();
    if (c != cause_name(SuspendCause::SystemSleep) && c != cause_name(SuspendCause::Background) && c != cause_name(SuspendCause::Injected)) return false;
    if (serial == nullptr || serial->type() != core::json::Type::Int || serial->as_int() < 1) return false;
    if (at == nullptr || at->type() != core::json::Type::Int || at->as_int() <= 0) return false;
    if (saved == nullptr || saved->type() != core::json::Type::Bool) return false;
    wall_ns = at->as_int() * 1'000'000'000LL;
    return true;
}

void read_marker_locked(Marker& m) {
    if (m.read) return;
    m.read = true;
    const std::string path = marker_path();
    std::string text;
    if (!read_text(path, text)) return;
    if (parse_marker(text, m.wall_ns)) m.ended = true;
    else {
        m.wall_ns = 0;
        core::emit(core::Severity::Warning, "platform", "the run state file " + path + " is no jage-run-state of version 1: it counts as absent");
    }
    if (!remove_file(path)) core::emit(core::Severity::Warning, "platform", "the run state file " + path + " could not be removed");
}

void remove_marker() {
    Marker& m = marker();
    const std::lock_guard lock(m.mutex);
    if (!m.written) return;
    m.written = false;
    const std::string path = marker_path();
    if (!remove_file(path)) core::emit(core::Severity::Warning, "platform", "the run state file " + path + " could not be removed");
}

// The suspension starts: state, counters and the clocks it is measured from; under the mutex.
void begin_locked(Suspension& s, SuspendCause cause, std::int64_t budget_ns) {
    s.state.suspended = true;
    s.state.cause = cause;
    s.state.budget_ns = budget_ns > 0 ? budget_ns : 0;
    ++s.state.suspends;
    s.state.began_ns = monotonic_ns();
    s.notice = SuspendNotice{cause, s.state.budget_ns, s.state.suspends, s.state.began_ns};
    s.sleep_at_suspend = sleep_total();
    s.continuous_at_suspend = continuous_ns();
    s.wall_at_suspend = wall_ns();
    s.handler_done = false;
    s.suspended.store(true, std::memory_order_release);
}

// The handler, then the inactive listeners, then the event; with no lock held, on the polling thread (or the fake's caller).
void run_notice(Suspension& s, const SuspendNotice& n) {
    if (const SuspendHandler h = s.handler.load(std::memory_order_acquire); h != nullptr) h(n, s.user.load(std::memory_order_acquire));
    detail::set_suspended_inactive(true);
    Event e;
    e.type = EventType::Suspending;
    backend::queue_event(e);
    const std::lock_guard lock(s.mutex);
    s.handler_done = true;
    s.awake_at_handled = awake_ns();
    s.handled.notify_all();
}

// What a Resumed of the current suspension reports, from the clocks; under the mutex.
void measure_resume_locked(Suspension& s) {
    const std::int64_t asleep = std::max<std::int64_t>(0, sleep_total() - s.sleep_at_suspend);
    const bool counts = monotonic_counts_sleep();
    if (!clocks_real()) {
        s.resume_slept = std::max<std::int64_t>(0, wall_ns() - s.wall_at_suspend);
        s.resume_counted = counts ? s.resume_slept : 0;
    } else if (s.state.cause == SuspendCause::Background) {
        // away for that long whether or not the device slept; monotonic_ns counted the awake part, and the sleep where it counts sleep
        s.resume_slept = std::max(asleep, continuous_ns() - s.continuous_at_suspend);
        s.resume_counted = counts ? s.resume_slept : s.resume_slept - asleep;
    } else {
        s.resume_slept = asleep;
        s.resume_counted = counts ? asleep : 0;
    }
    s.resume_pending = true;
}

void queue_resumed(std::int64_t slept) {
    Event e;
    e.type = EventType::Resumed;
    e.slept_ns = slept;
    backend::queue_event(e);
}

// A suspension that waited for its Resumed ends; on the polling thread with the mutex held by `lock`.
void finish_resume(Suspension& s, std::unique_lock<std::mutex>& lock) {
    const std::int64_t slept = s.resume_slept, counted = s.resume_counted;
    s.resume_pending = false;
    s.state.suspended = false;
    ++s.state.resumes;
    s.state.last_slept_ns = slept;
    s.state.last_counted_ns = counted;
    s.suspended.store(false, std::memory_order_release);
    s.sleep_seen = sleep_total();
    s.seeded.store(true, std::memory_order_relaxed);
    g_counted_total.fetch_add(counted, std::memory_order_relaxed);
    lock.unlock();
    detail::set_suspended_inactive(false);
    remove_marker();
    queue_resumed(slept);
    lock.lock();
}

// While suspended by a system sleep: ten seconds awake after the handler with no Resumed is a sleep the system cancelled; under the mutex.
bool end_unended_locked(Suspension& s) {
    if (!s.state.suspended || s.resume_pending || !s.handler_done || s.state.cause != SuspendCause::SystemSleep) return false;
    if (awake_ns() - s.awake_at_handled < kUnendedNs) return false;
    measure_resume_locked(s);
    s.work.store(true, std::memory_order_release);
    return true;
}

void serve(Suspension& s) {
    std::unique_lock lock(s.mutex);
    if (s.notice_pending) {
        s.notice_pending = false;
        const SuspendNotice n = s.notice;
        lock.unlock();
        run_notice(s, n);
        lock.lock();
    }
    if (s.resume_pending) finish_resume(s, lock);
    s.work.store(s.notice_pending || s.resume_pending, std::memory_order_release);
}

// Path 1: the handler in place when the caller polls (or nobody polled yet, or no handler is set), else the handshake bounded by the budget.
void suspend(SuspendCause cause, std::int64_t budget_ns, bool in_place) {
    Suspension& s = suspension();
    std::unique_lock lock(s.mutex);
    if (s.state.suspended) {
        // a sleep again before the drain took the Resumed of the last one: the two make one suspension, measured from its start
        const bool merged = s.resume_pending;
        s.resume_pending = false;
        s.work.store(s.notice_pending, std::memory_order_release);
        lock.unlock();
        core::emit(core::Severity::Trace, "platform", merged ? "a suspension notice before the Resumed of the last one was taken: one suspension" : "a suspension notice while suspended is ignored");
        return;
    }
    begin_locked(s, cause, budget_ns);
    const std::thread::id poller = s.poller.load(std::memory_order_relaxed);
    if (in_place || poller == std::thread::id{} || poller == std::this_thread::get_id() || s.handler.load(std::memory_order_acquire) == nullptr) {
        const SuspendNotice n = s.notice;
        lock.unlock();
        run_notice(s, n);
        return;
    }
    s.notice_pending = true;
    s.work.store(true, std::memory_order_release);
    lock.unlock();
    wake_events();
    lock.lock();
    const std::int64_t wait_ns = s.notice.budget_ns > 0 ? s.notice.budget_ns : kUnnamedBudgetNs;
    (void)s.handled.wait_for(lock, std::chrono::nanoseconds(wait_ns), [&s] { return s.handler_done; });
}

}  // namespace

std::int64_t continuous_ns() noexcept {
    if (const Clock c = g_continuous.load(std::memory_order_relaxed)) return c();
    return detail::system_continuous_ns();
}

std::int64_t awake_ns() noexcept {
    if (const Clock c = g_awake.load(std::memory_order_relaxed)) return c();
    return detail::system_awake_ns();
}

bool monotonic_counts_sleep() noexcept {
    const int counts = g_counts_sleep.load(std::memory_order_relaxed);
    return counts < 0 ? detail::system_monotonic_counts_sleep() : counts != 0;
}

bool sleep_clocks_available() noexcept { return detail::system_sleep_clocks(); }

std::int64_t realtime_since_startup_ns() noexcept { return monotonic_ns() - g_start_ns - g_counted_total.load(std::memory_order_relaxed); }

void set_suspend_handler(SuspendHandler handler, void* user) noexcept {
    Suspension& s = suspension();
    s.user.store(user, std::memory_order_release);
    s.handler.store(handler, std::memory_order_release);
}

SuspendState suspend_state() noexcept {
    Suspension& s = suspension();
    const std::lock_guard lock(s.mutex);
    return s.state;
}

std::int64_t wait_while_suspended() noexcept {
    Suspension& s = suspension();
    const std::int64_t start = monotonic_ns();
    for (;;) {
        {
            const std::lock_guard lock(s.mutex);
            if (!s.state.suspended || s.resume_pending || end_unended_locked(s)) break;
        }
        if (detail::wait_events_woken(1.0)) break;
    }
    return monotonic_ns() - start;
}

bool previous_run_ended_suspended(std::int64_t* suspended_wall_ns) {
    Marker& m = marker();
    const std::lock_guard lock(m.mutex);
    read_marker_locked(m);
    if (suspended_wall_ns != nullptr) *suspended_wall_ns = m.ended ? m.wall_ns : 0;
    return m.ended;
}

void set_run_state_marker(const SuspendNotice* notice, bool saved) {
    if (notice == nullptr) { remove_marker(); return; }
    std::string env;
    if (notice->cause == SuspendCause::Injected && !(get_env("JAGE_RUN_STATE", env) && env == "1")) return;
    Marker& m = marker();
    const std::lock_guard lock(m.mutex);
    read_marker_locked(m);
    core::json::Object o;
    o.emplace_back("format", core::json::Value("jage-run-state"));
    o.emplace_back("version", core::json::Value(static_cast<std::int64_t>(1)));
    o.emplace_back("cause", core::json::Value(cause_name(notice->cause)));
    o.emplace_back("serial", core::json::Value(static_cast<std::int64_t>(notice->serial)));
    o.emplace_back("suspended_unix", core::json::Value(wall_ns() / std::int64_t{1'000'000'000}));
    o.emplace_back("saved", core::json::Value(saved));
    const std::string path = marker_path();
    (void)create_directories(parent_path(path));
    if (write_text(path, core::json::write_line(core::json::Value(std::move(o))))) m.written = true;
    else core::emit(core::Severity::Warning, "platform", "the run state file " + path + " could not be written");
}

void inject_suspend(std::int64_t slept_ns) {
    suspend(SuspendCause::Injected, 0, true);
    Suspension& s = suspension();
    {
        const std::lock_guard lock(s.mutex);
        if (!s.state.suspended || s.state.cause != SuspendCause::Injected || s.resume_pending) return;
        s.resume_slept = slept_ns > 0 ? slept_ns : 0;
        s.resume_counted = 0;  // no clock counted it
        s.resume_pending = true;
        s.work.store(true, std::memory_order_release);
    }
    wake_events();
}

namespace backend {

void notify_suspending(SuspendCause cause, std::int64_t budget_ns) noexcept { suspend(cause, budget_ns, false); }

void notify_resumed() noexcept {
    Suspension& s = suspension();
    {
        const std::lock_guard lock(s.mutex);
        // without a suspension the clock floor of the next drain decides
        if (s.state.suspended && !s.resume_pending) {
            measure_resume_locked(s);
            s.work.store(true, std::memory_order_release);
        }
    }
    wake_events();
}

void set_sleep_clocks(std::int64_t (*continuous)() noexcept, std::int64_t (*awake)() noexcept) noexcept {
    g_continuous.store(continuous, std::memory_order_relaxed);
    g_awake.store(awake, std::memory_order_relaxed);
    suspension().seeded.store(false, std::memory_order_relaxed);
}

void set_monotonic_counts_sleep(int counts) noexcept { g_counts_sleep.store(counts < 0 ? -1 : counts != 0 ? 1 : 0, std::memory_order_relaxed); }

}  // namespace backend

void detail::suspend_drain() noexcept {
    Suspension& s = suspension();
    s.poller.store(std::this_thread::get_id(), std::memory_order_relaxed);
    if (s.work.load(std::memory_order_acquire)) serve(s);
    if (s.suspended.load(std::memory_order_acquire)) {
        bool ended = false;
        {
            const std::lock_guard lock(s.mutex);
            ended = end_unended_locked(s);
        }
        if (ended) {
            core::emit(core::Severity::Warning, "platform", "a system sleep was announced and no wake came within 10 s awake: the suspension ends here");
            serve(s);
        }
        return;
    }
    const std::int64_t total = sleep_total();
    const std::int64_t gap = total - s.sleep_seen;
    s.sleep_seen = total;
    if (!s.seeded.load(std::memory_order_relaxed)) {
        s.seeded.store(true, std::memory_order_relaxed);
        static std::atomic<bool> told{false};
        if (!clocks_real() && !told.exchange(true)) core::emit(core::Severity::Warning, "platform", "the system gives no sleep clocks: a sleep nobody announces reports no Resumed");
        return;
    }
    if (gap < kFloorNs) return;
    const std::int64_t counted = monotonic_counts_sleep() ? gap : 0;
    {
        const std::lock_guard lock(s.mutex);
        ++s.state.unannounced;
        ++s.state.resumes;
        s.state.last_slept_ns = gap;
        s.state.last_counted_ns = counted;
    }
    g_counted_total.fetch_add(counted, std::memory_order_relaxed);
    core::emit(core::Severity::Info, "platform", "resumed after " + seconds_text(gap) + " s of sleep nobody announced");
    queue_resumed(gap);
}

}  // namespace jage::platform
