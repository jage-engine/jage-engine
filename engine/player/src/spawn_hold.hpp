#pragma once
#include <cstdint>

#include "jage/platform/stall_clock.hpp"

// The spawn hold's clock (manual 26, "The spawn hold"): which stretches of the wait count against the limit.
namespace jage::player {

// Derivation progress: work done (assets::derivation_work), or one began or ended while one runs, within this share of the limit.
inline constexpr double kDerivationProgressShare = 1.0;

class SpawnHoldClock {
public:
    static constexpr std::int64_t kPollNs = 500'000;
    // `events` (derivations begun plus ended) and `work` as they stand when the hold starts: what came before is no progress.
    SpawnHoldClock(double limit_s, std::int64_t t0, std::uint64_t events, std::uint64_t work) noexcept;
    // One look at `now`: the stretch since the last counts against the limit unless a derivation made progress; true once expired.
    bool step(std::int64_t now, std::uint64_t events, std::uint64_t work, std::uint32_t running) noexcept;
    [[nodiscard]] std::int64_t counted_ns() const noexcept { return counted_; }
    [[nodiscard]] std::int64_t progress_ns() const noexcept { return progress_; }

private:
    platform::StallClock clock_;
    std::int64_t limit_ns_, window_ns_, last_ = 0, last_event_, last_work_, counted_ = 0, progress_ = 0;
    std::uint64_t events_, work_;
};

}  // namespace jage::player
