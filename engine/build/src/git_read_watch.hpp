#pragma once
#include <cstdint>

#include "jage/platform/stall_clock.hpp"

namespace jage::build::detail {

// One blob from git cat-file. A closed pipe can still have delivered the last bytes.
class GitReadWatch {
public:
    static constexpr int kPollMs = 1000;
    explicit GitReadWatch(std::int64_t start_ns) : idle_(start_ns, kPollMs * 1'000'000) {}

    [[nodiscard]] bool stopped(std::int64_t now, bool open, bool received) noexcept {
        return (!open && !received) || idle_.sample(now, received) > 120'000'000'000;
    }

private:
    platform::StallClock idle_;
};

}  // namespace jage::build::detail
