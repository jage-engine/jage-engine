#pragma once
#include <cstdint>

#include "jage/animation/components.hpp"
#include "jage/core/loop_time.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The exact clock lives in core (`jage/core/loop_time.hpp`); animation adds the crowd phases (manual chapter 32, "Clocks").
namespace jage::animation {

using core::LoopStep;
using core::kTwo64;
using core::saturating_add;
using core::loop_step;
using core::loop_time;
using core::advanced;
using core::fraction_of;
using core::normalized;
using core::local_time;
using core::earlier;
using core::loop_span;
using core::loop_difference;
using core::loop_fraction;

// A crowd member's phase one step of dt seconds later, a clip of `duration` seconds played at `speed`.
[[nodiscard]] inline std::uint64_t crowd_phase_after(std::uint64_t phase, double dt, float speed, float duration) noexcept {
    return phase + loop_fraction(dt * static_cast<double>(speed) / static_cast<double>(duration));
}

// The bucket of a phase among `buckets`: phase * buckets / 2^64 rounded down, exact.
[[nodiscard]] inline std::uint32_t phase_bucket(std::uint64_t phase, std::uint32_t buckets) noexcept {
    return static_cast<std::uint32_t>(core::mul128(phase, buckets).hi);
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
