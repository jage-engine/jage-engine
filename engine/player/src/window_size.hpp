#pragma once
#include <atomic>
#include <cstdint>

#include "jage/platform/time.hpp"

namespace jage::player {

// Whether the loader waits for a window's size before the game's code: one without a size, splash or not.
[[nodiscard]] inline bool waits_for_window_size(bool window, std::uint32_t width, std::uint32_t height) noexcept { return window && (width == 0 || height == 0); }

// Asks `probe` for a window's size in pixels until both are known, `timeout_ns` passed or `cancel` is set: false without one.
template <class Probe>
[[nodiscard]] bool await_window_size(Probe&& probe, std::int64_t timeout_ns, std::uint32_t& width, std::uint32_t& height, const std::atomic<bool>* cancel = nullptr) {
    const std::int64_t start = platform::monotonic_ns();
    for (probe(width, height); width == 0 || height == 0; probe(width, height)) {
        if (platform::monotonic_ns() - start >= timeout_ns || (cancel != nullptr && cancel->load())) return false;
        platform::sleep_ns(2'000'000);
    }
    return true;
}

}  // namespace jage::player
