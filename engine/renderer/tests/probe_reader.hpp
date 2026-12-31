#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "jage/renderer/renderer.hpp"
#include "velocity_reader.hpp"

namespace jage::renderer::test {

// Mip 0 of a reflection probe's chain towards a direction, in the picture's units: the octahedral encoding inside the padded square.
[[nodiscard]] inline std::array<float, 3> chain_texel(const ReflectionProbeReadback& r, float x, float y, float z) {
    const float s = std::fabs(x) + std::fabs(y) + std::fabs(z);
    x /= s; y /= s; z /= s;
    const float t = std::clamp(-z, 0.0f, 1.0f);
    const float u = std::clamp((x + (x >= 0 ? t : -t)) * 0.5f + 0.5f, 0.0f, 1.0f), v = std::clamp((y + (y >= 0 ? t : -t)) * 0.5f + 0.5f, 0.0f, 1.0f);
    const std::uint32_t inner = r.layout.size[0] - 2;
    const std::size_t ix = 1 + std::min(static_cast<std::size_t>(u * static_cast<float>(inner)), static_cast<std::size_t>(inner - 1));
    const std::size_t iy = 1 + std::min(static_cast<std::size_t>(v * static_cast<float>(inner)), static_cast<std::size_t>(inner - 1));
    const std::size_t o = (iy * r.layout.width + ix) * 4;
    return {half_bits(r.chain[o]), half_bits(r.chain[o + 1]), half_bits(r.chain[o + 2])};
}

}  // namespace jage::renderer::test
