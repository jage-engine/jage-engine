#include "late_input.hpp"
#include "jage/test/test.hpp"

namespace {
namespace d = jage::player::detail;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t period = 16 * ms;

struct Display {
    d::InputPacer pacer;
    std::int64_t tick = 0;
    std::uint64_t id = 0;

    Display() { pacer.configure(period); }
    void show(std::int64_t cpu, std::int64_t gpu, int ticks = 1) {
        pacer.work(cpu, gpu, tick + cpu, 0);
        tick += ticks * period;
        pacer.displayed(++id, tick);
    }
    void warm() {
        for (int i = 0; i < 24; ++i) show(3 * ms, 4 * ms);
    }
};
}

JAGE_TEST(late_input, the_clock_sleeps_once_before_input_and_counts_the_actual_sleep) {
    Display screen;
    screen.warm();
    int sleeps = 0;
    auto now = screen.tick + ms;
    const auto plan = screen.pacer.read([&] { return now; }, [&](std::int64_t ns) { ++sleeps; now += ns + 100; }, true);
    JAGE_CHECK(sleeps == 1 && plan.forecast_ns == 7 * ms);
    JAGE_CHECK(plan.wait_ns == 7 * ms + 100 && plan.input_ns == screen.tick + 8 * ms + 100);
    JAGE_CHECK(plan.target_ns == screen.tick + period);
    JAGE_CHECK(plan.target_ns - plan.input_ns < period - 5 * ms);
    const auto next = screen.pacer.plan(now + ms, true);
    JAGE_CHECK(next.target_ns == plan.target_ns + period && next.wait_ns < period);
}

JAGE_TEST(late_input, doubling_the_work_loses_one_picture_and_cancels_the_next_sleep) {
    Display screen;
    screen.warm();
    int late = 0;
    for (int i = 0; i < 60; ++i) {
        const auto plan = screen.pacer.plan(screen.tick, true);
        if (i == 0) JAGE_CHECK(plan.wait_ns == 8 * ms);
        if (i == 1) JAGE_CHECK(plan.wait_ns == 0);
        if (i == 59) JAGE_CHECK(plan.wait_ns == ms);
        const auto submit = screen.tick + plan.wait_ns + 6 * ms;
        const bool missed = submit + 8 * ms > screen.tick + period;
        late += missed ? 1 : 0;
        // The card's times arrive two frames behind the processor's.
        screen.pacer.work(6 * ms, (i < 2 ? 4 : 8) * ms, submit, plan.target_ns);
        screen.tick += missed ? 2 * period : period;
        screen.pacer.displayed(++screen.id, screen.tick);
    }
    JAGE_CHECK(late == 1);
}

JAGE_TEST(late_input, an_overrun_backs_off_before_the_display_reports_it) {
    Display screen;
    screen.warm();
    const auto plan = screen.pacer.plan(screen.tick, true);
    screen.pacer.work(6 * ms, 4 * ms, screen.tick + 14 * ms, plan.target_ns);
    JAGE_CHECK(screen.pacer.plan(screen.tick + period, true).wait_ns == 0);
}

JAGE_TEST(late_input, main_work_can_cancel_a_sleep_while_the_render_thread_is_still_recording) {
    Display screen;
    screen.warm();
    const auto plan = screen.pacer.read([&] { return screen.tick; }, [&](std::int64_t ns) { screen.tick += ns; }, true);
    screen.pacer.main_work(plan, 6 * ms);
    JAGE_CHECK(screen.pacer.plan(screen.tick + 6 * ms, true).wait_ns == 0);
}

JAGE_TEST(late_input, the_drawable_wait_is_neither_work_nor_a_missed_picture) {
    d::InputHistory history;
    std::array<d::InputPicture, 2> queued{};
    for (int i = 1; i <= 24; ++i) {
        const auto start = i * period;
        auto& shown = queued[static_cast<std::size_t>(i % 2)];
        if (shown) shown->shown.store(start);
        auto frame = history.begin(period, 1, 0);
        frame->plan = history.pacer.plan(start, true);
        if (i > 16) JAGE_CHECK(frame->plan.wait_ns == 8 * ms);
        frame->plan.input_ns = start + frame->plan.wait_ns;
        frame->stalls_ns = 4 * ms;
        frame->submit(frame->plan.input_ns + 7 * ms, 4 * ms);
        shown = frame;
    }
}

JAGE_TEST(late_input, no_budget_or_no_card_sample_means_no_sleep) {
    for (const int gpu : {0, 12, 16}) {
        Display screen;
        for (int i = 0; i < 20; ++i) screen.show(3 * ms, gpu * ms);
        int sleeps = 0;
        const auto plan = screen.pacer.read([&] { return screen.tick; }, [&](std::int64_t) { ++sleeps; }, true);
        JAGE_CHECK(sleeps == 0 && plan.wait_ns == 0);
    }
    Display screen;
    screen.warm();
    JAGE_CHECK(screen.pacer.plan(screen.tick + 9 * ms, true).wait_ns == 0);
    JAGE_CHECK(screen.pacer.plan(screen.tick + 5 * period, true).wait_ns == 0);
}

JAGE_TEST(late_input, off_measures_the_same_work_and_a_rate_or_scene_change_restarts_cold) {
    Display screen;
    screen.warm();
    const auto off = screen.pacer.plan(screen.tick, false);
    JAGE_CHECK(off.wait_ns == 0 && off.forecast_ns == 7 * ms);
    screen.pacer.configure(period / 2);
    JAGE_CHECK(screen.pacer.plan(screen.tick, true).forecast_ns == 0);
    screen.pacer.configure(period);
    screen.warm();
    JAGE_CHECK(screen.pacer.plan(screen.tick, true).wait_ns > 0);
    screen.pacer.configure(0);
    screen.pacer.configure(period);
    JAGE_CHECK(screen.pacer.plan(screen.tick, true).wait_ns == 0);
}

JAGE_TEST(late_input, a_small_budget_saves_at_least_half_the_spare_time_without_a_miss) {
    Display screen;
    for (int i = 0; i < 24; ++i) screen.show(5 * ms, 7 * ms);
    for (int i = 0; i < 20; ++i) {
        const auto plan = screen.pacer.plan(screen.tick, true);
        JAGE_CHECK(plan.wait_ns >= 2 * ms && plan.wait_ns + 12 * ms < period);
        screen.show(5 * ms, 7 * ms);
    }
}

JAGE_TEST(late_input, a_varying_refresh_never_locks_to_a_nominal_rate) {
    Display screen;
    for (int i = 0; i < 48; ++i) {
        screen.tick += i % 2 == 0 ? 2 * ms : -2 * ms;
        screen.show(3 * ms, 4 * ms);
        JAGE_CHECK(screen.pacer.plan(screen.tick, true).wait_ns == 0);
    }
}

JAGE_TEST(late_input, old_submissions_and_delayed_card_samples_cannot_warm_a_new_scene) {
    d::InputHistory history;
    d::InputPicture old;
    for (int i = 0; i < 24; ++i) {
        old = history.begin(period, 1, 2);
        old->plan.input_ns = period * i;
        old->stalls_ns = 5 * ms;
        old->submit(period * i + 8 * ms, 4 * ms);
        old->shown.store(period * (i + 1));
    }
    (void)history.begin(period, 1, 2);
    JAGE_CHECK(history.pacer.plan(24 * period, true).wait_ns == 8 * ms);
    history.clear();
    old->shown.store(25 * period);
    for (int i = 0; i < 18; ++i) {
        auto current = history.begin(period, 1, 2);
        current->plan.input_ns = (25 + i) * period;
        JAGE_CHECK(history.pacer.plan(current->plan.input_ns, true).wait_ns == 0);
        current->submit(current->plan.input_ns + ms, i < 2 ? 15 * ms : 2 * ms);
        current->shown.store(current->plan.input_ns + period);
    }
    (void)history.begin(period, 1, 2);
    JAGE_CHECK(history.pacer.plan(43 * period, true).wait_ns == 12 * ms);
}

JAGE_TEST(late_input, the_csv_matches_a_late_display_answer_to_its_own_input) {
    auto picture = std::make_shared<d::InputFrame>();
    picture->plan = {50, 100, 25, 12};
    picture->refresh_ns = 60;
    picture->submit(70, 5);
    const std::vector<d::PresentRow> rows{{50, 71, picture}, {110, 125, {}}};
    picture->shown.store(100);
    JAGE_CHECK(d::present_times_csv(rows) ==
               "input_ns,present_ns,wait_ns,forecast_ns,display_ns,cpu_ns,gpu_ns,refresh_ns\n50,71,12,25,100,20,5,60\n110,125,0,0,0,0,0,0\n");
}

JAGE_TEST(late_input, only_live_input_in_the_games_own_window_can_wait) {
    jage::player::Options run;
    JAGE_CHECK(d::live_input(run));
    run.window = false;
    JAGE_CHECK(!d::live_input(run));
    run.window = true;
    run.fixed_hz = 60;
    JAGE_CHECK(!d::live_input(run));
    run.fixed_hz = 0;
    run.input = "steps.json";
    JAGE_CHECK(!d::live_input(run));
    run.input.clear();
    run.ar_replay = "session";
    JAGE_CHECK(!d::live_input(run));
    run.ar_replay.clear();
    run.server = true;
    JAGE_CHECK(!d::live_input(run));
    run.server = false;
    run.headless = true;
    JAGE_CHECK(!d::live_input(run));
}
