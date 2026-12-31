#pragma once

#include <cstdint>

namespace jage::platform::detail {

// Calls `wait_once(left_us)` until it reports (non-zero) or `now()` reaches `until_ns`; an early time-out waits again.
template <class Now, class WaitOnce>
int wait_until(std::int64_t until_ns, Now now, WaitOnce wait_once) {
    for (;;) {
        const std::int64_t left_ns = until_ns - now();
        const int ready = wait_once(left_ns > 0 ? (left_ns + 999) / 1000 : std::int64_t{0});
        if (ready != 0) return ready;
        if (now() >= until_ns) return 0;
    }
}

}  // namespace jage::platform::detail
