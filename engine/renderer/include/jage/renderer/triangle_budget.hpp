#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace jage::renderer {

// Exact binary steps. Each octave has the same number of choices, including the one just above full detail.
inline constexpr unsigned kErrorSteps = 32;
inline constexpr unsigned kLastError = 10 * kErrorSteps;
[[nodiscard]] constexpr float level_error(unsigned step) noexcept {
    step = std::min(step, kLastError);
    return static_cast<float>((kErrorSteps + step % kErrorSteps) << (step / kErrorSteps)) / kErrorSteps;
}

// Range sums over the error steps. A class or a view contributes once per change of level.
struct TriangleDemand {
    std::array<std::uint64_t, kLastError + 1> changes{};

    void add(unsigned begin, unsigned end, std::uint64_t triangles) noexcept {
        if (begin >= end || begin > kLastError) return;
        changes[begin] += triangles;
        if (end <= kLastError) changes[end] -= triangles;
    }
    void fixed(std::uint64_t triangles) noexcept { changes[0] += triangles; }
    void include(const TriangleDemand& other) noexcept {
        for (unsigned i = 0; i <= kLastError; ++i) changes[i] += other.changes[i];
    }
    [[nodiscard]] std::uint64_t at(unsigned step) const noexcept {
        std::uint64_t sum = 0;
        for (unsigned i = 0; i <= std::min(step, kLastError); ++i) sum += changes[i];
        return sum;
    }

    // The chosen level only increases. Its price need not fall (a cross-fade can cost both levels).
    template<class Level, class Cost>
    void levels(Level level, Cost cost, unsigned first = 0, unsigned end = kLastError + 1) {
        while (first < end) {
            const auto picked = level(first);
            unsigned lo = first + 1, hi = end;
            while (lo < hi) {
                const unsigned mid = lo + (hi - lo) / 2;
                if (level(mid) == picked) lo = mid + 1;
                else hi = mid;
            }
            add(first, lo, cost(picked));
            first = lo;
        }
    }
};

struct TriangleMotion {
    double changed = 0;
    int direction = 0;

    [[nodiscard]] unsigned advance(unsigned from, unsigned to, double seconds, bool reset = false) noexcept {
        if (reset || seconds < changed) direction = 0;
        if (from == to) return from;
        const int next = to > from ? 1 : -1;
        if (direction == -next && seconds - changed < 0.5) return from;
        changed = seconds;
        direction = next;
        return to;
    }
};

struct TriangleChoice {
    unsigned step = 0;
    std::uint64_t asked = 0, drawn = 0;
    [[nodiscard]] float error() const noexcept { return level_error(step); }
};

[[nodiscard]] inline TriangleChoice solve_triangles(const TriangleDemand& demand, std::uint64_t budget, unsigned previous,
                                                    unsigned dead_percent, unsigned speed, bool reset = false) noexcept {
    previous = reset ? 0u : std::min(previous, kLastError);
    const auto asked = demand.at(0);
    if (budget == 0) return {0, asked, asked};
    unsigned target = 0;
    if (asked > budget) {
        const auto room = (budget / 100) * std::min(dead_percent, 100u);
        std::uint64_t best = asked, sum = asked;
        for (unsigned i = 1; i <= kLastError; ++i) {
            sum += demand.changes[i];
            if (sum < best) { best = sum; target = i; }
            if (sum <= budget) {
                target = i;
                if (reset && i < kLastError) {
                    // Reserve one small step on entry only if steady demand can give it back.
                    const auto margin = budget / kErrorSteps;
                    const auto next = sum + demand.changes[i + 1];
                    if (budget - sum >= room && budget - sum < margin && next < sum && sum - next <= margin) target = i + 1;
                } else if (i < previous && sum > budget - room && demand.at(previous) <= budget) target = previous;
                break;
            }
        }
    }
    const auto step = previous < target ? previous + std::min(target - previous, speed) : previous - std::min(previous - target, speed);
    return {step, asked, demand.at(step)};
}

}  // namespace jage::renderer
