#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <span>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::audio {

class CaptureRing {
public:
    // Only the device publishes complete packets.
    bool push(const float* samples, std::size_t count) {
        auto cursor = written_.load(std::memory_order_relaxed);
        if (count > data_.size() - (cursor - read_.load(std::memory_order_acquire))) return false;
        for (std::size_t i = 0; i < count; ++i) data_[cursor++ % data_.size()] = samples ? samples[i] : 0.0f;
        written_.store(cursor, std::memory_order_release);
        return true;
    }

    std::size_t read(std::span<float> out) {
        auto cursor = read_.load(std::memory_order_relaxed);
        const auto count = std::min(out.size(), written_.load(std::memory_order_acquire) - cursor);
        for (auto& sample : out.first(count)) sample = data_[cursor++ % data_.size()];
        read_.store(cursor, std::memory_order_release);
        return count;
    }

private:
    std::array<float, 8192> data_{};
    std::atomic<std::size_t> read_{0}, written_{0};
};
}  // namespace jage::audio

JAGE_FP_STRICT_END
