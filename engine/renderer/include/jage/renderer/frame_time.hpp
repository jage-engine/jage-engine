#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>

#include "jage/platform/time.hpp"

namespace jage::renderer {

// What a frame has for an upload step (manual 15, "Loader threads"). A step hands over what the loader threads finished; the hand-over, and
// what the step copies itself, all of it where a device makes its objects on its own thread, end with that time, one part at least.
struct FrameTime {
    static constexpr std::int64_t kWhole = std::numeric_limits<std::int64_t>::max();
    std::int64_t left_ns = kWhole;  // from the call on
    bool covered = false;           // nothing a player watches: the loader threads take every core
    bool recorded = true;           // false: no frame is recorded between the steps, so no pipeline is waited for

    // A frame of `period_ns` that began `elapsed_ns` ago has the rest of it, an eighth at least: a game that is late already goes on loading.
    [[nodiscard]] static FrameTime of_frame(std::int64_t period_ns, std::int64_t elapsed_ns) noexcept {
        FrameTime t;
        t.left_ns = std::max(period_ns / 8, period_ns - std::max<std::int64_t>(0, elapsed_ns));
        return t;
    }
    [[nodiscard]] std::int64_t until() const {  // on platform::monotonic_ns
        const std::int64_t now = platform::monotonic_ns();
        return left_ns > kWhole - now ? kWhole : now + left_ns;
    }
};

}  // namespace jage::renderer
