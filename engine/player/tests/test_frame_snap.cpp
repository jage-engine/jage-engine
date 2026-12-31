// player.frame_snap (manual 26, "Display-paced frames"): display-paced frame times in whole periods, through the simulation's own stepping.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "frame_snap.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace d = jage::player::detail;
namespace sim = jage::sim;

namespace {

constexpr std::int64_t kPeriod = 16'666'667;  // a display link that reports 60 Hz
constexpr std::int64_t kJitter = 1'500'000;

// A deterministic jitter in [-kJitter, kJitter] for each frame start.
struct Jitter {
    std::uint64_t state = 0x2545F4914F6CDD1Dull;
    std::int64_t next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<std::int64_t>((state >> 33) % static_cast<std::uint64_t>(2 * kJitter + 1)) - kJitter;
    }
};

// Frame times of display-paced frames: each frame starts `ticks` display periods (of `display` ns) after the one before, late by its jitter.
std::vector<std::int64_t> paced_frames(const std::vector<int>& ticks, std::int64_t display) {
    Jitter j;
    std::vector<std::int64_t> out;
    std::int64_t tick = 0, start = j.next();
    for (const int n : ticks) {
        tick += n * display;
        const std::int64_t next = tick + j.next();
        out.push_back(next - start);
        start = next;
    }
    return out;
}

struct Steps {
    std::uint64_t counts[4] = {};
    std::vector<std::uint32_t> each;
};

// The steps a 60 Hz simulation runs for each frame time.
Steps run(const std::vector<std::int64_t>& frames) {
    jage::ecs::World w;
    sim::Simulation s(w, 60);
    Steps out;
    for (const std::int64_t f : frames) {
        const std::uint32_t n = s.frame(f).steps;
        out.each.push_back(n);
        ++out.counts[n < 3 ? n : 3];
    }
    return out;
}

std::vector<std::int64_t> snapped(const std::vector<std::int64_t>& frames, std::int64_t& remainder, std::int64_t& largest_remainder) {
    std::vector<std::int64_t> out;
    for (const std::int64_t f : frames) {
        out.push_back(d::snap_frame_time(f, kPeriod, remainder));
        largest_remainder = std::max(largest_remainder, remainder < 0 ? -remainder : remainder);
    }
    return out;
}

}  // namespace

// Acceptance: frame starts jittering by up to 1.5 ms around one period give frames of 0 and 2 steps unsnapped and one step each snapped.
JAGE_TEST(frame_snap, jitter_around_one_period_runs_one_step_a_frame) {
    const std::vector<std::int64_t> frames = paced_frames(std::vector<int>(3600, 1), kPeriod);
    const Steps before = run(frames);
    std::printf("    unsnapped steps per frame: 0: %llu, 1: %llu, 2: %llu, 3 or more: %llu\n", static_cast<unsigned long long>(before.counts[0]),
                static_cast<unsigned long long>(before.counts[1]), static_cast<unsigned long long>(before.counts[2]), static_cast<unsigned long long>(before.counts[3]));
    JAGE_CHECK(before.counts[0] > 0 && before.counts[2] > 0);
    std::int64_t remainder = 0, largest = 0;
    const Steps after = run(snapped(frames, remainder, largest));
    std::printf("    snapped steps per frame: 0: %llu, 1: %llu, 2: %llu, 3 or more: %llu\n", static_cast<unsigned long long>(after.counts[0]),
                static_cast<unsigned long long>(after.counts[1]), static_cast<unsigned long long>(after.counts[2]), static_cast<unsigned long long>(after.counts[3]));
    JAGE_CHECK(after.counts[1] == 3600);
}

// A frame of two periods is two periods and runs two steps; three periods run three.
JAGE_TEST(frame_snap, a_frame_of_two_periods_runs_two_steps) {
    std::int64_t remainder = 0;
    JAGE_CHECK(d::snap_frame_time(33'300'000, kPeriod, remainder) == 2 * kPeriod && remainder == 33'300'000 - 2 * kPeriod);
    remainder = 0;
    JAGE_CHECK(d::snap_frame_time(50'100'000, kPeriod, remainder) == 3 * kPeriod);
    const Steps s = run({kPeriod, 2 * kPeriod, 3 * kPeriod});
    JAGE_CHECK(s.each.size() == 3 && s.each[0] == 1 && s.each[1] == 2 && s.each[2] == 3);
}

// After an hour of jittered frames on a display that runs at 59.95 Hz but reports 60, the snapped clock is within a step of the wall clock.
JAGE_TEST(frame_snap, an_hour_of_jittered_frames_stays_within_a_step_of_the_wall_clock) {
    const std::vector<std::int64_t> frames = paced_frames(std::vector<int>(216'000, 1), 1'000'000'000LL * 100 / 5995);
    std::int64_t remainder = 0, wall = 0, clock = 0;
    for (const std::int64_t f : frames) {
        wall += f;
        clock += d::snap_frame_time(f, kPeriod, remainder);
    }
    const std::int64_t gap = wall > clock ? wall - clock : clock - wall;
    std::printf("    an hour: wall %lld ns, snapped %lld ns, apart %lld ns\n", static_cast<long long>(wall), static_cast<long long>(clock), static_cast<long long>(gap));
    JAGE_CHECK(gap < kPeriod && gap == (remainder < 0 ? -remainder : remainder) && gap <= kPeriod / 4);
}

// A time between multiples (25 ms, 41 ms) passes unchanged and leaves the remainder as it was.
JAGE_TEST(frame_snap, a_time_between_multiples_passes_unchanged) {
    std::int64_t remainder = 700'000;
    JAGE_CHECK(d::snap_frame_time(25'000'000, kPeriod, remainder) == 25'000'000 && remainder == 700'000);
    JAGE_CHECK(d::snap_frame_time(41'000'000, kPeriod, remainder) == 41'000'000 && remainder == 700'000);
    JAGE_CHECK(d::snap_frame_time(16'000'000, 0, remainder) == 16'000'000 && remainder == 700'000);
}

// Frames alternating two and three periods with jitter run two and three steps each, and the remainder stays inside the tolerance without a release.
JAGE_TEST(frame_snap, alternating_two_and_three_periods_run_two_and_three_steps) {
    std::vector<int> ticks;
    for (int i = 0; i < 3600; ++i) ticks.push_back(i % 2 == 0 ? 2 : 3);
    const std::vector<std::int64_t> frames = paced_frames(ticks, kPeriod);
    std::int64_t remainder = 0, largest = 0;
    const Steps s = run(snapped(frames, remainder, largest));
    bool exact = true;
    for (std::size_t i = 0; i < s.each.size(); ++i) exact = exact && s.each[i] == static_cast<std::uint32_t>(ticks[i]);
    JAGE_CHECK(exact);
    JAGE_CHECK(largest <= 2 * kJitter && largest < kPeriod / 4);
}
