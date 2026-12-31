// player.frame_rate_policy (manual 26, "Frame-rate policy"): the adaptive policy on a scripted frame clock.
#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <functional>

#include "frame_rate_policy.hpp"
#include "jage/test/test.hpp"

namespace d = jage::player::detail;

namespace {

constexpr std::int64_t kPeriod = 16'666'667;

// A display-paced run: at the full rate a frame takes as many periods as its time needs, at half two periods; `gpu` the frame's time,
// `work` what the frame thread measures of it. Returns the switches' count.
struct Run {
    d::AdaptiveRate rate;
    std::int64_t now = 0;
    std::uint64_t frame = 0;
    void play(double seconds, const std::function<double(std::int64_t)>& gpu_ms, const std::function<double(std::int64_t)>& work_ms) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            const double g = gpu_ms(now), w = work_ms(now);
            const std::int64_t need = static_cast<std::int64_t>(std::max(g, w) * 1e6);
            const std::int64_t periods = rate.half() ? std::max<std::int64_t>(2, (need + kPeriod - 1) / kPeriod) : std::max<std::int64_t>(1, (need + kPeriod - 1) / kPeriod);
            const std::int64_t frame_ns = periods * kPeriod;
            now += frame_ns;
            (void)rate.feed(++frame, now, frame_ns, static_cast<std::int64_t>(w * 1e6), kPeriod);
        }
    }
};

}  // namespace

// A load that rises above the period switches to half once, within the 2 s window
JAGE_TEST(frame_rate_policy, a_load_rising_above_the_period_switches_to_half_once) {
    Run r;
    r.play(30, [](std::int64_t) { return 10.0; }, [](std::int64_t) { return 4.0; });
    JAGE_CHECK(r.rate.switches().empty() && !r.rate.half());
    const std::int64_t rise = r.now;
    r.play(60, [](std::int64_t) { return 20.0; }, [](std::int64_t) { return 12.0; });
    JAGE_CHECK(r.rate.switches().size() == 1 && r.rate.half() && r.rate.switches()[0].to_half);
    JAGE_CHECK(r.rate.switches()[0].at_ns - rise <= 2'500'000'000);
}

// A load that falls back under the period returns to the full rate once, after the dwell, and the try holds
JAGE_TEST(frame_rate_policy, a_load_falling_returns_to_the_full_rate_after_the_dwell) {
    Run r;
    r.play(10, [](std::int64_t) { return 22.0; }, [](std::int64_t) { return 12.0; });
    JAGE_CHECK(r.rate.switches().size() == 1 && r.rate.half());
    const std::int64_t down = r.rate.switches()[0].at_ns;
    r.play(120, [](std::int64_t) { return 8.0; }, [](std::int64_t) { return 3.0; });
    JAGE_CHECK(r.rate.switches().size() == 2 && !r.rate.half() && !r.rate.switches()[1].to_half);
    JAGE_CHECK(r.rate.switches()[1].at_ns - down >= 30'000'000'000);
}

// Five minutes at the limit: the frame thread's work looks fine at half but the full rate is late; every try fails at once and doubles the
// dwell (30, 60, 120, 240 s), so the bound in five minutes is one switch down and three tries with their returns: 7
JAGE_TEST(frame_rate_policy, five_minutes_at_the_limit_switch_a_bounded_number_of_times) {
    Run r;
    r.play(300, [](std::int64_t t) { return 16.4 + 1.2 * std::sin(static_cast<double>(t) * 1e-9 * 7.0); }, [](std::int64_t) { return 5.0; });
    std::printf("    %zu switches in five minutes at the limit\n", r.rate.switches().size());
    JAGE_CHECK(r.rate.switches().size() <= 7 && r.rate.switches().size() >= 3);
    for (std::size_t i = 1; i < r.rate.switches().size(); ++i) JAGE_CHECK(r.rate.switches()[i].to_half == (i % 2 == 0));
    Run steady;
    steady.play(300, [](std::int64_t t) { return 16.4 + 1.2 * std::sin(static_cast<double>(t) * 1e-9 * 7.0); }, [](std::int64_t) { return 14.0; });
    JAGE_CHECK(steady.rate.switches().size() == 1 && steady.rate.half());
}

// One late frame does not switch
JAGE_TEST(frame_rate_policy, a_single_late_frame_does_not_switch) {
    Run r;
    r.play(20, [&r](std::int64_t) { return r.frame == 600 ? 40.0 : 10.0; }, [](std::int64_t) { return 4.0; });
    JAGE_CHECK(r.rate.switches().empty() && !r.rate.half() && r.rate.time_full_ns() > 0);
    JAGE_CHECK(d::frame_rate_policy_line(d::FrameRatePolicy::Adaptive, r.rate) == "frame rate policy adaptive: 0 switches, full 100% half 0%");
}
