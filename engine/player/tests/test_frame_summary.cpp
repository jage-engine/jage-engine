// player.frame_summary (manual 26, "Frame summary"): the statistics of --frame-summary on known frame times.
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "frame_summary.hpp"
#include "jage/test/test.hpp"

namespace d = jage::player::detail;

JAGE_TEST(frame_summary, the_bounded_slow_frames_keep_the_earliest_ties_and_their_intervals) {
    d::SlowFrames slow;
    slow.add({0, 0, 0, 999});
    for (std::uint64_t i = 0; i < d::kWorstFrames + 3; ++i) slow.add({i, i, i + 1, 10});
    slow.add({20, 20, 22, 30});
    slow.add({21, 22, 23, 9});
    JAGE_CHECK(slow.count == d::kWorstFrames && slow.frames[0].number == 20 && slow.frames[0].end == 22);
    for (std::size_t i = 1; i < slow.count; ++i) JAGE_CHECK(slow.frames[i].number == i - 1);
}

JAGE_TEST(frame_summary, a_cpu_hitch_survives_ten_longer_waits_and_keeps_its_wall_time) {
    d::SlowFrames cpu;
    for (std::uint64_t i = 0; i < d::kWorstFrames; ++i) cpu.add({i, i, i + 1, 150, 9}, &d::SlowFrames::Frame::cpu_ns);
    cpu.add({12, 12, 14, 25, 21}, &d::SlowFrames::Frame::cpu_ns);
    JAGE_CHECK(cpu.count == d::kWorstFrames && cpu.frames[0].number == 12);
    JAGE_CHECK(cpu.frames[0].ns == 25 && cpu.frames[0].cpu_ns == 21 && cpu.frames[0].end == 14);
    JAGE_CHECK(cpu.frames[1].number == 0 && cpu.frames.back().number == d::kWorstFrames - 2);
}

namespace {

constexpr std::int64_t ms(double v) { return static_cast<std::int64_t>(v * 1e6 + 0.5); }

}  // namespace

// Acceptance: 60 warm-up frames left out, then the mean, the median, the nearest-rank p95, the largest with its frame and step, the two counts and the steps per frame.
JAGE_TEST(frame_summary, the_warmup_is_left_out_and_the_statistics_are_of_the_rest) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 60; ++i) ring.add(ms(100), 6);  // the warm-up: none of it counts
    for (int i = 0; i < 95; ++i) ring.add(ms(16), 1);
    for (int i = 0; i < 4; ++i) ring.add(ms(20), 2);
    ring.add(ms(40), 0, 823, 412);
    const d::FrameStats s = d::frame_stats(ring);
    JAGE_CHECK(s.total == 160 && s.counted == 100 && s.warmup == 60 && !s.all);
    JAGE_CHECK(std::abs(s.mean_ms - (95 * 16.0 + 4 * 20.0 + 40.0) / 100.0) < 1e-9);
    JAGE_CHECK(s.median_ms == 16.0 && s.p95_ms == 16.0 && s.largest_ms == 40.0 && s.largest_frame == 412 && s.largest_step == 823);
    JAGE_CHECK(s.over_16_7 == 5 && s.over_33_3 == 1);
    JAGE_CHECK(s.steps[0] == 1 && s.steps[1] == 95 && s.steps[2] == 4 && s.steps[3] == 0);
    JAGE_CHECK(d::frame_summary_line(s, 1639, 1229, 1.2f) ==
               "frame times: 100 frames after 60, mean 16.40 ms, median 16.00, p95 16.00, largest 40.00 at frame 412 (step 823), over 16.7 ms: 5, over 33.3 ms: 1; drawable 1639x1229 at scale 1.20\n"
               "steps per frame: 0: 1, 1: 95, 2: 4, 3 or more: 0\n"
               "worst frames (ms at frame/step): 40.0 at 412/823, 20.0 at 156/0, 20.0 at 157/0, 20.0 at 158/0, 20.0 at 159/0, 16.0 at 61/0, 16.0 at 62/0, 16.0 at 63/0, 16.0 at 64/0, 16.0 at 65/0");
}

// An even count's median is the mean of the two middle times; p95 is the ceil(0.95 n)-th shortest.
JAGE_TEST(frame_summary, the_median_of_an_even_count_and_the_nearest_rank_percentile) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 60; ++i) ring.add(ms(1));
    for (const double v : {10.0, 20.0, 30.0, 40.0}) ring.add(ms(v));
    const d::FrameStats s = d::frame_stats(ring);
    JAGE_CHECK(s.counted == 4 && s.median_ms == 25.0 && s.p95_ms == 40.0 && s.largest_ms == 40.0);
    d::FrameTimeRing twenty;
    for (int i = 0; i < 60; ++i) twenty.add(ms(1));
    for (int i = 1; i <= 20; ++i) twenty.add(ms(i));
    JAGE_CHECK(d::frame_stats(twenty).p95_ms == 19.0);
}

// A run of no more frames than the warm-up counts every frame and says so; a run without frames says that.
JAGE_TEST(frame_summary, a_short_run_counts_all_its_frames_and_says_so) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 40; ++i) ring.add(ms(16.5));
    const d::FrameStats s = d::frame_stats(ring);
    JAGE_CHECK(s.all && s.counted == 40 && s.warmup == 0 && s.median_ms == 16.5 && s.over_16_7 == 0);
    JAGE_CHECK(d::frame_summary_line(s, 0, 0, 0).starts_with("frame times: 40 frames, all of them: the run had no more than the warm-up of 60, mean 16.50 ms"));
    JAGE_CHECK(d::frame_summary_line(s, 0, 0, 0).find("; no drawable\nsteps per frame: 0: 0, 1: 40, 2: 0, 3 or more: 0\nworst frames (ms at frame/step): 16.5 at 1/0, ") != std::string::npos);
    const d::FrameStats none = d::frame_stats(d::FrameTimeRing{});
    JAGE_CHECK(none.counted == 0 && d::frame_summary_line(none, 320, 180, 1.0f) == "frame times: no frames; drawable 320x180 at scale 1.00\nsteps per frame: 0: 0, 1: 0, 2: 0, 3 or more: 0\nworst frames (ms at frame/step): none");
}

// The ring keeps the last frames only: the oldest go, the count of the run stays, and the line names the share.
JAGE_TEST(frame_summary, the_ring_keeps_the_last_frames_and_the_warmup_it_still_holds_is_left_out) {
    d::FrameTimeRing ring(100);
    for (int i = 0; i < 130; ++i) ring.add(ms(i < 60 ? 50 : 10));  // 30 dropped: 30 warm-up frames still held
    d::FrameStats s = d::frame_stats(ring);
    JAGE_CHECK(ring.held() == 100 && s.total == 130 && s.counted == 70 && s.largest_ms == 10.0);
    for (int i = 0; i < 1000; ++i) ring.add(ms(i == 999 ? 33.4 : 8));
    s = d::frame_stats(ring);
    JAGE_CHECK(s.total == 1130 && s.counted == 100 && s.largest_ms == 33.4 && s.largest_frame == 1130 && s.over_33_3 == 1 && s.median_ms == 8.0);
    JAGE_CHECK(d::frame_summary_line(s, 0, 0, 0).starts_with("frame times: 100 frames after 60 (the last 100 of 1130), mean"));
    const std::vector<std::int64_t> order = ring.in_order();
    JAGE_CHECK(order.size() == 100 && order.back() == ms(33.4) && order.front() == ms(8));
    JAGE_CHECK(d::kFrameSummaryCapacity == 36000 && d::FrameTimeRing().held() == 0);
}

// The per-second series: late frames (over 1.25 periods, over 20 ms without one) and the worst of every 60 counted frames, the last 180
JAGE_TEST(frame_summary, the_per_second_series_counts_late_frames_and_the_worst_of_each_60) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 60; ++i) ring.add(ms(100));  // the warm-up
    for (int i = 0; i < 60; ++i) ring.add(ms(i == 7 ? 17.0 : 16.7));
    for (int i = 0; i < 60; ++i) ring.add(ms(i % 2 == 0 ? 33.4 : 16.6));
    for (int i = 0; i < 10; ++i) ring.add(ms(25.0));
    const std::vector<d::SecondStats> paced = d::per_second(ring, 16'666'667);
    JAGE_CHECK(paced.size() == 3 && paced[0].late == 0 && paced[0].worst_ms == 17.0 && paced[1].late == 30 && paced[1].worst_ms == 33.4 && paced[2].late == 10);
    const std::vector<d::SecondStats> unpaced = d::per_second(ring, 0);
    JAGE_CHECK(unpaced[1].late == 30 && unpaced[2].late == 10 && unpaced[0].late == 0);
    d::SummaryMore more;
    more.pipelines = 3;
    more.pipeline_ns = 1'250'000;
    more.period_ns = 16'666'667;
    more.kept_ahead = 2;
    JAGE_CHECK(d::frame_summary_more(ring, more) == "\npipelines made after the first frame: 3, 1.25 ms\npipelines kept ahead at the end: 2\nper second (late/worst ms): 0/17.0 30/33.4 10/25.0");
    jage::core::json::Value summary = d::frame_summary_json(d::frame_stats(ring), 64, 64, 1.0f);
    d::frame_summary_more_json(summary, ring, more);
    const jage::core::json::Value* kept = summary.find("pipelines_kept_ahead");
    JAGE_CHECK(kept != nullptr && kept->is_number() && kept->as_int() == 2);
    d::FrameTimeRing hours;
    for (int i = 0; i < 60 + 200 * 60; ++i) hours.add(ms(i >= 60 + 199 * 60 ? 40.0 : 16.0));
    const std::vector<d::SecondStats> capped = d::per_second(hours, 0);
    JAGE_CHECK(capped.size() == d::kPerSecondEntries && capped.back().late == 60 && capped.front().late == 0);
}

// Frames the app was not active in are counted apart and left out of every statistic; with nothing else the summary says so and gives no numbers
JAGE_TEST(frame_summary, inactive_frames_are_counted_apart_and_take_no_part_in_the_timings) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 60; ++i) ring.add(ms(100));  // the warm-up
    for (int i = 0; i < 20; ++i) ring.add(ms(16), 1);
    for (int i = 0; i < 5; ++i) ring.add(ms(26), 0, 0, 0, true);  // the alert in front: no steps, not paced
    for (int i = 0; i < 20; ++i) ring.add(ms(16), 1);
    for (int i = 0; i < 3; ++i) ring.add(ms(25), 0, 0, 0, true);
    const d::FrameStats s = d::frame_stats(ring);
    JAGE_CHECK(s.counted == 40 && s.inactive == 8 && s.inactive_stretches == 2 && s.inactive_first == 81);
    JAGE_CHECK(s.largest_ms == 16.0 && s.steps[0] == 0 && s.steps[1] == 40 && s.worst.size() == 10 && s.worst[0].ms == 16.0);
    const std::string line = d::frame_summary_line(s, 0, 0, 0);
    JAGE_CHECK(line.starts_with("frame times: 40 frames after 60, mean 16.00 ms") && line.ends_with("\ninactive: 8 frames in 2 stretches, first at frame 81"));
    JAGE_CHECK(d::per_second(ring, 0).size() == 1 && d::per_second(ring, 0)[0].late == 0);
    d::FrameTimeRing away;
    for (int i = 0; i < 60; ++i) away.add(ms(100));
    for (int i = 0; i < 30; ++i) away.add(ms(25), 0, 0, 0, true);
    const d::FrameStats none = d::frame_stats(away);
    JAGE_CHECK(none.all_inactive() && d::frame_summary_line(none, 320, 180, 1.0f) == "all counted frames were inactive: no timings\ninactive: 30 frames in 1 stretch, first at frame 61");
    JAGE_CHECK(d::frame_summary_more(away, d::SummaryMore{}).ends_with("per second (late/worst ms): none"));
    d::PassTimeSummary passes;
    for (int i = 0; i < 70; ++i) {
        passes.add_pass("forward", 1'000'000);
        passes.end_gpu_frame(100'000, true);
    }
    JAGE_CHECK(passes.lines() == "pass times: all counted frames were inactive: no timings\n");
}

// A pass that waited for an earlier frame or ran beside it says for how long; one that did not says nothing
JAGE_TEST(frame_summary, a_pass_line_says_how_much_of_the_pass_ran_beside_an_earlier_frame) {
    d::PassTimeSummary passes;
    for (int i = 0; i < 100; ++i) {
        passes.add_pass("filter", 6'000'000, i < 60 ? 0 : 5'500'000);
        passes.add_pass("forward", 2'000'000);
        passes.add_pass("ui", 1'000'000, 200);
        if (i >= 4) passes.add_frame_gpu(static_cast<std::uint64_t>(i - 4), i < 64 ? 90'000'000 : 3'500'000);
        passes.end_gpu_frame(100'000);
    }
    JAGE_CHECK(passes.lines() == "pass times: 40 frames after 60, frame GPU mean 3.500 ms\n  filter 6.000 ms, 5.500 of it beside an earlier frame\n  forward 2.000 ms\n  ui 1.000 ms\n");
}

// The sky tables' line follows the per-second series only when the run had a weather sky, and --json carries its numbers under sky_tables
JAGE_TEST(frame_summary, the_sky_tables_line_follows_the_per_second_series_only_with_a_sky) {
    d::FrameTimeRing ring;
    for (int i = 0; i < 120; ++i) ring.add(ms(16.7));
    d::SummaryMore plain;
    plain.pipelines = 3;
    plain.pipeline_ns = 1'250'000;
    d::SummaryMore more = plain;
    more.sky = {true, 14, 1, 2, 5, 3, 9, 71.3};
    const std::string without = d::frame_summary_more(ring, plain);
    JAGE_CHECK(without == "\npipelines made after the first frame: 3, 1.25 ms\npipelines kept ahead at the end: 0\nper second (late/worst ms): 0/16.7");
    JAGE_CHECK(d::frame_summary_more(ring, more) == without + "\nsky tables: 14 built, 1 waited for, worst wait 71.30 ms, 2 late by at most 5 frames, 3 yields, 9 shown again");
    jage::core::json::Value a{jage::core::json::Object{}}, b{jage::core::json::Object{}};
    d::frame_summary_more_json(a, ring, plain);
    d::frame_summary_more_json(b, ring, more);
    JAGE_CHECK(a.find("sky_tables") == nullptr && a.as_object().size() == 4);
    const jage::core::json::Value* sky = b.find("sky_tables");
    JAGE_CHECK(sky != nullptr && sky->as_object().size() == 7);
    if (sky == nullptr) return;
    const auto num = [&](const char* key) { const jage::core::json::Value* v = sky->find(key); return v != nullptr ? v->as_double() : -1.0; };
    JAGE_CHECK(num("built") == 14 && num("waited") == 1 && num("worst_wait_ms") == 71.3 && num("late") == 2 && num("worst_late_frames") == 5 && num("yields") == 3 && num("shown_again") == 9);
}

// A client's line counts from its first 60 synchronised frames on: pairs, frames not locked, placements and the least margin of the
// counted span, beside the totals and the clock at the end; the same as the JSON's "clients".
JAGE_TEST(frame_summary, a_client_clock_counts_after_its_first_synchronised_second) {
    d::ClientClockSummary clocks;
    const int key = 0;
    d::ClientClockSample s;
    for (int i = 0; i < 10; ++i) clocks.add(&key, "client anne", s);  // not synchronised: neither warm-up nor counted
    s.synchronised = true;
    s.step_pairs = 2;
    s.placements = 1;
    s.margin_ticks = 0.01;
    for (int i = 0; i < 60; ++i) clocks.add(&key, "client anne", s);
    s.lead_ticks = 2.25;
    s.command_slack = 2;
    for (int i = 0; i < 100; ++i) {
        s.margin_ticks = i == 40 ? 0.125 : 0.25;
        s.input_groups = i >= 5 ? 1 : 0;
        s.locked = i >= 10 && i != 70;
        s.step_pairs = i >= 90 ? 3 : 2;
        s.placements = i >= 50 ? 2 : 1;
        clocks.add(&key, "client anne", s);
    }
    JAGE_CHECK(clocks.lines() ==
               "\nclock of client anne: 100 frames after its first 60 synchronised ones: step pairs 1 (3 in all), not locked 11, placements 1 (2 in all), least margin 0.125 ticks; "
               "first command in synchronised frame 66, first lock in synchronised frame 71, not locked after it 1; at the end locked, lead 2.250 ticks, command slack 2.000, ticks skipped 0");
    jage::core::json::Value summary{jage::core::json::Object{}};
    clocks.json(summary);
    const jage::core::json::Value& c = summary.find("clients")->as_array()[0];
    JAGE_CHECK(c.find("frames")->as_int() == 100 && c.find("step_pairs_counted")->as_int() == 1 && c.find("step_pairs")->as_int() == 3);
    JAGE_CHECK(c.find("clock_first_lock_frame")->as_int() == 71 && c.find("clock_unlocked_after_lock")->as_int() == 1 && c.find("first_command_frame")->as_int() == 66);
    JAGE_CHECK(c.find("clock_unlocked_frames_counted")->as_int() == 11 && c.find("clock_placements_counted")->as_int() == 1 && c.find("clock_margin_least")->as_double() == 0.125);
    JAGE_CHECK(c.find("clock_locked")->as_bool() && c.find("name")->as_string() == "client anne");
    JAGE_CHECK(d::ClientClockSummary{}.lines().empty());
}

JAGE_TEST(frame_summary, a_shadow_pass_keeps_its_camera_and_name_when_the_next_frame_skips_it) {
    struct Pass { std::string name; std::uint64_t gpu_ns, beside_ns; bool culled = false; };
    struct Frame { std::uint64_t frame, timed_frame; std::vector<Pass> timed, passes; };
    d::TimedPasses main, other;
    std::vector<std::string> rows;
    const auto write = [&](std::uint64_t source, const std::string& name, std::uint64_t ns, std::uint64_t beside) {
        rows.push_back(std::to_string(source) + " " + name + " " + std::to_string(ns) + " " + std::to_string(beside));
    };
    const Frame first{0, 0, {}, {{"local-shadows", 0, 0}}};
    main.collect(first, 1, 23, {}, write);
    other.collect(first, 1, 23, "camera-1/", write);
    JAGE_CHECK(rows.empty());
    main.collect(Frame{1, 0, {{"local-shadows", 17, 3}}, {{"forward", 0, 0}}}, 1, 25, {}, write);
    other.collect(Frame{1, 0, {{"local-shadows", 21, 4}, {"reset", 0, 0}}, {{"sky", 9, 0}}}, 1, 25, "beside/", write);
    other.collect(Frame{2, 1, {{"sky", 9, 0}}, {}}, 1, 30, "camera-2/", write);
    const std::vector<std::string> expected{"23 local-shadows 17 3", "23 camera-1/local-shadows 21 4", "23 camera-1/reset 0 0", "25 beside/sky 9 0"};
    JAGE_CHECK(rows == expected);
}
