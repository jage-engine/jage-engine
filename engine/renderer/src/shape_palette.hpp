// source: own, manual 15 "Blend shapes before skinning"
#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace jage::renderer {

struct ShapeFrameRow {
    float threshold, extent;
    std::uint32_t offset, count;
};

// Calls add(frame, coefficient) for the frames each channel's weight lies between; ends[c] is one past channel c's last frame.
void each_shape_frame(std::span<const std::size_t> ends, std::span<const float> weights, const auto& threshold, const auto& add) {
    std::size_t i = 0;
    for (std::size_t channel = 0; channel < weights.size(); ++channel) {
        const auto end = ends[channel];
        const float weight = weights[channel];
        if (weight != 0 && std::isfinite(weight)) {
            std::size_t k = i;
            while (k + 1 < end && weight > threshold(k)) ++k;
            const float lower = k == i ? 0 : threshold(k - 1);
            const float t = (weight - lower) / (threshold(k) - lower);
            if (k != i) add(k - 1, 1 - t);
            add(k, t);
        }
        i = end;
    }
}

std::uint32_t append_shape_palette(std::span<const ShapeFrameRow> frames, std::span<const std::size_t> ends,
                                   std::span<const float> weights, std::vector<float>& palette, float& extent);

}  // namespace jage::renderer
