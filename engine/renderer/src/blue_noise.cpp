// source: ulichney1993, reed2013, own, manual 15 "LOD cross-fade"

// JAGE's blue noise (manual 15, "LOD cross-fade"): void and cluster on a torus, deterministic.
#include "jage/renderer/blue_noise.hpp"
#include "jage/core/detmath.hpp"

#include <algorithm>
#include <cmath>

namespace jage::renderer {

std::vector<std::uint8_t> blue_noise(std::uint32_t n) {
    const std::size_t count = static_cast<std::size_t>(n) * n;
    // toroidal Gaussian kernel
    const float sigma = 1.9f;
    std::vector<float> kernel(count);
    for (std::uint32_t y = 0; y < n; ++y) for (std::uint32_t x = 0; x < n; ++x) {
        const float dx = static_cast<float>(std::min(x, n - x)), dy = static_cast<float>(std::min(y, n - y));
        kernel[y * n + x] = core::detmath::expf(-(dx * dx + dy * dy) / (2 * sigma * sigma));
    }
    std::vector<std::uint8_t> on(count, 0);
    std::vector<float> energy(count, 0.0f);
    auto splat = [&](std::size_t p, float sign) {
        const std::uint32_t px = static_cast<std::uint32_t>(p % n), py = static_cast<std::uint32_t>(p / n);
        for (std::uint32_t y = 0; y < n; ++y) {
            // the kernel row shifted by px: two runs, no modulo per cell
            const float* k = &kernel[((y + n - py) % n) * n];
            float* e = &energy[y * n];
            for (std::uint32_t x = 0; x < px; ++x) e[x] += sign * k[x + n - px];
            for (std::uint32_t x = px; x < n; ++x) e[x] += sign * k[x - px];
        }
    };
    // initial pattern: 10 % of the cells from a fixed LCG
    std::uint32_t seed = 0x5EED1234u;
    std::size_t ones = count / 10;
    for (std::size_t placed = 0; placed < ones;) {
        seed = seed * 1664525u + 1013904223u;
        const std::size_t p = (seed >> 8) % count;
        if (!on[p]) { on[p] = 1; splat(p, 1); ++placed; }
    }
    auto tightest = [&]() { std::size_t best = 0; float e = -1e30f; for (std::size_t i = 0; i < count; ++i) if (on[i] && energy[i] > e) { e = energy[i]; best = i; } return best; };
    auto largest_void = [&]() { std::size_t best = 0; float e = 1e30f; for (std::size_t i = 0; i < count; ++i) if (!on[i] && energy[i] < e) { e = energy[i]; best = i; } return best; };
    // relax: move the tightest cluster into the largest void until stable
    for (int guard = 0; guard < 4096; ++guard) {
        const std::size_t c = tightest();
        on[c] = 0; splat(c, -1);
        const std::size_t v = largest_void();
        on[v] = 1; splat(v, 1);
        if (v == c) break;
    }
    std::vector<std::uint32_t> rank(count, 0);
    const std::vector<std::uint8_t> prototype = on;
    const std::vector<float> prototype_energy = energy;
    // rank the initial ones by removing the tightest cluster
    for (std::size_t r1 = ones; r1-- > 0;) { const std::size_t c = tightest(); on[c] = 0; splat(c, -1); rank[c] = static_cast<std::uint32_t>(r1); }
    on = prototype;
    energy = prototype_energy;
    // rank the remaining cells by filling the largest voids
    for (std::size_t r2 = ones; r2 < count; ++r2) { const std::size_t v = largest_void(); on[v] = 1; splat(v, 1); rank[v] = static_cast<std::uint32_t>(r2); }
    std::vector<std::uint8_t> out(count);
    for (std::size_t i = 0; i < count; ++i) out[i] = static_cast<std::uint8_t>((rank[i] * 256) / count);
    return out;
}

}  // namespace jage::renderer
