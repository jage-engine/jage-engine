#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace t = jage::test;

namespace {

// A machine whose clock moves only when the helper sleeps and whose load follows a script, one reading per call, the last one repeating.
struct FakeMachine {
    std::int64_t now = 0;
    std::int64_t slept = 0;
    int sleeps = 0;
    std::vector<double> loads;
    std::size_t next = 0;
    std::vector<std::string> lines;

    t::TimingEnvironment environment(bool asserted = true, unsigned cpus = 10) {
        t::TimingEnvironment env;
        env.asserted = asserted;
        env.cpus = cpus;
        env.load = [this] {
            const double v = loads.empty() ? 0.0 : loads[next < loads.size() ? next : loads.size() - 1];
            ++next;
            return v;
        };
        env.now_ns = [this] { return now; };
        env.sleep_ns = [this](std::int64_t ns) { now += ns; slept += ns; ++sleeps; };
        env.print = [this](std::string_view line) { lines.emplace_back(line); };
        return env;
    }

    [[nodiscard]] bool printed(const std::string& part) const {
        for (const std::string& l : lines)
            if (l.find(part) != std::string::npos) return true;
        return false;
    }
};

// The measurements of a case, in order; the callable counts its runs.
struct Script {
    std::vector<double> values;
    int runs = 0;
    t::TimingMeasure operator()() {
        const double v = values[static_cast<std::size_t>(runs) < values.size() ? static_cast<std::size_t>(runs) : values.size() - 1];
        ++runs;
        return {v <= 500.0, std::to_string(v) + " us"};
    }
};


}  // namespace

JAGE_TEST(timing, a_bound_that_holds_is_measured_once_and_printed_with_the_load) {
    FakeMachine m;
    m.loads = {3.5};
    Script s{{312.0}};
    const t::TimingVerdict v = t::judge_timing(m.environment(), "water.debris", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && v.held_first && !v.remeasured);
    JAGE_CHECK(s.runs == 1 && m.sleeps == 0);
    JAGE_CHECK(m.lines.size() == 1 && m.printed("water.debris") && m.printed("312") && m.printed("at most 500 us") && m.printed("load 3.50 on 10 cpus") && m.printed("held"));
}

JAGE_TEST(timing, a_miss_waits_until_the_load_is_calm_and_the_second_measurement_decides) {
    FakeMachine m;
    m.loads = {38.0, 38.0, 38.0, 9.0, 9.0, 9.0, 9.0, 9.0, 9.0};
    Script s{{501.5, 480.0}};
    const t::TimingVerdict v = t::judge_timing(m.environment(), "water.debris", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && !v.held_first && v.held_second && v.remeasured && v.calm);
    JAGE_CHECK(s.runs == 2);
    JAGE_CHECK(m.slept > 0 && m.slept <= m.environment().calm_wait_ns && v.waited_ns == m.slept);
    JAGE_CHECK(m.printed("501.5") && m.printed("480") && m.printed("load 38.00 on 10 cpus") && m.printed("calm at load 9.00") && m.printed("held"));
}

JAGE_TEST(timing, a_bound_missed_twice_fails_and_both_figures_are_printed) {
    FakeMachine m;
    m.loads = {2.0};
    Script s{{600.0, 700.0}};
    const t::TimingVerdict v = t::judge_timing(m.environment(), "audio.weather", "at most 500 us", std::ref(s));
    JAGE_CHECK(v.failed && !v.held_first && !v.held_second && v.remeasured);
    JAGE_CHECK(s.runs == 2 && m.printed("600") && m.printed("700") && m.printed("over the bound again"));
}

JAGE_TEST(timing, a_machine_that_never_calms_is_waited_for_a_bounded_time_and_measured_anyway) {
    FakeMachine m;
    m.loads = {40.0};
    Script s{{501.0, 502.0}};
    t::TimingEnvironment env = m.environment();
    const t::TimingVerdict v = t::judge_timing(env, "audio.devices", "at most 500 us", std::ref(s));
    JAGE_CHECK(v.failed && !v.calm && s.runs == 2);
    JAGE_CHECK(m.slept >= env.calm_wait_ns && m.slept <= env.calm_wait_ns + env.poll_ns);
    JAGE_CHECK(m.printed("not calm at load 40.00"));
}

JAGE_TEST(timing, one_calm_reading_between_busy_ones_is_not_calm) {
    FakeMachine m;
    m.loads = {40.0, 40.0, 5.0, 40.0, 5.0, 5.0, 5.0, 5.0, 5.0, 5.0};  // one calm reading between two busy ones does not count
    Script s{{501.0, 400.0}};
    t::TimingEnvironment env = m.environment();
    const t::TimingVerdict v = t::judge_timing(env, "x", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && v.calm);
    JAGE_CHECK(v.waited_ns >= env.calm_hold_ns + 2 * env.poll_ns);
}

JAGE_TEST(timing, without_timing_asserts_a_miss_is_reported_and_never_fails_or_waits) {
    FakeMachine m;
    m.loads = {40.0};
    Script s{{900.0}};
    const t::TimingVerdict v = t::judge_timing(m.environment(false), "net.bench", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && !v.held_first && !v.remeasured);
    JAGE_CHECK(s.runs == 1 && m.sleeps == 0 && m.printed("900") && m.printed("reported only (JAGE_TIMING_ASSERT=0)"));
}

JAGE_TEST(timing, a_miss_that_is_only_reported_fails_no_check_around_the_checking_forms) {
    FakeMachine m;
    m.loads = {40.0};
    int runs = 0;
    JAGE_CHECK(t::timing_bound(m.environment(false), "helper.reported", t::Bound::Below, 16.0, "ms", [&] { ++runs; return 31.75; }));
    JAGE_CHECK(t::timing_holds(m.environment(false), "helper.reported", "never over", [&] { ++runs; return t::TimingMeasure{false, "over"}; }));
    JAGE_CHECK(runs == 2 && m.sleeps == 0 && m.printed("31.75 ms (below 16 ms") && m.printed("reported only (JAGE_TIMING_ASSERT=0)"));
}

JAGE_TEST(timing, a_platform_without_a_load_figure_settles_a_fixed_time_before_measuring_again) {
    FakeMachine m;
    m.loads = {-1.0};
    Script s{{900.0, 100.0}};
    t::TimingEnvironment env = m.environment();
    const t::TimingVerdict v = t::judge_timing(env, "x", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && v.held_second && !v.calm && m.slept == env.settle_ns && m.sleeps == 1);
    JAGE_CHECK(m.printed("load unknown"));
}

JAGE_TEST(timing, bounds_are_judged_by_their_kind) {
    JAGE_CHECK(t::bound_holds(t::Bound::AtMost, 500, 500) && !t::bound_holds(t::Bound::Below, 500, 500));
    JAGE_CHECK(t::bound_holds(t::Bound::AtLeast, 20, 20) && !t::bound_holds(t::Bound::Above, 20, 20));
    JAGE_CHECK(t::bound_holds(t::Bound::Above, 21, 20) && !t::bound_holds(t::Bound::AtMost, 500.5, 500));
    JAGE_CHECK(t::bound_text(t::Bound::AtMost, 500, "us") == "at most 500 us" && t::bound_text(t::Bound::Above, 20, "MB/s") == "above 20 MB/s");
    JAGE_CHECK(t::bound_text(t::Bound::Below, 0.75, "") == "below 0.75");
}

JAGE_TEST(timing, the_checking_forms_hold_on_a_figure_far_inside_its_bound) {
    int runs = 0;
    JAGE_CHECK(t::timing_bound("helper.scalar", t::Bound::Below, 1e9, "ns", [&] { ++runs; return 1.0; }));
    JAGE_CHECK(t::timing_holds("helper.compound", "never over", [&] { ++runs; return t::TimingMeasure{true, "fine"}; }));
    JAGE_CHECK(t::hang_guard("helper.guard", 1.0, 1e9, "ns"));
    JAGE_CHECK(runs == 2);
}

// The load beside the figures is the one at hand: a bound that holds never waits for a load figure.
JAGE_TEST(timing, a_held_bound_prints_the_load_at_hand_and_never_asks_the_deciding_reader) {
    FakeMachine m;
    m.loads = {3.5};
    t::TimingEnvironment env = m.environment();
    env.report_load = [] { return 2.0; };
    Script s{{312.0}};
    const t::TimingVerdict v = t::judge_timing(env, "audio.clip_blob", "at most 500 us", std::ref(s));
    JAGE_CHECK(!v.failed && v.held_first && m.next == 0);
    JAGE_CHECK(m.printed("load 2.00 on 10 cpus") && !m.printed("load 3.50"));
}

// The first guard of a process prints the load without waiting for one (Windows' sampler takes its first sample 250 ms after the first ask).
JAGE_TEST(timing, a_first_hang_guard_in_a_process_returns_within_milliseconds) {
    const std::int64_t begin = jage::platform::monotonic_ns();
    JAGE_CHECK(t::hang_guard("helper.first_guard", 1.0, 1e9, "ns"));
    const double took_ms = static_cast<double>(jage::platform::monotonic_ns() - begin) / 1e6;
    t::hang_guard("the first hang_guard call", took_ms, 150.0, "ms");
}

JAGE_TEST(timing, every_platform_reports_a_system_load) {
    const double load = t::load_average_1min();
    JAGE_CHECK(load >= 0.0);
}

JAGE_TEST(timing, the_waits_of_all_misses_of_one_process_stop_at_its_cap) {
    FakeMachine m;
    m.loads = {40.0};
    std::atomic<std::int64_t> waited{0};
    t::TimingEnvironment env = m.environment();
    env.process_waited_ns = &waited;
    env.process_wait_cap_ns = 50'000'000'000;  // 20 s, 20 s, then the 10 s that are left
    for (int miss = 0; miss < 3; ++miss) {
        Script s{{900.0, 900.0}};
        const t::TimingVerdict v = t::judge_timing(env, "x", "at most 500 us", std::ref(s));
        JAGE_CHECK(v.failed && s.runs == 2 && !v.capped);
    }
    JAGE_CHECK(waited.load() == 50'000'000'000 && m.slept >= 50'000'000'000 && m.slept <= 50'000'000'000 + 3 * env.poll_ns);
    const std::int64_t slept = m.slept;
    Script spent{{900.0, 100.0}};
    const t::TimingVerdict v = t::judge_timing(env, "x", "at most 500 us", std::ref(spent));
    JAGE_CHECK(!v.failed && v.capped && v.remeasured && v.held_second && spent.runs == 2 && m.slept == slept);
    JAGE_CHECK(m.printed("has waited its 50.0 s for a calm machine: measuring again at once"));
}

// A wait's deadline is open until its seconds have passed and closed after them.
JAGE_TEST(timing, a_hang_deadline_is_open_for_its_seconds_and_closed_after) {
    const jage::test::HangDeadline long_wait;
    const jage::test::HangDeadline spent(0.0);
    const jage::test::HangDeadline past(-1.0);
    JAGE_CHECK(long_wait.open());
    JAGE_CHECK(!spent.open());
    JAGE_CHECK(!past.open());
}

// jage timing-calm, which a script's bound runs before its second run, is this wait and prints this line
JAGE_TEST(timing, the_wait_before_a_second_run_is_one_function_and_names_its_wait) {
    FakeMachine m;
    m.loads = {-1.0};
    const t::TimingEnvironment env = m.environment();
    const jage::core::CalmWait none = jage::core::wait_for_calm(env, env.calm_wait_ns);
    JAGE_CHECK(!none.calm && none.waited_ns == env.settle_ns && m.slept == env.settle_ns);
    JAGE_CHECK(jage::core::calm_wait_text(env, none) == "waited 1.0 s, not calm at load unknown");
    t::TimingEnvironment without = m.environment();
    without.load_available = false;
    JAGE_CHECK(jage::core::calm_wait_text(without, none) == "waited 1.0 s, not calm at load not available");
    FakeMachine busy;
    busy.loads = {38.0, 38.0, 9.0};
    const t::TimingEnvironment busy_env = busy.environment();
    const jage::core::CalmWait calm = jage::core::wait_for_calm(busy_env, busy_env.calm_wait_ns);
    JAGE_CHECK(calm.calm && calm.waited_ns >= busy_env.calm_hold_ns);
    JAGE_CHECK(jage::core::calm_wait_text(busy_env, calm).find("calm at load 9.00 on 10 cpus") != std::string::npos);
}

// Windows' load figure rises above the cpus while three busy threads per cpu run and falls below them after.
JAGE_TEST(timing, busy_threads_raise_the_load_above_the_cpus_hold_a_calm_wait_and_it_falls_after) {
#if defined(_WIN32)
    const jage::core::TimingEnvironment env = t::machine_timing();
    const unsigned cpus = env.cpus;
    const double before = jage::core::load_average_1min();
    JAGE_CHECK(before >= 0.0);
    std::atomic<bool> stop{false};
    std::vector<t::Thread> busy;
    for (unsigned i = 0; i < 3 * cpus; ++i)
        busy.emplace_back([&stop] {
            volatile std::uint64_t spin = 0;
            while (!stop.load(std::memory_order_relaxed)) spin = spin + 1;
        });
    double loaded = 0.0, averaged = 0.0, peak = 0.0;
    const std::int64_t rise_begin = jage::platform::monotonic_ns();
    for (t::HangDeadline deadline(45.0); deadline.open() && averaged <= cpus;) {
        jage::platform::sleep_ns(250'000'000);
        loaded = jage::core::load_now();
        averaged = jage::core::load_average_1min();
        peak = loaded > peak ? loaded : peak;
    }
    const double rise_s = static_cast<double>(jage::platform::monotonic_ns() - rise_begin) / 1e9;
    const jage::core::CalmWait held = jage::core::wait_for_calm(env, 3'000'000'000);
    stop.store(true);
    for (t::Thread& b : busy) b.join();
    double calm = peak;
    for (t::HangDeadline deadline(10.0); deadline.open() && calm >= peak / 2;) {
        jage::platform::sleep_ns(250'000'000);
        calm = jage::core::load_now();
    }
    std::printf("    load on %u cpus: %.2f a minute before; with %u busy threads the minute figure passed the cpus after %.1f s (%.2f, sample %.2f)\n", cpus, before, 3 * cpus, rise_s, averaged, loaded);
    std::printf("    a wait for calm of at most 3 s under them: %s; the sample after them %.2f (peak %.2f)\n", jage::core::calm_wait_text(env, held).c_str(), calm, peak);
    JAGE_CHECK(loaded > cpus);
    JAGE_CHECK(averaged > cpus);
    JAGE_CHECK(!held.calm);
    JAGE_CHECK(held.waited_ns >= 3'000'000'000);
    JAGE_CHECK(calm < peak / 2);
#else
    std::printf("    the kernel's 1-minute load (getloadavg): %.2f\n", jage::core::load_average_1min());
#endif
}
