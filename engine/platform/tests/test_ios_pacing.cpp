// The iOS frame pacing on a scripted display: ticks, frame work, a pool of three drawables, run on every host (manual 04, "A late frame").
#include <algorithm>
#include <cstdint>
#include <vector>

#include "ios_pacing.hpp"
#include "jage/platform/application.hpp"
#include "jage/test/test.hpp"

namespace i = jage::platform::ios;

namespace {

constexpr std::int64_t kPeriod = 16'667;  // microseconds of a 60 Hz panel

// One frame of the model: its start, its drawable, the GPU's end and the tick it went on the screen.
struct Frame {
    std::int64_t start = 0, drawable = 0, done = 0;
    std::uint64_t start_tick = 0, shown = 0;
};

struct Model {
    std::int64_t cpu = 1'000, record = 500, release = 500;  // frame thread before the drawable, render thread, the compositor's release
    std::size_t drawables = 3;
    bool queue_rule = true;
};

std::uint64_t ceil_tick(std::int64_t t) { return static_cast<std::uint64_t>((t + kPeriod - 1) / kPeriod); }

// The player's loop as the platform paces it: simulate, take a drawable, hand the frame over, wait in pace_to_display's rules.
std::vector<Frame> run(const Model& m, const std::vector<std::int64_t>& gpu) {
    std::vector<Frame> f(gpu.size());
    i::PaceState s;
    std::int64_t now = 0, gpu_free = 0;
    for (std::size_t n = 0; n < gpu.size(); ++n) {
        Frame& fr = f[n];
        fr.start = now;
        fr.start_tick = static_cast<std::uint64_t>(now / kPeriod);
        fr.drawable = now + m.cpu;
        // the frame thread blocks in nextDrawable until the drawable of the frame `drawables` back is free: its successor replaced it
        if (n >= m.drawables) fr.drawable = std::max(fr.drawable, static_cast<std::int64_t>(f[n - m.drawables + 1].shown) * kPeriod + m.release);
        fr.done = std::max(fr.drawable + m.record, gpu_free) + gpu[n];
        gpu_free = fr.done;
        fr.shown = std::max(ceil_tick(fr.done), n > 0 ? f[n - 1].shown + 1 : 0);
        s.handed = n + 1;
        now = fr.drawable;
        const std::uint64_t ticks = static_cast<std::uint64_t>(now / kPeriod);
        std::uint64_t due = i::start_tick(s, {ticks, now - static_cast<std::int64_t>(ticks) * kPeriod, kPeriod, 1});
        // presentations reach the pacer at their tick, before its own wake: the case the rule must still see
        const auto known = [&](std::uint64_t tick) {
            s.shown = 0;
            for (std::size_t k = 0; k <= n; ++k) if (f[k].shown <= tick) { s.shown = k + 1; s.shown_tick = f[k].shown; }
        };
        known(due);
        while (m.queue_rule && i::queued_behind_display(s, due)) known(++due);
        s.frame_tick = std::max(due, ticks);
        now = std::max(now, static_cast<std::int64_t>(due) * kPeriod);
    }
    return f;
}

std::vector<std::int64_t> work(std::size_t count, std::int64_t us) { return std::vector<std::int64_t>(count, us); }

}  // namespace

JAGE_TEST(ios_pacing, a_frame_on_time_waits_for_its_tick_and_a_late_one_for_the_next) {
    i::PaceState s;
    s.frame_tick = 10;
    // the frame thread is done within the period: the next frame starts on the tick after the last start
    JAGE_CHECK(i::start_tick(s, {10, 3'000'000, 16'666'667, 1}) == 11);
    // a 30 Hz rate waits two ticks
    JAGE_CHECK(i::start_tick(s, {10, 3'000'000, 16'666'667, 2}) == 12);
    // past its tick by more than a quarter period: the next frame starts on the next tick, not in the middle of the period
    JAGE_CHECK(i::start_tick(s, {11, 9'000'000, 16'666'667, 1}) == 12);
    // past its tick by a moment: the frame starts at once, on the newest tick
    JAGE_CHECK(i::start_tick(s, {11, 1'000'000, 16'666'667, 1}) == 11);
    JAGE_CHECK(i::start_tick(s, {14, 2'000'000, 16'666'667, 1}) == 14);
}

JAGE_TEST(ios_pacing, a_start_waits_while_a_finished_frame_is_queued_behind_the_display) {
    i::PaceState s;
    s.handed = 6;
    // every frame before the newest is shown, the one before it on tick 20: a start on 21 queues nothing
    s.shown = 5;
    s.shown_tick = 20;
    JAGE_CHECK(!i::queued_behind_display(s, 21));
    // that frame goes on the screen on 21 itself: a frame started on 21 would show on 23, behind two others
    s.shown_tick = 21;
    JAGE_CHECK(i::queued_behind_display(s, 21) && !i::queued_behind_display(s, 22));
    // its presentation is not reported yet
    s.shown = 4;
    JAGE_CHECK(i::queued_behind_display(s, 30));
    // all shown, a dropped one among them, or nothing handed
    s.shown = 6;
    JAGE_CHECK(!i::queued_behind_display(s, 21));
    s.shown = 5;
    s.shown_tick = 0;
    JAGE_CHECK(!i::queued_behind_display(s, 21));
    JAGE_CHECK(!i::queued_behind_display(i::PaceState{}, 1));
}

JAGE_TEST(ios_pacing, a_presentation_maps_to_its_tick_whichever_callback_comes_first) {
    const double p = 1.0 / 60.0;
    // the presented handler before the display link's callback of the same refresh, and after it
    JAGE_CHECK(i::presented_tick(41, 100.0, p, 100.0 + p) == 42);
    JAGE_CHECK(i::presented_tick(42, 100.0 + p, p, 100.0 + p + 0.0004) == 42);
    // callbacks the main thread skipped do not move a presentation past the tick after the newest counted one
    JAGE_CHECK(i::presented_tick(42, 100.0, p, 100.0 + 4 * p) == 43);
    // a dropped drawable has no time; nothing maps before the first tick
    JAGE_CHECK(i::presented_tick(42, 100.0, p, 0.0) == 0);
    JAGE_CHECK(i::presented_tick(1, 100.0, p, 100.0 - 5 * p) == 0);
}

JAGE_TEST(ios_pacing, one_late_frame_costs_one_tick_and_the_frames_after_it_show_one_tick_after_their_start) {
    std::vector<std::int64_t> gpu = work(40, 13'000);
    gpu[3] = 20'000;
    Model before;
    before.queue_rule = false;
    const std::vector<Frame> latched = run(before, gpu);
    // without the queue rule every later frame shows two ticks after its start: two drawables queue for good, at the full rate
    for (std::size_t n = 4; n < latched.size(); ++n) JAGE_CHECK(latched[n].shown - latched[n].start_tick == 2 && latched[n].shown == latched[n - 1].shown + 1);
    const std::vector<Frame> f = run(Model{}, gpu);
    std::size_t repeats = 0;
    for (std::size_t n = 1; n < f.size(); ++n) repeats += f[n].shown - f[n - 1].shown - 1;
    // one refresh shows the old picture again, then every frame shows on the tick after its start, each on its own tick
    JAGE_CHECK(repeats == 1);
    for (std::size_t n = 6; n < f.size(); ++n) JAGE_CHECK(f[n].shown - f[n].start_tick == 1 && f[n].start % kPeriod == 0);
}

JAGE_TEST(ios_pacing, frames_slower_than_the_period_never_queue_a_second_frame_behind_the_display) {
    for (const std::int64_t us : {17'000, 21'000, 25'000}) {
        const std::vector<Frame> f = run(Model{}, work(60, us));
        for (std::size_t n = 2; n < f.size(); ++n) {
            // a frame finished a whole period before it showed waited behind another one
            JAGE_CHECK(static_cast<std::int64_t>(f[n].shown) * kPeriod - f[n].done < kPeriod);
            // no frame starts before the one two back is on the screen
            JAGE_CHECK(f[n].start_tick > f[n - 2].shown);
        }
    }
}

JAGE_TEST(ios_pacing, a_steady_load_under_the_period_shows_every_frame_on_the_tick_after_its_start) {
    const std::vector<Frame> f = run(Model{}, work(40, 13'000));
    for (std::size_t n = 1; n < f.size(); ++n) JAGE_CHECK(f[n].shown == f[n - 1].shown + 1 && f[n].shown - f[n].start_tick == 1 && f[n].drawable - f[n].start == 1'000);
}

JAGE_TEST(ios_pacing, the_display_loop_is_the_default_and_queue_aware_pacing_is_asked_for) {
    namespace p = jage::platform;
    JAGE_CHECK(p::frame_pacing() == p::FramePacing::Display);
    p::set_frame_pacing(p::FramePacing::QueueAware);
    JAGE_CHECK(p::frame_pacing() == p::FramePacing::QueueAware);
    p::set_frame_pacing(p::FramePacing::Display);
}

JAGE_TEST(ios_pacing, a_trace_line_gives_each_event_in_milliseconds_after_the_first_tick) {
    i::TraceFrame f;
    f.serial = 12;
    f.tick = 840;
    f.tick_s = 100.0;
    f.target_s = 100.0 + 1.0 / 60.0;
    f.start_s = 100.0004;
    f.next_s = 100.0012;
    f.got_s = 100.0150;
    f.out = 2;
    f.commit_s = 100.0030 + 0.0150;
    f.presented_s = 100.0 + 3.0 / 60.0;
    f.handler_s = 100.0510;
    f.reported = true;
    JAGE_CHECK(i::trace_line(f, 100.0) == "pacing 12 tick 840 0.00/16.67 start 0.40 next 1.20-15.00 out 2 commit 18.00 shown 50.00 handler 51.00");
    // a dropped drawable, and a frame without a drawable or a report
    f.presented_s = 0.0;
    JAGE_CHECK(i::trace_line(f, 100.0).ends_with("shown dropped handler 51.00"));
    i::TraceFrame bare;
    bare.tick_s = bare.start_s = 100.0;
    JAGE_CHECK(i::trace_line(bare, 100.0) == "pacing 0 tick 0 0.00/- start 0.00 next --- out - commit - shown - handler -");
    // a frame that waited for no tick, and the header of a trace with nothing in it and with frames
    i::TraceFrame unpaced;
    unpaced.serial = 3;
    unpaced.start_s = 100.0250;
    unpaced.unpaced = true;
    JAGE_CHECK(i::trace_line(unpaced, 100.0) == "pacing 3 unpaced start 25.00 next --- out - commit - shown - handler -");
    JAGE_CHECK(i::trace_header(0, 0, 0, false) == "pacing trace: 0 frames recorded, display pacing");
    JAGE_CHECK(i::trace_header(10, 250, 12, true).starts_with("pacing trace: 240 frames recorded (12 unpaced: no tick wait), frames 10 to 249, queue-aware pacing, ms after"));
}

JAGE_TEST(ios_pacing, the_thermal_state_line_names_both_states) {
    JAGE_CHECK(i::thermal_change_line(0, 1) == "thermal state: nominal -> fair");
    JAGE_CHECK(i::thermal_change_line(2, 3) == "thermal state: serious -> critical");
    JAGE_CHECK(i::thermal_state_name(7) == "unknown");
}
