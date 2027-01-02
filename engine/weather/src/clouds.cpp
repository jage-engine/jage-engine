// The cloud types' columns, the weather map and the baked shape noise (manual 38, "The cloud model").
#include "jage/weather/clouds.hpp"
#include "cloud_domes.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"

namespace jage::weather {

namespace detail {
std::uint32_t mix32(std::uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
float unit(std::uint32_t h) { return static_cast<float>(h >> 8) * (1.0f / 16777216.0f); }
}  // namespace detail

namespace {
using detail::Dome;
using detail::mix32;
using detail::unit;

std::uint32_t lattice(std::int64_t x, std::int64_t z, std::uint32_t seed) {
    return mix32(static_cast<std::uint32_t>(x) * 0x9e3779b1u + mix32(static_cast<std::uint32_t>(z) * 0x85ebca77u + seed));
}
float quintic(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
float lerpf(float a, float b, float t) { return a + (b - a) * t; }

// gradient noise over the plan in metres with a cell of `cell` metres, mean 0.5: eight directions at the points of a lattice the seed
// shifts, for at a point the noise is its mean and the world's origin would be one under every seed
float gradient2(double x, double z, double cell, std::uint32_t seed) {
    const double fx = x / cell + static_cast<double>(unit(mix32(seed ^ 0x68e31da4u))), fz = z / cell + static_cast<double>(unit(mix32(seed ^ 0x1b56c4e9u)));
    const double ix = std::floor(fx), iz = std::floor(fz);
    const float px = static_cast<float>(fx - ix), pz = static_cast<float>(fz - iz), u = quintic(px), v = quintic(pz);
    const auto i = static_cast<std::int64_t>(ix), k = static_cast<std::int64_t>(iz);
    const auto corner = [&](std::int64_t di, std::int64_t dk) {
        static constexpr float kD = 0.70710677f;
        static constexpr float kDirections[8][2] = {{1, 0}, {kD, kD}, {0, 1}, {-kD, kD}, {-1, 0}, {-kD, -kD}, {0, -1}, {kD, -kD}};
        const float* g = kDirections[lattice(i + di, k + dk, seed) >> 29];
        return g[0] * (px - static_cast<float>(di)) + g[1] * (pz - static_cast<float>(dk));
    };
    return 0.5f + lerpf(lerpf(corner(0, 0), corner(1, 0), u), lerpf(corner(0, 1), corner(1, 1), u), v);
}
// fractal gradient noise, mean 0.5, the octaves halving from `cell` and each turned against the last, so no outline follows an axis
float fbm2(double x, double z, double cell, int octaves, std::uint32_t seed) {
    float sum = 0, amp = 0.5f, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * gradient2(x, z, cell, seed + static_cast<std::uint32_t>(o) * 131u);
        norm += amp;
        cell *= 0.5;
        amp *= 0.5f;
        const double turned = 0.8 * x - 0.6 * z;
        z = 0.6 * x + 0.8 * z;
        x = turned;
    }
    return sum / norm;
}
constexpr double kTypeCell = 22000.0, kGatherCell = 8000.0;
constexpr double kLevelCell = 2600.0;                         // m, groups of clouds whose bases lie close together
constexpr float kLevelOwn = 0.2f;                             // the share of a base's place that is the cloud's own
constexpr double kVigourCell = 14000.0;                       // m, regions of tall clouds and of low ones
constexpr double kRowLong = 3200.0, kRowWide = 1100.0;        // m, the small clouds' groups along and across the sky's rows

// a value clamped to [0, 1], NaN as 0: a NaN never reaches a float-to-int cast
float unit01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }
// a level of -1 to 1 as 1 to 255, 128 the middle
std::uint8_t level_byte(float v) { return static_cast<std::uint8_t>(128.0f + std::clamp(v, -1.0f, 1.0f) * 127.0f + 0.5f); }
std::uint8_t byte_of(float v) { return static_cast<std::uint8_t>(unit01(v) * 255.0f + 0.5f); }

// ---- the field of single clouds (manual 38, "The field of clouds") ------------------------------------------------------------
// A cloud is a few domes, each as wide as the cover's reach less its offset: a higher cover moves every outline out by the same metres.
struct CloudSize { double cell; float chance, width; };   // one place a cell in m, its chance to hold a cloud, that cloud's width in m
constexpr CloudSize kCloudSizes[5] = {{700.0, 0.36f, 320.0f}, {1100.0, 0.60f, 560.0f}, {1900.0, 0.83f, 950.0f}, {3900.0, 0.56f, 1600.0f}, {11000.0, 0.37f, 2600.0f}};
constexpr double kYoungCell = 400.0;       // the young clouds a higher cover adds: one a cell, at offsets of 0 to kYoungMost
constexpr float kYoungMost = 700.0f, kDomeBlend = 150.0f, kDomeSteepest = 2.5f;   // m, m and a dome's height over its radius
constexpr float kScrapGap = 200.0f;        // m that lie at least between a scrap's outline and a much larger cloud's
constexpr double kGrownMargin = 2700.0;    // m further that the large clouds are looked for, so every box drops the same scraps
constexpr float kDomeWiden = 75.0f, kTopReach = 130.0f;   // clouds.slang's kHeapWiden, and the reach whose tops the map keeps (a cover of 0.35)
constexpr float kMassReach = 200.0f;       // m, the reach whose outlines say which domes have grown together (a cover of 0.63)
constexpr float kC1 = 0.9238795f, kC2 = 0.70710677f, kC3 = 0.38268343f;
constexpr float kTurns[16][2] = {{1, 0}, {kC1, kC3}, {kC2, kC2}, {kC3, kC1}, {0, 1}, {-kC3, kC1}, {-kC2, kC2}, {-kC1, kC3},
                                 {-1, 0}, {-kC1, -kC3}, {-kC2, -kC2}, {-kC3, -kC1}, {0, -1}, {kC3, -kC1}, {kC2, -kC2}, {kC1, -kC3}};
struct Draw {
    std::uint32_t h;
    float operator()() { h = mix32(h + 0x9e3779b9u); return unit(h); }
};

// the domes that reach into the box at (x, z) with a side of `side` metres nearer than `far`
void domes_near(std::uint32_t seed, double x, double z, double side, float far, std::vector<Dome>& out) {
    out.clear();
    const auto add = [&](double dx, double dz, float offset, float steep, float level, double cx, double cz) {
        const double ax = std::max(std::max(x - dx, dx - x - side), 0.0), az = std::max(std::max(z - dz, dz - z - side), 0.0);
        const double most = static_cast<double>(far - offset);
        if (most > 0.0 && ax * ax + az * az < most * most) out.push_back({static_cast<float>(dx - x), static_cast<float>(dz - z), offset, steep, level, static_cast<float>(cx - x), static_cast<float>(cz - z)});
    };
    const auto cells = [&](double cell, double margin, std::uint32_t salt, const auto& at) {
        // the seed shifts each lattice: with a corner in common no cloud would stand on it under any seed
        const std::uint32_t own = seed * 0x27d4eb2fu + salt;
        const double sx = static_cast<double>(unit(mix32(own ^ 0x68e31da4u))) * cell, sz = static_cast<double>(unit(mix32(own ^ 0x1b56c4e9u))) * cell;
        const auto lo = [&](double v) { return core::saturate_cast<std::int64_t>(std::floor((v - margin) / cell)); };
        const auto hi = [&](double v) { return core::saturate_cast<std::int64_t>(std::floor((v + side + margin) / cell)); };
        for (std::int64_t k = lo(z - sz); k <= hi(z - sz); ++k)
            for (std::int64_t i = lo(x - sx); i <= hi(x - sx); ++i) {
                Draw u{lattice(i, k, own)};
                const double cx = (static_cast<double>(i) + 0.12 + 0.76 * static_cast<double>(u())) * cell + sx;
                at(cx, (static_cast<double>(k) + 0.12 + 0.76 * static_cast<double>(u())) * cell + sz, u);
            }
    };
    const auto reach = static_cast<double>(far);
    const float* rows = kTurns[mix32(seed * 0x27d4eb2fu + 811u) >> 28];
    const auto spread = [](float n, float gain) { return unit01(0.5f + gain * (n - 0.5f)); };
    // a cloud's base stands by its group's height and a little by its own lot
    const auto level_of = [&](double cx, double cz, std::uint32_t lot) {
        return (1.0f - kLevelOwn) * (2.0f * spread(gradient2(cx, cz, kLevelCell, seed * 0x27d4eb2fu + 401u), 1.9f) - 1.0f) + kLevelOwn * (2.0f * unit(mix32(lot ^ 0x3c6ef372u)) - 1.0f);
    };
    // a scrap that would touch a much larger cloud is none: its skirt would hang at that cloud's side
    struct Grown { double x, z; float radius; };
    std::vector<Grown> grown;
    const auto beside_grown = [&](double cx, double cz, float radius) {
        return std::any_of(grown.begin(), grown.end(), [&](const Grown& g) {
            const double dx = cx - g.x, dz = cz - g.z, touch = static_cast<double>(g.radius + radius + kScrapGap);
            return g.radius > 1.8f * radius && dx * dx + dz * dz < touch * touch;
        });
    };
    for (std::uint32_t k = 0; k < 5; ++k) {
        const std::uint32_t c = 4 - k;
        const CloudSize& size = kCloudSizes[c];
        const double margin = reach + 1.1 * static_cast<double>(size.width) + (c >= 2 ? kGrownMargin : 0.0);
        cells(size.cell, margin, 1009u + c * 977u, [&](double cx, double cz, Draw& u) {
            const float lot = u();
            if (lot > 1.95f * size.chance || cx < x - margin || cx > x + side + margin || cz < z - margin || cz > z + side + margin) return;
            // wide cells gather the clouds and leave gaps
            if (lot > size.chance * (0.2f + 1.6f * spread(gradient2(cx, cz, kGatherCell, seed * 0x27d4eb2fu + 53u), 1.8f)) && c >= 2) return;
            // the small ones stand in rows, from a sixth to the whole of the widest and most of them flat; the large ones grow by region
            const bool small = c < 2;
            if (small) {
                const double along = cx * static_cast<double>(rows[0]) + cz * static_cast<double>(rows[1]), across = cz * static_cast<double>(rows[0]) - cx * static_cast<double>(rows[1]);
                if (lot > size.chance * (0.05f + 1.9f * spread(gradient2(along * (kRowWide / kRowLong), across, kRowWide, seed * 0x27d4eb2fu + 211u), 2.4f))) return;
            }
            const float vigour = spread(gradient2(cx, cz, kVigourCell, seed * 0x27d4eb2fu + 307u), 2.2f), drawn = u();
            const float width = size.width * (small ? 0.35f + 1.5f * drawn * drawn : (0.72f + 0.6f * drawn) * (0.75f + 0.45f * vigour));
            // three forms: flat and wide, a broad shoulder with towers beside its middle, a single heap
            const float form = u();
            const bool flat = form < 0.35f, towers = !flat && form < 0.8f;
            const float high = width * (0.42f + 0.38f * unit01((width - 400.0f) / 1200.0f)) * (0.7f + 0.6f * u()) * (flat ? 0.7f : 1.0f) * (small ? 0.75f + 0.5f * drawn : 0.55f + 0.8f * vigour);
            const int domes = width < 400.0f ? 2 : width < 800.0f ? 3 : width < 1400.0f ? 5 : 7;
            const float* axis = kTurns[mix32(u.h) >> 28];
            if (c < 2 && beside_grown(cx, cz, 0.45f * width)) return;
            const float level = level_of(cx, cz, u.h);
            for (int d = 0; d < domes; ++d) {
                const float radius = width * (d == 0 ? 0.30f + 0.08f * u() : (towers && d == 1 ? 0.21f : 0.15f) + (towers && d == 1 ? 0.08f : 0.14f) * u()), off = d == 0 ? 0.0f : width * (0.2f + 0.24f * u());
                const float lift = u(), share = flat ? 0.65f + 0.35f * lift : !towers ? (d == 0 ? 1.0f : 0.35f + 0.55f * lift)
                                              : d == 0 ? 0.45f + 0.2f * lift : d == 1 ? 1.0f : d == 2 ? 0.55f + 0.35f * lift : 0.3f + 0.35f * lift;
                const float* turn = kTurns[mix32(u.h ^ 0x68e31da4u) >> 28];
                const float along = turn[0] * off * 1.25f, across = turn[1] * off * 0.8f;
                const double dx = cx + static_cast<double>(along * axis[0] - across * axis[1]), dz = cz + static_cast<double>(along * axis[1] + across * axis[0]);
                if (c >= 2) grown.push_back({dx, dz, radius});
                add(dx, dz, -radius, std::min(high * share / radius, kDomeSteepest), level, cx, cz);
            }
        });
    }
    if (far > 0.0f) cells(kYoungCell, reach, 7919u, [&](double cx, double cz, Draw& u) {
        const float offset = kYoungMost * u();
        const std::uint32_t lot = u.h;
        if (!beside_grown(cx, cz, 0.0f)) add(cx, cz, offset, 0.9f + 0.7f * u(), level_of(cx, cz, lot), cx, cz);
    });
}

}  // namespace

// the domes that can be the nearest somewhere in the square at (x, z) from the box's corner, or blend with that one
void detail::domes_of(const std::vector<Dome>& all, float x, float z, float side, std::vector<Dome>& out) {
    out.clear();
    const float mx = x + 0.5f * side, mz = z + 0.5f * side, half = 0.70710677f * side;
    const auto from = [&](const Dome& d) { return std::sqrt((d.x - mx) * (d.x - mx) + (d.z - mz) * (d.z - mz)); };
    float most = WeatherMap::kFar;
    for (const Dome& d : all) most = std::min(most, from(d) + half + d.offset);
    for (const Dome& d : all)
        if (from(d) - half + d.offset <= std::max(most + kDomeBlend, kMassReach)) out.push_back(d);
}

namespace {
// a dome's height over its own at `inside` metres from its outline: clouds.slang's heap_dome at its surface
float dome_share(float inside, float size) {
    const float rho = unit01(1.0f - inside / size);
    return static_cast<float>(core::detmath::exp(0.4 * core::detmath::log(std::max(1.0 - static_cast<double>(rho * rho * std::sqrt(rho)), 1e-6))));
}
}  // namespace

// the nearest dome at a point from the box's corner; where two meet, their offset and steepness blend. The steepness carries the
// height of the highest dome over the point: a scrap at a tall cloud's side never cuts it off
void detail::field_at(const std::vector<Dome>& domes, float x, float z, float far, WeatherMapTexel& t) {
    const auto reach_of = [&](const Dome& d) { return std::sqrt((d.x - x) * (d.x - x) + (d.z - z) * (d.z - z)) + d.offset; };
    float best = far;
    for (const Dome& d : domes) best = std::min(best, reach_of(d));
    t.reach = best;
    if (best >= far) return;
    float sum = 0, offset = 0, steep = 0, level = 0, cloud_x = 0, cloud_z = 0;
    for (const Dome& d : domes) {
        const float w = std::max(1.0f - (reach_of(d) - best) / kDomeBlend, 0.0f);
        sum += w * w;
        offset += w * w * d.offset;
        steep += w * w * d.steep;
        level += w * w * d.level;
        cloud_x += w * w * d.cloud_x;
        cloud_z += w * w * d.cloud_z;
    }
    // where domes have grown together the point belongs to the largest: its size is what the light and the lobes go by
    const float own = offset / sum;
    t.offset = own;
    for (const Dome& d : domes) {
        const float in = unit01((kMassReach - reach_of(d)) / kDomeBlend);
        if (d.offset < own) t.offset = std::min(t.offset, own + (d.offset - own) * in * in * (3.0f - 2.0f * in));
    }
    t.steep = steep / sum;
    t.level = level / sum;
    t.centre_x = cloud_x / sum - x;
    t.centre_z = cloud_z / sum - z;
    const float reach = std::max(kTopReach, best + 20.0f), size = reach - t.offset;
    float top = 0;
    for (const Dome& d : domes) {
        const float inside = reach - reach_of(d), wide = reach - d.offset;
        if (inside <= 0.0f || wide <= kDomeWiden) continue;
        const float high = (wide - kDomeWiden) * d.steep * dome_share(inside, wide), two = high * high, four = two * two;
        top += four * four;
    }
    if (top > 0.0f && size > kDomeWiden + 1.0f) t.steep = std::min(std::sqrt(std::sqrt(std::sqrt(top))) / ((size - kDomeWiden) * dome_share(reach - best, size)), WeatherMap::kSteepest);
}

namespace {

// ---- the shape noise: tileable gradient and cellular noise on a lattice of `period` cells ------------------------------------------
std::uint32_t lattice3(int x, int y, int z, int period, std::uint32_t seed) {
    const auto w = [period](int v) { return static_cast<std::uint32_t>(((v % period) + period) % period); };
    return mix32(w(x) * 0x9e3779b1u + mix32(w(y) * 0x85ebca77u + mix32(w(z) * 0xc2b2ae3du + seed)));
}
float grad_dot(std::uint32_t h, float x, float y, float z) {
    switch (h % 12u) {
        case 0: return x + y; case 1: return -x + y; case 2: return x - y; case 3: return -x - y;
        case 4: return x + z; case 5: return -x + z; case 6: return x - z; case 7: return -x - z;
        case 8: return y + z; case 9: return -y + z; case 10: return y - z; default: return -y - z;
    }
}
// gradient noise in [-1, 1] at a point in cells
float perlin3(float px, float py, float pz, int period, std::uint32_t seed) {
    const int ix = core::saturate_cast<int>(std::floor(px)), iy = core::saturate_cast<int>(std::floor(py)), iz = core::saturate_cast<int>(std::floor(pz));
    const float fx = px - static_cast<float>(ix), fy = py - static_cast<float>(iy), fz = pz - static_cast<float>(iz);
    const float u = quintic(fx), v = quintic(fy), w = quintic(fz);
    float c[8];
    for (int k = 0; k < 8; ++k) {
        const int dx = k & 1, dy = (k >> 1) & 1, dz = k >> 2;
        c[k] = grad_dot(lattice3(ix + dx, iy + dy, iz + dz, period, seed), fx - static_cast<float>(dx), fy - static_cast<float>(dy), fz - static_cast<float>(dz));
    }
    return lerpf(lerpf(lerpf(c[0], c[1], u), lerpf(c[2], c[3], u), v), lerpf(lerpf(c[4], c[5], u), lerpf(c[6], c[7], u), v), w);
}
// inverted cellular noise: 1 at a feature point, 0 a cell away
float worley3(float px, float py, float pz, int period, std::uint32_t seed) {
    const int ix = core::saturate_cast<int>(std::floor(px)), iy = core::saturate_cast<int>(std::floor(py)), iz = core::saturate_cast<int>(std::floor(pz));
    float best = 1.0f;
    for (int k = 0; k < 27; ++k) {
        const int cx = ix + k % 3 - 1, cy = iy + (k / 3) % 3 - 1, cz = iz + k / 9 - 1;
        const std::uint32_t h = lattice3(cx, cy, cz, period, seed);
        const float dx = static_cast<float>(cx) + unit(h) - px;
        const float dy = static_cast<float>(cy) + unit(mix32(h ^ 0x68e31da4u)) - py;
        const float dz = static_cast<float>(cz) + unit(mix32(h ^ 0x1b56c4e9u)) - pz;
        best = std::min(best, dx * dx + dy * dy + dz * dz);
    }
    return 1.0f - std::min(std::sqrt(best), 1.0f);
}
// a texel's Worley octaves from `cells` per tile, weighted 0.625, 0.25 and 0.125
float worley_fbm(float x, float y, float z, int cells, int octaves, std::uint32_t seed) {
    static constexpr float kWeights[3] = {0.625f, 0.25f, 0.125f};
    float sum = 0, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        const int c = cells << o;
        sum += kWeights[o] * worley3(x * static_cast<float>(c), y * static_cast<float>(c), z * static_cast<float>(c), c, seed + static_cast<std::uint32_t>(o) * 977u);
        norm += kWeights[o];
    }
    return sum / norm;
}

}  // namespace

CloudTypeColumns cloud_type_columns(float altitude, float thickness) {
    const float k = thickness / 1800.0f;
    CloudTypeColumns c;
    c[0] = {std::max(100.0f, altitude * 0.47f), 300.0f * k, 600.0f * k, 0.15f, 0.55f, 0.0f};
    c[1] = {std::max(100.0f, altitude * 0.8f), 500.0f * k, 1200.0f * k, 0.1f, 0.5f, 0.0f};
    c[2] = {std::max(100.0f, altitude), 540.0f * k, 2520.0f * k, 0.06f, 0.55f, 0.0f};
    c[3] = {std::max(100.0f, altitude * 0.73f), 7000.0f * k, 9500.0f * k, 0.03f, 0.65f, 1.0f};
    return c;
}

CloudTypeColumn cloud_type_column(const CloudTypeColumns& a, float type) {
    const float t = unit01(type) * 3.0f;
    const std::size_t i = std::min<std::size_t>(2, static_cast<std::size_t>(t));
    const float f = t - static_cast<float>(i);
    const CloudTypeColumn& p = a[i];
    const CloudTypeColumn& q = a[i + 1];
    return {lerpf(p.base, q.base, f), lerpf(p.thin, q.thin, f), lerpf(p.thick, q.thick, f), lerpf(p.ramp, q.ramp, f), lerpf(p.taper, q.taper, f), lerpf(p.anvil, q.anvil, f)};
}

// a logistic fit of the share of the plan under each reach (weather.clouds checks it)
float cloud_reach(float coverage) {
    const double c = std::clamp(static_cast<double>(unit01(coverage)), 0.001, 0.999);
    return static_cast<float>(132.0 + 126.0 * core::detmath::log(c / (1.0 - c)));
}
float cloud_share(float reach) { return static_cast<float>(1.0 / (1.0 + core::detmath::exp((132.0 - static_cast<double>(reach)) / 126.0))); }
float cloud_placement(std::uint32_t seed, double x, double z) { return 1.0f - cloud_share(weather_map_texel(WeatherMapInputs{seed, 0.0f}, x, z).reach); }

WeatherMapInputs weather_map_inputs(const ResolvedWeather& w) { return {w.seed, w.cloud_type}; }

std::array<std::int64_t, 2> weather_map_origin(double centre_x, double centre_z) {
    const std::int64_t step = WeatherMap::kSize / 8, half = WeatherMap::kSize / 2;
    const auto snap = [&](double c) { return core::saturate_cast<std::int64_t>(std::floor(c / WeatherMap::kTexel / static_cast<double>(step) + 0.5)) * step - half; };
    return {snap(centre_x), snap(centre_z)};
}

constexpr float kTypeSpread = 0.08f;

WeatherMap start_weather_map(const WeatherMapInputs& in, double centre_x, double centre_z) {
    WeatherMap m;
    const std::array<std::int64_t, 2> o = weather_map_origin(centre_x, centre_z);
    m.origin[0] = o[0];
    m.origin[1] = o[1];
    constexpr std::uint32_t n = WeatherMap::kSize;
    m.rgba.assign(static_cast<std::size_t>(n) * n * 4, 0);
    m.clouds.assign(static_cast<std::size_t>(n) * n * 4, 128);
    const float type = unit01(in.cloud_type);
    m.type = type;
    m.type_min = std::max(0.0f, type - kTypeSpread);
    m.type_max = std::min(1.0f, type + kTypeSpread);
    return m;
}

namespace {
float type_at(const WeatherMapInputs& in, double x, double z) {
    const float type = unit01(in.cloud_type);
    return std::clamp(type + kTypeSpread * 2.0f * (fbm2(x, z, kTypeCell, 2, in.seed * 0x27d4eb2fu + 23u) - 0.5f) * 2.0f, std::max(0.0f, type - kTypeSpread), std::min(1.0f, type + kTypeSpread));
}
constexpr std::uint32_t kMapTile = 32;
}  // namespace

WeatherMapTexel weather_map_texel(const WeatherMapInputs& in, double x, double z, float limit) {
    WeatherMapTexel t;
    thread_local std::vector<Dome> domes;
    domes_near(in.seed, x, z, 0.0, limit, domes);
    detail::field_at(domes, 0.0f, 0.0f, limit, t);
    t.type = type_at(in, x, z);
    return t;
}

void build_weather_map_rows(const WeatherMapInputs& in, WeatherMap& m, std::uint32_t first, std::uint32_t count) {
    constexpr std::uint32_t n = WeatherMap::kSize;
    static_assert(n % kMapTile == 0);
    if (first >= n || m.rgba.size() != static_cast<std::size_t>(n) * n * 4) return;
    count = std::min(count, n - first);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.cloud_map", "weather", n / kMapTile, 1, [&](std::size_t b, std::size_t e) {
        std::vector<Dome> near, own;
        for (std::size_t tile = b; tile < e; ++tile)
            for (std::uint32_t from = first; from < first + count; from += kMapTile) {
                const std::uint32_t rows = std::min(kMapTile, first + count - from);
                const double x0 = static_cast<double>(m.origin[0] + static_cast<std::int64_t>(tile * kMapTile)) * WeatherMap::kTexel;
                const double z0 = static_cast<double>(m.origin[1] + static_cast<std::int64_t>(from)) * WeatherMap::kTexel;
                domes_near(in.seed, x0, z0, kMapTile * WeatherMap::kTexel, WeatherMap::kFar, near);
                constexpr std::uint32_t kPart = 8;
                for (std::uint32_t part = 0; part < (kMapTile / kPart) * ((rows + kPart - 1) / kPart); ++part) {
                    const std::uint32_t pc = part % (kMapTile / kPart) * kPart, pr = part / (kMapTile / kPart) * kPart;
                    constexpr auto kStep = static_cast<float>(WeatherMap::kTexel);
                    detail::domes_of(near, static_cast<float>(pc) * kStep, static_cast<float>(pr) * kStep, kPart * kStep, own);
                    for (std::uint32_t row = pr; row < std::min(pr + kPart, rows); ++row)
                        for (std::uint32_t col = pc; col < pc + kPart; ++col) {
                            WeatherMapTexel v;
                            detail::field_at(own, (static_cast<float>(col) + 0.5f) * kStep, (static_cast<float>(row) + 0.5f) * kStep, WeatherMap::kFar, v);
                            std::uint8_t* t = &m.rgba[(static_cast<std::size_t>(from + row) * n + tile * kMapTile + col) * 4];
                            t[0] = byte_of((WeatherMap::kFar - v.reach) / WeatherMap::kSpan);
                            t[1] = byte_of(type_at(in, x0 + (static_cast<double>(col) + 0.5) * WeatherMap::kTexel, z0 + (static_cast<double>(row) + 0.5) * WeatherMap::kTexel));
                            t[2] = byte_of((WeatherMap::kFar - v.offset) / WeatherMap::kSpan);
                            t[3] = byte_of(std::sqrt(v.steep / WeatherMap::kSteepest));
                            std::uint8_t* cloud = &m.clouds[(static_cast<std::size_t>(from + row) * n + tile * kMapTile + col) * 4];
                            cloud[0] = level_byte(v.level);
                            cloud[1] = level_byte(v.centre_x / (127.0f * WeatherMap::kCentre));
                            cloud[2] = level_byte(v.centre_z / (127.0f * WeatherMap::kCentre));
                        }
                }
            }
    }, &done});
    jobs::wait(done);
}

void finish_weather_map(WeatherMap& m) { m.hash = core::xxh64(m.rgba.data(), m.rgba.size(), 0); }

WeatherMap build_weather_map(const WeatherMapInputs& in, double centre_x, double centre_z) {
    WeatherMap m = start_weather_map(in, centre_x, centre_z);
    build_weather_map_rows(in, m, 0, WeatherMap::kSize);
    finish_weather_map(m);
    return m;
}

float cloud_noise_shape(const std::uint8_t* t) {
    const float r = static_cast<float>(t[0]) / 255.0f;
    return cloud_noise_shape(r, static_cast<float>(t[1]) / 255.0f, static_cast<float>(t[2]) / 255.0f, static_cast<float>(t[3]) / 255.0f);
}
float cloud_noise_shape(float r, float g, float b, float a) {
    const float cells = g * 0.3f + b * 0.35f + a * 0.35f;
    return std::clamp((r - (1.0f - cells)) / std::max(cells, 0.05f), 0.0f, 1.0f);
}

float cloud_density(float shape, float profile, float cover, float threshold, float height) {
    // clouds.slang's constants of the same names (manual 38, "Detail", "The closed deck")
    constexpr float kErosion = 1.0f, kErosionBand = 2.0f, kCarveMean = 0.51f, kErosionFoot = kErosion * kCarveMean / (1.0f + kErosion * kCarveMean / kErosionBand);
    constexpr float kClosedFrom = 0.85f, kClosedFloor = 0.5f, kClosedCalm = 0.4f, kBaseErosion = 0.15f;
    const float x = unit01((cover - kClosedFrom) / (1.0f - kClosedFrom)), closed = x * x * (3.0f - 2.0f * x);
    const float body = lerpf(shape, 1.0f, kClosedFloor * closed) * profile;
    const float d = unit01((body * (1.0f - kErosionFoot) - threshold + kErosionFoot) / std::max(1.0f - threshold, 0.05f));
    const float e = kErosion * (1.0f - kClosedCalm * closed) * (1.0f - d / kErosionBand) * lerpf(1.5f, 1.0f, unit01(height / kBaseErosion)) * kCarveMean;
    return unit01((d - e) / std::max(1.0f - e, 0.05f));
}

float cloud_cirrus_fibre_mean(const CloudNoise& noise) {
    double sum = 0;
    const std::size_t texels = noise.detail.size() / 4;
    for (std::size_t i = 0; i < texels; ++i) {
        const float g = static_cast<float>(noise.detail[i * 4 + 1]) / 255.0f, r = static_cast<float>(noise.detail[i * 4]) / 255.0f;
        const float x = std::clamp((g - 0.2f) / 0.6f, 0.0f, 1.0f);
        sum += static_cast<double>(x * x * (3.0f - 2.0f * x) * (0.7f + 0.3f * r));
    }
    return texels == 0 ? 0.0f : static_cast<float>(sum / static_cast<double>(texels));
}

namespace {

// the quantiles, the means' table and the hashes from the bytes
void finish_noise(CloudNoise& c) {
    c.hash = core::xxh64(c.rgba.data(), c.rgba.size(), 0);
    c.detail_hash = core::xxh64(c.detail.data(), c.detail.size(), 0);
    std::vector<std::uint32_t> histogram(4096, 0);
    for (std::size_t i = 0; i + 3 < c.rgba.size(); i += 4) ++histogram[std::min<std::size_t>(4095, static_cast<std::size_t>(cloud_noise_shape(&c.rgba[i]) * 4096.0f))];
    const std::size_t total = c.rgba.size() / 4;
    std::size_t seen = 0, bin = 0;
    for (std::size_t q = 0; q < c.quantiles.size(); ++q) {
        const std::size_t want = q == 0 ? 1 : std::min(total, total * q / 7);
        while (bin < histogram.size() && seen + histogram[bin] < want) seen += histogram[bin++];
        c.quantiles[q] = static_cast<float>(std::min<std::size_t>(bin, 4095)) / 4096.0f;
    }
    c.quantiles[7] = std::max(c.quantiles[7], c.quantiles[6] + 1.0f / 4096.0f);
    constexpr std::uint32_t m = CloudNoise::kMeanSize;
    c.mean.assign(static_cast<std::size_t>(m) * m, 0.0f);
    for (std::uint32_t y = 0; y < m; ++y)
        for (std::uint32_t x = 0; x < m; ++x)
            c.mean[static_cast<std::size_t>(y) * m + x] = cloud_column_mean(c.quantiles, static_cast<float>(x) / static_cast<float>(m - 1), static_cast<float>(y) / static_cast<float>(m - 1));
    c.cells = deck_cells(c);
    c.fibre = cloud_cirrus_fibre_mean(c);
}

// a curl over the plan from a tiled gradient noise: the potential's slopes along z and x, so the field moves without sources
void curl_of(float x, float y, float z, int cells, std::uint32_t seed, float& cx, float& cz) {
    constexpr float h = 0.5f / static_cast<float>(CloudNoise::kDetailSize);
    const auto psi = [&](float px, float pz) { return perlin3(px * static_cast<float>(cells), y * static_cast<float>(cells), pz * static_cast<float>(cells), cells, seed); };
    cx = (psi(x, z + h) - psi(x, z - h)) / (2.0f * h * static_cast<float>(cells));
    cz = -(psi(x + h, z) - psi(x - h, z)) / (2.0f * h * static_cast<float>(cells));
}

}  // namespace

std::uint8_t deck_cell(const CloudNoise& noise, std::uint32_t x, std::uint32_t z) {
    constexpr std::uint32_t n = CloudNoise::kSize;
    double sum = 0;
    for (const std::uint32_t y : {n - 1, 0u}) {
        const std::uint8_t* t = &noise.rgba[((std::size_t{z} * n + y) * n + x) * 4];
        sum += 0.7 * static_cast<double>(t[1]) + 0.3 * static_cast<double>(t[2]);
    }
    return static_cast<std::uint8_t>(0.5 * sum + 0.5);
}

float deck_fill(float cell) {
    const float x = unit01((cell - 0.3f) / 0.4f);
    return lerpf(0.4f, 1.0f, x * x * (3.0f - 2.0f * x));
}

std::vector<std::uint8_t> deck_cells(const CloudNoise& noise) {
    constexpr std::uint32_t n = CloudNoise::kSize;
    std::vector<float> cells(std::size_t{n} * n);
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t x = 0; x < n; ++x) cells[std::size_t{z} * n + x] = static_cast<float>(deck_cell(noise, x, z)) / 255.0f;
    // the cells at a place counted in their own tile of 6 km, by a linear, repeating read
    const auto at = [&](float u, float v) {
        const float x = u * static_cast<float>(n) - 0.5f, z = v * static_cast<float>(n) - 0.5f, fx = x - std::floor(x), fz = z - std::floor(z);
        const auto cell = [](float c) { return core::saturate_cast<std::uint32_t>(std::floor(c) + static_cast<float>(n)) % n; };
        const std::uint32_t x0 = cell(x), z0 = cell(z);
        const std::uint32_t x1 = (x0 + 1) % n, z1 = (z0 + 1) % n;
        return lerpf(lerpf(cells[std::size_t{z0} * n + x0], cells[std::size_t{z0} * n + x1], fx), lerpf(cells[std::size_t{z1} * n + x0], cells[std::size_t{z1} * n + x1], fx), fz);
    };
    std::vector<std::uint8_t> out(std::size_t{kDeckSize} * kDeckSize * 4, 255);
    for (std::uint32_t z = 0; z < kDeckSize; ++z)
        for (std::uint32_t x = 0; x < kDeckSize; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(n), v = (static_cast<float>(z) + 0.5f) / static_cast<float>(n);
            // rates of 0.5, 1.75 and 4 of the cells' own keep to the period of 24 km
            const float wide = at(0.5f * u, 0.5f * v), fine = at(1.75f * v + 0.15f * wide, 1.75f * u + 0.15f * wide), least = at(4.0f * u + 0.1f * fine, 4.0f * v + 0.1f * fine);
            std::uint8_t* t = &out[(std::size_t{z} * kDeckSize + x) * 4];
            t[0] = deck_cell(noise, x % n, z % n);
            t[1] = byte_of(0.5f + 3.0f * (0.4f * wide + 0.35f * fine + 0.25f * least - 0.5f));
            t[2] = byte_of(0.5f + 2.5f * (0.6f * wide + 0.4f * fine - 0.5f));
        }
    return out;
}

namespace {
// a tile's round heaps, one a cell at a hashed place: 1 at its middle, falling with the square of the way
float relief_heap(float px, float py, std::uint32_t cells, std::uint32_t seed) {
    const std::uint32_t cx = core::saturate_cast<std::uint32_t>(px), cy = core::saturate_cast<std::uint32_t>(py);
    float nearest = 1;
    for (std::uint32_t j = 0; j < 3; ++j)
        for (std::uint32_t i = 0; i < 3; ++i) {
            const std::uint32_t h = ((cy + j + cells - 1) % cells * cells + (cx + i + cells - 1) % cells) * 2u + seed * 0x9e3779b1u;
            const float dx = static_cast<float>(cx) + static_cast<float>(i) - 1.0f + unit(mix32(h)) - px, dy = static_cast<float>(cy) + static_cast<float>(j) - 1.0f + unit(mix32(h + 1u)) - py;
            nearest = std::min(nearest, dx * dx + dy * dy);
        }
    return 1.0f - nearest;
}
struct ReliefHeaps { std::uint32_t cells, seed; float amount; };
constexpr ReliefHeaps kReliefLumps[] = {{7, 21, 0.62f}, {15, 22, 0.38f}}, kReliefBumps[] = {{31, 23, 0.5f}, {57, 24, 0.3f}, {97, 25, 0.2f}};
// their lowest and highest two hundredth over the tile, which layer_relief stretches to 0 and 1 (weather.clouds checks them)
constexpr float kLumpsLow = 0.3744029f, kLumpsHigh = 0.9841161f, kBumpsLow = 0.4282904f, kBumpsHigh = 0.9694950f;
}  // namespace

LayerRelief layer_relief_at(double x, double z) {
    const auto share = [](double v) { return static_cast<float>(v / kLayerReliefTile - std::floor(v / kLayerReliefTile)); };
    const float u = share(x), v = share(z);
    const auto read = [&](std::span<const ReliefHeaps> heaps, float low, float high) {
        float sum = 0;
        for (const ReliefHeaps& h : heaps) sum += h.amount * relief_heap(u * static_cast<float>(h.cells), v * static_cast<float>(h.cells), h.cells, h.seed);
        return unit01((sum - low) / (high - low));
    };
    return {read(kReliefLumps, kLumpsLow, kLumpsHigh), read(kReliefBumps, kBumpsLow, kBumpsHigh)};
}

std::vector<std::uint8_t> layer_relief() {
    constexpr std::uint32_t n = kLayerReliefSize;
    const auto heaps = [&](std::vector<float>& sum, const ReliefHeaps& h) {
        const float scale = static_cast<float>(h.cells) / static_cast<float>(n);
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x)
                sum[std::size_t{y} * n + x] += h.amount * relief_heap((static_cast<float>(x) + 0.5f) * scale, (static_cast<float>(y) + 0.5f) * scale, h.cells, h.seed);
    };
    // stretched to 0 to 1 between its lowest and highest two hundredth
    const auto stretched = [](std::vector<float>& v) {
        std::vector<float> order = v;
        std::sort(order.begin(), order.end());
        const float low = order[order.size() / 200], high = order[order.size() - 1 - order.size() / 200];
        for (float& x : v) x = std::clamp((x - low) / std::max(high - low, 1e-6f), 0.0f, 1.0f);
    };
    std::vector<float> lumps(std::size_t{n} * n), bumps(std::size_t{n} * n);
    for (const ReliefHeaps& h : kReliefLumps) heaps(lumps, h);
    for (const ReliefHeaps& h : kReliefBumps) heaps(bumps, h);
    stretched(lumps);
    stretched(bumps);
    const auto lump = [&](std::uint32_t x, std::uint32_t y) { return lumps[std::size_t{y % n} * n + x % n]; };
    std::vector<std::uint8_t> out(std::size_t{n} * n * 4);
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x) {
            std::uint8_t* t = &out[(std::size_t{y} * n + x) * 4];
            t[0] = byte_of(lump(x, y));
            t[1] = byte_of(0.5f + 1.25f * (lump(x + 2, y) - lump(x + n - 2, y)));
            t[2] = byte_of(0.5f + 1.25f * (lump(x, y + 2) - lump(x, y + n - 2)));
            t[3] = byte_of(bumps[std::size_t{y} * n + x]);
        }
    return out;
}

float cloud_column_mean(const std::array<float, 8>& quantiles, float profile, float cover, float gain) {
    const float x = unit01(1.0f - cover) * 7.0f;
    const std::size_t i = std::min<std::size_t>(static_cast<std::size_t>(x), 6);
    const float threshold = lerpf(quantiles[i], quantiles[i + 1], x - static_cast<float>(i));
    float sum = 0;
    for (std::size_t k = 0; k < 8; ++k) {
        const float s = cloud_density(quantiles[k], profile, cover, threshold, 1.0f);
        sum += s * gain / (1.0f + (gain - 1.0f) * s) * (k == 0 || k == 7 ? 0.5f : 1.0f);
    }
    return sum / 7.0f;
}

namespace {
constexpr std::size_t kNoisePlanes = std::size_t{CloudNoise::kSize} + CloudNoise::kDetailSize;
void size_noise(CloudNoise& c) {
    c.rgba.assign(static_cast<std::size_t>(CloudNoise::kSize) * CloudNoise::kSize * CloudNoise::kSize * 4, 0);
    c.detail.assign(static_cast<std::size_t>(CloudNoise::kDetailSize) * CloudNoise::kDetailSize * CloudNoise::kDetailSize * 4, 0);
}
// plane `zi` of the shape noise, past its last one of the detail noise
void noise_plane(CloudNoise& c, std::size_t zi) {
    constexpr std::uint32_t n = CloudNoise::kSize, d = CloudNoise::kDetailSize;
    constexpr std::uint32_t kSeed = 0x5eedc10du, kDetailSeed = 0xde7a11edu;
    if (zi >= n) {
        const std::size_t dz = zi - n;
        for (std::uint32_t yi = 0; yi < d; ++yi)
            for (std::uint32_t xi = 0; xi < d; ++xi) {
                const float x = (static_cast<float>(xi) + 0.5f) / static_cast<float>(d), y = (static_cast<float>(yi) + 0.5f) / static_cast<float>(d), z = (static_cast<float>(dz) + 0.5f) / static_cast<float>(d);
                float wisp = 0, amp = 1, norm = 0;
                for (int o = 0; o < 3; ++o) {
                    const int cells = 4 << o;
                    wisp += amp * perlin3(x * static_cast<float>(cells), y * static_cast<float>(cells), z * static_cast<float>(cells), cells, kDetailSeed + 7u + static_cast<std::uint32_t>(o));
                    norm += amp;
                    amp *= 0.5f;
                }
                float cx = 0, cz = 0;
                curl_of(x, y, z, 4, kDetailSeed + 29u, cx, cz);
                std::uint8_t* t = &c.detail[((dz * d + yi) * d + xi) * 4];
                t[0] = byte_of(worley_fbm(x, y, z, 4, 3, kDetailSeed + 3u));
                t[1] = byte_of(wisp / norm * 0.85f + 0.5f);
                t[2] = byte_of(cx * 0.25f + 0.5f);
                t[3] = byte_of(cz * 0.25f + 0.5f);
            }
        return;
    }
    for (std::uint32_t yi = 0; yi < n; ++yi)
        for (std::uint32_t xi = 0; xi < n; ++xi) {
            const float x = (static_cast<float>(xi) + 0.5f) / static_cast<float>(n), y = (static_cast<float>(yi) + 0.5f) / static_cast<float>(n), z = (static_cast<float>(zi) + 0.5f) / static_cast<float>(n);
            float perlin = 0, amp = 1, norm = 0;
            for (int o = 0; o < 3; ++o) {
                const int cells = 4 << o;
                perlin += amp * perlin3(x * static_cast<float>(cells), y * static_cast<float>(cells), z * static_cast<float>(cells), cells, kSeed + static_cast<std::uint32_t>(o));
                norm += amp;
                amp *= 0.5f;
            }
            const float p01 = std::clamp(perlin / norm * 0.85f + 0.5f, 0.0f, 1.0f);
            const float cells4 = worley_fbm(x, y, z, 4, 3, kSeed + 101u);
            const float pw = cells4 + p01 * (1.0f - cells4);
            std::uint8_t* t = &c.rgba[((zi * n + yi) * n + xi) * 4];
            t[0] = byte_of(pw);
            t[1] = byte_of(worley_fbm(x, y, z, 8, 3, kSeed + 211u));
            t[2] = byte_of(worley_fbm(x, y, z, 16, 3, kSeed + 307u));
            t[3] = byte_of(worley_fbm(x, y, z, 32, 2, kSeed + 401u));
        }
}
}  // namespace

CloudNoise build_cloud_noise() {
    const std::int64_t t0 = platform::monotonic_ns();
    CloudNoise c;
    size_noise(c);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.cloud_noise", "weather", kNoisePlanes, 2, [&](std::size_t b, std::size_t e) {
        for (std::size_t zi = b; zi < e; ++zi) noise_plane(c, zi);
    }, &done});
    jobs::wait(done);
    finish_noise(c);
    c.build_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    return c;
}

CloudNoise cloud_noise_of(std::vector<std::uint8_t> rgba, std::vector<std::uint8_t> detail) {
    CloudNoise c;
    c.rgba = std::move(rgba);
    c.detail = std::move(detail);
    finish_noise(c);
    return c;
}

namespace {
constexpr std::size_t kShapeBytes = static_cast<std::size_t>(CloudNoise::kSize) * CloudNoise::kSize * CloudNoise::kSize * 4;
constexpr std::size_t kDetailBytes = static_cast<std::size_t>(CloudNoise::kDetailSize) * CloudNoise::kDetailSize * CloudNoise::kDetailSize * 4;
// the key names the bytes the generator makes (their pinned hashes), so a changed generator never reads an older file
core::Sha256 noise_key() {
    char name[64];
    (void)std::snprintf(name, sizeof name, "jage.weather.cloud-noise.%016llx.%016llx", static_cast<unsigned long long>(CloudNoise::kShapeHash),
                        static_cast<unsigned long long>(CloudNoise::kDetailHash));
    return core::sha256(std::string_view(name));
}
bool read_noise(std::string_view directory, CloudNoise& out) {
    std::vector<std::uint8_t> bytes;
    if (!assets::DerivationCache(directory).read(noise_key(), bytes) || bytes.size() != kShapeBytes + kDetailBytes + 16) return false;
    std::uint64_t want[2];
    std::memcpy(want, bytes.data() + kShapeBytes + kDetailBytes, sizeof want);
    CloudNoise c = cloud_noise_of(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(kShapeBytes)),
                                  std::vector<std::uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(kShapeBytes), bytes.begin() + static_cast<std::ptrdiff_t>(kShapeBytes + kDetailBytes)));
    if (c.hash != want[0] || c.detail_hash != want[1] || c.hash != CloudNoise::kShapeHash || c.detail_hash != CloudNoise::kDetailHash) return false;
    out = std::move(c);
    return true;
}
void store_noise(std::string_view directory, const CloudNoise& c) {
    if (c.hash != CloudNoise::kShapeHash || c.detail_hash != CloudNoise::kDetailHash) return;
    std::vector<std::uint8_t> bytes = c.rgba;
    bytes.insert(bytes.end(), c.detail.begin(), c.detail.end());
    const std::uint64_t have[2] = {c.hash, c.detail_hash};
    const auto* h = reinterpret_cast<const std::uint8_t*>(have);
    bytes.insert(bytes.end(), h, h + sizeof have);
    (void)assets::DerivationCache(directory).write(noise_key(), bytes);
}
}  // namespace

CloudNoise load_cloud_noise(std::string_view directory, bool& cached) {
    CloudNoise c;
    cached = read_noise(directory, c);
    if (cached) return c;
    c = build_cloud_noise();
    store_noise(directory, c);
    return c;
}

struct CloudNoiseLoad::State {
    std::string directory;
    CloudNoise noise;
    std::int64_t begun_ns = 0;
    std::atomic<std::size_t> next{0}, left{kNoisePlanes};
    std::atomic<bool> done{false}, dropped{false}, building{false};
    bool cached = false;
    static void submit(std::shared_ptr<State> s, void (*step)(const std::shared_ptr<State>&)) {
        jobs::JobDesc job;
        job.name = "weather.cloud_noise_load";
        job.subsystem = "weather";
        job.background = true;
        job.fn = [s = std::move(s), step] { step(s); };
        jobs::run(std::move(job));
    }
    static void plane(const std::shared_ptr<State>& s) {
        const std::size_t zi = s->next.fetch_add(1, std::memory_order_relaxed);
        if (zi >= kNoisePlanes || s->dropped.load(std::memory_order_relaxed)) return;
        noise_plane(s->noise, zi);
        if (s->left.fetch_sub(1, std::memory_order_acq_rel) != 1) { submit(s, &plane); return; }
        finish_noise(s->noise);
        s->noise.build_ms = static_cast<double>(platform::monotonic_ns() - s->begun_ns) / 1e6;
        store_noise(s->directory, s->noise);
        s->done.store(true, std::memory_order_release);
    }
    static void read(const std::shared_ptr<State>& s) {
        if (s->dropped.load(std::memory_order_relaxed)) return;
        s->cached = read_noise(s->directory, s->noise);
        if (s->cached) { s->done.store(true, std::memory_order_release); return; }
        s->begun_ns = platform::monotonic_ns();
        size_noise(s->noise);
        s->building.store(true, std::memory_order_release);
        // half the pool at most, so the frame's own jobs keep workers
        const unsigned strands = std::clamp(jobs::worker_count() / 2u, 1u, 4u);
        for (unsigned k = 0; k < strands; ++k) submit(s, &plane);
    }
};
CloudNoiseLoad::CloudNoiseLoad(std::string_view directory) : state_(std::make_shared<State>()) {
    state_->directory = directory;
    State::submit(state_, &State::read);
}
CloudNoiseLoad::~CloudNoiseLoad() { state_->dropped.store(true, std::memory_order_relaxed); }
bool CloudNoiseLoad::done() const noexcept { return state_->done.load(std::memory_order_acquire); }
std::shared_ptr<const CloudNoise> CloudNoiseLoad::noise(bool& cached) const {
    if (!done()) return nullptr;
    cached = state_->cached;
    return {state_, &state_->noise};
}
CloudNoiseLoad::Progress CloudNoiseLoad::progress() const noexcept {
    if (!state_->building.load(std::memory_order_acquire)) return {};
    const std::size_t built = kNoisePlanes - state_->left.load(std::memory_order_acquire);
    const std::size_t begun = std::min(state_->next.load(std::memory_order_relaxed), kNoisePlanes);
    return {built, begun - built, kNoisePlanes};
}

}  // namespace jage::weather
