// The shore surf's foam texture (manual 37, "Shore surf"): made once from integer hashes with sums, products, quotients and roots only.
#include "shore_foam.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>

#include "jage/core/fp_strict.hpp"
#include "jage/core/saturate.hpp"

// no contraction: the texture is the same bytes on every machine
JAGE_FP_STRICT_BEGIN
namespace jage::water::detail {
namespace {

constexpr std::uint32_t kSide = 512;

std::uint32_t mix(std::uint32_t x, std::uint32_t y, std::uint32_t seed) {
    std::uint32_t h = (x * 0x8da6b343u) ^ (y * 0xd8163841u) ^ (seed * 0xcb1ab31fu);
    h ^= h >> 15; h *= 0x2c1b3c6du;
    h ^= h >> 12; h *= 0x297a2d39u;
    h ^= h >> 15;
    return h;
}
float unit(std::uint32_t h) { return static_cast<float>(h >> 8) / 16777216.0f; }
std::uint32_t wrap(std::int32_t i, std::uint32_t n) { const std::int32_t m = static_cast<std::int32_t>(n); return static_cast<std::uint32_t>(((i % m) + m) % m); }

// value noise of period `n` cells
float value(float x, float y, std::uint32_t n, std::uint32_t seed) {
    const float fx = std::floor(x), fy = std::floor(y);
    const std::int32_t ix = static_cast<std::int32_t>(fx), iy = static_cast<std::int32_t>(fy);
    float tx = x - fx, ty = y - fy;
    tx = tx * tx * tx * (tx * (tx * 6.0f - 15.0f) + 10.0f);
    ty = ty * ty * ty * (ty * (ty * 6.0f - 15.0f) + 10.0f);
    const std::uint32_t x0 = wrap(ix, n), x1 = wrap(ix + 1, n), y0 = wrap(iy, n), y1 = wrap(iy + 1, n);
    const float a = unit(mix(x0, y0, seed)), b = unit(mix(x1, y0, seed)), c = unit(mix(x0, y1, seed)), d = unit(mix(x1, y1, seed));
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty;
}

// the round holes of the cells of period `n`, one a cell, its radius 0.3 to 0.75 of a cell: 0 at a hole's centre, 1 at its rim and
// more between the holes, where the foam's walls stand; holes that overlap open the wall between them
float holes(float x, float y, std::uint32_t n, std::uint32_t seed) {
    const float fx = std::floor(x), fy = std::floor(y);
    const std::int32_t ix = static_cast<std::int32_t>(fx), iy = static_cast<std::int32_t>(fy);
    float nearest = 1e9f;
    for (std::int32_t dy = -1; dy <= 1; ++dy)
        for (std::int32_t dx = -1; dx <= 1; ++dx) {
            const std::uint32_t cx = wrap(ix + dx, n), cy = wrap(iy + dy, n);
            const float px = fx + static_cast<float>(dx) + unit(mix(cx, cy, seed)), py = fy + static_cast<float>(dy) + unit(mix(cx, cy, seed + 1u));
            const float radius = 0.3f + 0.45f * unit(mix(cx, cy, seed + 2u));
            nearest = std::min(nearest, std::sqrt((px - x) * (px - x) + (py - y) * (py - y)) / radius);
        }
    return nearest;
}

// every value as frequent as any other: a texel's rank among all, so a threshold t leaves the share t
void equalise(std::vector<float>& v) {
    std::vector<std::uint32_t> order(v.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return v[a] < v[b]; });
    const float last = static_cast<float>(v.size() - 1);
    for (std::size_t rank = 0; rank < order.size(); ++rank) v[order[rank]] = static_cast<float>(rank) / last;
}

std::uint8_t byte(float v) { return core::saturate_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }

}  // namespace

std::vector<assets::Image> shore_foam_mips() {
    const std::size_t count = std::size_t{kSide} * kSide;
    std::vector<float> lace(count), bubbles(count), height(count);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSide), v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSide);
            // the holes bend: the point is moved by a slow noise before they are read
            const float wu = u + 0.05f * (value(u * 5.0f, v * 5.0f, 5, 11) - 0.5f) + 0.02f * (value(u * 14.0f, v * 14.0f, 14, 13) - 0.5f);
            const float wv = v + 0.05f * (value(u * 5.0f, v * 5.0f, 5, 12) - 0.5f) + 0.02f * (value(u * 14.0f, v * 14.0f, 14, 14) - 0.5f);
            // foam in patches, each a wall between round holes of four sizes: the walls of the densest patches are the last to go
            const float wall = std::min({holes(wu * 5.0f, wv * 5.0f, 5, 21), 1.1f * holes(wu * 11.0f, wv * 11.0f, 11, 23), 1.25f * holes(wu * 23.0f, wv * 23.0f, 23, 25),
                                         1.5f * holes(wu * 47.0f, wv * 47.0f, 47, 27), 1.6f}) / 1.6f;
            const float patch = (value(u * 3.0f, v * 3.0f, 3, 31) + 0.5f * value(u * 6.0f, v * 6.0f, 6, 33) + 0.25f * value(u * 12.0f, v * 12.0f, 12, 35)) / 1.75f;
            const std::size_t at = std::size_t{y} * kSide + x;
            lace[at] = wall * (0.3f + 0.7f * patch);
            bubbles[at] = std::min({holes(u * 37.0f, v * 37.0f, 37, 41), 1.3f * holes(u * 89.0f, v * 89.0f, 89, 43), 1.6f}) / 1.6f;
            height[at] = value(u * 10.0f, v * 10.0f, 10, 51) + 0.45f * value(u * 23.0f, v * 23.0f, 23, 53) + 0.2f * value(u * 47.0f, v * 47.0f, 47, 55);
        }
    equalise(lace);
    equalise(bubbles);
    // the ripples' slope by central differences across the tile's seam, scaled so the steepest fills the byte
    std::vector<float> slope(count * 2);
    float steepest = 1e-6f;
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const std::size_t at = std::size_t{y} * kSide + x;
            const float du = height[std::size_t{y} * kSide + (x + 1) % kSide] - height[std::size_t{y} * kSide + (x + kSide - 1) % kSide];
            const float dv = height[std::size_t{(y + 1) % kSide} * kSide + x] - height[std::size_t{(y + kSide - 1) % kSide} * kSide + x];
            slope[at * 2] = du;
            slope[at * 2 + 1] = dv;
            steepest = std::max({steepest, std::fabs(du), std::fabs(dv)});
        }
    std::vector<assets::Image> mips;
    assets::Image top;
    top.width = top.height = kSide;
    top.format = assets::PixelFormat::RGBA8;
    top.srgb = false;
    top.pixels.resize(count * 4);
    for (std::size_t at = 0; at < count; ++at) {
        top.pixels[at * 4] = byte(lace[at]);
        top.pixels[at * 4 + 1] = byte(bubbles[at]);
        top.pixels[at * 4 + 2] = byte(0.5f + 0.5f * slope[at * 2] / steepest);
        top.pixels[at * 4 + 3] = byte(0.5f + 0.5f * slope[at * 2 + 1] / steepest);
    }
    mips.push_back(std::move(top));
    // each level the mean of the four texels over it
    while (mips.back().width > 1) {
        const assets::Image& over = mips.back();
        assets::Image level;
        level.width = level.height = over.width / 2;
        level.format = assets::PixelFormat::RGBA8;
        level.srgb = false;
        level.pixels.resize(std::size_t{level.width} * level.height * 4);
        for (std::uint32_t y = 0; y < level.height; ++y)
            for (std::uint32_t x = 0; x < level.width; ++x)
                for (std::uint32_t c = 0; c < 4; ++c) {
                    const std::size_t a = (std::size_t{y} * 2 * over.width + std::size_t{x} * 2) * 4 + c, b = a + std::size_t{over.width} * 4;
                    const std::uint32_t sum = std::uint32_t{over.pixels[a]} + over.pixels[a + 4] + over.pixels[b] + over.pixels[b + 4];
                    level.pixels[(std::size_t{y} * level.width + x) * 4 + c] = static_cast<std::uint8_t>((sum + 2u) / 4u);
                }
        mips.push_back(std::move(level));
    }
    return mips;
}

}  // namespace jage::water::detail
JAGE_FP_STRICT_END
