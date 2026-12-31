// The fine ripples' tile (manual 37): made once from integer hashes with sums, products, quotients and roots only.
#include "ripple_tile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

#include "jage/core/fp_strict.hpp"
#include "jage/core/saturate.hpp"

// no contraction: the texture is the same bytes on every machine
JAGE_FP_STRICT_BEGIN
namespace jage::water::detail {
namespace {

constexpr std::uint32_t kSide = 512;

float unit(std::uint32_t x, std::uint32_t y, std::uint32_t seed) {
    std::uint32_t h = (x * 0x8da6b343u) ^ (y * 0xd8163841u) ^ (seed * 0xcb1ab31fu);
    h ^= h >> 15; h *= 0x2c1b3c6du;
    h ^= h >> 12; h *= 0x297a2d39u;
    h ^= h >> 15;
    return static_cast<float>(h >> 8) / 16777216.0f;
}

// value noise over the tile, `n` cells a side
float noise(float u, float v, std::uint32_t n, std::uint32_t seed) {
    const float x = (u + 1.0f) * static_cast<float>(n), y = (v + 1.0f) * static_cast<float>(n);
    const std::uint32_t ix = static_cast<std::uint32_t>(x), iy = static_cast<std::uint32_t>(y);
    float tx = x - static_cast<float>(ix), ty = y - static_cast<float>(iy);
    tx = tx * tx * tx * (tx * (tx * 6.0f - 15.0f) + 10.0f);
    ty = ty * ty * ty * (ty * (ty * 6.0f - 15.0f) + 10.0f);
    const std::uint32_t x0 = ix % n, x1 = (ix + 1) % n, y0 = iy % n, y1 = (iy + 1) % n;
    const float a = unit(x0, y0, seed), b = unit(x1, y0, seed), c = unit(x0, y1, seed), d = unit(x1, y1, seed);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty;
}

// one octave of waves: narrow crests along the noise's middle, wide troughs between them, a crest rounded over `round`
struct Octave { std::uint32_t cells; float height; float round; };
constexpr Octave kOctaves[] = {{13, 0.016f, 0.25f}, {23, 0.0095f, 0.25f}, {41, 0.0055f, 0.3f}, {73, 0.0028f, 0.35f}};

// a pattern's slopes along u and v, their root mean square 1 a component
std::vector<float> pattern(std::uint32_t seed) {
    std::vector<float> height(std::size_t{kSide} * kSide);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSide), v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSide);
            const float wu = u + 0.03f * (noise(u, v, 6, seed) - 0.5f) + 0.012f * (noise(u, v, 17, seed + 2) - 0.5f);
            const float wv = v + 0.03f * (noise(u, v, 6, seed + 1) - 0.5f) + 0.012f * (noise(u, v, 17, seed + 3) - 0.5f);
            float h = 0;
            for (const Octave& o : kOctaves) {
                const float q = 2.0f * noise(wu, wv, o.cells, seed + o.cells) - 1.0f;
                h -= o.height * std::sqrt(q * q + o.round * o.round);
            }
            height[std::size_t{y} * kSide + x] = h;
        }
    std::vector<float> slope(height.size() * 2);
    double sum = 0;
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const std::size_t at = (std::size_t{y} * kSide + x) * 2;
            slope[at] = height[std::size_t{y} * kSide + (x + 1) % kSide] - height[std::size_t{y} * kSide + (x + kSide - 1) % kSide];
            slope[at + 1] = height[std::size_t{(y + 1) % kSide} * kSide + x] - height[std::size_t{(y + kSide - 1) % kSide} * kSide + x];
            sum += static_cast<double>(slope[at]) * static_cast<double>(slope[at]) + static_cast<double>(slope[at + 1]) * static_cast<double>(slope[at + 1]);
        }
    const float scale = static_cast<float>(1.0 / std::sqrt(sum / static_cast<double>(slope.size())));
    for (float& s : slope) s *= scale;
    return slope;
}

std::uint8_t byte(float slope) { return core::saturate_cast<std::uint8_t>(std::clamp(slope / kRippleTileStep + 128.5f, 1.0f, 255.0f)); }

}  // namespace

std::vector<assets::Image> ripple_tile_mips() {
    const std::vector<float> first = pattern(101), second = pattern(307);
    std::vector<assets::Image> mips;
    for (std::uint32_t side = kSide; side >= 1; side /= 2) {
        assets::Image level;
        level.width = level.height = side;
        level.format = assets::PixelFormat::RGBA8;
        level.srgb = false;
        level.pixels.resize(std::size_t{side} * side * 4);
        if (side == kSide) {
            for (std::size_t at = 0; at < level.pixels.size(); at += 4) {
                level.pixels[at] = byte(first[at / 2]);
                level.pixels[at + 1] = byte(first[at / 2 + 1]);
                level.pixels[at + 2] = byte(second[at / 2]);
                level.pixels[at + 3] = byte(second[at / 2 + 1]);
            }
        } else {
            // each level the mean of the four texels over it, a half to the even neighbour: rounding tilts no level
            const assets::Image& over = mips.back();
            for (std::uint32_t y = 0; y < side; ++y)
                for (std::uint32_t x = 0; x < side; ++x)
                    for (std::uint32_t c = 0; c < 4; ++c) {
                        const std::size_t a = (std::size_t{y} * 2 * over.width + std::size_t{x} * 2) * 4 + c, b = a + std::size_t{over.width} * 4;
                        const std::uint32_t sum = std::uint32_t{over.pixels[a]} + over.pixels[a + 4] + over.pixels[b] + over.pixels[b + 4], low = sum / 4, rest = sum % 4;
                        level.pixels[(std::size_t{y} * side + x) * 4 + c] = static_cast<std::uint8_t>(low + (rest > 2 || (rest == 2 && low % 2 != 0) ? 1u : 0u));
                    }
        }
        mips.push_back(std::move(level));
    }
    return mips;
}

}  // namespace jage::water::detail
JAGE_FP_STRICT_END
