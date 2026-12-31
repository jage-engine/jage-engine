#pragma once
#include <cstdint>

namespace jage::platform {

// Time without progress, sampled by the thread watching the work (manual 04, "Watched runs").
class StallClock {
public:
    static constexpr std::int64_t kFramePollNs = 250'000'000;  // watches checked once per frame, even on a slow start

    StallClock(std::int64_t start_ns, std::int64_t poll_ns) noexcept : last_(start_ns), poll_(poll_ns) {}

    [[nodiscard]] static std::int64_t gap_ns(std::int64_t gap, std::int64_t poll_ns) noexcept {
        // Allow scheduling jitter and work between polls. After a long absence we witnessed just one poll.
        return gap > 4 * poll_ns && gap > 250'000'000 ? poll_ns : gap;
    }

    [[nodiscard]] std::int64_t sample(std::int64_t now, bool progress = false) noexcept {
        if (progress) elapsed_ = 0;
        else if (now > last_) elapsed_ += gap_ns(now - last_, poll_);
        if (now > last_) last_ = now;
        return elapsed_;
    }

private:
    std::int64_t last_, poll_, elapsed_ = 0;
};

}  // namespace jage::platform
