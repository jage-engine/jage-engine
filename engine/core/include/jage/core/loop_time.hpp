#pragma once
#include <cmath>
#include <cstdint>
#include <limits>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Exact normalised time in 64.64: the clock of animation states and tweens (manual 32 "Clocks", manual 43 "Clock").
namespace jage::core {

// A normalised time held exactly: whole loops plus the fraction of a loop in 2^-64 (no drift, no wrap, either sign).
struct LoopTime {
    std::int64_t loops = 0;
    std::uint64_t fraction = 0;
    friend bool operator==(const LoopTime&, const LoopTime&) = default;
};

// A signed step of loops: `whole` plus `fraction` in 2^-64 (a negative step is whole -1 or below with a fraction).
struct LoopStep {
    std::int64_t whole = 0;
    std::uint64_t fraction = 0;
};

inline constexpr double kTwo64 = 18446744073709551616.0;

[[nodiscard]] inline std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept {
    if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) return std::numeric_limits<std::int64_t>::max();
    if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) return std::numeric_limits<std::int64_t>::min();
    return a + b;
}

// NaN or infinite gives no step; a finite value is clamped to 2^62 loops before any cast, a negative one is the exact inverse of its magnitude.
[[nodiscard]] inline LoopStep loop_step(double loops) noexcept {
    if (!std::isfinite(loops)) return {};
    constexpr double kLimit = 4611686018427387904.0;
    const double x = std::fabs(loops) > kLimit ? kLimit : std::fabs(loops);
    const double whole = std::floor(x);
    const LoopStep up{static_cast<std::int64_t>(whole), static_cast<std::uint64_t>((x - whole) * kTwo64)};
    if (!(loops < 0)) return up;
    return LoopStep{-up.whole - (up.fraction != 0 ? 1 : 0), 0 - up.fraction};
}

[[nodiscard]] inline LoopTime loop_time(double normalized) noexcept {
    const LoopStep s = loop_step(normalized);
    return LoopTime{s.whole, s.fraction};
}

[[nodiscard]] inline LoopTime advanced(LoopTime t, LoopStep s) noexcept {
    const std::uint64_t f = t.fraction + s.fraction;
    return LoopTime{saturating_add(saturating_add(t.loops, s.whole), f < t.fraction ? 1 : 0), f};
}

[[nodiscard]] inline double fraction_of(std::uint64_t fraction) noexcept { return static_cast<double>(fraction) / kTwo64; }

// What a game reads (StateInfo.normalized_time): loops plus the fraction.
[[nodiscard]] inline double normalized(LoopTime t) noexcept { return static_cast<double>(t.loops) + fraction_of(t.fraction); }

// What a sampler reads: the whole loops clamped to [-1, 1] plus the fraction, the same bits after any number of loops.
[[nodiscard]] inline double local_time(LoopTime t) noexcept {
    const std::int64_t w = t.loops < -1 ? -1 : t.loops > 1 ? 1 : t.loops;
    return static_cast<double>(w) + fraction_of(t.fraction);
}

[[nodiscard]] inline bool earlier(LoopTime a, LoopTime b) noexcept { return a.loops != b.loops ? a.loops < b.loops : a.fraction < b.fraction; }

// `to - from` exactly, as a step (saturating in the whole loops).
[[nodiscard]] inline LoopStep loop_span(LoopTime to, LoopTime from) noexcept {
    const std::int64_t back = from.loops == std::numeric_limits<std::int64_t>::min() ? std::numeric_limits<std::int64_t>::max() : -from.loops;
    return LoopStep{saturating_add(saturating_add(to.loops, back), to.fraction < from.fraction ? -1 : 0), to.fraction - from.fraction};
}

// `to - from` in loops: the exact span, then the whole loops and the fraction each rounded to double and summed.
[[nodiscard]] inline double loop_difference(LoopTime to, LoopTime from) noexcept {
    const LoopStep s = loop_span(to, from);
    return static_cast<double>(s.whole) + fraction_of(s.fraction);
}

// The fraction of a loop a value carries, in 2^-64 (a crowd member's phase).
[[nodiscard]] inline std::uint64_t loop_fraction(double loops) noexcept { return loop_step(loops).fraction; }

}  // namespace jage::core

JAGE_FP_STRICT_END
