#include "spawn_hold.hpp"

namespace jage::player {

SpawnHoldClock::SpawnHoldClock(double limit_s, std::int64_t t0, std::uint64_t events, std::uint64_t work) noexcept
    : clock_(t0, kPollNs), limit_ns_(static_cast<std::int64_t>(limit_s * 1e9)), window_ns_(static_cast<std::int64_t>(limit_s * kDerivationProgressShare * 1e9)),
      last_event_(-window_ns_ - 1), last_work_(last_event_), events_(events), work_(work) {}

bool SpawnHoldClock::step(std::int64_t sample_ns, std::uint64_t events, std::uint64_t work, std::uint32_t running) noexcept {
    const std::int64_t now = clock_.sample(sample_ns);
    if (events != events_) { events_ = events; last_event_ = now; }
    if (work != work_) { work_ = work; last_work_ = now; }
    const bool progress = now - last_work_ <= window_ns_ || (running != 0 && now - last_event_ <= window_ns_);
    if (progress) progress_ += now - last_;
    else counted_ += now - last_;
    last_ = now;
    return counted_ > limit_ns_;
}

}  // namespace jage::player
