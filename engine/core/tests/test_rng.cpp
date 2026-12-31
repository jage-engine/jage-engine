#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;

namespace {

using Block = std::array<std::uint64_t, 4>;
using Key = std::array<std::uint64_t, 2>;

// FNV-1a over the little-endian bytes of each value: one number stands for a golden sequence.
struct Digest {
    std::uint64_t h = 14695981039346656037ULL;
    void add(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (8 * i)) & 0xffU;
            h *= 1099511628211ULL;
        }
    }
};

constexpr int kGolden = 1'000'000;
constexpr std::uint64_t kUniformF32Digest = 0x2467a5c05684859eULL;

double correlation(const std::vector<double>& a, const std::vector<double>& b, std::size_t lag) {
    const std::size_t n = a.size() - lag;
    double ma = 0, mb = 0;
    for (std::size_t i = 0; i < n; ++i) { ma += a[i]; mb += b[i + lag]; }
    ma /= static_cast<double>(n);
    mb /= static_cast<double>(n);
    double sab = 0, saa = 0, sbb = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double x = a[i] - ma, y = b[i + lag] - mb;
        sab += x * y;
        saa += x * x;
        sbb += y * y;
    }
    return sab / std::sqrt(saa * sbb);
}

std::vector<double> draw(core::Rng r, int n) {
    std::vector<double> v(static_cast<std::size_t>(n));
    for (double& x : v) x = r.uniform();
    return v;
}

}  // namespace

// Random123 tests/kat_vectors, philox4x64 with 10 rounds.
JAGE_TEST(rng, philox4x64_10_matches_the_random123_known_answers) {
    JAGE_CHECK((core::philox4x64_10(Block{0, 0, 0, 0}, Key{0, 0}) == Block{0x16554d9eca36314cULL, 0xdb20fe9d672d0fdcULL, 0xd7e772cee186176bULL, 0x7e68b68aec7ba23bULL}));
    JAGE_CHECK((core::philox4x64_10(Block{~0ULL, ~0ULL, ~0ULL, ~0ULL}, Key{~0ULL, ~0ULL}) ==
                Block{0x87b092c3013fe90bULL, 0x438c3c67be8d0224ULL, 0x9cc7d7c69cd777b6ULL, 0xa09caebf594f0ba0ULL}));
    JAGE_CHECK((core::philox4x64_10(Block{0x243f6a8885a308d3ULL, 0x13198a2e03707344ULL, 0xa4093822299f31d0ULL, 0x082efa98ec4e6c89ULL},
                                    Key{0x452821e638d01377ULL, 0xbe5466cf34e90c6cULL}) ==
                Block{0xa528f45403e61d95ULL, 0x38c72dbd566e9788ULL, 0xa5a1610e72fd18b5ULL, 0x57bd43b5e52b7fe6ULL}));
}

JAGE_TEST(rng, a_stream_is_the_philox_sequence_of_its_counter) {
    core::Rng r = core::Rng::stream(0x243f6a8885a308d3ULL, "physics", 7, 3);
    const Key key{0x243f6a8885a308d3ULL, core::fnv1a64("physics")};
    for (std::uint64_t block = 0; block < 5; ++block) {
        const Block expect = core::philox4x64_10(Block{block, 7, 3, 0}, key);
        for (std::uint64_t w : expect) JAGE_CHECK(r.next_u64() == w);
    }
    JAGE_CHECK(r.state().block == 5 && r.state().position == 0);
}

JAGE_TEST(rng, streams_do_not_depend_on_creation_or_draw_order) {
    core::Rng a1 = core::Rng::stream(42, "ais", 1), b1 = core::Rng::stream(42, "radar", 1), c1 = core::Rng::stream(42, "ais", 2);
    std::array<std::uint64_t, 3> first{};
    for (int i = 0; i < 1000; ++i) { first[0] = a1.next_u64(); first[1] = b1.next_u64(); first[2] = c1.next_u64(); }
    core::Rng c2 = core::Rng::stream(42, "ais", 2), b2 = core::Rng::stream(42, "radar", 1), a2 = core::Rng::stream(42, "ais", 1);
    std::uint64_t lastc = 0, lastb = 0, lasta = 0;
    for (int i = 0; i < 1000; ++i) lastc = c2.next_u64();
    for (int i = 0; i < 1000; ++i) lastb = b2.next_u64();
    for (int i = 0; i < 1000; ++i) lasta = a2.next_u64();
    JAGE_CHECK(lasta == first[0] && lastb == first[1] && lastc == first[2]);
    JAGE_CHECK(core::Rng::stream(42, "ais", 1) == core::Rng::stream(42, core::fnv1a64("ais"), 1));
    const std::uint64_t base = core::Rng::stream(42, "ais", 1, 0).next_u64();
    JAGE_CHECK(base != core::Rng::stream(43, "ais", 1, 0).next_u64() && base != core::Rng::stream(42, "gnss", 1, 0).next_u64());
    JAGE_CHECK(base != core::Rng::stream(42, "ais", 2, 0).next_u64() && base != core::Rng::stream(42, "ais", 1, 1).next_u64());
}

JAGE_TEST(rng, state_round_trips_and_jump_skips) {
    core::Rng r = core::Rng::stream(7, "snapshot", 9);
    for (int i = 0; i < 13; ++i) (void)r.next_u64();
    const core::RngState saved = r.state();
    core::Rng resumed = core::Rng::from_state(saved);
    JAGE_CHECK(resumed == r);
    for (int i = 0; i < 100; ++i) JAGE_CHECK(resumed.next_u64() == r.next_u64());
    for (const std::uint64_t n : {0ULL, 1ULL, 3ULL, 4ULL, 5ULL, 7ULL, 64ULL, 1001ULL}) {
        core::Rng walked = core::Rng::from_state(saved), jumped = core::Rng::from_state(saved);
        for (std::uint64_t i = 0; i < n; ++i) (void)walked.next_u64();
        jumped.jump(n);
        JAGE_CHECK(walked == jumped && walked.next_u64() == jumped.next_u64());
    }
    core::Rng far = core::Rng::stream(1, "far");
    far.jump(1ULL << 40);
    JAGE_CHECK(far.state().block == (1ULL << 38) && far.state().position == 0);
}

JAGE_TEST(rng, golden_sequences_of_a_million_values_per_distribution) {
    struct Case { const char* name; std::uint64_t digest; std::uint64_t expect; };
    std::array<Case, 7> cases{};
    {
        core::Rng r = core::Rng::stream(1, "golden-u64");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(r.next_u64());
        cases[0] = {"u64", d.h, 0x2560c0bf3c4532ecULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-uniform");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(std::bit_cast<std::uint64_t>(r.uniform()));
        cases[1] = {"uniform", d.h, 0x121916b21ed8dc38ULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-normal");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(std::bit_cast<std::uint64_t>(r.normal()));
        cases[2] = {"normal", d.h, 0x0a9ad0c2dd0d0c7fULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-exponential");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(std::bit_cast<std::uint64_t>(r.exponential(0.5)));
        cases[3] = {"exponential", d.h, 0x80961bea074c2db9ULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-below");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(r.below(1000003));
        cases[4] = {"below", d.h, 0xae91a17405319071ULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-range");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(static_cast<std::uint64_t>(r.range(-500, 499)));
        cases[5] = {"range", d.h, 0x3185a0bcf0e73b30ULL};
    }
    {
        core::Rng r = core::Rng::stream(1, "golden-uniform-range");
        Digest d;
        for (int i = 0; i < kGolden; ++i) d.add(std::bit_cast<std::uint64_t>(r.uniform(-3.5, 12.25)));
        cases[6] = {"uniform(lo, hi)", d.h, 0x3ccd4ba7804ffcbaULL};
    }
    for (const Case& c : cases) {
        std::printf("rng golden %-16s %016llx\n", c.name, static_cast<unsigned long long>(c.digest));
        JAGE_CHECK(c.digest == c.expect);
    }
}

JAGE_TEST(rng, distributions_have_the_right_moments_and_ranges) {
    core::Rng r = core::Rng::stream(5, "moments");
    constexpr int n = 200000;
    double su = 0, su2 = 0, sn = 0, sn2 = 0, se = 0;
    double umin = 1, umax = 0;
    for (int i = 0; i < n; ++i) {
        const double u = r.uniform(), g = r.normal(), e = r.exponential(2.0);
        su += u; su2 += u * u; sn += g; sn2 += g * g; se += e;
        umin = std::min(umin, u); umax = std::max(umax, u);
        JAGE_CHECK(e >= 0);
    }
    JAGE_CHECK(umin >= 0 && umax < 1);
    JAGE_CHECK(std::fabs(su / n - 0.5) < 0.005 && std::fabs(su2 / n - 1.0 / 3.0) < 0.005);
    JAGE_CHECK(std::fabs(sn / n) < 0.01 && std::fabs(sn2 / n - 1.0) < 0.02);
    JAGE_CHECK(std::fabs(se / n - 0.5) < 0.01);
    JAGE_CHECK(core::Rng::stream(1, "x").exponential(0) == 0 && core::Rng::stream(1, "x").exponential(-1) == 0);
    const double m = core::Rng::stream(9, "ms").normal(10.0, 0.0);
    JAGE_CHECK(m == 10.0);
}

JAGE_TEST(rng, integer_ranges_are_unbiased_and_edge_safe) {
    core::Rng r = core::Rng::stream(11, "ints");
    std::array<int, 6> hist{};
    for (int i = 0; i < 600000; ++i) ++hist[static_cast<std::size_t>(r.below(6))];
    for (const int h : hist) JAGE_CHECK(std::abs(h - 100000) < 1500);
    JAGE_CHECK(r.below(0) == 0 && r.below(1) == 0);
    for (int i = 0; i < 1000; ++i) {
        const std::int64_t v = r.range(-3, 3);
        JAGE_CHECK(v >= -3 && v <= 3);
    }
    JAGE_CHECK(r.range(5, 5) == 5 && r.range(9, 2) == 9);
    (void)r.range(INT64_MIN, INT64_MAX);  // the full range does not divide by zero
    bool low = false, high = false;
    for (int i = 0; i < 200; ++i) {
        const std::int64_t v = r.range(INT64_MAX - 1, INT64_MAX);
        JAGE_CHECK(v == INT64_MAX - 1 || v == INT64_MAX);
        low |= v == INT64_MAX - 1;
        high |= v == INT64_MAX;
    }
    JAGE_CHECK(low && high);
    int heads = 0;
    for (int i = 0; i < 100000; ++i) heads += r.chance(0.25) ? 1 : 0;
    JAGE_CHECK(std::abs(heads - 25000) < 600);
}

// bound 5 / sqrt(N): five standard deviations of an independent pair
JAGE_TEST(rng, streams_are_uncorrelated) {
    constexpr int n = 131072;
    const double bound = 5.0 / std::sqrt(static_cast<double>(n));
    const std::vector<std::vector<double>> series = {
        draw(core::Rng::stream(2026, "ais", 1), n),    draw(core::Rng::stream(2026, "radar", 1), n),
        draw(core::Rng::stream(2026, "gnss", 1), n),   draw(core::Rng::stream(2026, "ais", 2), n),
        draw(core::Rng::stream(2027, "ais", 1), n),    draw(core::Rng::stream(2026, "ais", 1, 1), n)};
    double worst_cross = 0, worst_auto = 0;
    for (std::size_t i = 0; i < series.size(); ++i) {
        for (std::size_t lag = 1; lag <= 16; ++lag) worst_auto = std::max(worst_auto, std::fabs(correlation(series[i], series[i], lag)));
        for (std::size_t j = i + 1; j < series.size(); ++j)
            for (std::size_t lag = 0; lag <= 16; ++lag) {
                worst_cross = std::max(worst_cross, std::fabs(correlation(series[i], series[j], lag)));
                worst_cross = std::max(worst_cross, std::fabs(correlation(series[j], series[i], lag)));
            }
    }
    std::printf("rng worst cross-correlation %.5f, worst autocorrelation %.5f (bound %.5f)\n", worst_cross, worst_auto, bound);
    JAGE_CHECK(worst_cross < bound && worst_auto < bound);
}

// Float draw of presentation code: top 24 bits times 2^-24, pinned against an independent Philox implementation.
JAGE_TEST(rng, uniform_f32_is_exact_and_pinned) {
    core::Rng r = core::Rng::stream(42, "core.test", 7, 3);
    const std::uint32_t expected[8] = {0x30ad54, 0xcfbef9, 0x905023, 0xcf3478, 0xccd740, 0x650d22, 0xf525d9, 0x574e3d};
    bool pinned = true;
    for (const std::uint32_t k : expected) {
        const float u = r.uniform_f32();
        pinned = pinned && u == static_cast<float>(k) * 0x1.0p-24f;
    }
    JAGE_CHECK(pinned);
    core::Rng d;
    const std::uint32_t first[4] = {0x16554d, 0xdb20fe, 0xd7e772, 0x7e68b6};
    for (const std::uint32_t k : first) JAGE_CHECK(d.uniform_f32() == static_cast<float>(k) * 0x1.0p-24f);
    core::Rng g = core::Rng::stream(42, "core.golden.f32");
    Digest h;
    bool below_one = true;
    for (int i = 0; i < kGolden; ++i) {
        const float u = g.uniform_f32();
        below_one = below_one && u >= 0.0f && u < 1.0f;
        h.add(std::bit_cast<std::uint32_t>(u));
    }
    std::printf("    uniform_f32 over %d values: digest 0x%016llx\n", kGolden, static_cast<unsigned long long>(h.h));
    JAGE_CHECK(below_one && h.h == kUniformF32Digest);
}

// Fisher-Yates shuffle from the back with below(i), pinned and unbiased.
JAGE_TEST(rng, shuffle_is_pinned_and_unbiased) {
    core::Rng r = core::Rng::stream(42, "core.test", 7, 3);
    std::array<int, 10> items{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    core::shuffle(std::span<int>(items), r);
    JAGE_CHECK((items == std::array<int, 10>{0, 2, 6, 3, 9, 8, 5, 4, 7, 1}));
    core::Rng many = core::Rng::stream(42, "core.shuffle.bias");
    std::array<int, 24> seen{};
    for (int n = 0; n < 60000; ++n) {
        std::array<int, 4> four{0, 1, 2, 3};
        core::shuffle(std::span<int>(four), many);
        // the permutation's rank in the factorial number system
        int rank = 0;
        for (int i = 0; i < 4; ++i) {
            int smaller = 0;
            for (int j = i + 1; j < 4; ++j) smaller += four[static_cast<std::size_t>(j)] < four[static_cast<std::size_t>(i)] ? 1 : 0;
            rank = rank * (4 - i) + smaller;
        }
        ++seen[static_cast<std::size_t>(rank)];
    }
    const auto [lo, hi] = std::minmax_element(seen.begin(), seen.end());
    std::printf("    60000 shuffles of four: each of the 24 orders between %d and %d times\n", *lo, *hi);
    JAGE_CHECK(*lo >= 2200 && *hi <= 2800);
}
