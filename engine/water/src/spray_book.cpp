#include "spray_book.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "jage/core/saturate.hpp"

namespace jage::water::detail {
namespace {
constexpr std::uint32_t kFrames = 32, kGrid = 40;
constexpr std::size_t kTexels = std::size_t{kSprayCell} * kSprayCell, kCells = std::size_t{kGrid} * kGrid * kGrid;

struct Random {
    std::uint32_t state;
    float next() noexcept {
        state = state * 747796405u + 2891336453u;
        const std::uint32_t w = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
        return static_cast<float>(((w >> 22u) ^ w) >> 8u) / 16777216.0f;
    }
    float signed_next() noexcept { return 2 * next() - 1; }
};
float smooth(float a, float b, float x) noexcept { const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return t * t * (3 - 2 * t); }
std::uint8_t byte(float v) noexcept { return core::saturate_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }

// How much water stands in each cell of a cube of 2 a side, and what is left of the light of each side in it.
struct Volume {
    std::vector<float> water = std::vector<float>(kCells);
    std::array<std::vector<float>, 6> light;  // from +x, +y, +z, -x, -y, -z
    Volume() { for (std::vector<float>& l : light) l.resize(kCells); }
    [[nodiscard]] static std::size_t at(std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept { return (std::size_t{z} * kGrid + y) * kGrid + x; }
    void shade(float thick) {
        const std::size_t step[3] = {1, kGrid, std::size_t{kGrid} * kGrid};
        for (std::uint32_t axis = 0; axis < 3; ++axis) {
            const std::size_t along = step[axis], u = step[(axis + 1) % 3], v = step[(axis + 2) % 3];
            for (std::uint32_t i = 0; i < kGrid; ++i)
                for (std::uint32_t j = 0; j < kGrid; ++j) {
                    const std::size_t first = i * u + j * v;
                    float above = 0, below = 0;
                    for (std::uint32_t k = 0; k < kGrid; ++k) {
                        const std::size_t lo = first + k * along, hi = first + (kGrid - 1 - k) * along;
                        light[axis + 3][lo] = std::exp(-thick * (below + 0.5f * water[lo]));
                        light[axis][hi] = std::exp(-thick * (above + 0.5f * water[hi]));
                        below += water[lo];
                        above += water[hi];
                    }
                }
        }
    }
    template <typename F>
    void near(float x, float y, float z, F&& f) const {
        const auto cell = [](float p, float& t) {
            const float g = std::clamp((0.5f * p + 0.5f) * kGrid - 0.5f, 0.0f, kGrid - 1.001f), i = std::floor(g);
            t = g - i;
            return core::saturate_cast<std::uint32_t>(i);
        };
        float tx = 0, ty = 0, tz = 0;
        const std::uint32_t ix = cell(x, tx), iy = cell(y, ty), iz = cell(z, tz);
        for (std::uint32_t c = 0; c < 8; ++c)
            f(at(ix + (c & 1u), iy + (c >> 1u & 1u), iz + (c >> 2u)), ((c & 1u) != 0 ? tx : 1 - tx) * ((c >> 1u & 1u) != 0 ? ty : 1 - ty) * ((c >> 2u) != 0 ? tz : 1 - tz));
    }
};

struct Frame {
    std::vector<float> depth = std::vector<float>(kTexels);            // optical depth towards the eye
    std::vector<std::array<float, 6>> light = std::vector<std::array<float, 6>>(kTexels);  // times it
    void clear() { std::fill(depth.begin(), depth.end(), 0.0f); std::fill(light.begin(), light.end(), std::array<float, 6>{}); }
};

void write(SprayBook& book, const Frame& f, std::uint32_t index) {
    const std::uint32_t left = index % kSprayColumns * kSprayCell, top = index / kSprayColumns * kSprayCell;
    for (std::uint32_t y = 0; y < kSprayCell; ++y)
        for (std::uint32_t x = 0; x < kSprayCell; ++x) {
            const std::size_t from = std::size_t{y} * kSprayCell + x, to = ((std::size_t{top} + y) * kSpraySide + left + x) * 4;
            const float u = (static_cast<float>(x) + 0.5f) / kSprayCell * 2 - 1, v = (static_cast<float>(y) + 0.5f) / kSprayCell * 2 - 1;
            const float inside = smooth(1.0f, 0.8f, std::max(std::fabs(u), std::fabs(v)));
            const float d = f.depth[from];
            for (std::size_t c = 0; c < 3; ++c) {
                book.positive[to + c] = byte(d > 1e-5f ? f.light[from][c] / d : 0.6f);
                book.negative[to + c] = byte(d > 1e-5f ? f.light[from][c + 3] / d : 0.6f);
            }
            book.positive[to + 3] = book.negative[to + 3] = byte((1 - std::exp(-d)) * inside);
        }
}

// ---- a torn lump of water on its way up the picture: it comes apart into drops, the finest of them stay behind as haze ----
struct Drop { float x, y, z, vx, vy, vz, size, water; };
void lump(SprayBook& book) {
    Random random{0x5EA5u};
    const auto bell = [&] { return 0.72f * (random.signed_next() + random.signed_next() + random.signed_next()) * 0.8f; };
    std::vector<Drop> drops;
    for (std::uint32_t part = 0; part < 26; ++part) {
        // parts that hang together a little, each with a way of its own
        const float cx = 0.30f * bell(), cy = 0.52f * bell(), cz = 0.30f * bell(), ax = 0.34f * bell(), ay = 0.40f * bell(), az = 0.34f * bell(), r3 = random.next(), wide = 0.03f + 0.15f * r3 * r3;
        const std::uint32_t many = 60 + core::saturate_cast<std::uint32_t>(420 * random.next() * random.next());
        for (std::uint32_t k = 0; k < many; ++k) {
            const float ox = bell(), oy = bell(), oz = bell(), r = random.next();
            // few large drops, many fine ones
            const float size = 0.0045f + 0.020f * r * r * r * r * r * r;
            drops.push_back({cx + wide * ox, cy + 1.7f * wide * oy, cz + wide * oz, ax + 0.26f * ox, ay + 0.34f * oy, az + 0.26f * oz, size, 0.62f});
        }
        for (std::uint32_t k = 0; k < 7; ++k) drops.push_back({cx + wide * bell(), cy + 1.6f * wide * bell(), cz + wide * bell(), 0.6f * ax, 0.6f * ay - 0.12f, 0.6f * az, 0.10f + 0.09f * random.next(), 0.10f});
    }
    Volume volume;
    Frame frame;
    for (std::uint32_t n = 0; n < kFrames; ++n) {
        const float now = (static_cast<float>(n) + 0.5f) / kFrames;
        const auto place = [&](const Drop& d, float (&p)[3]) { p[0] = d.x + d.vx * now; p[1] = d.y + d.vy * now; p[2] = d.z + d.vz * now; };
        std::fill(volume.water.begin(), volume.water.end(), 0.0f);
        for (const Drop& d : drops) {
            float p[3];
            place(d, p);
            volume.near(p[0], p[1], p[2], [&](std::size_t i, float w) { volume.water[i] += w * (d.size > 0.05f ? 1.2f : 0.14f); });
        }
        volume.shade(0.16f);
        frame.clear();
        for (const Drop& d : drops) {
            float p[3];
            place(d, p);
            std::array<float, 6> seen{};
            volume.near(p[0], p[1], p[2], [&](std::size_t i, float w) { for (std::size_t c = 0; c < 6; ++c) seen[c] += w * volume.light[c][i]; });
            // haze widens and thins, a drop is a streak along the way of the whole as long as the picture was taken
            const float grown = 1 + 1.3f * now, size = d.size > 0.05f ? d.size * grown : d.size, thin = d.size > 0.05f ? 1 / (grown * grown) : 1.0f, drawn = d.size > 0.05f ? 0.0f : 0.05f + 1.6f * d.size;
            const float half = 0.5f * kSprayCell, ax = (p[0] + 1) * half, ay = (1 - p[1]) * half, bx = ax + 0.10f * d.vx * half, by = ay + drawn * half, radius = std::max(size * half, 0.55f);
            const float faint = std::min(1.0f, size * half / 0.55f), dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy, longer = 1 + std::sqrt(l2) / (2 * radius);
            const int x0 = std::max(core::saturate_cast<int>(std::min(ax, bx) - 2.2f * radius), 0), x1 = std::min(core::saturate_cast<int>(std::max(ax, bx) + 2.2f * radius) + 1, static_cast<int>(kSprayCell) - 1);
            const int y0 = std::max(core::saturate_cast<int>(std::min(ay, by) - 2.2f * radius), 0), y1 = std::min(core::saturate_cast<int>(std::max(ay, by) + 2.2f * radius) + 1, static_cast<int>(kSprayCell) - 1);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float px = static_cast<float>(x) + 0.5f - ax, py = static_cast<float>(y) + 0.5f - ay, t = l2 > 0 ? std::clamp((px * dx + py * dy) / l2, 0.0f, 1.0f) : 0.0f;
                    const float ox = px - t * dx, oy = py - t * dy, w = d.water * thin * faint / longer * std::exp(-1.3f * (ox * ox + oy * oy) / (radius * radius));
                    if (w < 1e-4f) continue;
                    const std::size_t i = static_cast<std::size_t>(y) * kSprayCell + static_cast<std::size_t>(x);
                    frame.depth[i] += w;
                    for (std::size_t c = 0; c < 6; ++c) frame.light[i][c] += w * seen[c];
                }
        }
        write(book, frame, n);
    }
}

// ---- a cloud of fine spray: a ball that noise eats away as it widens ----
struct Lattice {
    static constexpr std::uint32_t kSide = 32;
    std::vector<float> v = std::vector<float>(std::size_t{kSide} * kSide * kSide);
    explicit Lattice(std::uint32_t seed) { Random r{seed}; for (float& x : v) x = r.next(); }
    [[nodiscard]] float at(float x, float y, float z) const noexcept {
        const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
        const auto wrap = [](float f, std::uint32_t more) { return (static_cast<std::uint32_t>(static_cast<std::int32_t>(f)) + more) % kSide; };
        const auto ease = [](float t) { return t * t * (3 - 2 * t); };
        const float tx = ease(x - fx), ty = ease(y - fy), tz = ease(z - fz);
        float out = 0;
        for (std::uint32_t c = 0; c < 8; ++c) {
            const std::uint32_t a = c & 1u, b = c >> 1u & 1u, d = c >> 2u;
            out += (a != 0 ? tx : 1 - tx) * (b != 0 ? ty : 1 - ty) * (d != 0 ? tz : 1 - tz) * v[(std::size_t{wrap(fz, d)} * kSide + wrap(fy, b)) * kSide + wrap(fx, a)];
        }
        return out;
    }
};
void cloud(SprayBook& book) {
    const Lattice noise(0xC10Du);
    Volume volume;
    Frame frame;
    for (std::uint32_t n = 0; n < kFrames; ++n) {
        const float t = static_cast<float>(n) / (kFrames - 1);
        for (std::uint32_t k = 0; k < kGrid; ++k)
            for (std::uint32_t j = 0; j < kGrid; ++j)
                for (std::uint32_t i = 0; i < kGrid; ++i) {
                    const auto middle = [](std::uint32_t c) { return (static_cast<float>(c) + 0.5f) / kGrid * 2 - 1; };
                    const float x = middle(i), y = middle(j), z = middle(k), r = std::sqrt(x * x + y * y * 1.25f + z * z);
                    // it turns over: up in the middle, out and down at its sides
                    const float px = x * (1 - 0.35f * t), py = y - 0.7f * t * (1 - 1.5f * r), pz = z * (1 - 0.35f * t);
                    const float big = noise.at(px * 1.7f + 5, py * 1.7f + 9, pz * 1.7f + 0.8f * t), mid = noise.at(px * 3.9f + 11, py * 3.9f + 3 - 0.9f * t, pz * 3.9f + 7), small = noise.at(px * 8.3f + 1, py * 8.3f + 13 - 1.6f * t, pz * 8.3f + 17);
                    // thickest in the middle and nowhere a rim: the noise eats it away from outside in
                    const float round = std::max(0.0f, 1 - 1.08f * r * r), body = 0.30f + 2.6f * (0.50f * big + 0.33f * mid + 0.17f * small - 0.5f) + 0.55f * (round - 0.5f) - 0.12f * t;
                    volume.water[Volume::at(i, j, k)] = round * std::sqrt(round) * smooth(-0.05f, 0.8f, body) * (0.55f + 0.9f * mid) * 0.9f;
                }
        volume.shade(0.20f);
        frame.clear();
        for (std::uint32_t y = 0; y < kSprayCell; ++y)
            for (std::uint32_t x = 0; x < kSprayCell; ++x) {
                float u = (static_cast<float>(x) + 0.5f) / kSprayCell * 2 - 1, v = 1 - (static_cast<float>(y) + 0.5f) / kSprayCell * 2;
                // wisps finer than the cube's cells
                const float wx = 0.20f * (noise.at(u * 4.5f + 21, v * 4.5f - 1.2f * t, 3.5f) - 0.5f) + 0.12f * (noise.at(u * 10 + 5, v * 10 - 2.2f * t, 9.5f) - 0.5f) + 0.05f * (noise.at(u * 23, v * 23 - 4 * t, 1.5f) - 0.5f);
                const float wy = 0.20f * (noise.at(u * 4.5f + 2, v * 4.5f - 1.2f * t, 13.5f) - 0.5f) + 0.12f * (noise.at(u * 10 + 15, v * 10 - 2.2f * t, 19.5f) - 0.5f) + 0.05f * (noise.at(u * 23, v * 23 - 4 * t, 11.5f) - 0.5f);
                const float thin = 0.45f + 1.1f * noise.at(u * 7 + 8, v * 7 - 1.8f * t, 25.5f);
                u += wx;
                v += wy;
                const std::size_t to = std::size_t{y} * kSprayCell + x;
                // from the eye into it: what stands before hides what stands behind
                float gone = 0;
                for (std::uint32_t k = kGrid; k-- > 0;) {
                    float w = 0;
                    std::array<float, 6> seen{};
                    const float gx = std::clamp((0.5f * u + 0.5f) * kGrid - 0.5f, 0.0f, kGrid - 1.001f), gy = std::clamp((0.5f * v + 0.5f) * kGrid - 0.5f, 0.0f, kGrid - 1.001f);
                    const std::uint32_t ix = core::saturate_cast<std::uint32_t>(std::floor(gx)), iy = core::saturate_cast<std::uint32_t>(std::floor(gy));
                    const float tx = gx - std::floor(gx), ty = gy - std::floor(gy);
                    for (std::uint32_t c = 0; c < 4; ++c) {
                        const std::size_t i = Volume::at(ix + (c & 1u), iy + (c >> 1u), k);
                        const float s = ((c & 1u) != 0 ? tx : 1 - tx) * ((c >> 1u) != 0 ? ty : 1 - ty), here = s * volume.water[i];
                        w += here;
                        for (std::size_t q = 0; q < 6; ++q) seen[q] += here * volume.light[q][i];
                    }
                    if (w <= 0) continue;
                    const float d = 0.17f * thin * w, share = std::exp(-gone);
                    gone += d;
                    frame.depth[to] += d;
                    for (std::size_t q = 0; q < 6; ++q) frame.light[to][q] += 0.17f * thin * seen[q] * share;
                }
                // the light of what is seen, not of what is hidden
                if (gone > 1e-5f) for (float& l : frame.light[to]) l *= gone / (1 - std::exp(-gone));
            }
        write(book, frame, kFrames + n);
    }
}
}  // namespace

SprayBook spray_book() {
    SprayBook book;
    book.positive.resize(std::size_t{kSpraySide} * kSpraySide * 4);
    book.negative.resize(book.positive.size());
    lump(book);
    cloud(book);
    return book;
}
}  // namespace jage::water::detail
