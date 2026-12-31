#include <cmath>
#include <cstring>
#include <limits>

#include "jage/core/hash.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/tween/track.hpp"

namespace {
using namespace jage::tween;
using jage::schema::Kind;

JAGE_TEST(track, frame_steps_match_random_access_and_pinned_bits) {
    TrackKey keys[] = {{0, value(1, 2, 3, 4)}, {1'000'000'000, value(-4, 0, 0.125, 3)}};
    KeyTrack track;
    std::uint64_t digest = 0;
    for (std::uint16_t i = 0; i < kEaseCount; ++i) {
        keys[0].ease = static_cast<Ease>(i);
        JAGE_CHECK(track.assign(Kind::Color, keys));
        std::int64_t elapsed = 0;
        Value frames[31]{};
        for (std::uint64_t n = 0; n <= 30; ++n) {
            elapsed += jage::sim::nth_frame_ns(n, 30);
            frames[n] = sample(track, elapsed);
            const float share = evaluate(keys[0].ease, static_cast<double>(elapsed) / 1e9);
            JAGE_CHECK(frames[n].v[1] == static_cast<double>(2.0f - 2.0f * share));
        }
        for (int n = 30; n >= 0; --n) {
            const Value at = sample(track, n * 1'000'000'000LL / 30);
            JAGE_CHECK(std::memcmp(&at, &frames[n], sizeof(at)) == 0);
        }
        digest = jage::core::xxh64(frames, sizeof(frames), digest);
    }
    JAGE_CHECK(digest == 9142239072463214125ULL);
}

JAGE_TEST(track, step_hermite_and_adjacent_nanoseconds) {
    constexpr auto end = std::numeric_limits<std::int64_t>::max();
    TrackKey keys[] = {{end - 2'000'000'001, value(2, 3)}, {end - 1, value(6, 5)}, {end, value(9, 8)}};
    keys[0].hermite = true;
    keys[0].out_slope = value(2, 0);
    keys[1].in_slope = value(0, 2);
    keys[1].step = true;
    KeyTrack track;
    JAGE_CHECK(track.assign(Kind::Vec2, keys));
    const auto mid = sample(track, end - 1'000'000'001);
    JAGE_CHECK(mid.v[0] == 4.5 && mid.v[1] == 3.5);
    JAGE_CHECK(sample(track, -1).v[0] == 2);
    JAGE_CHECK(sample(track, end - 1).v[0] == 6);
    JAGE_CHECK(sample(track, end).v[0] == 9);
    keys[0].step = true;
    JAGE_CHECK(track.assign(Kind::Vec2, keys));
    JAGE_CHECK(sample(track, end - 2).v[0] == 2);
}

JAGE_TEST(track, field_kinds_use_their_own_precision_and_rounding) {
    KeyTrack track;
    TrackKey keys[] = {{0, value(1)}, {100, value(0)}};
    JAGE_CHECK(track.assign(Kind::Bool, keys));
    JAGE_CHECK(sample(track, 49).v[0] == 1 && sample(track, 50).v[0] == 0);
    keys[1].value = value(-4);
    JAGE_CHECK(track.assign(Kind::I32, keys));
    JAGE_CHECK(sample(track, 50).v[0] == -2);
    keys[1].value = value(300);
    JAGE_CHECK(track.assign(Kind::U8, keys));
    JAGE_CHECK(sample(track, 110).v[0] == 255);
    keys[1].value = value(1.0000000002);
    JAGE_CHECK(track.assign(Kind::F64, keys));
    JAGE_CHECK(sample(track, 50).v[0] == 1.0000000001);
    keys[0].value = value(0, 0, 0, 2);
    keys[1].value = value(0, -2, 0, -2);
    JAGE_CHECK(track.assign(Kind::Quat, keys));
    jage::test_alloc::start();
    const Value q = sample(track, 50);
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(allocations.thread_count == 0);
    JAGE_CHECK(std::abs(q.v[1] - 0.38268343) < 1e-6 && std::abs(q.v[3] - 0.92387953) < 1e-6);
    JAGE_CHECK(sample(track, 0).v[3] == 1);
}

JAGE_TEST(track, invalid_inputs_leave_the_prepared_track_intact) {
    KeyTrack track;
    TrackKey keys[] = {{0, value(3)}, {1, value(0)}};
    JAGE_CHECK(track.assign(Kind::F32, keys));
    JAGE_CHECK(!track.assign(Kind::F32, {}));
    JAGE_CHECK(!track.assign(Kind::I64, keys));
    JAGE_CHECK(!track.assign(Kind::Quat, keys));
    keys[1].time_ns = 0;
    JAGE_CHECK(!track.assign(Kind::F32, keys));
    keys[1].time_ns = 10;
    keys[1].value = value(std::numeric_limits<double>::quiet_NaN());
    JAGE_CHECK(!track.assign(Kind::F32, keys));
    JAGE_CHECK(sample(track, 0).v[0] == 3);
}
}  // namespace
