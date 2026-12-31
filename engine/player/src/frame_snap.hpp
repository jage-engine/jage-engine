#pragma once
// A display-paced frame's time in whole display periods (manual 26, "Display-paced frames").
#include <cstdint>

namespace jage::player::detail {

// A measured time within a quarter period of n >= 1 periods counts as n periods; the difference goes into `remainder_ns`, which
// stays within the tolerance: what passes it is added to the frame. Any other time, or no period, passes through unchanged.
constexpr std::int64_t snap_frame_time(std::int64_t measured_ns, std::int64_t period_ns, std::int64_t& remainder_ns) noexcept {
    if (period_ns <= 0 || measured_ns <= 0) return measured_ns;
    const std::int64_t tolerance = period_ns / 4;
    const std::int64_t n = (measured_ns + period_ns / 2) / period_ns;
    const std::int64_t off = measured_ns - n * period_ns;
    if (n < 1 || off > tolerance || off < -tolerance) return measured_ns;
    std::int64_t out = n * period_ns;
    remainder_ns += off;
    if (remainder_ns > tolerance) {
        out += remainder_ns - tolerance;
        remainder_ns = tolerance;
    } else if (remainder_ns < -tolerance) {
        out += remainder_ns + tolerance;
        remainder_ns = -tolerance;
    }
    return out;
}

}  // namespace jage::player::detail
