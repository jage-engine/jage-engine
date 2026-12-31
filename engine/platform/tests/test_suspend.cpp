#include <atomic>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "alloc_hook.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace p = jage::platform;

std::atomic<std::int64_t> g_continuous{1'000'000'000'000LL}, g_awake{1'000'000'000'000LL};
std::int64_t fake_continuous() noexcept { return g_continuous.load(); }
std::int64_t fake_awake() noexcept { return g_awake.load(); }
void awake_for(std::int64_t ns) { g_continuous += ns; g_awake += ns; }
void asleep_for(std::int64_t ns) { g_continuous += ns; }

struct FakeClocks {
    FakeClocks() { p::backend::set_sleep_clocks(&fake_continuous, &fake_awake); }
    ~FakeClocks() { p::backend::set_sleep_clocks(nullptr, nullptr); }
    FakeClocks(const FakeClocks&) = delete;
    FakeClocks& operator=(const FakeClocks&) = delete;
};

struct Trace {
    std::atomic<int> calls{0};
    std::thread::id thread;
    p::SuspendNotice notice;
    bool suspended_inside = false;
    std::int64_t sleep_ns = 0, started_ns = 0, ended_ns = 0;
};

void record(const p::SuspendNotice& n, void* user) {
    Trace& t = *static_cast<Trace*>(user);
    t.thread = std::this_thread::get_id();
    t.notice = n;
    t.suspended_inside = p::suspend_state().suspended;
    t.started_ns = p::monotonic_ns();
    if (t.sleep_ns > 0) p::sleep_ns(t.sleep_ns);
    t.ended_ns = p::monotonic_ns();
    t.calls.fetch_add(1);
}

struct Handler {
    explicit Handler(Trace& t) { p::set_suspend_handler(&record, &t); }
    ~Handler() { p::set_suspend_handler(nullptr, nullptr); }
    Handler(const Handler&) = delete;
    Handler& operator=(const Handler&) = delete;
};

std::vector<p::EventType> types(const std::vector<p::Event>& events) {
    std::vector<p::EventType> out;
    for (const p::Event& e : events)
        if (e.type == p::EventType::Suspending || e.type == p::EventType::Resumed) out.push_back(e.type);
    return out;
}

const p::Event* find(const std::vector<p::Event>& events, p::EventType type) {
    for (const p::Event& e : events) if (e.type == type) return &e;
    return nullptr;
}

using T = p::EventType;
}  // namespace

JAGE_TEST(suspend, an_injected_suspend_runs_the_handler_once_and_reports_suspending_then_resumed_with_the_time_slept) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    Trace t;
    const Handler h(t);
    const p::SuspendState before = p::suspend_state();
    const std::int64_t realtime = p::realtime_since_startup_ns();
    p::inject_suspend(30'000'000'000LL);
    JAGE_CHECK(t.calls == 1 && t.notice.cause == p::SuspendCause::Injected && t.notice.serial == before.suspends + 1 && t.notice.budget_ns == 0);
    JAGE_CHECK(t.suspended_inside && p::suspend_state().suspended && t.thread == std::this_thread::get_id());
    (void)p::poll_events(events);
    JAGE_CHECK((types(events) == std::vector<T>{T::Suspending, T::Resumed}));
    const p::Event* resumed = find(events, T::Resumed);
    JAGE_CHECK(resumed != nullptr && resumed->slept_ns == 30'000'000'000LL);
    const p::SuspendState after = p::suspend_state();
    JAGE_CHECK(!after.suspended && after.suspends == before.suspends + 1 && after.resumes == before.resumes + 1 && after.unannounced == before.unannounced);
    JAGE_CHECK(after.last_slept_ns == 30'000'000'000LL && after.last_counted_ns == 0 && after.cause == p::SuspendCause::Injected);
    // the fake moved no clock: the run time since startup goes on from where it was
    JAGE_CHECK(p::realtime_since_startup_ns() >= realtime);
    (void)p::poll_events(events);
    JAGE_CHECK(types(events).empty() && t.calls == 1);
}

JAGE_TEST(suspend, a_notice_from_another_thread_runs_the_handler_on_the_polling_thread_before_the_notifier_returns) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    Trace t;
    t.sleep_ns = 50'000'000;
    const Handler h(t);
    std::atomic<bool> returned{false};
    std::atomic<std::int64_t> returned_ns{0};
    std::thread notifier([&] {
        p::backend::notify_suspending(p::SuspendCause::SystemSleep, 5'000'000'000LL);
        returned_ns = p::monotonic_ns();
        returned = true;
    });
    const std::int64_t deadline = p::monotonic_ns() + 5'000'000'000LL;
    std::vector<T> seen;
    while (t.calls == 0 && p::monotonic_ns() < deadline) {
        p::wait_events(0.1);
        (void)p::poll_events(events);
        for (const T e : types(events)) seen.push_back(e);
    }
    notifier.join();
    JAGE_CHECK(t.calls == 1 && t.thread == std::this_thread::get_id() && t.notice.cause == p::SuspendCause::SystemSleep && t.notice.budget_ns == 5'000'000'000LL);
    JAGE_CHECK(returned && returned_ns >= t.ended_ns);
    JAGE_CHECK((seen == std::vector<T>{T::Suspending}) && p::suspend_state().suspended);
    p::backend::notify_resumed();
    (void)p::poll_events(events);
    JAGE_CHECK((types(events) == std::vector<T>{T::Resumed}) && !p::suspend_state().suspended);
}

JAGE_TEST(suspend, a_notifier_returns_at_its_budget_while_the_handler_still_runs) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    Trace t;
    t.sleep_ns = 600'000'000;
    const Handler h(t);
    std::atomic<std::int64_t> called_ns{0}, returned_ns{0};
    std::thread notifier([&] {
        called_ns = p::monotonic_ns();
        p::backend::notify_suspending(p::SuspendCause::SystemSleep, 100'000'000);
        returned_ns = p::monotonic_ns();
    });
    const std::int64_t deadline = p::monotonic_ns() + 5'000'000'000LL;
    while (t.calls == 0 && p::monotonic_ns() < deadline) {
        p::wait_events(0.1);
        (void)p::poll_events(events);
    }
    notifier.join();
    JAGE_CHECK(t.calls == 1 && returned_ns != 0);
    JAGE_CHECK(returned_ns - called_ns >= 100'000'000 && returned_ns < t.ended_ns);
    p::backend::notify_resumed();
    (void)p::poll_events(events);
    JAGE_CHECK(!p::suspend_state().suspended);
}

JAGE_TEST(suspend, a_sleep_nobody_announced_is_reported_by_the_clocks_and_a_poll_without_one_allocates_nothing) {
    const FakeClocks clocks;
    std::vector<p::Event> events;
    events.reserve(64);
    (void)p::backend::drain_events(events);
    const p::SuspendState before = p::suspend_state();
    awake_for(16'000'000);
    asleep_for(200'000'000);
    (void)p::backend::drain_events(events);
    JAGE_CHECK(types(events).empty());
    // what monotonic_ns counted of it follows the platform's answer, here set both ways
    p::backend::set_monotonic_counts_sleep(1);
    asleep_for(2'000'000'000LL);
    (void)p::backend::drain_events(events);
    const p::Event* resumed = find(events, T::Resumed);
    JAGE_CHECK((types(events) == std::vector<T>{T::Resumed}) && resumed != nullptr && resumed->slept_ns == 2'000'000'000LL);
    JAGE_CHECK(p::suspend_state().last_counted_ns == 2'000'000'000LL);
    p::backend::set_monotonic_counts_sleep(0);
    asleep_for(1'000'000'000LL);
    (void)p::backend::drain_events(events);
    JAGE_CHECK(find(events, T::Resumed) != nullptr && p::suspend_state().last_counted_ns == 0 && !p::monotonic_counts_sleep());
    p::backend::set_monotonic_counts_sleep(-1);
    const p::SuspendState after = p::suspend_state();
    JAGE_CHECK(after.unannounced == before.unannounced + 2 && after.resumes == before.resumes + 2 && after.suspends == before.suspends && !after.suspended);
    const std::size_t capacity = events.capacity();
    jage::platform::alloc_hook::count = 0;
    jage::platform::alloc_hook::watch = true;
    for (int i = 0; i < 10'000; ++i) {
        awake_for(1'000'000);
        (void)p::backend::drain_events(events);
    }
    jage::platform::alloc_hook::watch = false;
    if (jage::platform::alloc_hook::counts()) JAGE_CHECK(jage::platform::alloc_hook::count == 0);
    JAGE_CHECK(events.capacity() == capacity && p::suspend_state().resumes == after.resumes);
}

JAGE_TEST(suspend, an_announced_sleep_is_not_reported_again_by_the_clocks) {
    const FakeClocks clocks;
    std::vector<p::Event> events;
    (void)p::backend::drain_events(events);
    const p::SuspendState before = p::suspend_state();
    p::backend::notify_suspending(p::SuspendCause::SystemSleep, 0);
    asleep_for(5'000'000'000LL);
    p::backend::notify_resumed();
    (void)p::backend::drain_events(events);
    const p::Event* resumed = find(events, T::Resumed);
    JAGE_CHECK((types(events) == std::vector<T>{T::Suspending, T::Resumed}) && resumed != nullptr && resumed->slept_ns == 5'000'000'000LL);
    awake_for(16'000'000);
    (void)p::backend::drain_events(events);
    JAGE_CHECK(types(events).empty());
    const p::SuspendState after = p::suspend_state();
    JAGE_CHECK(after.unannounced == before.unannounced && after.resumes == before.resumes + 1 && after.suspends == before.suspends + 1);
}

JAGE_TEST(suspend, a_suspension_nobody_ends_is_ended_after_ten_seconds_awake) {
    const FakeClocks clocks;
    std::vector<p::Event> events;
    (void)p::backend::drain_events(events);
    p::backend::notify_suspending(p::SuspendCause::SystemSleep, 0);
    (void)p::backend::drain_events(events);
    JAGE_CHECK((types(events) == std::vector<T>{T::Suspending}));
    asleep_for(60'000'000'000LL);
    awake_for(9'000'000'000LL);
    (void)p::backend::drain_events(events);
    JAGE_CHECK(types(events).empty() && p::suspend_state().suspended);
    awake_for(1'500'000'000LL);
    (void)p::backend::drain_events(events);
    const p::Event* resumed = find(events, T::Resumed);
    JAGE_CHECK((types(events) == std::vector<T>{T::Resumed}) && resumed != nullptr && resumed->slept_ns == 60'000'000'000LL && !p::suspend_state().suspended);
}

JAGE_TEST(suspend, suspended_implies_inactive_and_the_listeners_run_once_each_way) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    std::vector<bool> seen;
    p::backend::set_application_suspended(false);
    p::set_suspend_listener(&seen, [](bool inactive, void* user) { static_cast<std::vector<bool>*>(user)->push_back(inactive); }, &seen);
    const std::uint64_t resumes = p::application_resumes();
    p::inject_suspend(1'000'000'000LL);
    JAGE_CHECK(p::application_suspended() && (seen == std::vector<bool>{true}));
    (void)p::poll_events(events);
    JAGE_CHECK(!p::application_suspended() && (seen == std::vector<bool>{true, false}) && p::application_resumes() == resumes + 1);
    // the platform's own inactive state (Android between onStart and onResume) holds past the Resumed
    seen.clear();
    p::backend::set_application_suspended(true);
    p::inject_suspend(1'000'000'000LL);
    (void)p::poll_events(events);
    JAGE_CHECK(p::application_suspended() && (seen == std::vector<bool>{true}));
    p::backend::set_application_suspended(false);
    JAGE_CHECK(!p::application_suspended() && (seen == std::vector<bool>{true, false}));
    p::set_suspend_listener(&seen, nullptr, nullptr);
}

JAGE_TEST(suspend, keys_buttons_and_fingers_held_across_a_suspension_read_up_without_edges) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    p::inject_key(0, p::Key::A, true);
    p::inject_mouse_move(0, 10, 10);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    p::inject_touch(0, p::TouchPhase::Began, 3, 5, 5);
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::A) && p::mouse_down(p::MouseButton::Left) && p::touches().size() == 1);
    p::inject_suspend(2'000'000'000LL);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_down(p::Key::A) && !p::mouse_down(p::MouseButton::Left) && p::touches().empty());
    JAGE_CHECK(!p::key_released(p::Key::A) && !p::mouse_released(p::MouseButton::Left) && !p::key_pressed(p::Key::A));
    bool ups = false;
    for (const p::Event& e : events) ups = ups || e.type == T::KeyUp || e.type == T::MouseUp || e.type == T::TouchCancelled || e.type == T::TouchEnded;
    JAGE_CHECK(!ups);
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_released(p::Key::A) && !p::mouse_released(p::MouseButton::Left));
}

JAGE_TEST(suspend, a_run_that_ended_suspended_is_known_to_the_next_start_and_an_orderly_end_leaves_no_marker) {
    const std::string name = "jage-test-run-state-" + std::to_string(p::current_process_id());
    const std::string before = p::application_name();
#if !defined(_WIN32)
    // the user data directory under a test path: HOME on macOS, XDG_DATA_HOME on Linux; the starts below inherit both
    const jage::test::TempDir home_tmp_1("suspend-home", false);
    const std::string& home = home_tmp_1.path();
    std::string home_before, xdg_before, data_before, cache_before;
    const bool had_home = p::get_env("HOME", home_before), had_xdg = p::get_env("XDG_DATA_HOME", xdg_before);
    const bool had_data = p::get_env("JAGE_USER_DATA_DIR", data_before), had_cache = p::get_env("JAGE_USER_CACHE_DIR", cache_before);
    JAGE_CHECK(p::create_directories(home) && p::set_env("HOME", home) && p::set_env("XDG_DATA_HOME", p::join(home, "share")) &&
               p::set_env("JAGE_USER_DATA_DIR", p::join(home, "share")) && p::set_env("JAGE_USER_CACHE_DIR", p::join(home, "cache")));
#endif
    p::set_application_name(name);
    const std::string folder = p::persistent_data_path();
    const std::string file = p::join(folder, "run-state.json");
    JAGE_CHECK(p::set_env("JAGE_RUN_STATE", "1"));
    const p::SuspendNotice notice{p::SuspendCause::Injected, 0, 3, 0};
    p::set_run_state_marker(&notice, false);
    std::string text;
    jage::core::json::Value doc;
    jage::core::json::ParseError error;
    JAGE_CHECK(p::read_text(file, text) && jage::core::json::parse(text, doc, error));
    JAGE_CHECK(doc.find("format") != nullptr && doc.find("format")->as_string() == "jage-run-state" && doc.find("version")->as_int() == 1);
    JAGE_CHECK(doc.find("cause")->as_string() == "injected" && doc.find("serial")->as_int() == 3 && !doc.find("saved")->as_bool() && doc.find("suspended_unix")->as_int() > 0);
    // the next start reads it once and removes it; the start after that finds none
    const std::string exe = p::process_arguments().front();
    const std::string_view args[] = {"run-state", name};
    // a start's "<ended> <wall> <again> <left>"; a failed check says what the start reported
    const auto start = [&](const char* which, std::string_view begins, std::string_view holds) {
        p::ProcessResult r;
        const bool ran = p::run_process(p::ProgramClass::Engine, exe, args, r);
        const bool ok = ran && r.exit_code == 0 && r.stdout_text.starts_with(begins) && r.stdout_text.find(holds) != std::string::npos;
        const std::string said = std::string(which) + ": " + (ran ? "exit code " + std::to_string(r.exit_code) : std::string("no start")) + ", stdout \"" + r.stdout_text + "\", stderr \"" + r.stderr_text +
                                 "\", " + (p::exists(file) ? "a marker is there" : "no marker");
        jage::test::check(ok, said.c_str());
    };
    start("the start after a suspended end", "1 ", " 1 0");
    JAGE_CHECK(!p::exists(file));
    start("the start after that", "0 0", " 0 0");
    // a foreign file counts as absent and goes
    JAGE_CHECK(p::write_text(file, "{\"format\": \"other\"}"));
    start("a start beside a foreign file", "0 0", " 0 0");
    JAGE_CHECK(!p::exists(file));
    // the reader is strict: a key version 1 does not have makes the file foreign
    JAGE_CHECK(p::write_text(file, "{\"format\": \"jage-run-state\", \"version\": 1, \"cause\": \"background\", \"serial\": 2, \"suspended_unix\": 1793000000, \"saved\": true, \"extra\": 1}"));
    start("a start beside a marker of seven keys", "0 0", " 0 0");
    JAGE_CHECK(!p::exists(file));
    // an orderly end removes the marker this run wrote
    p::set_run_state_marker(&notice, true);
    JAGE_CHECK(p::exists(file));
    p::set_run_state_marker(nullptr, false);
    JAGE_CHECK(!p::exists(file));
    // an injected suspension writes none without JAGE_RUN_STATE
    JAGE_CHECK(p::unset_env("JAGE_RUN_STATE"));
    p::set_run_state_marker(&notice, true);
    JAGE_CHECK(!p::exists(file));
    p::set_application_name(before);
    JAGE_CHECK(p::remove_directory(folder));
#if !defined(_WIN32)
    JAGE_CHECK(folder.starts_with(home));
    JAGE_CHECK(had_home ? p::set_env("HOME", home_before) : p::unset_env("HOME"));
    JAGE_CHECK(had_xdg ? p::set_env("XDG_DATA_HOME", xdg_before) : p::unset_env("XDG_DATA_HOME"));
    JAGE_CHECK(had_data ? p::set_env("JAGE_USER_DATA_DIR", data_before) : p::unset_env("JAGE_USER_DATA_DIR"));
    JAGE_CHECK(had_cache ? p::set_env("JAGE_USER_CACHE_DIR", cache_before) : p::unset_env("JAGE_USER_CACHE_DIR"));
    (void)p::remove_directory(home);
#endif
}

JAGE_TEST(suspend, the_system_gives_both_sleep_clocks) {
#if defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32)
    JAGE_CHECK(p::sleep_clocks_available());
#endif
    // and they agree while the machine is awake; the two reads of a pair are apart by the thread's pace, which a load stretches
    jage::test::timing_bound("platform.suspend the sleep clocks drift apart while awake", jage::test::Bound::Below, 5.0, "ms over a 20 ms sleep", [] {
        const std::int64_t gap = p::continuous_ns() - p::awake_ns();
        p::sleep_ns(20'000'000);
        return static_cast<double>(p::continuous_ns() - p::awake_ns() - gap) / 1e6;
    });
}

JAGE_TEST(suspend, a_handler_that_runs_after_the_budget_carries_the_time_of_the_notice) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    Trace t;
    const Handler h(t);
    std::atomic<std::int64_t> called_ns{0}, returned_ns{0};
    std::thread notifier([&] {
        called_ns = p::monotonic_ns();
        p::backend::notify_suspending(p::SuspendCause::SystemSleep, 50'000'000);
        returned_ns = p::monotonic_ns();
    });
    // the polling thread is busy past the budget: the system would sleep now, and the handler runs after
    p::sleep_ns(300'000'000);
    notifier.join();
    JAGE_CHECK(returned_ns != 0 && t.calls == 0);
    (void)p::poll_events(events);
    JAGE_CHECK(t.calls == 1 && t.notice.began_ns >= called_ns && t.notice.began_ns < returned_ns && t.started_ns - t.notice.began_ns >= 250'000'000);
    JAGE_CHECK(p::suspend_state().began_ns == t.notice.began_ns);
    p::backend::notify_resumed();
    (void)p::poll_events(events);
    JAGE_CHECK(!p::suspend_state().suspended);
}

JAGE_TEST(suspend, a_sleep_again_before_the_resumed_was_taken_is_one_suspension_with_both_sleeps) {
    const FakeClocks clocks;
    std::vector<p::Event> events;
    (void)p::backend::drain_events(events);
    const p::SuspendState before = p::suspend_state();
    p::backend::notify_suspending(p::SuspendCause::SystemSleep, 0);
    asleep_for(4'000'000'000LL);
    p::backend::notify_resumed();
    awake_for(1'000'000);
    p::backend::notify_suspending(p::SuspendCause::SystemSleep, 0);
    asleep_for(6'000'000'000LL);
    p::backend::notify_resumed();
    (void)p::backend::drain_events(events);
    const p::Event* resumed = find(events, T::Resumed);
    JAGE_CHECK((types(events) == std::vector<T>{T::Suspending, T::Resumed}) && resumed != nullptr && resumed->slept_ns == 10'000'000'000LL);
    const p::SuspendState after = p::suspend_state();
    JAGE_CHECK(after.suspends == before.suspends + 1 && after.resumes == before.resumes + 1 && !after.suspended);
}
