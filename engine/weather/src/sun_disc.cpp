// The sun's shadow strength from the clouds before its disc (manual 38, "The sun's shadow"): the clouds' columns and the layer's heaps on the CPU.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "jage/core/saturate.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/weather/render.hpp"

namespace jage::weather {
namespace {

float saturate(float x) { return std::clamp(x, 0.0f, 1.0f); }
float smoothstep(float e0, float e1, float x) {
    const float t = saturate((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}
float mix(float a, float b, float t) { return a + (b - a) * t; }

// sky_clouds.slang's hashes and value noise, the same integer arithmetic
std::uint32_t hash_u32(std::uint32_t x) {
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    x ^= x >> 16u;
    return x;
}
float hash_unit(std::uint32_t x) { return static_cast<float>(hash_u32(x) >> 8u) * (1.0f / 16777216.0f); }
float quintic(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
std::uint32_t lattice(float v) { return static_cast<std::uint32_t>(core::saturate_cast<std::int32_t>(std::floor(v))); }

float value_noise2(float px, float py, std::uint32_t seed) {
    const std::uint32_t ix = lattice(px), iy = lattice(py);
    const float ux = quintic(px - std::floor(px)), uy = quintic(py - std::floor(py));
    const std::uint32_t y0 = hash_u32(iy * 0x85ebca77u + seed), y1 = hash_u32((iy + 1u) * 0x85ebca77u + seed);
    const std::uint32_t x0 = ix * 0x9e3779b1u, x1 = (ix + 1u) * 0x9e3779b1u;
    const float a = hash_unit(x0 + y0), b = hash_unit(x1 + y0), c = hash_unit(x0 + y1), d = hash_unit(x1 + y1);
    return mix(mix(a, b, ux), mix(c, d, ux), uy);
}

float value_noise3(float px, float py, float pz, std::uint32_t seed) {
    const std::uint32_t ix = lattice(px), iy = lattice(py), iz = lattice(pz);
    const float ux = quintic(px - std::floor(px)), uy = quintic(py - std::floor(py)), uz = quintic(pz - std::floor(pz));
    const std::uint32_t z0 = hash_u32(iz * 0xc2b2ae3du + seed), z1 = hash_u32((iz + 1u) * 0xc2b2ae3du + seed);
    const std::uint32_t y0 = iy * 0x85ebca77u, y1 = (iy + 1u) * 0x85ebca77u;
    const std::uint32_t p00 = hash_u32(y0 + z0), p10 = hash_u32(y1 + z0), p01 = hash_u32(y0 + z1), p11 = hash_u32(y1 + z1);
    const std::uint32_t x0 = ix * 0x9e3779b1u, x1 = (ix + 1u) * 0x9e3779b1u;
    const float a = hash_unit(x0 + p00), b = hash_unit(x1 + p00), c = hash_unit(x0 + p10), d = hash_unit(x1 + p10);
    const float e = hash_unit(x0 + p01), f = hash_unit(x1 + p01), g = hash_unit(x0 + p11), h = hash_unit(x1 + p11);
    return mix(mix(mix(a, b, ux), mix(c, d, ux), uy), mix(mix(e, f, ux), mix(g, h, ux), uy), uz);
}

float fbm2(float px, float py, std::uint32_t seed, std::uint32_t octaves, float lod) {
    float sum = 0.0f, amp = 0.5f, norm = 0.0f;
    for (std::uint32_t o = 0; o < octaves; ++o) {
        const float w = saturate(lod - static_cast<float>(o));
        sum += amp * (w > 0.0f ? mix(0.5f, value_noise2(px, py, seed + o * 31u), w) : 0.5f);
        norm += amp;
        px = px * 2.03f + 17.3f;
        py = py * 2.03f + 9.1f;
        amp *= 0.5f;
    }
    return sum / norm;
}

float fbm3(float px, float py, float pz, std::uint32_t seed, std::uint32_t octaves, float lod) {
    float sum = 0.0f, amp = 0.5f, norm = 0.0f;
    for (std::uint32_t o = 0; o < octaves; ++o) {
        const float w = saturate(lod - static_cast<float>(o));
        sum += amp * (w > 0.0f ? mix(0.5f, value_noise3(px, py, pz, seed + o * 31u), w) : 0.5f);
        norm += amp;
        px = px * 2.11f + 11.7f;
        py = py * 2.11f + 5.3f;
        pz = pz * 2.11f + 19.1f;
        amp *= 0.5f;
    }
    return sum / norm;
}

float threshold_of(float coverage) {
    const float lin = 0.5f + 0.242f * (0.5f - coverage);
    const float t = mix(0.92f, lin, smoothstep(0.0f, 0.12f, coverage));
    return mix(t, 0.12f, smoothstep(0.88f, 1.0f, coverage)) - 0.08f;
}
float mask_of(float noise, float coverage) {
    const float t = threshold_of(coverage);
    return smoothstep(t, t + 0.16f, noise);
}

// field_clouds.slang's cloud_density: the field form's clouds at a world point and height fraction
float density_at(float wx, float wy, float wz, float h, float coverage, float density, std::uint32_t seed, const float drift[2], float lod, float erosion_lod, const float skew[2]) {
    const float px = wx + drift[0] - skew[0] * h, py = wy, pz = wz + drift[1] - skew[1] * h;
    float qx = px * (1.0f / 5000.0f), qy = pz * (1.0f / 5000.0f);
    float sum = 0.0f, amp = 0.5f;
    for (std::uint32_t o = 0; o < 2u; ++o) {
        const float w = saturate(lod - static_cast<float>(o));
        sum += amp * (w > 0.0f ? mix(0.5f, value_noise2(qx, qy, seed + o * 31u), w) : 0.5f);
        qx = qx * 2.03f + 17.3f;
        qy = qy * 2.03f + 9.1f;
        amp *= 0.5f;
    }
    const float threshold = threshold_of(coverage);
    const float most = smoothstep(threshold, threshold + 0.16f, (sum + 0.21875f) * (1.0f / 0.96875f));
    if (most <= 0.0f || h <= 0.0f || h >= 0.28f + 0.72f * most) return 0.0f;
    float rx = qx, ry = py * (4.1209f / 5000.0f), rz = qy;
    for (std::uint32_t o = 2; o < 5u; ++o) {
        const float w = saturate(lod - static_cast<float>(o));
        sum += amp * (w > 0.0f ? mix(0.5f, value_noise3(rx, ry, rz, seed + o * 31u), w) : 0.5f);
        rx = rx * 2.03f + 17.3f;
        ry = ry * 2.03f + 5.3f;
        rz = rz * 2.03f + 9.1f;
        amp *= 0.5f;
    }
    const float mask = smoothstep(threshold, threshold + 0.16f, sum * (1.0f / 0.96875f));
    if (mask <= 0.0f) return 0.0f;
    const float top = 0.28f + 0.72f * mask;
    const float profile = smoothstep(0.0f, 0.1f, h) * (1.0f - smoothstep(top * 0.55f, top, h));
    float shape = mask * profile;
    if (shape <= 0.0f) return 0.0f;
    const float erosion = erosion_lod > 0.0f ? fbm3(px * (1.0f / 640.0f), py * (1.0f / 640.0f), pz * (1.0f / 640.0f), seed + 77u, 2u, erosion_lod) : 0.5f;
    shape = saturate((shape - erosion * 0.55f * (1.0f - shape * 0.5f)) / (1.0f - 0.55f * erosion));
    return shape * density;
}

// field_clouds.slang's cloud_density_volume without its detail octaves (finer than the disc at the slab's distance): the warped outline
float density_volume_at(float wx, float wy, float wz, float h, float coverage, float density, std::uint32_t seed, const float drift[2], float lod, float erosion_lod, const float skew[2]) {
    const float px = wx + drift[0] - skew[0] * h, pz = wz + drift[1] - skew[1] * h;
    const float qx = px * (1.0f / 450.0f) + wy * (1.0f / 450.0f) * 0.7f, qz = pz * (1.0f / 450.0f) + wy * (1.0f / 450.0f) * 1.3f;
    const float ux = value_noise2(qx, qz, seed + 201u) - 0.5f, uz = value_noise2(qx + 31.7f, qz + 17.9f, seed + 202u) - 0.5f;
    return density_at(wx + ux * 240.0f, wy, wz + uz * 240.0f, h, coverage, density, seed, drift, lod, erosion_lod, skew);
}

// clouds.slang's periodic value noise and outline warp (CloudShading Volume): 480 m cells repeating every 50 of them
constexpr double kWarpCell = 480.0, kWarpPeriod = 50.0, kWarpReach = 120.0;
float periodic_value2(float px, float py, std::uint32_t seed) {
    const float cx = std::floor(px), cy = std::floor(py);
    const float ux = quintic(px - cx), uy = quintic(py - cy);
    const float wx0 = cx - std::floor(cx / static_cast<float>(kWarpPeriod)) * static_cast<float>(kWarpPeriod), wy0 = cy - std::floor(cy / static_cast<float>(kWarpPeriod)) * static_cast<float>(kWarpPeriod);
    const float wx1 = wx0 + 1.0f >= static_cast<float>(kWarpPeriod) ? 0.0f : wx0 + 1.0f, wy1 = wy0 + 1.0f >= static_cast<float>(kWarpPeriod) ? 0.0f : wy0 + 1.0f;
    const auto x0 = static_cast<std::uint32_t>(wx0), x1 = static_cast<std::uint32_t>(wx1), y0 = static_cast<std::uint32_t>(wy0), y1 = static_cast<std::uint32_t>(wy1);
    const std::uint32_t r0 = hash_u32(y0 * 0x85ebca77u + seed), r1 = hash_u32(y1 * 0x85ebca77u + seed);
    const float a = hash_unit(x0 * 0x9e3779b1u + r0), b = hash_unit(x1 * 0x9e3779b1u + r0), d = hash_unit(x0 * 0x9e3779b1u + r1), e = hash_unit(x1 * 0x9e3779b1u + r1);
    return mix(mix(a, b, ux), mix(d, e, ux), uy);
}

// clouds.slang's column at a point of the drifted plan: the map's cells for a coverage, the type's base and top, its anvil and profile
constexpr float kDome = 1.15f, kDomeRim = 0.75f, kDomeRise = 0.8f, kRimLift = 0.12f, kBrokenFill = 1.8f, kFineFade = 0.4f;
constexpr float kHeapYoung = 0.25f, kHeapLean = 0.4f, kHeapMetres = 700.0f, kHeapEdge = 9.0f, kHeapStem = 0.12f, kHeapNeck = 0.9f, kHeapNeckFrom = 0.12f, kLobeSpread = 0.18f, kHeapWiden = 75.0f;
constexpr float kFieldNear = 300.0f;
constexpr float kHeapFootRise = 0.0010f, kFootBend = 450.0f, kFootLift = 280.0f, kFootMean = 70.0f, kFootWide = 400.0f, kFootHang = 300.0f, kFootTorn = 500.0f;
constexpr float kLobes[3] = {420.0f, 620.0f, 750.0f}, kLobeFrom[3] = {250.0f, 40.0f, 10.0f}, kLobeFull[3] = {600.0f, 240.0f, 120.0f}, kLobeMeans[3] = {0.78f, 0.76f, 0.75f};
constexpr float kRimWide = 0.50f, kRimOut = 0.12f, kRimTorn = 2.3f, kRimThin = 0.6f, kRimMean = 0.72f, kRimCrisp = 0.04f, kRimNarrow = 0.07f, kRimDense = 0.25f;
constexpr float kLooseMost = 1.0f, kLooseLeast = 0.3f, kInner[2] = {-0.12f, 0.16f}, kInnerFill = 0.65f, kInnerSkin = 0.7f, kFlatFill = 0.4f;
// a column's density over its coverage: 1.8 times a deck's in a broken cover, `deck` of it once closed
float heap_dome(const CloudColumn& c, float h) {
    const float up = std::max(h, 0.0f) * (c.top - c.base) / c.tall;
    const float around = c.rho * c.rho * std::sqrt(c.rho), over = up * up * std::sqrt(up), share = over / std::max(around + over, 1e-6f);
    float in = 1.0f - std::pow(around + over, 0.4f);
    // over a cloud taller than wide by the metres to its top, so no lobe comes off it there
    if (in < 0.0f && c.tall > c.size) in /= 1.0f - (1.0f - c.size / c.tall) * share * share;
    const float dome = in * std::min(c.size, c.tall) / kHeapMetres;
    return c.gap > 0.0f ? std::min(dome, -c.gap / kHeapMetres) : dome;
}
// how deep a notch cuts inside a cloud taller than wide: never through its middle, or the head over it stands alone
float heap_neck(const CloudColumn& c, float cut, float y, float dome) {
    if (c.tall <= c.size) return cut;
    const float room = std::max(kHeapNeck * (1.0f - std::max(y - c.base, 0.0f) / c.tall) * c.size / kHeapMetres, 1e-4f);
    return cut > 0.5f * room ? mix(cut, room - 0.5f * room * std::exp(1.0f - 2.0f * cut / room), smoothstep(1.0f, 2.0f, c.tall / c.size) * smoothstep(0.0f, kHeapNeckFrom, dome)) : cut;
}
// a cloud of a few hundred metres is a veil
float heap_frail(const CloudColumn& c) { return 1.0f - smoothstep(150.0f, 650.0f, std::max(std::min(c.size, c.tall), c.rise * (c.top - c.base))); }
float heap_thin(const CloudColumn& c) { return mix(1.0f, smoothstep(40.0f, 240.0f, c.size) * mix(1.0f, mix(kFlatFill, 1.0f, smoothstep(0.2f, 0.7f, c.tall / c.size)), heap_frail(c)), c.heap); }
float cloud_fill(float deck, float closing) { return mix(kBrokenFill, 1.0f, closing) * mix(1.0f, deck, saturate(2.0f * closing)); }
}  // namespace

CloudColumn cloud_column(const WeatherMapInputs& in, const CloudTypeColumns& types, double px, double pz, float coverage, float type_shift) {
    return cloud_column_of(in, weather_map_texel(in, px, pz, std::min(cloud_reach(coverage) + kHeapWiden + kFieldNear, WeatherMap::kFar)), types, coverage, type_shift);
}
CloudColumn cloud_column_of(const WeatherMapInputs& in, const WeatherMapTexel& m, const CloudTypeColumns& types, float coverage, float type_shift) {
    CloudMeet meet;
    meet.reach = m.reach;
    meet.offset = m.offset;
    meet.steep = m.steep;
    meet.coverage = coverage;
    meet.base = cloud_type_column(types, saturate(in.cloud_type + type_shift)).base;
    return cloud_column_of(cloud_body(meet, types, in.cloud_type + type_shift, m.type + type_shift, 1.0f));
}
CloudColumn cloud_column_of(const CloudBody& b) {
    CloudColumn c;
    c.closing = b.closing;
    c.ramp = b.type.ramp;
    c.taper = b.type.taper;
    c.gap = b.gap;
    c.size = b.size;
    c.anvil = b.anvil;
    c.heap = b.heap;
    c.rho = b.rho;
    c.tall = b.tall;
    c.base = b.base;
    c.top = b.top;
    const float top = c.tall + std::min(0.9f * std::min(c.size, c.tall) + 120.0f, 420.0f), cell = saturate((b.coverage - cloud_share(b.reach)) * 4.0f);
    c.rise = c.gap > 0.0f ? -c.gap / kHeapMetres : std::pow(1.0f - c.rho * c.rho * std::sqrt(c.rho), 0.4f) * c.tall / top;
    c.cov = mix(mix(kDome * std::pow(cell, kDomeRim), c.gap > 0.0f ? 0.0f : 1.0f, c.heap), 1.0f, c.closing);
    return c;
}
float cloud_column_profile(const CloudColumn& c, float h) { return smoothstep(0.0f, c.ramp, h - kRimLift * (1.0f - c.closing) * saturate(1.0f - c.cov)) * (1.0f - smoothstep(c.taper, 1.0f, h)); }
float cloud_column_cover(const CloudColumn& c, float h) {
    const float cov = saturate(c.cov - kDome * (1.0f - c.closing) * (1.0f - c.anvil) * std::pow(std::max(h, 0.0f), kDomeRise));
    return std::pow(cov, mix(1.0f, mix(1.0f, 0.3f, c.anvil), smoothstep(0.6f, 0.85f, h)));
}
float cloud_column_density(const CloudColumn& c, float h, float gain) {
    const float deck = c.heap < 1.0f ? cloud_column_mean(CloudNoise::kQuantiles, cloud_column_profile(c, h), cloud_column_cover(c, h), gain) : 0.0f;
    return c.heap > 0.0f ? mix(deck, smoothstep(-kLobeSpread, kLobeSpread, heap_dome(c, h) * kHeapMetres / std::min(c.size, c.tall)) * mix(1.0f, 0.5f * kInnerFill, heap_frail(c)), c.heap) : deck;
}
float cloud_heap_noise_height(const CloudColumn& c, float y) {
    const float stem = std::min(kHeapStem * c.tall, 400.0f);
    return y + stem * std::exp(-std::max(y - c.base, 0.0f) / stem);
}
float cloud_heap_density(const CloudColumn& c, const float (&n)[4], float y) {
    const float h = (y - c.base) / std::max(c.top - c.base, 1.0f), dome = heap_dome(c, h);
    if (dome <= -0.4f) return 0.0f;
    const float body_size = std::min(c.size, c.tall);
    float swell = 0.0f;
    for (int k = 0; k < 3; ++k) swell += kLobes[k] / kHeapMetres * smoothstep(kLobeFrom[k], kLobeFull[k], body_size) * ((k == 0 ? n[k] : n[k] * (2.0f - n[k])) - kLobeMeans[k]);
    if (swell > 0.0f) swell *= mix(kHeapYoung, 1.0f, smoothstep(-0.35f, 0.05f, dome));
    else swell = -heap_neck(c, -swell, y, dome);
    const float body = dome + swell;
    // clouds.slang's heap_foot, then its rim, both with the two smallest lobes at their mean
    const float young = std::clamp(c.tall / 700.0f, 0.2f, 1.0f), edge = saturate(1.0f - (c.size * (1.0f - c.rho) + swell * kHeapMetres) / std::min(0.9f * c.size, kFootBend));
    const float bend = std::min(0.35f * c.tall, kFootLift) * (1.0f - std::sqrt(1.0f - 0.96f * edge * edge)) * 1.25f, hole = n[2] * (2.0f - n[2]) - kRimMean;
    float foot = y - c.base - bend - young * std::max(kFootMean - kFootWide * (n[0] - kLobeMeans[0]) - kFootHang * (n[2] - 0.62f), 0.0f);
    const float high = saturate((y - c.base) / c.tall), low = 1.0f - smoothstep(0.0f, 260.0f, foot);
    const float torn = saturate((kLooseMost - smoothstep(0.62f, 0.86f, n[0])) * (1.0f - 0.6f * smoothstep(0.3f, 0.9f, high)));
    const float loose = std::max({torn, low, kLooseLeast}) * (1.0f - smoothstep(20.0f, 160.0f, c.gap));
    const float soft = std::max(loose, smoothstep(0.06f, 0.18f, -dome)), frail = std::max(heap_frail(c), smoothstep(0.0f, 0.2f, -dome));
    const float outer = body + soft * (kRimOut - kRimTorn * mix(1.0f - smoothstep(0.0f, 0.2f, body), 1.0f, frail) * hole);
    foot -= kFootTorn * low * std::max(young, 0.7f) * hole;
    if (std::min(outer, foot) <= 0.0f) return 0.0f;
    float whole = std::pow(saturate(outer / mix(kRimCrisp, mix(kRimNarrow, kRimWide, frail), soft)), 1.0f + soft * kRimThin);
    whole *= mix(1.0f, smoothstep(-0.16f, 0.10f, body), soft);
    whole *= mix(1.0f, mix(1.0f, kInnerFill, frail) * smoothstep(kInner[0], kInner[1], hole), std::max(frail, kInnerSkin * (1.0f - smoothstep(0.05f, 0.4f, body))));
    whole *= mix(1.0f, mix(kRimDense, 1.0f, std::max(smoothstep(0.1f, 0.5f, body), 1.0f - frail)), soft);
    return whole * saturate(foot * kHeapFootRise * kHeapEdge);
}

namespace {

// the shape noise read as clouds.slang's linear, repeating sampler does at a point of the drifted plan
void noise_at(const CloudNoise& n, double px, float py, double pz, float (&c)[4]) {
    constexpr std::uint32_t kN = CloudNoise::kSize;
    const double scale = static_cast<double>(kN) / static_cast<double>(CloudNoise::kTile);
    const double at[3] = {px * scale - 0.5, static_cast<double>(py) * scale - 0.5, pz * scale - 0.5};
    std::uint32_t i0[3], i1[3];
    float f[3];
    for (int k = 0; k < 3; ++k) {
        const double fl = std::floor(at[k]);
        f[k] = static_cast<float>(at[k] - fl);
        const double m = std::fmod(fl, static_cast<double>(kN));
        i0[k] = static_cast<std::uint32_t>(m < 0 ? m + kN : m) % kN;
        i1[k] = (i0[k] + 1u) % kN;
    }
    for (float& v : c) v = 0.0f;
    for (int corner = 0; corner < 8; ++corner) {
        const std::uint32_t x = (corner & 1) ? i1[0] : i0[0], y = (corner & 2) ? i1[1] : i0[1], z = (corner & 4) ? i1[2] : i0[2];
        const float w = ((corner & 1) ? f[0] : 1.0f - f[0]) * ((corner & 2) ? f[1] : 1.0f - f[1]) * ((corner & 4) ? f[2] : 1.0f - f[2]);
        const std::uint8_t* t = &n.rgba[((static_cast<std::size_t>(z) * kN + y) * kN + x) * 4];
        for (int ch = 0; ch < 4; ++ch) c[ch] += w * static_cast<float>(t[ch]) / 255.0f;
    }
}
// clouds.slang's deck_density with the detail's mean
float noise_density(const CloudNoise& n, const float (&c)[4], float profile, float cover, float height) {
    const float q = saturate(1.0f - cover) * 7.0f;
    const std::size_t i = std::min<std::size_t>(static_cast<std::size_t>(q), 6);
    const float threshold = mix(n.quantiles[i], n.quantiles[i + 1], q - static_cast<float>(i));
    return cloud_density(cloud_noise_shape(c[0], c[1], c[2], c[3]), profile, cover, threshold, height);
}

// the closed deck's cells read as the march's linear, repeating sampler does at a point of the drifted plan
float deck_fill_at(const CloudNoise& n, double px, double pz) {
    constexpr std::uint32_t kN = CloudNoise::kSize;
    const double scale = static_cast<double>(kN) / static_cast<double>(CloudNoise::kTile), x = px * scale - 0.5, z = pz * scale - 0.5;
    const auto wrap = [](double v) { const double m = std::fmod(std::floor(v), static_cast<double>(kN)); return static_cast<std::uint32_t>(m < 0 ? m + kN : m) % kN; };
    const std::uint32_t x0 = wrap(x), z0 = wrap(z), x1 = (x0 + 1u) % kN, z1 = (z0 + 1u) % kN;
    const float fx = static_cast<float>(x - std::floor(x)), fz = static_cast<float>(z - std::floor(z));
    const auto cell = [&](std::uint32_t cx, std::uint32_t cz) { return static_cast<float>(deck_cell(n, cx, cz)) / 255.0f; };
    return deck_fill(mix(mix(cell(x0, z0), cell(x1, z0), fx), mix(cell(x0, z1), cell(x1, z1), fx), fz));
}

constexpr float kExtinction = 0.05f;   // clouds.slang: per metre at density 1
constexpr float kEdgeGain = 4.0f, kEdgeNear = 300.0f;  // clouds.slang: the steepened edge's slope, and where it starts in metres
constexpr float kDarkCut = 0.001f;     // the disc's own end: the march's 0.06 is a step of the light's strength in one frame
constexpr float kTypeSpread = 0.08f;   // clouds.cpp: how far a map's types stray from the weather's
constexpr int kSteps = 64;             // the disc's steps through a band of the shell
constexpr float kMarchFar = 40000.0f;  // the march's far distance (kCloudMarchFar)
constexpr float kFadeStart = 0.75f;    // clouds.slang's kFarDeckStart: where the march fades out
constexpr int kMeanRays = 20, kMeanSteps = 12, kMeanMost = 48;  // the mean's rays along an axis, its steps up the shell
constexpr float kMeanStride = 400.0f;  // m of the plan between two of its steps
constexpr double kMeanPlan = 34000.0;
constexpr std::uint32_t kMeanRows = 384;  // the plan's rows its rays lie in: kMeanPlan in whole tiles of the map
static_assert(kMeanRows * WeatherMap::kTexel >= kMeanPlan);

// sky_clouds.slang's layer_outline, its constants of the same names: what the layer's heaps hide of a ray, 0 to 1
constexpr float kLayerWiden = 130.0f, kLayerClosed = 2600.0f, kLayerNotch = 330.0f, kLayerFine = 3.7f, kLayerGrow = 90.0f, kLayerFray = 350.0f;
struct LayerCell { float reach = WeatherMap::kFar, offset = WeatherMap::kFar, root = 1; };  // the weather map's r and b in metres, its a
// the weather map as the shader filters it, each texel computed once
class LayerTexels {
public:
    explicit LayerTexels(const WeatherMapInputs& in) : in_(in) {}
    LayerCell operator()(double x, double z) {
        const double tx = x / WeatherMap::kTexel - 0.5, tz = z / WeatherMap::kTexel - 0.5, ix = std::floor(tx), iz = std::floor(tz);
        const LayerCell a = texel(ix, iz), b = texel(ix + 1, iz), c = texel(ix, iz + 1), d = texel(ix + 1, iz + 1);
        const auto across = static_cast<float>(tx - ix), down = static_cast<float>(tz - iz);
        const auto between = [&](float LayerCell::* v) { return mix(mix(a.*v, b.*v, across), mix(c.*v, d.*v, across), down); };
        return {between(&LayerCell::reach), between(&LayerCell::offset), between(&LayerCell::root)};
    }
private:
    LayerCell texel(double ix, double iz) {
        for (std::size_t i = 0; i < std::min(kept_.size(), made_); ++i) if (kept_[i].x == ix && kept_[i].z == iz) return kept_[i].cell;
        const WeatherMapTexel m = weather_map_texel(in_, (ix + 0.5) * WeatherMap::kTexel, (iz + 0.5) * WeatherMap::kTexel);
        const LayerCell cell{std::max(m.reach, WeatherMap::kFar - WeatherMap::kSpan), std::max(m.offset, WeatherMap::kFar - WeatherMap::kSpan), std::sqrt(saturate(m.steep / WeatherMap::kSteepest))};
        kept_[made_++ % kept_.size()] = {ix, iz, cell};
        return cell;
    }
    struct Kept { double x = 0, z = 0; LayerCell cell; };
    WeatherMapInputs in_;
    std::array<Kept, 32> kept_;
    std::size_t made_ = 0;
};
// `map` reads a cell of the drifted plan, (x, z) the ray's start on it, `rise` m under the layer's plane
template <class Map>
float layer_cover(Map&& map, double x, double z, float rise, Vec3 dir, float coverage, float density) {
    if (dir.y <= 0.004f || coverage <= 0.0f || density <= 0.0f) return 0.0f;
    rise = std::max(rise, 1.0f);
    struct Heap { float away, size, tall; };
    const float closed = saturate((coverage - 0.9f) * 10.0f);
    const float reach = cloud_reach(coverage) + kLayerWiden * saturate((1.0f - coverage) * 4.0f) + kLayerClosed * closed;
    const auto heap_at = [&](double px, double pz) {
        const LayerCell m = map(px, pz);
        const float size = std::max(reach - m.offset, 60.0f);
        return Heap{m.reach - reach, size, std::clamp((size - 70.0f) * m.root * m.root * WeatherMap::kSteepest, 60.0f, 1500.0f)};
    };
    const float level = std::max(std::sqrt(dir.x * dir.x + dir.z * dir.z), 1e-4f), ahead[2] = {dir.x / level, dir.z / level};
    const float up = std::min(dir.y / level, 50.0f), slope = std::sqrt(up * up + kLayerBend * kLayerBend), run = rise / slope, far = std::sqrt(run * run + rise * rise);
    const double px = x + static_cast<double>(ahead[0] * run), pz = z + static_cast<double>(ahead[1] * run);
    const Heap under = heap_at(px, pz);
    const float k = under.size * slope / under.tall, nearest = saturate(1.0f - k * (under.away * slope / under.tall + k) / (1.0f + k * k));
    const float onward = std::clamp(under.away + nearest * under.size, 0.0f, 1.5f * under.tall / slope);
    const Heap heap = heap_at(px + static_cast<double>(ahead[0] * onward), pz + static_cast<double>(ahead[1] * onward));
    const float r = std::max(1.0f + heap.away / heap.size, 0.0f), h = onward * slope / heap.tall;
    const float body = (1.0f - std::sqrt(r * r + h * h)) * std::min(heap.size, heap.tall), over = -under.away;
    const float join = saturate(0.5f + (over - body) / 140.0f), depth = mix(body, over, join) + 70.0f * join * (1.0f - join);
    const float size = mix(std::min(heap.size, std::max(heap.tall, 80.0f)), under.size, join);
    const float beyond = std::max(under.away, 0.0f) * (1.0f - std::min(slope, 1.0f));
    const double at[2] = {px + static_cast<double>(ahead[0] * beyond), pz + static_cast<double>(ahead[1] * beyond)}, fine_tile = static_cast<double>(kLayerFine);
    const LayerRelief relief = layer_relief_at(at[0], at[1]), grain = layer_relief_at(at[0] * fine_tile + 0.30 * kLayerReliefTile, at[1] * fine_tile + 0.13 * kLayerReliefTile);
    const float edge = 1.0f - smoothstep(0.0f, kLayerFray, depth), fray = mix(mix(0.35f, 0.9f, 1.0f - smoothstep(130.0f, 300.0f, size)), 1.0f, smoothstep(0.35f, 0.65f, 1.0f - relief.lumps)) * mix(0.33f, 1.0f, edge);
    const float fine = 0.5f + (0.55f * (grain.lumps - 0.5f) + 0.45f * (grain.bumps - 0.5f) * mix(0.4f, 1.0f, edge)) * fray, tiny = 1.0f - smoothstep(200.0f, 800.0f, size);
    const float notch = std::min(kLayerNotch, 0.8f * size), rim = 1.0f - smoothstep(0.0f, 2.5f * notch, depth);
    const float cut = depth - notch * (1.0f - mix(relief.lumps, fine, 0.3f + 0.3f * tiny)) * rim + kLayerGrow * (1.0f - 0.6f * tiny) * (1.0f - closed);
    const float torn = std::min(60.0f + 170.0f * smoothstep(0.35f, 0.75f, 1.0f - relief.lumps) * std::clamp(size / 400.0f, 0.3f, 1.0f), (0.45f + 0.25f * tiny) * size);
    const float whole = std::max(cut, 0.0f) / torn;
    const float thick = whole * (1.0f - 0.35f * tiny) * (1.0f - (0.75f + 0.1f * tiny) * smoothstep(0.25f, 0.95f, 1.0f - fine) * std::exp(-0.7f * whole * (1.0f - 0.8f * tiny)));
    const float cover = (1.0f - std::exp(-thick)) * saturate(0.6f + density) * smoothstep(0.25f, 1.0f, size / (far * 0.018f)) * smoothstep(0.0f, 0.03f, coverage);
    return mix(cover, 1.0f, closed) * smoothstep(0.004f, 0.05f, dir.y);
}

// clouds.slang's on_ray and to_height for a ray that rises: the earth's bend, and the way to a height (0 from above it)
constexpr float kBend = 7.848e-8f;
float to_height(float from, Vec3 dir, float height) {
    const float a = kBend * (dir.x * dir.x + dir.z * dir.z), c = height - from;
    return c > 0.0f ? 2.0f * c / (dir.y + std::sqrt(dir.y * dir.y + 4.0f * a * c)) : 0.0f;
}

constexpr float kLightShare = 0.6f;  // cloud_shadow.slang's kCloudLightShare
// the field form's clouds before the disc: its slab by clouds.slang's fsMarchField at the steps' middles, or its layer (sky.slang)
constexpr float kFieldExtinction = 0.03f;
constexpr int kFieldSteps = 56;
constexpr int kDiscTaps = 12;  // the rays of the sun's disc through the layer
constexpr float kFieldDiscAngle = 0.00925f;  // the sun's disc, 0.53 degrees: the footprint the erosion averages over
// field_clouds.slang's broken_cover, and its broken_edge with the finer octaves at their mean, which the disc averages over
float broken_cover(float coverage) { return smoothstep(0.36f, 0.4f, coverage) * (1.0f - smoothstep(0.65f, 0.84f, coverage)); }
float broken_edge_mean(float shape) {
    const float risen = shape * 3.0f / (1.0f + 2.0f * shape);
    return saturate((risen - 0.4f * (1.0f - risen * 0.5f)) / 0.6f);
}
float field_disc(const CloudSky& sky, Vec3 from, Vec3 dir, Vec3 wind, const float drift[2], bool volumetric) {
    const ResolvedWeather& r = sky.weather;
    const float base = cloud_plane(sky, 0), thickness = r.cloud_thickness;
    if (!volumetric) {
        if (from.y >= base) return 1.0f;
        const float t = (base - from.y) / dir.y, x = from.x + dir.x * t, z = from.z + dir.z * t;
        const CloudCover here = cloud_cover_at(r, sky.zones, static_cast<double>(x), static_cast<double>(z));
        const float coverage = here.coverage, density = here.density;
        const float lod = std::clamp(7.0f - std::log2(std::max(t * 0.0016f, 1.0f) / 40.0f), 3.0f, 6.0f);
        const float noise = fbm2((x + drift[0]) * (1.0f / 5000.0f), (z + drift[1]) * (1.0f / 5000.0f), r.seed, 5u, lod);
        const float tau = coverage > 0.0f ? mask_of(noise, coverage) * density * 14.0f : 0.0f;
        return tau > 0.001f ? 1.0f - (1.0f - std::exp(-tau)) * smoothstep(0.004f, 0.12f, dir.y) : 1.0f;
    }
    const float lean = std::min(60.0f, 0.5f * thickness / std::max(r.wind_speed, 1e-3f));
    const float skew[2] = {wind.x * lean, wind.z * lean};
    const float tb = (base - from.y) / dir.y, tt = (base + thickness - from.y) / dir.y;
    const float t0 = std::max(std::min(tb, tt), 0.0f), t1 = std::min(std::max(tb, tt), kMarchFar);
    if (!(t1 > t0)) return 1.0f;
    const float dt = (t1 - t0) / static_cast<float>(kFieldSteps);
    float march = 1.0f, first_hit = -1.0f;
    for (int s = 0; s < kFieldSteps; ++s) {
        const float t = t0 + (static_cast<float>(s) + 0.5f) * dt;
        const float x = from.x + dir.x * t, y = from.y + dir.y * t, z = from.z + dir.z * t;
        const float lod = std::clamp(6.5f - std::log2(std::max(t * 0.0016f, 1.0f) / 40.0f), 3.0f, 6.0f);
        const float erosion_lod = std::clamp(std::log2(24000.0f / std::max(t, 1.0f)), 0.0f, 2.0f);
        const CloudCover here = cloud_cover_at(r, sky.zones, static_cast<double>(x), static_cast<double>(z));
        const float coverage = here.coverage, density = here.density;
        const float h = (y - base) / std::max(thickness, 1.0f);
        float d = r.cloud_shading == CloudShading::Volume ? density_volume_at(x, y, z, h, coverage, density, r.seed, drift, lod, std::clamp(std::log2(320.0f / std::max(t * kFieldDiscAngle, 1e-3f)), 0.0f, 2.0f), skew)
                                                          : density_at(x, y, z, h, coverage, density, r.seed, drift, lod, erosion_lod, skew);
        if (d <= 0.002f) continue;
        if (const float broken = broken_cover(coverage); broken > 0.0f && r.cloud_shading != CloudShading::Volume) {
            const float shape = d / density;
            d = (shape + (broken_edge_mean(shape) - shape) * broken) * density;
            if (d <= 0.002f) continue;
        }
        if (first_hit < 0.0f) first_hit = t;
        march *= std::exp(-d * kFieldExtinction * dt);
        if (march < 0.02f) { march = 0.0f; break; }
    }
    return first_hit >= 0.0f ? 1.0f - (1.0f - march) * (1.0f - smoothstep(0.5f, 1.0f, first_hit / kMarchFar)) : 1.0f;
}
// the mean of that over a deck, fitted to rays through it
float field_mean(const ResolvedWeather& r, float sun_y, bool volumetric) {
    const float cover = std::clamp(r.cloud_coverage, 0.0f, 1.0f), thin = std::min(cover / 0.2f, 1.0f), deck = std::max(cover, 0.2f), density = std::max(r.cloud_density, 0.0f);
    const float y = std::clamp(sun_y, 0.05f, 1.0f), thick = r.cloud_thickness / 1800.0f;
    // the gaps, which close at a cover of about 0.95 and, in a deck of some thickness, for a low sun
    const float clear = std::max((volumetric ? 0.96f : 0.95f) - deck, 0.0f);
    float gaps = 0.0f;
    if (clear > 0.0f) gaps = volumetric ? 0.72f * std::pow(clear, 0.44f) * std::exp(-0.075f / std::pow(clear, 0.77f) * std::sqrt(1.0f - y * y) / y * thick) : 0.69f * std::pow(clear, 0.55f);
    // the clouds between them let light through where they are thin
    const float depth = volumetric ? 37.8f * density * deck * thick / y : 14.0f * density * std::pow(deck, 0.57f);
    return 1.0f - thin * (1.0f - gaps) * (1.0f - std::exp(-depth));
}

}  // namespace

float layer_deck_light(float coverage, float density, float lighting) {
    // the heaps cover about their coverage of the plan, a deck from 0.9 all of it
    coverage = saturate(coverage);
    const float tau = density * 14.0f * kLightShare, share = (std::exp(-tau) + 0.5f * std::exp(-0.5f * tau) + 0.25f * std::exp(-0.25f * tau)) / 1.75f;
    const float mean = 1.0f - mix(coverage, 1.0f, saturate((coverage - 0.9f) * 10.0f)) * (1.0f - share);
    return mean < lighting && mean < 1.0f ? (lighting - mean) / (1.0f - mean) : 0.0f;
}

float mean_sun_transmittance(const ResolvedWeather& r, float sun_y, bool volumetric, const WeatherMap& plan) {
    if (r.cloud_form == CloudForm::Field) return field_mean(r, sun_y, volumetric);
    if (r.second_coverage > 0.001f) {
        ResolvedWeather one = r, two = r;
        one.second_coverage = two.second_coverage = 0;
        two.cloud_coverage = r.second_coverage;
        two.cloud_density = r.second_density;
        two.cloud_altitude = r.second_altitude;
        two.cloud_thickness = r.second_thickness;
        two.cloud_type = r.second_type;
        return mean_sun_transmittance(one, sun_y, volumetric, plan) * mean_sun_transmittance(two, sun_y, volumetric, plan);
    }
    const float coverage = saturate(r.cloud_coverage), y = std::clamp(sun_y, 0.05f, 1.0f);
    if (coverage <= 0.001f) return 1.0f;
    const WeatherMapInputs in = weather_map_inputs(r);
    const CloudTypeColumns types = cloud_type_columns(r.cloud_altitude, r.cloud_thickness);
    float lo = 1e9f, hi = 0.0f;
    for (int k = 0; k <= 4; ++k) {
        const CloudTypeColumn c = cloud_type_column(types, saturate(r.cloud_type + kTypeSpread * (0.5f * static_cast<float>(k) - 1.0f)));
        lo = std::min(lo, c.base);
        hi = std::max(hi, c.base + std::max(c.thick, c.thick / 1.5f + 420.0f));
    }
    // rays towards the sun from a lattice over kMeanPlan metres of the plan, through the columns or the layer's plane; under a low sun as
    // many steps more as keep kMeanStride metres of the plan between two, or the ray goes past a cloud
    const float run = std::sqrt(1.0f - y * y) / y;
    const int steps = std::clamp(static_cast<int>(run * (hi - lo) / kMeanStride), kMeanSteps, kMeanMost);
    const float rise = (hi - lo) / static_cast<float>(steps);
    constexpr std::uint32_t n = WeatherMap::kSize;
    constexpr double texel = WeatherMap::kTexel;
    double sum = 0;
    for (int i = 0; i < kMeanRays * kMeanRays; ++i) {
        const double x = (static_cast<double>(i % kMeanRays) + 0.5) * kMeanPlan / kMeanRays, z = (static_cast<double>(i / kMeanRays) + 0.5) * kMeanPlan / kMeanRays;
        const std::size_t row = static_cast<std::size_t>(z / texel) * n;
        const auto at_plan = [&](double px) {
            const std::uint8_t* t = &plan.rgba[(row + std::min(static_cast<std::size_t>(px / texel), std::size_t{n - 1})) * 4];
            WeatherMapTexel m;
            m.reach = WeatherMap::kFar - static_cast<float>(t[0]) * (WeatherMap::kSpan / 255.0f);
            m.type = saturate(r.cloud_type + static_cast<float>(t[1]) * (1.0f / 255.0f) - plan.type);
            m.offset = WeatherMap::kFar - static_cast<float>(t[2]) * (WeatherMap::kSpan / 255.0f);
            const float root = static_cast<float>(t[3]) * (1.0f / 255.0f);
            m.steep = root * root * WeatherMap::kSteepest;
            return m;
        };
        if (!volumetric) {
            const auto cell = [&](double px, double) {
                const WeatherMapTexel m = at_plan(px);
                return LayerCell{m.reach, m.offset, std::sqrt(m.steep / WeatherMap::kSteepest)};
            };
            sum += 1.0 - static_cast<double>(layer_cover(cell, x, z, r.cloud_altitude, {std::sqrt(1.0f - y * y), y, 0}, coverage, r.cloud_density));
            continue;
        }
        float depth = 0;
        for (int k = 0; k < steps; ++k) {
            const float up = (static_cast<float>(k) + 0.5f) * rise, at = lo + up;
            const CloudColumn c = cloud_column_of(in, at_plan(x + static_cast<double>(run * up)), types, coverage, 0);
            if (!c.cloudy() || at <= c.base || at >= c.top) continue;
            const float h = (at - c.base) / std::max(c.top - c.base, 1.0f);
            depth += cloud_column_density(c, h) * cloud_fill(CloudNoise::kDeckFill, c.closing) * heap_thin(c);
        }
        sum += static_cast<double>(std::exp(-depth * r.cloud_density * kExtinction * rise / y));
    }
    return static_cast<float>(sum / (kMeanRays * kMeanRays));
}

WeatherMap mean_sun_plan(std::uint32_t seed) {
    const WeatherMapInputs in{seed, 0.5f};
    WeatherMap plan = start_weather_map(in, 0, 0);
    build_weather_map_rows(in, plan, 0, kMeanRows);
    return plan;
}

float sun_disc_transmittance(const ResolvedWeather& r, std::span<const ResolvedZone> zones, Vec3 from, Vec3 sun, double seconds, bool volumetric, const CloudNoise* noise,
                             float detail_fade) {
    const Vec3 wind = wind_vector(r.wind_speed, r.wind_direction);
    return sun_disc_transmittance_drift(r, zones, from, sun, -static_cast<double>(wind.x) * seconds, -static_cast<double>(wind.z) * seconds, volumetric, noise, detail_fade);
}

namespace {
// clouds.slang's columns of a layer along the sun's ray at the steps' middles, each sample the column's mean over the shape noise, cut at
// the march's far end and faded towards it
float volume_disc(const CloudSky& sky, std::uint32_t index, Vec3 from, Vec3 dir, Vec3 wind, const CloudNoise* noise, float detail_fade) {
    const ResolvedWeather& r = sky.weather;
    const CloudLayer layer = cloud_layer(r, index);
    const float own = saturate(layer.map.cloud_type), thickness = index == 0 ? r.cloud_thickness : r.second_thickness;
    // the lean starts at the lowest base outside the zones, the steps span what their types and heights reach as well
    float type_lo = own, type_hi = own;
    if (index == 0) for (const ResolvedZone& z : sky.zones) {
        type_lo = std::min(type_lo, z.weather.cloud_type);
        type_hi = std::max(type_hi, z.weather.cloud_type);
    }
    const CloudShell deck = cloud_open_shell(sky, index, own - kTypeSpread, own + kTypeSpread), all = cloud_shell(sky, index, type_lo - kTypeSpread, type_hi + kTypeSpread);
    const float lean = std::min(60.0f, 0.5f * thickness / std::max(r.wind_speed, 1e-3f));
    const float skew[2] = {wind.x * lean / thickness, wind.z * lean / thickness};
    const float flat = std::sqrt(dir.x * dir.x + dir.z * dir.z), leaning = std::sqrt(skew[0] * skew[0] + skew[1] * skew[1]);
    // the world's own deck in kSteps wherever the zones and the land lie, what those reach under and over it in as many
    const int steps = kSteps;
    const float edges[4] = {std::min(all.low, deck.low), deck.low, deck.high, std::max(all.high, deck.high)};
    const bool baked = noise != nullptr && noise->rgba.size() == std::size_t{CloudNoise::kSize} * CloudNoise::kSize * CloudNoise::kSize * 4;
    float march = 1.0f, first_hit = -1.0f;
    for (int band = 0; band < 3 && march > 0.0f; ++band) {
        const float t0 = to_height(from.y, dir, edges[band]), t1 = std::min(to_height(from.y, dir, edges[band + 1]), kMarchFar);
        if (!(t1 > t0)) continue;
        const float dt = (t1 - t0) / static_cast<float>(steps);
        float room = 0.0f;  // m of the plan before the ray that no cloud reaches into
        for (int s = 0; s < steps; ++s) {
            if ((room -= dt * (flat + leaning * (dir.y + 2.0f * kBend * t1))) > 0.0f) continue;
            const float t = t0 + (static_cast<float>(s) + 0.5f) * dt;
            const float x = from.x + dir.x * t, y = from.y + dir.y * t + kBend * (dir.x * dir.x + dir.z * dir.z) * t * t, z = from.z + dir.z * t;
            const float coverage = index == 0 ? cloud_cover_at(r, sky.zones, static_cast<double>(x), static_cast<double>(z)).coverage : r.second_coverage;
            if (coverage <= 0.0f) continue;
            const float closed = saturate((coverage - 0.9f) * 10.0f), lift = std::max(y - deck.low, 0.0f) * mix(kHeapLean, 1.0f, closed);
            double px = static_cast<double>(x) + sky.drift[0] - static_cast<double>(skew[0] * lift), pz = static_cast<double>(z) + sky.drift[1] - static_cast<double>(skew[1] * lift);
            if (r.cloud_shading == CloudShading::Volume && closed > 0.0f) {
                const double period = kWarpCell * kWarpPeriod;
                const auto wrap = [period](double v) { const double m = std::fmod(v, period); return m < 0 ? m + period : m; };
                const float qx = static_cast<float>(wrap(px) / kWarpCell) + y * static_cast<float>(0.7 / kWarpCell), qz = static_cast<float>(wrap(pz) / kWarpCell) + y * static_cast<float>(1.3 / kWarpCell);
                px += static_cast<double>(closed) * (static_cast<double>(periodic_value2(qx, qz, r.seed + 201u)) - 0.5) * 2.0 * kWarpReach;
                pz += static_cast<double>(closed) * (static_cast<double>(periodic_value2(qx + 31.7f, qz + 17.9f, r.seed + 202u)) - 0.5) * 2.0 * kWarpReach;
            }
            const CloudBody body = cloud_body_at(sky, layer, static_cast<double>(x), static_cast<double>(z), px, pz);
            if (closed <= 0.0f && (index != 0 || sky.zones.empty())) room = body.free;
            const CloudColumn c = cloud_column_of(body);
            if (!c.cloudy() || y <= c.base || y >= c.top) continue;
            const float h = (y - c.base) / std::max(c.top - c.base, 1.0f);
            const float profile = cloud_column_profile(c, h), cover = cloud_column_cover(c, h);
            const float fill = c.closing > 0.0f ? cloud_fill(baked ? deck_fill_at(*noise, px, pz) : CloudNoise::kDeckFill, c.closing) : kBrokenFill;
            // clouds.slang's edge_steepened
            const float gain = detail_fade > 0.0f ? 1.0f + (kEdgeGain - 1.0f) * smoothstep(kEdgeNear, 3.0f * kEdgeNear, t) * saturate(2.0f * kFineFade * detail_fade / t - 1.0f) : 1.0f;
            float d = 0.0f;
            if (!baked) {
                d = cloud_column_density(c, h, gain);
            } else {
                float n[4];
                if (c.heap < 1.0f) {
                    noise_at(*noise, px, y, pz, n);
                    const float shape = noise_density(*noise, n, profile, cover, h);
                    d = shape * gain / (1.0f + (gain - 1.0f) * shape);
                }
                if (c.heap > 0.0f) {
                    noise_at(*noise, px, cloud_heap_noise_height(c, y), pz, n);
                    d = mix(d, cloud_heap_density(c, n, y), c.heap);
                }
            }
            d *= body.density * fill * heap_thin(c);
            if (d <= 0.002f) continue;
            if (first_hit < 0.0f) first_hit = t;
            march *= std::exp(-d * kExtinction * dt);
            if (march < kDarkCut) { march = 0.0f; break; }
        }
    }
    return first_hit >= 0.0f ? 1.0f - (1.0f - march) * (1.0f - smoothstep(kFadeStart, 1.0f, first_hit / kMarchFar)) : 1.0f;
}

// the layer's heaps before the sun's disc as the land shapes them (cloud_ground.slang's land_heap), the mean over its rays: its edge is wider
// on the layer than a rim
float plane_disc(const CloudSky& sky, std::uint32_t index, Vec3 from, Vec3 dir) {
    const ResolvedWeather& r = sky.weather;
    const float rise = cloud_plane(sky, index) - from.y;
    if (rise <= 0.0f) return 1.0f;
    const float flat = std::max(std::sqrt(dir.x * dir.x + dir.z * dir.z), 1e-4f), up = dir.y / flat, run = rise / std::sqrt(up * up + kLayerBend * kLayerBend);
    const CloudLayer layer = cloud_layer(r, index);
    CloudCover here = cloud_cover_at(r, sky.zones, static_cast<double>(from.x + dir.x / flat * run), static_cast<double>(from.z + dir.z / flat * run));
    float base = cloud_type_column(layer.types, saturate(saturate(r.cloud_type) + here.type_shift)).base * here.rise;
    if (index != 0) {
        here.coverage = r.second_coverage;
        here.density = r.second_density;
        base = r.second_altitude;
    }
    const double off[2] = {sky.drift[0] + (index != 0 ? kSecondAside[0] : 0.0), sky.drift[1] + (index != 0 ? kSecondAside[1] : 0.0)};
    LayerTexels texels(layer.map);
    const auto map = [&](double x, double z) {
        LayerCell c = texels(x, z);
        if (sky.ground == nullptr || !(here.terrain > 0.0f)) return c;
        const CloudGroundTexel at = cloud_ground_at(*sky.ground, x - off[0], z - off[1]);
        const CloudPlace place = cloud_place(&at, cloud_land(r, here, cloud_air(x - off[0], z - off[1], sky.air), index), here.coverage, base);
        WeatherMapTexel m;
        m.reach = c.reach;
        m.offset = c.offset;
        m.steep = c.root * c.root * WeatherMap::kSteepest;
        m.level = 0;
        const CloudMeet meet = cloud_meet(m, &at, place, place);
        const float grown = cloud_reach(meet.coverage) - cloud_reach(here.coverage);
        return LayerCell{meet.reach - grown, meet.offset - grown, std::sqrt(meet.steep / WeatherMap::kSteepest)};
    };
    float hidden = 0;
    for (int k = 0; k < kDiscTaps; ++k) {
        const float out = 0.5f * kFieldDiscAngle * std::sqrt((static_cast<float>(k) + 0.5f) / static_cast<float>(kDiscTaps)), turn = 2.39996f * static_cast<float>(k);
        const float side = out * std::sin(turn) / flat, over = out * std::cos(turn);
        const Vec3 ray{dir.x - dir.z * side - dir.y * dir.x / flat * over, dir.y + flat * over, dir.z + dir.x * side - dir.y * dir.z / flat * over};
        hidden += layer_cover(map, static_cast<double>(from.x) + off[0], static_cast<double>(from.z) + off[1], rise, ray, here.coverage, here.density);
    }
    return 1.0f - hidden / static_cast<float>(kDiscTaps);
}
}  // namespace

float sun_disc_transmittance_drift(const ResolvedWeather& r, std::span<const ResolvedZone> zones, Vec3 from, Vec3 sun, double drift_x, double drift_z, bool volumetric,
                                   const CloudNoise* noise, float detail_fade) {
    return sun_disc_transmittance(CloudSky{r, zones, {drift_x, drift_z}, {0, 0}, nullptr}, from, sun, volumetric, noise, detail_fade);
}

float sun_disc_transmittance(const CloudSky& sky, Vec3 from, Vec3 sun, bool volumetric, const CloudNoise* noise, float detail_fade) {
    const ResolvedWeather& r = sky.weather;
    const float len = std::sqrt(sun.x * sun.x + sun.y * sun.y + sun.z * sun.z);
    if (!(len > 0.0f)) return 1.0f;
    const Vec3 dir{sun.x / len, sun.y / len, sun.z / len};
    if (dir.y <= 0.0f) return 1.0f;
    const Vec3 wind = wind_vector(r.wind_speed, r.wind_direction);
    const float drift[2] = {static_cast<float>(sky.drift[0]), static_cast<float>(sky.drift[1])};
    float transmittance = 1.0f;
    bool any_cover = r.cloud_coverage > 0.001f;
    for (const ResolvedZone& z : sky.zones) any_cover = any_cover || z.weather.cloud_coverage > 0.001f;
    if (r.cloud_form == CloudForm::Field) {
        if (any_cover) transmittance *= field_disc(sky, from, dir, wind, drift, volumetric);
    } else {
        for (std::uint32_t layer = 0; layer < kCloudLayers && transmittance > 0.0f; ++layer)
            if (layer == 0 ? any_cover : r.second_coverage > 0.001f) transmittance *= volumetric ? volume_disc(sky, layer, from, dir, wind, noise, detail_fade) : plane_disc(sky, layer, from, dir);
    }
    if (r.cirrus > 0.001f && from.y < 9000.0f && dir.y > 0.004f) {
        // the cirrus at 9000 m
        const float t = (9000.0f - from.y) / dir.y;
        const float x = from.x + dir.x * t, z = from.z + dir.z * t;
        const float qx = (x + drift[0] * 1.6f) * (1.0f / 5000.0f) * 0.45f, qz = (z + drift[1] * 1.6f) * (1.0f / 5000.0f) * 1.7f;
        const float streak = mask_of(fbm2(qx, qz, r.seed + 913u, 4u, 4.0f), r.cirrus * 0.7f) * r.cirrus * smoothstep(0.02f, 0.25f, dir.y);
        transmittance *= 1.0f - streak * 0.32f;
    }
    return saturate(transmittance);
}

float cloud_detail_fade(float tan_y, std::uint32_t height, std::uint32_t span) {
    const float pixel_angle = 2.0f * tan_y / static_cast<float>(std::max(1u, height)) * static_cast<float>(std::min(span, 2u));
    return 1.25f * (CloudNoise::kDetailTile / static_cast<float>(CloudNoise::kDetailSize)) / pixel_angle;
}

float sun_shadow_strength(const ResolvedWeather& r, float lighting, float disc_transmittance) {
    if (r.sun_shadow != SunShadow::Disc) return lighting;
    return lighting + (1.0f - lighting) * saturate(disc_transmittance);
}

}  // namespace jage::weather
