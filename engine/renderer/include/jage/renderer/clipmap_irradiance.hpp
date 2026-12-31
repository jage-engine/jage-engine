#pragma once
#include <array>
#include <span>

#include "jage/renderer/scene_clipmap.hpp"

namespace jage::renderer {

[[nodiscard]] constexpr unsigned clipmap_emitter_cap(SceneClipmapTier tier) noexcept {
    return tier == SceneClipmapTier::Low ? 23u : tier == SceneClipmapTier::Medium ? 5u : 1u;
}

// One history per stationary receiver of cosine-distributed rays. Reset when its position or normal changes.
class ClipmapIrradiance {
public:
    void reset() noexcept { valid_ = false; }

    [[nodiscard]] static std::array<double, 3> mean(std::span<const ClipmapRayResult> rays) noexcept {
        if (rays.empty()) return {};
        std::array<double, 3> sum{};
        for (const auto& r : rays) for (std::size_t k = 0; k < 3; ++k) sum[k] += static_cast<double>(r.radiance[k]);
        for (std::size_t k = 0; k < 3; ++k) sum[k] /= static_cast<double>(rays.size());
        return sum;
    }

    [[nodiscard]] std::array<double, 3> update(const std::array<double, 3>& sample, unsigned cap) noexcept {
        if (!valid_ || cap <= 1) value_ = sample;
        else for (std::size_t k = 0; k < 3; ++k) value_[k] += (sample[k] - value_[k]) / static_cast<double>(cap);
        valid_ = true;
        return value_;
    }

private:
    std::array<double, 3> value_{};
    bool valid_ = false;
};

}
