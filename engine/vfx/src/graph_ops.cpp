// The interpreter function of every VFX graph operation: the CPU form's twin of vfx_sim.slang (manual 49, "The CPU form").
#include "jage/vfx/graph_ops.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

#include "jage/renderer/environment.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/simulate.hpp"

namespace jage::vfx::graph {
namespace {
constexpr float kPi = 3.14159265358979f;
// source: own, manual 49 "Inverse angles"
float asin_core(float s) noexcept {
    const float z = s * s;
    const float p = 0.0457077873442662f + z * (0.0231422854222395f + z * 0.04376303954164151f);
    return s * (z * (0.16666821529740225f + z * (0.07493077182878873f + z * p)));
}
// source: dlmf-trig, own, manual 49 "Inverse angles"
float atan_quadrant(float a, bool mirror) noexcept {
    const bool shallow = a <= 0.414213562373095f;
    const bool steep = a > 2.414213562373095f;
    constexpr float quarter = 0.785398006439209f;
    const float base = shallow ? 0.0f : (steep ? 2.0f * quarter : quarter);
    const float slope = shallow ? a : (steep ? -1.0f : a - 1.0f) / (steep ? a : a + 1.0f);
    const float offset = mirror ? 4.0f * quarter - base : base;
    const float t = mirror ? -slope : slope;
    const float z = t * t;
    const float p = -0.1382445382196481f + z * 0.07902598347118296f;
    const float correction = t * (z * (-0.3333275666942416f + z * (0.19971879314069352f + z * p)));
    return offset + (t + (correction + offset * 1.9984547708012716e-7f));
}
}  // namespace

// source: dlmf-trig, own, manual 49 "Inverse angles"
float asin_rule(float x) noexcept {
    const float a = std::fabs(x);
    const bool inner = a <= 0.5f;
    const float s = inner ? x : std::sqrt(a < 1.0f ? 0.5f - 0.5f * a : 0.0f);
    const float d = asin_core(s);
    const float outer = 0.5f * kPi - 2.0f * (s + (d + 2.1855694143368964e-8f));
    return inner ? s + d : (x < 0.0f ? -outer : outer);
}
// source: dlmf-trig, own, manual 49 "Inverse angles"
float acos_rule(float x) noexcept {
    const float a = std::fabs(x);
    const bool inner = a <= 0.5f;
    const bool mirror = x < -0.5f;
    const float s = inner ? x : std::sqrt(a < 1.0f ? 0.5f - 0.5f * a : 0.0f);
    const float arc = s + (asin_core(s) + (mirror ? 4.371138828673793e-8f : 0.0f));
    return inner ? 0.5f * kPi - arc : (mirror ? kPi - 2.0f * arc : 2.0f * arc);
}
// source: own, manual 49 "Inverse angles"
float atan_rule(float x) noexcept {
    const float angle = atan_quadrant(std::fabs(x), false);
    return std::copysign(angle, x);
}
// source: own, manual 49 "Inverse angles"
float atan2_rule(float y, float x) noexcept {
    if (x == 0.0f) return y < 0.0f ? -0.5f * kPi : (y > 0.0f ? 0.5f * kPi : 0.0f);
    const float angle = atan_quadrant(std::fabs(y / x), x < 0.0f);
    return std::copysign(angle, y);
}

namespace {

using W = std::uint32_t;
using O = Opcode;
inline float F(W w) noexcept { return std::bit_cast<float>(w); }
inline W U(float f) noexcept { return std::bit_cast<W>(f); }
constexpr float kDeg = 0.0174532925199433f;

// ---- the scalar functions of vfx_sim.slang, line for line ----

struct V3 { float x = 0, y = 0, z = 0; };
inline V3 operator+(V3 a, V3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline float dot3(V3 a, V3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross3(V3 a, V3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float len3(V3 a) noexcept { return std::sqrt(dot3(a, a)); }
inline V3 nz3(V3 v) noexcept { const float l = len3(v); return l > 0.0f ? v * (1.0f / l) : v; }
inline V3 lerp3(V3 a, V3 b, float t) noexcept { return a + (b - a) * t; }
inline V3 across3(V3 a, V3 b, V3 fallback) noexcept { const V3 c = cross3(a, b); const float l = len3(c); return l > 1e-6f ? c * (1.0f / l) : fallback; }
inline V3 v3(const float* p) noexcept { return {p[0], p[1], p[2]}; }
inline void put3(float* p, V3 v) noexcept { p[0] = v.x; p[1] = v.y; p[2] = v.z; }
inline float sat(float x) noexcept { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }  // NaN gives 0

inline W hash32w(W x) noexcept { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
inline W hash2w(W a, W b) noexcept { return hash32w(a ^ hash32w(b + 0x9e3779b9u)); }
inline float random01w(W seed, W ch) noexcept { return static_cast<float>(hash2w(seed, ch) >> 8) * (1.0f / 16777216.0f); }

// Euler angles in degrees: z, then x, then y
V3 euler(V3 deg, V3 v) noexcept {
    const float z = deg.z * kDeg, x = deg.x * kDeg, y = deg.y * kDeg;
    const float cz = std::cos(z), sz = std::sin(z), cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y);
    v = {v.x * cz - v.y * sz, v.x * sz + v.y * cz, v.z};
    v = {v.x, v.y * cx - v.z * sx, v.y * sx + v.z * cx};
    return {v.x * cy + v.z * sy, v.y, -v.x * sy + v.z * cy};
}
// vg_euler_axes: euler's columns from one set of sines and cosines (degrees)
void euler_axes(V3 deg, V3& ex, V3& ey, V3& ez) noexcept {
    const float z = deg.z * kDeg, x = deg.x * kDeg, y = deg.y * kDeg;
    const float cz = std::cos(z), sz = std::sin(z), cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y);
    const V3 a{cz, sz * cx, sz * sx}, b{-sz, cz * cx, cz * sx}, c{0.0f, -sx, cx};
    ex = {a.x * cy + a.z * sy, a.y, -a.x * sy + a.z * cy};
    ey = {b.x * cy + b.z * sy, b.y, -b.x * sy + b.z * cy};
    ez = {c.x * cy + c.z * sy, c.y, -c.x * sy + c.z * cy};
}
V3 euler_inv(V3 deg, V3 v) noexcept {
    const float z = deg.z * kDeg, x = deg.x * kDeg, y = deg.y * kDeg;
    const float cz = std::cos(z), sz = std::sin(z), cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y);
    v = {v.x * cy - v.z * sy, v.y, v.x * sy + v.z * cy};
    v = {v.x, v.y * cx + v.z * sx, -v.y * sx + v.z * cx};
    return {v.x * cz + v.y * sz, -v.x * sz + v.y * cz, v.z};
}

float round_even(float x) noexcept {
    if (std::fabs(x) >= 8388608.0f) return x;
    float r = std::floor(x + 0.5f);
    if (r - x == 0.5f && r - 2.0f * std::floor(r * 0.5f) != 0.0f) r -= 1.0f;
    return r;
}
float pow_rule(float x, float y) noexcept {
    if (x > 0.0f) return std::exp2(y * std::log2(x));
    if (x == 0.0f) return y > 0.0f ? 0.0f : y == 0.0f ? 1.0f : std::numeric_limits<float>::infinity();
    return std::numeric_limits<float>::quiet_NaN();
}
float smooth_rule(float e0, float e1, float x) noexcept { const float t = sat((x - e0) / (e1 - e0)); return t * t * (3.0f - 2.0f * t); }
float fmod_rule(float x, float y) noexcept { return x - y * std::trunc(x / y); }
float sign_rule(float x) noexcept { return x > 0.0f ? 1.0f : x < 0.0f ? -1.0f : 0.0f; }
std::int32_t f2i(float x) noexcept { return x == x ? static_cast<std::int32_t>(std::clamp(std::trunc(x), -2147483648.0f, 2147483520.0f)) : 0; }
W f2u(float x) noexcept { return x == x ? static_cast<W>(std::clamp(std::trunc(x), 0.0f, 4294967040.0f)) : 0u; }
std::int32_t idiv(std::int32_t a, std::int32_t b) noexcept { return b == 0 ? 0 : (a == std::numeric_limits<std::int32_t>::min() && b == -1) ? a : a / b; }
std::int32_t imod(std::int32_t a, std::int32_t b) noexcept { return b == 0 || b == -1 ? 0 : a % b; }

// ---- noise: value (0), gradient (1) and cellular (2) in 1 to 3 dimensions, with derivatives (vfx_sim.slang's noise_octave) ----
float lattice(std::int32_t x, std::int32_t y, std::int32_t z, W seed) noexcept {
    const W h = hash2w(hash2w(hash2w(seed, static_cast<W>(x)), static_cast<W>(y)), static_cast<W>(z));
    return static_cast<float>(h >> 8) * (2.0f / 16777216.0f) - 1.0f;
}
V3 random_direction(float u1, float u2) noexcept {
    const float z = u1 * 2.0f - 1.0f, a = u2 * 2.0f * kPi, r = std::sqrt(std::max(0.0f, 1.0f - z * z));
    return {r * std::cos(a), r * std::sin(a), z};
}
V3 lattice_gradient(std::int32_t x, std::int32_t y, std::int32_t z, W dims) noexcept {
    const W h = hash2w(hash2w(hash2w(0x51ed27u, static_cast<W>(x)), static_cast<W>(y)), static_cast<W>(z));
    const V3 g = random_direction(static_cast<float>(h >> 8) * (1.0f / 16777216.0f), static_cast<float>(hash32w(h) >> 8) * (1.0f / 16777216.0f));
    if (dims == 1u) return {g.x >= 0.0f ? 1.0f : -1.0f, 0, 0};
    if (dims == 2u) { const float l = std::sqrt(g.x * g.x + g.y * g.y); return l > 0.0f ? V3{g.x / l, g.y / l, 0} : V3{1, 0, 0}; }
    return g;
}
V3 lattice_point(std::int32_t x, std::int32_t y, std::int32_t z, W dims) noexcept {
    const W h = hash2w(hash2w(hash2w(0x2c1b3u, static_cast<W>(x)), static_cast<W>(y)), static_cast<W>(z));
    V3 o{static_cast<float>(h >> 8) * (1.0f / 16777216.0f), static_cast<float>(hash32w(h) >> 8) * (1.0f / 16777216.0f), static_cast<float>(hash32w(h + 1u) >> 8) * (1.0f / 16777216.0f)};
    if (dims < 3u) o.z = 0.0f;
    if (dims < 2u) o.y = 0.0f;
    return o;
}
// one octave in [-1, 1]: the value and its derivatives
void noise_octave(V3 p, W type, W dims, float* out) noexcept {
    if (dims < 3u) p.z = 0.0f;
    if (dims < 2u) p.y = 0.0f;
    const V3 f{std::floor(p.x), std::floor(p.y), std::floor(p.z)};
    const std::int32_t ix = static_cast<std::int32_t>(f.x), iy = static_cast<std::int32_t>(f.y), iz = static_cast<std::int32_t>(f.z);
    const V3 r = p - f;
    if (type == 2u) {
        float best = 1e30f;
        V3 toward{};
        const int nz = dims == 3u ? 1 : 0, ny = dims >= 2u ? 1 : 0;
        for (int z = -nz; z <= nz; ++z)
            for (int y = -ny; y <= ny; ++y)
                for (int x = -1; x <= 1; ++x) {
                    const V3 d = (V3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)} + lattice_point(ix + x, iy + y, iz + z, dims)) - r;
                    const float dd = dot3(d, d);
                    if (dd < best) { best = dd; toward = d; }
                }
        const float dist = std::sqrt(best);
        const V3 grad = dist > 0.0f ? toward * (-1.0f / dist) : V3{};
        out[0] = 2.0f * dist - 1.0f; out[1] = 2.0f * grad.x; out[2] = 2.0f * grad.y; out[3] = 2.0f * grad.z;
        return;
    }
    const auto sm = [](float t) { return t * t * (3.0f - 2.0f * t); };
    const V3 s3{sm(r.x), sm(r.y), sm(r.z)};
    const V3 ds{6.0f * r.x * (1.0f - r.x), 6.0f * r.y * (1.0f - r.y), 6.0f * r.z * (1.0f - r.z)};
    float v[8];
    V3 gr[8];
    for (W k = 0; k < 8u; ++k) {
        const std::int32_t ox = static_cast<std::int32_t>(k & 1u), oy = static_cast<std::int32_t>((k >> 1u) & 1u), oz = static_cast<std::int32_t>((k >> 2u) & 1u);
        if (type == 1u) {
            const V3 g = lattice_gradient(ix + ox, iy + oy, iz + oz, dims);
            v[k] = dot3(g, r - V3{static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(oz)});
            gr[k] = g;
        } else {
            v[k] = lattice(ix + ox, iy + oy, iz + oz, 0u);
            gr[k] = V3{};
        }
    }
    const float a = v[0], b = v[1] - v[0], c = v[2] - v[0], d = v[4] - v[0], e = v[0] - v[1] - v[2] + v[3], ff = v[0] - v[2] - v[4] + v[6], g = v[0] - v[1] - v[4] + v[5],
                h = -v[0] + v[1] + v[2] - v[3] + v[4] - v[5] - v[6] + v[7];
    const float value = a + b * s3.x + c * s3.y + d * s3.z + e * s3.x * s3.y + ff * s3.y * s3.z + g * s3.z * s3.x + h * s3.x * s3.y * s3.z;
    V3 deriv{ds.x * (b + e * s3.y + g * s3.z + h * s3.y * s3.z), ds.y * (c + e * s3.x + ff * s3.z + h * s3.x * s3.z), ds.z * (d + ff * s3.y + g * s3.x + h * s3.x * s3.y)};
    const V3 ga = gr[0], gb = gr[1] - gr[0], gc = gr[2] - gr[0], gd = gr[4] - gr[0], ge = gr[0] - gr[1] - gr[2] + gr[3], gf = gr[0] - gr[2] - gr[4] + gr[6], gg = gr[0] - gr[1] - gr[4] + gr[5],
             gh = gr[1] + gr[2] - gr[3] + gr[4] - gr[5] - gr[6] + gr[7] - gr[0];
    deriv = deriv + ga + gb * s3.x + gc * s3.y + gd * s3.z + ge * (s3.x * s3.y) + gf * (s3.y * s3.z) + gg * (s3.z * s3.x) + gh * (s3.x * s3.y * s3.z);
    if (dims < 3u) deriv.z = 0.0f;
    if (dims < 2u) deriv.y = 0.0f;
    out[0] = value; out[1] = deriv.x; out[2] = deriv.y; out[3] = deriv.z;
}
// fractal sum normalised by its amplitudes
void noise(V3 coord, float frequency, std::int32_t octaves, float roughness, float lacunarity, W mode, float* out) noexcept {
    const W type = mode & 15u, dims = std::clamp((mode >> 4u) & 15u, 1u, 3u);
    float sum[4] = {0, 0, 0, 0};
    float amp = 1.0f, freq = frequency, total = 0.0f;
    const std::int32_t n = std::clamp(octaves, 1, 8);
    for (std::int32_t o = 0; o < n; ++o) {
        float q[4];
        noise_octave(coord * freq, type, dims, q);
        sum[0] += q[0] * amp;
        for (int k = 1; k < 4; ++k) sum[k] += q[k] * (amp * freq);
        total += amp;
        amp *= roughness;
        freq *= lacunarity;
    }
    for (int k = 0; k < 4; ++k) out[k] = total > 0.0f ? sum[k] / total : sum[k];
}
constexpr V3 kCurlOffset1{31.416f, 17.32f, 4.71f}, kCurlOffset2{-11.34f, 53.73f, 27.11f};
void curl_noise(V3 coord, float frequency, std::int32_t octaves, float roughness, float lacunarity, float amplitude, W mode, float* out) noexcept {
    const W dims = std::clamp((mode >> 4u) & 15u, 1u, 3u);
    float a[4], b[4], c[4];
    noise(coord, frequency, octaves, roughness, lacunarity, mode, a);
    if (dims < 3u) { out[0] = a[2] * amplitude; out[1] = -a[1] * amplitude; out[2] = 0.0f; return; }
    noise(coord + kCurlOffset1, frequency, octaves, roughness, lacunarity, mode, b);
    noise(coord + kCurlOffset2, frequency, octaves, roughness, lacunarity, mode, c);
    out[0] = (c[2] - b[3]) * amplitude; out[1] = (a[3] - c[1]) * amplitude; out[2] = (b[1] - a[2]) * amplitude;
}
void field_noise(V3 p, const float* box, float frequency, std::int32_t octaves, float roughness, float lacunarity, W type, float* out) noexcept {
    V3 q = euler_inv(v3(box + 3), p - v3(box));
    q = {box[6] != 0.0f ? q.x / box[6] : 0.0f, box[7] != 0.0f ? q.y / box[7] : 0.0f, box[8] != 0.0f ? q.z / box[8] : 0.0f};
    const W mode = type | (3u << 4u);
    float a[4], b[4], c[4];
    noise(q, frequency, octaves, roughness, lacunarity, mode, a);
    noise(q + kCurlOffset1, frequency, octaves, roughness, lacunarity, mode, b);
    noise(q + kCurlOffset2, frequency, octaves, roughness, lacunarity, mode, c);
    out[0] = a[0]; out[1] = b[0]; out[2] = c[0];
}

// ---- position shapes: every axis of a shape is +y (vfx_sim.slang's vg_sample_shape) ----
float placed_radius(float r, float thickness, W placement, float u, float power) noexcept {
    if (placement == 0u) return r;
    const float inner = placement == 1u ? 0.0f : (placement == 2u ? std::max(r - thickness, 0.0f) : r * sat(1.0f - thickness));
    const float a = std::pow(inner, power), b = std::pow(r, power);
    return std::pow(a + (b - a) * u, 1.0f / power);
}
void sample_shape(const float* s, float arc, float thickness, V3 u, W mode, W placement, float* o) noexcept {
    const W shape = mode & 255u;
    const bool volume_height = (mode & 256u) != 0u;
    V3 pos{}, dir{0, 1, 0};
    if (shape == 0u) {
        const float z = 1.0f - 2.0f * u.x, phi = arc * u.y, rr = std::sqrt(std::max(0.0f, 1.0f - z * z));
        dir = {rr * std::cos(phi), z, rr * std::sin(phi)};
        pos = v3(s) + dir * placed_radius(s[3], thickness, placement, u.z, 3.0f);
    } else if (shape == 1u || shape == 6u) {
        const float phi = arc * u.x;
        const V3 ring{std::cos(phi), 0.0f, std::sin(phi)};
        if (shape == 1u) {
            dir = euler(v3(s + 3), ring);
            pos = v3(s) + euler(v3(s + 3), ring * placed_radius(s[6], thickness, placement, u.y, 2.0f));
        } else {
            const float psi = 2.0f * kPi * u.y;
            const V3 tube{std::cos(psi) * std::cos(phi), std::sin(psi), std::cos(psi) * std::sin(phi)};
            dir = euler(v3(s + 3), tube);
            pos = v3(s) + euler(v3(s + 3), ring * s[6] + tube * placed_radius(s[7], thickness, placement, u.z, 2.0f));
        }
    } else if (shape == 2u) {
        const float phi = arc * u.x;
        const float h = volume_height ? s[8] * u.y : 0.0f;
        const float t = s[8] != 0.0f ? h / s[8] : 0.0f;
        const float r = s[6] + (s[7] - s[6]) * t;
        const V3 ring{std::cos(phi), 0.0f, std::sin(phi)};
        dir = euler(v3(s + 3), nz3(V3{ring.x * (s[7] - s[6]), s[8], ring.z * (s[7] - s[6])}));
        pos = v3(s) + euler(v3(s + 3), ring * placed_radius(r, thickness, placement, u.z, 2.0f) + V3{0.0f, h, 0.0f});
    } else if (shape == 3u || shape == 4u) {
        const V3 center = v3(s);
        const V3 e = shape == 4u ? v3(s + 3) : V3{};
        const V3 half = (shape == 4u ? v3(s + 6) : v3(s + 3)) * 0.5f;
        V3 local{};
        if (placement == 1u) {
            local = {(u.x - 0.5f) * 2.0f * half.x, (u.y - 0.5f) * 2.0f * half.y, (u.z - 0.5f) * 2.0f * half.z};
            dir = nz3(local);
        } else {
            const float fs = u.x * 6.0f;
            const W face = std::min(static_cast<W>(fs), 5u);
            const float fr = fs - static_cast<float>(face);
            const W axis = face % 3u;
            const float side = face < 3u ? -1.0f : 1.0f;
            const float h = axis == 0u ? half.x : (axis == 1u ? half.y : half.z);
            const float depth = placement == 0u ? 0.0f : (placement == 2u ? std::min(thickness, h) * fr : sat(thickness) * h * fr);
            const float a = (u.y - 0.5f) * 2.0f, b = (u.z - 0.5f) * 2.0f;
            if (axis == 0u) { local = {side * (h - depth), a * half.y, b * half.z}; dir = {side, 0, 0}; }
            else if (axis == 1u) { local = {a * half.x, side * (h - depth), b * half.z}; dir = {0, side, 0}; }
            else { local = {a * half.x, b * half.y, side * (h - depth)}; dir = {0, 0, side}; }
        }
        dir = euler(e, dir);
        pos = center + euler(e, local);
    } else if (shape == 5u) {
        const V3 a = v3(s), b = v3(s + 3);
        pos = a + (b - a) * u.x;
        dir = nz3(b - a);
    }
    put3(o, pos);
    put3(o + 3, dir);
}
W sequence_index(W i, W count, W wrap) noexcept {
    const W n = std::max(count, 1u);
    if (wrap == 1u) return std::min(i, n - 1u);
    if (wrap == 2u && n > 1u) { const W period = 2u * n - 2u, m = i % period; return m < n ? m : period - m; }
    return i % n;
}
// line: start, end, count; circle: center, normal, up, radius, count; grid: origin, axis x, y, z, counts x, y, z
void sequential(W index, const float* a, const W* counts, W imm, W wrap, float* o) noexcept {
    V3 p{}, d{};
    if (imm == 0u) {
        const W count = counts[0], i = sequence_index(index, count, wrap);
        const float t = count > 1u ? static_cast<float>(i) / static_cast<float>(count - 1u) : 0.0f;
        p = v3(a) + (v3(a + 3) - v3(a)) * t;
        d = nz3(v3(a + 3) - v3(a));
    } else if (imm == 1u) {
        const W count = counts[0], i = sequence_index(index, count, wrap);
        const float ang = 2.0f * kPi * static_cast<float>(i) / static_cast<float>(std::max(count, 1u));
        V3 n = nz3(v3(a + 3));
        if (len3(n) == 0.0f) n = {0, 1, 0};
        const V3 up = v3(a + 6);
        V3 x = nz3(up - n * dot3(up, n));
        if (len3(x) == 0.0f) x = across3(n, V3{0, 0, 1}, V3{1, 0, 0});
        const V3 y = cross3(n, x);
        d = x * std::cos(ang) + y * std::sin(ang);
        p = v3(a) + d * a[9];
    } else {
        const W nx = std::max(counts[0], 1u), ny = std::max(counts[1], 1u), nzc = std::max(counts[2], 1u);
        const W i = sequence_index(index, nx * ny * nzc, wrap);
        const W ix = i % nx, iy = (i / nx) % ny, iz = i / (nx * ny);
        p = v3(a) + v3(a + 3) * (nx > 1u ? static_cast<float>(ix) / static_cast<float>(nx - 1u) : 0.0f) + v3(a + 6) * (ny > 1u ? static_cast<float>(iy) / static_cast<float>(ny - 1u) : 0.0f) +
            v3(a + 9) * (nzc > 1u ? static_cast<float>(iz) / static_cast<float>(nzc - 1u) : 0.0f);
        d = nz3(p - v3(a));
    }
    put3(o, p);
    put3(o + 3, d);
}

// ---- mesh and point cache sets (ShapeMesh on the CPU form; vfx_graph_sample.slang's vg_mesh_point) ----
struct MeshPoint { V3 pos{}, normal{0, 1, 0}; float color[4] = {1, 1, 1, 1}; float uv[2] = {0, 0}; };
MeshPoint mesh_vertex(const ShapeMesh& m, W v) noexcept {
    const W nv = static_cast<W>(m.positions.size());
    v %= nv;
    MeshPoint out;
    const schema::Vec3& q = m.positions[v];
    out.pos = {q.x, q.y, q.z};
    if (m.normals.size() == nv) out.normal = {m.normals[v].x, m.normals[v].y, m.normals[v].z};
    if (m.colors.size() == nv) { const schema::Color& c = m.colors[v]; out.color[0] = c.r; out.color[1] = c.g; out.color[2] = c.b; out.color[3] = c.a; }
    if (m.uvs.size() == nv) { out.uv[0] = m.uvs[v].x; out.uv[1] = m.uvs[v].y; }
    return out;
}
// placement vertex 0, edge 1, surface 2: position, normal, colour, uv
MeshPoint mesh_point(const ShapeMesh* m, W index, W place) noexcept {
    if (m == nullptr || m->positions.empty()) return {};
    const W nt = static_cast<W>(m->indices.size() / 3);
    if (place == 0u || nt == 0u) return mesh_vertex(*m, index);
    MeshPoint out;
    if (place == 1u) {
        const W t = index % nt, e = hash32w(index) % 3u;
        const float f = static_cast<float>(hash32w(index ^ 0x9e3779b9u) >> 8) * (1.0f / 16777216.0f);
        const MeshPoint a = mesh_vertex(*m, m->indices[t * 3u + e]), b = mesh_vertex(*m, m->indices[t * 3u + (e + 1u) % 3u]);
        out.pos = lerp3(a.pos, b.pos, f);
        out.normal = nz3(lerp3(a.normal, b.normal, f));
        for (int c = 0; c < 4; ++c) out.color[c] = a.color[c] + (b.color[c] - a.color[c]) * f;
        for (int c = 0; c < 2; ++c) out.uv[c] = a.uv[c] + (b.uv[c] - a.uv[c]) * f;
        return out;
    }
    W t = index % nt;
    if (m->area.size() == nt && m->area.back() > 0.0f) {
        const float u = static_cast<float>(hash32w(index) >> 8) * (1.0f / 16777216.0f) * m->area.back();
        W lo = 0, hi = nt - 1u;
        while (lo < hi) { const W mid = (lo + hi) / 2u; if (m->area[mid] > u) hi = mid; else lo = mid + 1u; }
        t = lo;
    }
    const float r1 = static_cast<float>(hash32w(index ^ 0x85ebca6bu) >> 8) * (1.0f / 16777216.0f), r2 = static_cast<float>(hash32w(index ^ 0xc2b2ae35u) >> 8) * (1.0f / 16777216.0f);
    const float s = std::sqrt(r1), b0 = 1.0f - s, b1 = s * (1.0f - r2), b2 = s * r2;
    const MeshPoint p0 = mesh_vertex(*m, m->indices[t * 3u]), p1 = mesh_vertex(*m, m->indices[t * 3u + 1u]), p2 = mesh_vertex(*m, m->indices[t * 3u + 2u]);
    out.pos = p0.pos * b0 + p1.pos * b1 + p2.pos * b2;
    out.normal = nz3(p0.normal * b0 + p1.normal * b1 + p2.normal * b2);
    for (int c = 0; c < 4; ++c) out.color[c] = p0.color[c] * b0 + p1.color[c] * b1 + p2.color[c] * b2;
    for (int c = 0; c < 2; ++c) out.uv[c] = p0.uv[c] * b0 + p1.uv[c] * b1 + p2.uv[c] * b2;
    return out;
}

// ---- update blocks (vfx_sim.slang's shape_penetration, vg_collide, vg_inside, vg_conform_sphere, vg_orient, vg_camera_fade) ----
bool shape_penetration(const float* s, W shape, bool inverted, V3 q, float r, V3& n, float& depth) noexcept {
    n = {0, 1, 0};
    depth = 0.0f;
    if (shape == 0u) {
        V3 normal = nz3(v3(s + 3));
        float d = dot3(q - v3(s), normal);
        if (inverted) { normal = normal * -1.0f; d = -d; }
        n = normal;
        depth = r - d;
        return depth > 0.0f;
    }
    if (shape == 1u) {
        const V3 v = q - v3(s);
        const float l = len3(v);
        const V3 out_dir = l > 0.0f ? v * (1.0f / l) : V3{0, 1, 0};
        if (!inverted) { n = out_dir; depth = s[3] + r - l; }
        else { n = out_dir * -1.0f; depth = l - (s[3] - r); }
        return depth > 0.0f;
    }
    if (shape == 2u) {
        const V3 half = v3(s + 3) * 0.5f, d = q - v3(s);
        if (!inverted) {
            const V3 pen{half.x + r - std::fabs(d.x), half.y + r - std::fabs(d.y), half.z + r - std::fabs(d.z)};
            if (pen.x <= 0.0f || pen.y <= 0.0f || pen.z <= 0.0f) return false;
            if (pen.x <= pen.y && pen.x <= pen.z) { n = {d.x >= 0.0f ? 1.0f : -1.0f, 0, 0}; depth = pen.x; }
            else if (pen.y <= pen.z) { n = {0, d.y >= 0.0f ? 1.0f : -1.0f, 0}; depth = pen.y; }
            else { n = {0, 0, d.z >= 0.0f ? 1.0f : -1.0f}; depth = pen.z; }
            return true;
        }
        const V3 over{std::fabs(d.x) - (half.x - r), std::fabs(d.y) - (half.y - r), std::fabs(d.z) - (half.z - r)};
        if (over.x <= 0.0f && over.y <= 0.0f && over.z <= 0.0f) return false;
        if (over.x >= over.y && over.x >= over.z) { n = {d.x >= 0.0f ? -1.0f : 1.0f, 0, 0}; depth = over.x; }
        else if (over.y >= over.z) { n = {0, d.y >= 0.0f ? -1.0f : 1.0f, 0}; depth = over.y; }
        else { n = {0, 0, d.z >= 0.0f ? -1.0f : 1.0f}; depth = over.z; }
        return true;
    }
    if (shape == 3u) {
        const V3 l = euler_inv(v3(s + 3), q - v3(s));
        const float h = s[8];
        const float t = h != 0.0f ? sat(l.y / h) : 0.0f;
        const float radius = s[6] + (s[7] - s[6]) * t;
        const float rho = std::sqrt(l.x * l.x + l.z * l.z);
        const V3 radial = rho > 0.0f ? V3{l.x / rho, 0.0f, l.z / rho} : V3{1, 0, 0};
        V3 ln{};
        if (!inverted) {
            if (l.y < -r || l.y > h + r || rho > radius + r) return false;
            const float side = radius + r - rho, below = l.y + r, above = h + r - l.y;
            if (side <= below && side <= above) { ln = radial; depth = side; }
            else if (below <= above) { ln = {0, -1, 0}; depth = below; }
            else { ln = {0, 1, 0}; depth = above; }
        } else {
            const float side = rho - (radius - r), below = r - l.y, above = l.y - (h - r);
            depth = std::max(side, std::max(below, above));
            if (depth <= 0.0f) return false;
            ln = side >= below && side >= above ? radial * -1.0f : (below >= above ? V3{0, 1, 0} : V3{0, -1, 0});
        }
        n = euler(v3(s + 3), ln);
        return true;
    }
    return false;
}
// the depth shape (5) on the CPU form: a sweep of the world collider from p to the predicted point, in world space
void collide(V3 p, V3 v, const float* s, const float* prm, float dt, W shape, W flags, const ExecFrame& f, bool world_space, float* o) noexcept {
    const V3 q = p + v * dt;
    V3 n{0, 1, 0};
    float depth = 0.0f;
    bool hit = false;
    if (shape == 5u) {
        if (f.world != nullptr) {
            const auto& m = f.local_to_world;
            const auto pt = [&](V3 x) { return world_space ? x : V3{m[0] * x.x + m[4] * x.y + m[8] * x.z + m[12], m[1] * x.x + m[5] * x.y + m[9] * x.z + m[13], m[2] * x.x + m[6] * x.y + m[10] * x.z + m[14]}; };
            const V3 a = pt(p), b = pt(q);
            schema::Vec3 point{}, wn{};
            if (f.world->sweep({a.x, a.y, a.z}, {b.x, b.y, b.z}, prm[2], point, wn)) {
                const V3 c0{m[0], m[1], m[2]}, c1{m[4], m[5], m[6]}, c2{m[8], m[9], m[10]}, w{wn.x, wn.y, wn.z};
                n = world_space ? nz3(w) : nz3(V3{dot3(c0, w), dot3(c1, w), dot3(c2, w)});
                depth = std::max(dot3(v, n * -1.0f) * dt, 0.0f);
                hit = true;
            }
        }
    } else {
        hit = shape_penetration(s, shape, (flags & 1u) != 0u, q, prm[2], n, depth);
    }
    V3 np = p, nv = v;
    if (hit) {
        if ((flags & 2u) != 0u) {
            const V3 t = across3(n, V3{0, 1, 0}, V3{1, 0, 0});
            n = nz3(n + t * ((prm[3] - 0.5f) * 0.5f));
        }
        np = p + n * depth;
        const float vn = dot3(v, n);
        if (vn < 0.0f) nv = (v - n * vn) * (1.0f - sat(prm[1])) - n * (vn * prm[0]);
    }
    put3(o, np);
    put3(o + 3, nv);
    put3(o + 6, n);
    o[9] = hit ? 1.0f : 0.0f;
}
bool inside(const float* s, V3 p, W shape) noexcept {
    if (shape == 1u) return len3(p - v3(s)) <= s[3];
    const V3 d = p - v3(s);
    return std::fabs(d.x) <= s[3] * 0.5f && std::fabs(d.y) <= s[4] * 0.5f && std::fabs(d.z) <= s[5] * 0.5f;
}
V3 conform_sphere(V3 p, V3 v, const float* s, const float* prm, float dt) noexcept {
    const V3 to = v3(s) - p;
    const float l = len3(to);
    const float surface = l - s[3];
    const V3 dir = to * (1.0f / std::max(l, 0.0001f));
    const float normal_speed = dot3(dir, v);
    const float ratio = smooth_rule(0.0f, prm[2] * 2.0f, std::fabs(surface));
    const float target = sign_rule(surface) * prm[0] * ratio;
    const float delta = target - normal_speed;
    const float force = prm[3] + (prm[1] - prm[3]) * ratio;
    return v + dir * (sign_rule(delta) * std::min(std::fabs(delta), dt * force));
}
void orient(V3 p, V3 a, V3 b, V3 camera, W mode, W axes, float* o) noexcept {
    V3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
    if (mode == 0u) {
        y = nz3(a);
        if (len3(y) == 0.0f) y = {0, 1, 0};
        V3 fw = camera - p;
        fw = nz3(fw - y * dot3(fw, y));
        if (len3(fw) == 0.0f) fw = across3(y, V3{1, 0, 0}, V3{0, 0, 1});
        z = fw;
        x = cross3(y, z);
    } else if (mode == 1u) {
        z = nz3(a - p);
        if (len3(z) == 0.0f) z = {0, 0, 1};
        x = across3(V3{0, 1, 0}, z, V3{1, 0, 0});
        y = cross3(z, x);
    } else {
        V3 primary = nz3(a);
        const W first = axes == 0u || axes == 2u ? 2u : (axes == 1u || axes == 5u ? 1u : 0u);
        if (len3(primary) == 0.0f) primary = first == 0u ? V3{1, 0, 0} : (first == 1u ? V3{0, 1, 0} : V3{0, 0, 1});
        V3 second = b - primary * dot3(b, primary);
        const V3 fallback = first == 1u ? V3{0, 0, 1} : V3{0, 1, 0};
        second = len3(second) > 1e-6f ? second * (1.0f / len3(second)) : across3(primary, across3(fallback, primary, V3{1, 0, 0}), fallback);
        if (axes == 0u) { z = primary; y = second; x = cross3(y, z); }
        else if (axes == 1u) { y = primary; z = second; x = cross3(y, z); }
        else if (axes == 2u) { z = primary; x = second; y = cross3(z, x); }
        else if (axes == 3u) { x = primary; z = second; y = cross3(z, x); }
        else if (axes == 4u) { x = primary; y = second; z = cross3(x, y); }
        else { y = primary; x = second; z = cross3(x, y); }
    }
    put3(o, x);
    put3(o + 3, y);
    put3(o + 6, z);
}
float camera_fade(V3 p, V3 camera, float fade_in, float fade_out) noexcept {
    const float d = len3(p - camera);
    const float span = fade_in - fade_out;
    return span > 0.0f ? sat((d - fade_out) / span) : (d > fade_out ? 1.0f : 0.0f);
}
V3 axes_euler(V3 ax, V3 ay, V3 az) noexcept {
    const float x = asin_rule(std::clamp(-az.y, -1.0f, 1.0f));
    return {x, atan2_rule(az.x, az.z), atan2_rule(ax.y, ay.y)};
}

W quantise(float v) noexcept { return static_cast<W>(sat(v) * 255.0f + 0.5f); }

// ---- registers of a batch ----
struct Arg {
    const W* p = nullptr;
    std::uint32_t w = 1;
    Base base = Base::Float;
    [[nodiscard]] const W* comp(std::uint32_t c) const noexcept { return p + (w == 1 ? 0u : std::min(c, w - 1u)) * kLanes; }
    [[nodiscard]] float f(std::uint32_t c, std::uint32_t l) const noexcept {
        const W v = comp(c)[l];
        switch (base) {
            case Base::Float: return F(v);
            case Base::Int: return static_cast<float>(static_cast<std::int32_t>(v));
            case Base::Uint: return static_cast<float>(v);
            case Base::Bool: return v != 0u ? 1.0f : 0.0f;
        }
        return 0.0f;
    }
    [[nodiscard]] W u(std::uint32_t c, std::uint32_t l) const noexcept {
        const W v = comp(c)[l];
        return base == Base::Float ? f2u(F(v)) : base == Base::Bool ? (v != 0u ? 1u : 0u) : v;
    }
    [[nodiscard]] bool b(std::uint32_t l) const noexcept { return base == Base::Float ? F(comp(0)[l]) != 0.0f : comp(0)[l] != 0u; }
    void gather(std::uint32_t l, float* dst, std::uint32_t n) const noexcept { for (std::uint32_t c = 0; c < n; ++c) dst[c] = c < w || w == 1 ? f(c, l) : 0.0f; }
    [[nodiscard]] V3 v(std::uint32_t l) const noexcept { return {f(0, l), f(1, l), f(2, l)}; }
};

W from_double(Base b, double v) noexcept {
    switch (b) {
        case Base::Float: return U(static_cast<float>(v));
        case Base::Int: return static_cast<W>(static_cast<std::int32_t>(std::clamp(v, -2147483648.0, 2147483647.0)));
        case Base::Uint: return static_cast<W>(std::clamp(v, 0.0, 4294967295.0));
        case Base::Bool: return v != 0.0 ? 1u : 0u;
    }
    return 0u;
}
// a value of one base as another: float to integers truncates and saturates, NaN to 0; integers to bool is != 0
W convert_word(Base from, Base to, W v) noexcept {
    if (from == to) return v;
    switch (to) {
        case Base::Float: return U(from == Base::Int ? static_cast<float>(static_cast<std::int32_t>(v)) : from == Base::Uint ? static_cast<float>(v) : (v != 0u ? 1.0f : 0.0f));
        case Base::Int:
            if (from == Base::Float) return static_cast<W>(f2i(F(v)));
            if (from == Base::Uint) return static_cast<W>(static_cast<std::int32_t>(std::min<W>(v, 2147483647u)));
            return v != 0u ? 1u : 0u;
        case Base::Uint:
            if (from == Base::Float) return f2u(F(v));
            if (from == Base::Int) return static_cast<std::int32_t>(v) < 0 ? 0u : v;
            return v != 0u ? 1u : 0u;
        case Base::Bool: return from == Base::Float ? (F(v) != 0.0f ? 1u : 0u) : (v != 0u ? 1u : 0u);
    }
    return v;
}

bool particle_leaf(Opcode c) noexcept {
    switch (c) {
        case O::LoadAttribute: case O::StoreAttribute: case O::LoadSource: case O::LoadAlive: case O::Kill: case O::Cull: case O::ParticleTotalTime: case O::ParticleId:
        case O::ParticleSeed: case O::SpawnIndex: case O::SpawnCount: case O::SpawnTime: case O::StripIndex: case O::IndexInStrip: case O::TriggerEvent: case O::WriteRecord:
            return true;
        default: return false;
    }
}

}  // namespace

ExecSection plan_section(const Section& s) {
    ExecSection out;
    out.section = &s;
    const std::size_t n = s.ops.size();
    out.offset.resize(n);
    out.uniform.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Op& op = s.ops[i];
        bool uni = !particle_leaf(op.code);
        for (const std::uint32_t a : op.args) if (a < i && out.uniform[a] == 0) uni = false;
        out.uniform[i] = uni ? 1 : 0;
        const std::uint32_t words = static_cast<std::uint32_t>(op.type.width) * kLanes;
        if (uni) { out.offset[i] = out.uniform_words; out.uniform_words += words; out.uniform_ops.push_back(static_cast<std::uint32_t>(i)); }
        else { out.offset[i] = out.lane_words; out.lane_words += words; out.lane_ops.push_back(static_cast<std::uint32_t>(i)); }
    }
    return out;
}

void execute(const ExecFrame& f, const ExecSection& s, std::uint32_t i, ExecBatch& b) {
    const Section& sec = *s.section;
    const Op& op = sec.ops[i];
    const bool uni = s.uniform[i] != 0;
    W* out = (uni ? b.uniform : b.lanes) + s.offset[i];
    const std::uint32_t n = uni ? kLanes : b.count;
    const std::uint32_t w = op.type.width;
    const Base base = op.type.base;
    std::array<Arg, 18> a{};
    for (std::size_t k = 0; k < op.args.size() && k < a.size(); ++k) {
        const std::uint32_t r = op.args[k];
        a[k].p = (s.uniform[r] != 0 ? b.uniform : b.lanes) + s.offset[r];
        a[k].w = std::max<std::uint32_t>(1u, sec.ops[r].type.width);
        a[k].base = sec.ops[r].type.base;
    }
    auto fill = [&](std::uint32_t c, W v) { for (std::uint32_t l = 0; l < n; ++l) out[c * kLanes + l] = v; };
    auto put = [&](std::uint32_t c, std::uint32_t l, float v) { out[c * kLanes + l] = U(v); };
    auto map1 = [&](auto fn) {
        for (std::uint32_t c = 0; c < w; ++c) {
            const W* pa = a[0].comp(c);
            W* po = out + c * kLanes;
            for (std::uint32_t l = 0; l < n; ++l) po[l] = U(fn(F(pa[l])));
        }
    };
    auto map2 = [&](auto fn) {
        for (std::uint32_t c = 0; c < w; ++c) {
            const W *pa = a[0].comp(c), *pb = a[1].comp(c);
            W* po = out + c * kLanes;
            for (std::uint32_t l = 0; l < n; ++l) po[l] = U(fn(F(pa[l]), F(pb[l])));
        }
    };
    auto map3 = [&](auto fn) {
        for (std::uint32_t c = 0; c < w; ++c) {
            const W *pa = a[0].comp(c), *pb = a[1].comp(c), *pc = a[2].comp(c);
            W* po = out + c * kLanes;
            for (std::uint32_t l = 0; l < n; ++l) po[l] = U(fn(F(pa[l]), F(pb[l]), F(pc[l])));
        }
    };
    // integer bases: the integer rule where one exists, else the float function and its result truncated back as convert does
    auto imap = [&](auto ifn) {
        for (std::uint32_t c = 0; c < w; ++c)
            for (std::uint32_t l = 0; l < n; ++l) {
                const W x = a[0].comp(c)[l], y = op.args.size() > 1 ? a[1].comp(c)[l] : 0u, z = op.args.size() > 2 ? a[2].comp(c)[l] : 0u;
                W r = ifn(x, y, z);
                if (base == Base::Bool) r = r != 0u ? 1u : 0u;
                out[c * kLanes + l] = r;
            }
    };
    auto via_float = [&](auto fn) {
        for (std::uint32_t c = 0; c < w; ++c)
            for (std::uint32_t l = 0; l < n; ++l) {
                const float x = a[0].f(c, l), y = op.args.size() > 1 ? a[1].f(c, l) : 0.0f, z = op.args.size() > 2 ? a[2].f(c, l) : 0.0f;
                out[c * kLanes + l] = convert_word(Base::Float, base, U(fn(x, y, z)));
            }
    };
    const bool fl = base == Base::Float;
    const bool sgn = base == Base::Int;
    auto si = [](W v) { return static_cast<std::int32_t>(v); };
    switch (op.code) {
        case O::Const: {
            const Constant& c = f.program->constants[op.imm];
            for (std::uint32_t k = 0; k < w; ++k) fill(k, from_double(base, c.value.empty() ? 0.0 : c.value[std::min<std::size_t>(k, c.value.size() - 1)]));
            return;
        }
        case O::LoadProperty: {
            const PropertySlot& ps = f.program->properties.properties[op.imm];
            for (std::uint32_t k = 0; k < w; ++k) { const std::size_t at = ps.slot * 4u + ps.lane + k; fill(k, at < f.properties.size() ? f.properties[at] : 0u); }
            return;
        }
        case O::LoadFrame: {
            const FrameValue& fv = f.program->properties.frame_values[op.imm];
            for (std::uint32_t k = 0; k < w; ++k) { const std::size_t at = fv.slot * 4u + fv.lane + k; fill(k, at < f.properties.size() ? f.properties[at] : 0u); }
            return;
        }
        case O::AssetHandle: fill(0, op.imm < f.asset_handles.size() ? f.asset_handles[op.imm] : op.imm + 1u); return;
        case O::LoadAttribute:
            for (std::uint32_t k = 0; k < w; ++k) std::memcpy(out + k * kLanes, b.state[b.component_base[op.imm] + k] + b.first_slot, n * sizeof(W));
            return;
        case O::StoreAttribute:
            for (std::uint32_t k = 0; k < a[0].w; ++k) {
                W* dst = b.state[b.component_base[op.imm] + k] + b.first_slot;
                const W* src = a[0].comp(k);
                for (std::uint32_t l = 0; l < n; ++l) if (b.active[l] != 0) dst[l] = src[l];
            }
            return;
        case O::LoadSource:
            for (std::uint32_t k = 0; k < w; ++k)
                for (std::uint32_t l = 0; l < n; ++l) {
                    const std::size_t at = static_cast<std::size_t>(b.source_record[l]) * b.source_words + (op.imm < b.source_offset.size() ? b.source_offset[op.imm] : 0u) + k;
                    out[k * kLanes + l] = at < b.source.size() ? b.source[at] : 0u;
                }
            return;
        case O::LoadAlive: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.alive[l] != 0 ? 1u : 0u; return;
        case O::Kill: for (std::uint32_t l = 0; l < n; ++l) if (a[0].b(l)) b.alive[l] = 0; return;
        case O::Cull: for (std::uint32_t l = 0; l < n; ++l) if (a[0].b(l)) b.visible[l] = 0; return;
        case O::DeltaTime: fill(0, U(f.dt)); return;
        case O::TotalTime: fill(0, U(f.total_time)); return;
        case O::ParticleTotalTime: for (std::uint32_t l = 0; l < n; ++l) put(0, l, b.initialize ? f.total_time - f.dt + b.spawn_time[l] : f.total_time); return;
        case O::SystemSeed: fill(0, f.system_seed); return;
        case O::ParticleId: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.serial[l]; return;
        case O::ParticleSeed: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.seed[l]; return;
        case O::SpawnIndex: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.spawn_index[l]; return;
        case O::SpawnCount: for (std::uint32_t l = 0; l < n; ++l) out[l] = U(b.spawn_count[l]); return;
        case O::SpawnTime: for (std::uint32_t l = 0; l < n; ++l) out[l] = U(b.spawn_time[l]); return;
        case O::StripIndex: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.strip[l]; return;
        case O::IndexInStrip: for (std::uint32_t l = 0; l < n; ++l) out[l] = b.strip_index[l]; return;
        case O::LocalToWorld: for (std::uint32_t k = 0; k < 16u && k < w; ++k) fill(k, U(f.local_to_world[k])); return;
        case O::WorldToLocal: for (std::uint32_t k = 0; k < 16u && k < w; ++k) fill(k, U(f.world_to_local[k])); return;
        case O::GustRow: {
            const float exposure[4] = {f.wind_exposure, 0, 0, 0};
            static_assert(offsetof(weather::GustRows, back) == (kGustRowCount - 1) * 16);
            for (std::uint32_t k = 0; k < 4u && k < w; ++k) {
                std::uint32_t word = 0;
                if (op.imm + 1 < kGustRowCount) std::memcpy(&word, reinterpret_cast<const unsigned char*>(&f.wind) + op.imm * 16 + k * 4, sizeof word);
                else word = U(exposure[k]);
                fill(k, word);
            }
            return;
        }
        case O::SceneWind:
            for (std::uint32_t l = 0; l < n; ++l) {
                const float share = weather::gust_share(f.wind, a[0].f(0, l), a[0].f(2, l), f.wind_exposure);
                const float speed = f.wind.wind[2] * (1.0f + f.wind.wind[3] * (2.0f * share - 1.0f));
                put(0, l, f.wind.wind[0] * speed); put(1, l, 0.0f); put(2, l, f.wind.wind[1] * speed); put(3, l, share);
            }
            return;
        case O::ViewMatrix: for (std::uint32_t k = 0; k < 16u && k < w; ++k) fill(k, U(f.view[k])); return;
        case O::Camera: {
            static constexpr std::array<std::uint32_t, 9> kAt = {0, 3, 6, 9, 12, 13, 14, 15, 16};
            const std::uint32_t at = op.imm < kAt.size() ? kAt[op.imm] : 0u;
            for (std::uint32_t k = 0; k < w; ++k) fill(k, U(at + k < kCameraFloats ? f.camera[at + k] : 0.0f));
            return;
        }
        case O::Add: if (fl) map2([](float x, float y) { return x + y; }); else imap([](W x, W y, W) { return x + y; }); return;
        case O::Sub: if (fl) map2([](float x, float y) { return x - y; }); else imap([](W x, W y, W) { return x - y; }); return;
        case O::Mul: if (fl) map2([](float x, float y) { return x * y; }); else imap([](W x, W y, W) { return x * y; }); return;
        case O::Div:
            if (fl) map2([](float x, float y) { return x / y; });
            else imap([&](W x, W y, W) { return sgn ? static_cast<W>(idiv(si(x), si(y))) : (y == 0u ? 0u : x / y); });
            return;
        case O::Mod:
            if (fl) map2(fmod_rule);
            else imap([&](W x, W y, W) { return sgn ? static_cast<W>(imod(si(x), si(y))) : (y == 0u ? 0u : x % y); });
            return;
        case O::Neg: if (fl) map1([](float x) { return -x; }); else imap([](W x, W, W) { return 0u - x; }); return;
        case O::Min: if (fl) map2([](float x, float y) { return x < y ? x : y; }); else imap([&](W x, W y, W) { return sgn ? (si(x) < si(y) ? x : y) : std::min(x, y); }); return;
        case O::Max: if (fl) map2([](float x, float y) { return x > y ? x : y; }); else imap([&](W x, W y, W) { return sgn ? (si(x) > si(y) ? x : y) : std::max(x, y); }); return;
        case O::Clamp:
            if (fl) map3([](float x, float lo, float hi) { const float m = x > lo ? x : lo; return m < hi ? m : hi; });
            else imap([&](W x, W lo, W hi) { if (sgn) { const std::int32_t m = std::max(si(x), si(lo)); return static_cast<W>(std::min(m, si(hi))); } return std::min(std::max(x, lo), hi); });
            return;
        case O::Abs: if (fl) map1([](float x) { return std::fabs(x); }); else imap([&](W x, W, W) { return sgn && si(x) < 0 ? 0u - x : x; }); return;
        case O::Sign: if (fl) map1(sign_rule); else imap([&](W x, W, W) { return sgn ? static_cast<W>(si(x) > 0 ? 1 : si(x) < 0 ? -1 : 0) : (x > 0u ? 1u : 0u); }); return;
        case O::Rcp: if (fl) map1([](float x) { return 1.0f / x; }); else via_float([](float x, float, float) { return 1.0f / x; }); return;
        case O::Pow: if (fl) map2(pow_rule); else via_float([](float x, float y, float) { return pow_rule(x, y); }); return;
        case O::Sqrt: if (fl) map1([](float x) { return std::sqrt(x); }); else via_float([](float x, float, float) { return std::sqrt(x); }); return;
        case O::Exp: if (fl) map1([](float x) { return std::exp(x); }); else via_float([](float x, float, float) { return std::exp(x); }); return;
        case O::Exp2: if (fl) map1([](float x) { return std::exp2(x); }); else via_float([](float x, float, float) { return std::exp2(x); }); return;
        case O::Log: if (fl) map1([](float x) { return std::log(x); }); else via_float([](float x, float, float) { return std::log(x); }); return;
        case O::Log2: if (fl) map1([](float x) { return std::log2(x); }); else via_float([](float x, float, float) { return std::log2(x); }); return;
        case O::Log10: if (fl) map1([](float x) { return std::log10(x); }); else via_float([](float x, float, float) { return std::log10(x); }); return;
        case O::Saturate: if (fl) map1(sat); else via_float([](float x, float, float) { return sat(x); }); return;
        case O::Floor: if (fl) map1([](float x) { return std::floor(x); }); else via_float([](float x, float, float) { return std::floor(x); }); return;
        case O::Ceil: if (fl) map1([](float x) { return std::ceil(x); }); else via_float([](float x, float, float) { return std::ceil(x); }); return;
        case O::Round: if (fl) map1(round_even); else via_float([](float x, float, float) { return round_even(x); }); return;
        case O::Frac: if (fl) map1([](float x) { return x - std::floor(x); }); else via_float([](float x, float, float) { return x - std::floor(x); }); return;
        case O::Lerp: if (fl) map3([](float x, float y, float t) { return x + (y - x) * t; }); else via_float([](float x, float y, float t) { return x + (y - x) * t; }); return;
        case O::Smoothstep: if (fl) map3(smooth_rule); else via_float(smooth_rule); return;
        case O::Sin: if (fl) map1([](float x) { return std::sin(x); }); else via_float([](float x, float, float) { return std::sin(x); }); return;
        case O::Cos: if (fl) map1([](float x) { return std::cos(x); }); else via_float([](float x, float, float) { return std::cos(x); }); return;
        case O::Tan: if (fl) map1([](float x) { return std::tan(x); }); else via_float([](float x, float, float) { return std::tan(x); }); return;
        case O::Asin: if (fl) map1([](float x) { return asin_rule(x); }); else via_float([](float x, float, float) { return asin_rule(x); }); return;
        case O::Acos: if (fl) map1([](float x) { return acos_rule(x); }); else via_float([](float x, float, float) { return acos_rule(x); }); return;
        case O::Atan: if (fl) map1(atan_rule); else via_float([](float x, float, float) { return atan_rule(x); }); return;
        case O::Atan2: if (fl) map2(atan2_rule); else via_float([](float y, float x, float) { return atan2_rule(y, x); }); return;
        case O::CmpEq: case O::CmpNe: case O::CmpLt: case O::CmpLe: case O::CmpGt: case O::CmpGe: {
            const bool as_float = a[0].base == Base::Float || a[1].base == Base::Float;
            const bool as_int = !as_float && a[0].base == Base::Int;
            for (std::uint32_t l = 0; l < n; ++l) {
                int cmp = 0;
                bool unordered = false;
                if (as_float) { const float x = a[0].f(0, l), y = a[1].f(0, l); unordered = x != x || y != y; cmp = x < y ? -1 : x > y ? 1 : 0; }
                else if (as_int) { const std::int32_t x = si(a[0].comp(0)[l]), y = si(a[1].comp(0)[l]); cmp = x < y ? -1 : x > y ? 1 : 0; }
                else { const W x = a[0].u(0, l), y = a[1].u(0, l); cmp = x < y ? -1 : x > y ? 1 : 0; }
                bool r = false;
                switch (op.code) {
                    case O::CmpEq: r = !unordered && cmp == 0; break;
                    case O::CmpNe: r = unordered || cmp != 0; break;
                    case O::CmpLt: r = !unordered && cmp < 0; break;
                    case O::CmpLe: r = !unordered && cmp <= 0; break;
                    case O::CmpGt: r = !unordered && cmp > 0; break;
                    default: r = !unordered && cmp >= 0; break;
                }
                out[l] = r ? 1u : 0u;
            }
            return;
        }
        case O::And: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].b(l) && a[1].b(l) ? 1u : 0u; return;
        case O::Or: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].b(l) || a[1].b(l) ? 1u : 0u; return;
        case O::Xor: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].b(l) != a[1].b(l) ? 1u : 0u; return;
        case O::Not: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].b(l) ? 0u : 1u; return;
        case O::Select:
            for (std::uint32_t c = 0; c < w; ++c)
                for (std::uint32_t l = 0; l < n; ++l) {
                    const Arg& src = a[0].b(l) ? a[1] : a[2];
                    out[c * kLanes + l] = convert_word(src.base, base, src.comp(c)[l]);
                }
            return;
        case O::BitAnd: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].u(0, l) & a[1].u(0, l); return;
        case O::BitOr: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].u(0, l) | a[1].u(0, l); return;
        case O::BitXor: for (std::uint32_t l = 0; l < n; ++l) out[l] = a[0].u(0, l) ^ a[1].u(0, l); return;
        case O::BitNot: for (std::uint32_t l = 0; l < n; ++l) out[l] = ~a[0].u(0, l); return;
        case O::Shl: for (std::uint32_t l = 0; l < n; ++l) { const W s2 = a[1].u(0, l); out[l] = s2 < 32u ? a[0].u(0, l) << s2 : 0u; } return;
        case O::Shr: for (std::uint32_t l = 0; l < n; ++l) { const W s2 = a[1].u(0, l); out[l] = s2 < 32u ? a[0].u(0, l) >> s2 : 0u; } return;
        case O::Convert:
            for (std::uint32_t c = 0; c < w; ++c)
                for (std::uint32_t l = 0; l < n; ++l) {
                    W v;
                    if (a[0].w == 1u) v = convert_word(a[0].base, base, a[0].p[l]);
                    else if (c < a[0].w) v = convert_word(a[0].base, base, a[0].p[c * kLanes + l]);
                    else v = from_double(base, op.imm == 1u && c == w - 1u ? 1.0 : 0.0);
                    out[c * kLanes + l] = v;
                }
            return;
        case O::Slice:
            for (std::uint32_t c = 0; c < w; ++c) std::memcpy(out + c * kLanes, a[0].p + std::min(op.imm + c, a[0].w - 1u) * kLanes, n * sizeof(W));
            return;
        case O::Insert:
            for (std::uint32_t c = 0; c < w; ++c) {
                if (c >= op.imm && c < op.imm + op.imm2) {
                    const std::uint32_t k = c - op.imm;
                    for (std::uint32_t l = 0; l < n; ++l) out[c * kLanes + l] = convert_word(a[1].base, base, a[1].comp(k)[l]);
                } else if (c < a[0].w) std::memcpy(out + c * kLanes, a[0].p + c * kLanes, n * sizeof(W));
                else fill(c, 0u);
            }
            return;
        case O::Construct: {
            std::uint32_t c = 0;
            for (std::size_t k = 0; k < op.args.size() && c < w; ++k)
                for (std::uint32_t j = 0; j < a[k].w && c < w; ++j, ++c)
                    for (std::uint32_t l = 0; l < n; ++l) out[c * kLanes + l] = convert_word(a[k].base, base, a[k].p[j * kLanes + l]);
            for (; c < w; ++c) fill(c, 0u);
            return;
        }
        case O::Swizzle:
            for (std::uint32_t c = 0; c < w; ++c) std::memcpy(out + c * kLanes, a[0].p + std::min((op.imm >> (2u * c)) & 3u, a[0].w - 1u) * kLanes, n * sizeof(W));
            return;
        case O::Dot:
            for (std::uint32_t l = 0; l < n; ++l) {
                float sum = 0.0f;
                for (std::uint32_t c = 0; c < a[0].w; ++c) sum += a[0].f(c, l) * a[1].f(c, l);
                put(0, l, sum);
            }
            return;
        case O::Cross: for (std::uint32_t l = 0; l < n; ++l) { const V3 r = cross3(a[0].v(l), a[1].v(l)); put(0, l, r.x); put(1, l, r.y); put(2, l, r.z); } return;
        case O::Length: case O::Distance: case O::Normalize:
            for (std::uint32_t l = 0; l < n; ++l) {
                float sum = 0.0f;
                for (std::uint32_t c = 0; c < a[0].w; ++c) { const float d = op.code == O::Distance ? a[0].f(c, l) - a[1].f(c, l) : a[0].f(c, l); sum += d * d; }
                const float len = std::sqrt(sum);
                if (op.code != O::Normalize) { put(0, l, len); continue; }
                for (std::uint32_t c = 0; c < w; ++c) put(c, l, len > 0.0f ? a[0].f(c, l) / len : a[0].f(c, l));
            }
            return;
        case O::Rotate2D:
            for (std::uint32_t l = 0; l < n; ++l) {
                const float dx = a[0].f(0, l) - a[1].f(0, l), dy = a[0].f(1, l) - a[1].f(1, l), ang = a[2].f(0, l);
                const float c = std::cos(ang), s2 = std::sin(ang);
                put(0, l, dx * c - dy * s2 + a[1].f(0, l));
                put(1, l, dx * s2 + dy * c + a[1].f(1, l));
            }
            return;
        case O::Rotate3D:
            for (std::uint32_t l = 0; l < n; ++l) {
                const V3 center = a[1].v(l), axis = nz3(a[2].v(l)), v = a[0].v(l) - center;
                const float ang = a[3].f(0, l), c = std::cos(ang), s2 = std::sin(ang);
                const V3 r = v * c + cross3(axis, v) * s2 + axis * (dot3(axis, v) * (1.0f - c));
                const V3 p = r + center;
                put(0, l, p.x); put(1, l, p.y); put(2, l, p.z);
            }
            return;
        case O::LookAt:
            for (std::uint32_t l = 0; l < n; ++l) {
                const V3 from = a[0].v(l), z = nz3(a[1].v(l) - from), x = across3(a[2].v(l), z, V3{1, 0, 0}), y = cross3(z, x);
                const float m[16] = {x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, from.x, from.y, from.z, 1};
                for (std::uint32_t c = 0; c < 16u; ++c) put(c, l, m[c]);
            }
            return;
        case O::TransformPosition: case O::TransformDirection: case O::TransformVector:
            for (std::uint32_t l = 0; l < n; ++l) {
                float m[16];
                a[0].gather(l, m, 16);
                const V3 v = a[1].v(l);
                V3 r{m[0] * v.x + m[4] * v.y + m[8] * v.z, m[1] * v.x + m[5] * v.y + m[9] * v.z, m[2] * v.x + m[6] * v.y + m[10] * v.z};
                if (op.code == O::TransformPosition) r = r + V3{m[12], m[13], m[14]};
                if (op.code == O::TransformDirection) r = nz3(r);
                put(0, l, r.x); put(1, l, r.y); put(2, l, r.z);
            }
            return;
        case O::Random: for (std::uint32_t l = 0; l < n; ++l) put(0, l, random01w(a[0].u(0, l), op.imm)); return;
        case O::RandomDirection:
            for (std::uint32_t l = 0; l < n; ++l) {
                const float z = a[0].f(0, l) * 2.0f - 1.0f, ang = a[1].f(0, l) * 2.0f * kPi, r = std::sqrt(std::max(0.0f, 1.0f - z * z));
                put(0, l, r * std::cos(ang)); put(1, l, r * std::sin(ang)); put(2, l, z);
            }
            return;
        case O::Noise: case O::CurlNoise: case O::FieldNoise:
            for (std::uint32_t l = 0; l < n; ++l) {
                const bool field = op.code == O::FieldNoise;
                const std::size_t at = field ? 2 : 1;
                const std::int32_t octaves = static_cast<std::int32_t>(convert_word(a[at + 1].base, Base::Int, a[at + 1].comp(0)[l]));
                float r[4];
                if (op.code == O::Noise) noise(a[0].v(l), a[1].f(0, l), octaves, a[3].f(0, l), a[4].f(0, l), op.imm, r);
                else if (op.code == O::CurlNoise) curl_noise(a[0].v(l), a[1].f(0, l), octaves, a[3].f(0, l), a[4].f(0, l), a[5].f(0, l), op.imm, r);
                else {
                    float box[9];
                    a[1].gather(l, box, 9);
                    field_noise(a[0].v(l), box, a[2].f(0, l), octaves, a[4].f(0, l), a[5].f(0, l), op.imm & 15u, r);
                }
                for (std::uint32_t c = 0; c < w && c < 4u; ++c) put(c, l, r[c]);
            }
            return;
        case O::SampleCurve: case O::SampleGradient: {
            const Table& t = f.program->tables[op.imm];
            const float* samples = t.samples.data();
            if (op.imm < f.table_offsets.size() && f.table_offsets[op.imm] + t.samples.size() <= f.tables.size()) samples = f.tables.data() + f.table_offsets[op.imm];
            const std::uint32_t lanes_per = t.gradient ? 4u : 1u;
            for (std::uint32_t l = 0; l < n; ++l) {
                const float x = sat(a[0].f(0, l)) * 31.0f;
                const std::uint32_t k = std::min(static_cast<std::uint32_t>(x), 30u);
                const float fr = x - static_cast<float>(k);
                for (std::uint32_t c = 0; c < w; ++c) {
                    const std::uint32_t cc = std::min(c, lanes_per - 1u);
                    const float lo = samples[k * lanes_per + cc], hi = samples[(k + 1u) * lanes_per + cc];
                    put(c, l, lo + (hi - lo) * fr);
                }
            }
            return;
        }
        case O::SampleMesh: case O::SampleSkinnedMesh: case O::PositionMesh: case O::PositionSkinnedMesh:
            for (std::uint32_t l = 0; l < n; ++l) {
                const ShapeMesh* m = f.mesh != nullptr ? f.mesh(f.mesh_user, a[0].u(0, l)) : nullptr;
                const MeshPoint q = mesh_point(m, a[1].u(0, l), op.imm);
                const float r[12] = {q.pos.x, q.pos.y, q.pos.z, q.normal.x, q.normal.y, q.normal.z, q.color[0], q.color[1], q.color[2], q.color[3], q.uv[0], q.uv[1]};
                for (std::uint32_t c = 0; c < w; ++c) put(c, l, c < 12u ? r[c] : 0.0f);
            }
            return;
        case O::SamplePointCache: case O::PositionPointCache:
            for (std::uint32_t l = 0; l < n; ++l) {
                const ShapeMesh* m = f.mesh != nullptr ? f.mesh(f.mesh_user, a[0].u(0, l)) : nullptr;
                const bool any = m != nullptr && !m->positions.empty();
                const MeshPoint q = any ? mesh_vertex(*m, a[1].u(0, l)) : MeshPoint{};
                const float count = any ? static_cast<float>(m->positions.size()) : 0.0f;
                const float sample[8] = {q.pos.x, q.pos.y, q.pos.z, q.color[0], q.color[1], q.color[2], q.color[3], count};
                const float place[6] = {q.pos.x, q.pos.y, q.pos.z, q.normal.x, q.normal.y, q.normal.z};
                const float* r = op.code == O::SamplePointCache ? sample : place;
                const std::uint32_t k = op.code == O::SamplePointCache ? 8u : 6u;
                for (std::uint32_t c = 0; c < w; ++c) put(c, l, c < k ? r[c] : 0.0f);
            }
            return;
        case O::SampleShape:
            for (std::uint32_t l = 0; l < n; ++l) {
                float shape[9], r[6];
                a[0].gather(l, shape, std::min(a[0].w, 9u));
                for (std::uint32_t c = a[0].w; c < 9u; ++c) shape[c] = 0.0f;
                sample_shape(shape, a[1].f(0, l), a[2].f(0, l), a[3].v(l), op.imm, op.imm2, r);
                for (std::uint32_t c = 0; c < 6u; ++c) put(c, l, r[c]);
            }
            return;
        case O::Sequential:
            for (std::uint32_t l = 0; l < n; ++l) {
                float ports[12] = {};
                W counts[3] = {1, 1, 1};
                const std::size_t vectors = op.imm == 0u ? 2 : op.imm == 1u ? 3 : 4;
                for (std::size_t k = 0; k < vectors && k + 1 < op.args.size(); ++k)
                    for (std::uint32_t c = 0; c < 3u; ++c) ports[k * 3 + c] = a[k + 1].f(c, l);
                if (op.imm == 1u && op.args.size() > 4) ports[9] = a[4].f(0, l);
                const std::size_t first_count = op.imm == 0u ? 3 : op.imm == 1u ? 5 : 5;
                for (std::size_t k = 0; k < (op.imm == 2u ? 3u : 1u) && first_count + k < op.args.size(); ++k) counts[k] = a[first_count + k].u(0, l);
                float r[6];
                sequential(a[0].u(0, l), ports, counts, op.imm, op.imm2, r);
                for (std::uint32_t c = 0; c < 6u; ++c) put(c, l, r[c]);
            }
            return;
        case O::Collide:
            for (std::uint32_t l = 0; l < n; ++l) {
                float shape[9] = {}, prm[4], r[10];
                a[2].gather(l, shape, std::min(a[2].w, 9u));
                a[3].gather(l, prm, 4);
                collide(a[0].v(l), a[1].v(l), shape, prm, a[4].f(0, l), op.imm, op.imm2, f, b.world_space, r);
                for (std::uint32_t c = 0; c < 10u; ++c) put(c, l, r[c]);
            }
            return;
        case O::Inside:
            for (std::uint32_t l = 0; l < n; ++l) {
                float shape[6] = {};
                a[0].gather(l, shape, std::min(a[0].w, 6u));
                out[l] = inside(shape, a[1].v(l), op.imm) ? 1u : 0u;
            }
            return;
        case O::Conform:
            for (std::uint32_t l = 0; l < n; ++l) {
                float sphere[4] = {}, prm[4];
                a[2].gather(l, sphere, std::min(a[2].w, 4u));
                a[3].gather(l, prm, 4);
                const V3 v = op.imm == 0u ? conform_sphere(a[0].v(l), a[1].v(l), sphere, prm, a[4].f(0, l)) : a[1].v(l);
                put(0, l, v.x); put(1, l, v.y); put(2, l, v.z);
            }
            return;
        case O::Orient:
            for (std::uint32_t l = 0; l < n; ++l) {
                float r[9];
                orient(a[0].v(l), a[2].v(l), a[3].v(l), a[4].v(l), op.imm, op.imm2, r);
                for (std::uint32_t c = 0; c < 9u; ++c) put(c, l, r[c]);
            }
            return;
        case O::CameraFade:
            for (std::uint32_t l = 0; l < n; ++l) put(0, l, camera_fade(a[0].v(l), a[1].v(l), a[2].f(0, l), a[2].f(1, l)));
            return;
        case O::TriggerEvent:
            if (b.events == nullptr || b.event_words == nullptr) return;
            for (std::uint32_t l = 0; l < n; ++l) {
                if (b.active[l] == 0 || !a[1].b(l)) continue;
                const W count = a[0].u(0, l);
                if (count == 0u) continue;
                const auto first = static_cast<std::uint32_t>(b.event_words->size());
                for (std::size_t k = 2; k < op.args.size(); ++k)
                    for (std::uint32_t c = 0; c < a[k].w; ++c) b.event_words->push_back(a[k].comp(c)[l]);
                b.events->push_back(ExecBatch::Event{op.imm, l, count, first});
            }
            return;
        case O::WriteRecord:
            if (b.records == nullptr) return;
            for (std::uint32_t l = 0; l < n; ++l) {
                RecordInputs in;
                for (int c = 0; c < 3; ++c) {
                    const auto cu = static_cast<std::uint32_t>(c);
                    in.position[cu] = a[0].f(cu, l); in.color[cu] = a[1].f(cu, l); in.scale[cu] = a[4].f(cu, l); in.angle[cu] = a[5].f(cu, l); in.velocity[cu] = a[6].f(cu, l);
                    in.pivot[cu] = a[8].f(cu, l); in.axis_x[cu] = a[9].f(cu, l); in.axis_y[cu] = a[10].f(cu, l); in.axis_z[cu] = a[11].f(cu, l);
                }
                in.alpha = a[2].f(0, l);
                in.size = a[3].f(0, l);
                in.tex_index = a[7].f(0, l);
                in.visible = a[12].b(l) && b.visible[l] != 0 && b.alive[l] != 0;
                in.world = op.imm == 1u;
                in.axes = b.axes;
                b.visible[l] = in.visible ? 1 : 0;
                const auto rec = record_of(in, f.local_to_world);
                std::memcpy(b.records + static_cast<std::size_t>(l) * kRecordFloats, rec.data(), sizeof rec);
            }
            return;
        case O::SampleTexture2D: case O::SampleTexture3D: case O::SampleCubemap: case O::SampleMap: case O::SampleSdf:
        case O::SampleSceneDepth: case O::SampleSceneColor: case O::SampleVectorField: case O::PositionSdf: case O::PositionDepth:
            for (std::uint32_t c = 0; c < w; ++c) fill(c, 0u);
            return;
    }
}

weather::GustRows scene_wind_rows() noexcept {
    const renderer::SceneWind& air = renderer::kDefaultSceneWind;
    weather::GustRows rows;
    rows.wind[0] = air.velocity[0] / air.speed; rows.wind[1] = air.velocity[2] / air.speed; rows.wind[2] = air.speed;
    return rows;
}

void run_uniform(const ExecFrame& f, const ExecSection& s, ExecBatch& b) {
    for (const std::uint32_t i : s.uniform_ops) execute(f, s, i, b);
}
void run_lanes(const ExecFrame& f, const ExecSection& s, ExecBatch& b) {
    for (const std::uint32_t i : s.lane_ops) execute(f, s, i, b);
}

W pack_pivot(const std::array<float, 3>& offset) noexcept {
    const auto q = [](float v, float scale, float lo, float hi) { return std::isfinite(v) ? static_cast<std::int32_t>(std::clamp(std::floor(v * scale + 0.5f), lo, hi)) : 0; };
    const auto x = static_cast<W>(q(offset[0], 256.0f, -1024.0f, 1023.0f)), y = static_cast<W>(q(offset[1], 256.0f, -1024.0f, 1023.0f)), z = static_cast<W>(q(offset[2], 128.0f, -512.0f, 511.0f));
    return (x & 0x7FFu) | ((y & 0x7FFu) << 11) | ((z & 0x3FFu) << 22);
}
std::array<float, 3> unpack_pivot(W w) noexcept {
    return {static_cast<float>(static_cast<std::int32_t>(w << 21) >> 21) / 256.0f, static_cast<float>(static_cast<std::int32_t>(w << 10) >> 21) / 256.0f, static_cast<float>(static_cast<std::int32_t>(w) >> 22) / 128.0f};
}

std::array<float, kRecordFloats> record_of(const RecordInputs& in, const std::array<float, 16>& m) noexcept {
    const auto point = [&](V3 p) { return V3{m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12], m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13], m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14]}; };
    const auto vector = [&](V3 v) { return V3{m[0] * v.x + m[4] * v.y + m[8] * v.z, m[1] * v.x + m[5] * v.y + m[9] * v.z, m[2] * v.x + m[6] * v.y + m[10] * v.z}; };
    const V3 p = v3(in.position.data()), v = v3(in.velocity.data());
    const V3 wp = in.world ? p : point(p), wv = in.world ? v : vector(v);
    V3 rot{in.angle[0] * kDeg, in.angle[1] * kDeg, in.angle[2] * kDeg};
    if (in.axes) {
        // the angle turns the quad within its axes: the axes' frame after the rotation
        const auto axis = [&](const std::array<float, 3>& x) { return in.world ? v3(x.data()) : nz3(vector(v3(x.data()))); };
        const V3 ax = axis(in.axis_x), ay = axis(in.axis_y), az = axis(in.axis_z), ang = v3(in.angle.data());
        V3 ex, ey, ez;
        euler_axes(ang, ex, ey, ez);
        rot = axes_euler(ax * ex.x + ay * ex.y + az * ex.z, ax * ey.x + ay * ey.y + az * ey.z, ax * ez.x + ay * ez.y + az * ez.z);
    }
    const W color = quantise(in.color[0]) | (quantise(in.color[1]) << 8) | (quantise(in.color[2]) << 16) | (quantise(in.alpha) << 24);
    return {wp.x, wp.y, wp.z, rot.z, in.scale[0] * in.size, in.scale[1] * in.size, in.scale[2] * in.size, F(color), wv.x, wv.y, wv.z, in.tex_index, rot.x, rot.y, F(in.visible ? kRecordAlive : 0u), F(pack_pivot({-in.pivot[0], -in.pivot[1], -in.pivot[2]}))};
}

}  // namespace jage::vfx::graph
