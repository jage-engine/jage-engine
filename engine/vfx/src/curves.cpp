#include "jage/vfx/curves.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#if defined(__clang__)
// clang-cl's immintrin.h leaves out what /arch does not enable
#include <smmintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
#else
#include <cpuid.h>
#endif
#define JAGE_VFX_NOISE_AVX2 1
#if defined(__clang__) || defined(__GNUC__)
#define JAGE_AVX2_TARGET __attribute__((target("avx,avx2")))
#define JAGE_AVX2_INLINE __attribute__((target("avx,avx2"), always_inline)) inline
#else
#define JAGE_AVX2_TARGET
#define JAGE_AVX2_INLINE __forceinline
#endif
#endif

namespace jage::vfx {

schema::Vec3 rotate(const schema::Quat& q, const schema::Vec3& v) noexcept {
    const schema::Vec3 u{q.x, q.y, q.z};
    const schema::Vec3 t = cross(u, v) * 2.0f;
    return v + t * q.w + cross(u, t);
}

schema::Quat multiply(const schema::Quat& a, const schema::Quat& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

schema::Quat euler_degrees(const schema::Vec3& e) noexcept {
    constexpr float k = 3.14159265358979f / 360.0f;
    const schema::Quat qx{dsin(e.x * k), 0, 0, dcos(e.x * k)}, qy{0, dsin(e.y * k), 0, dcos(e.y * k)}, qz{0, 0, dsin(e.z * k), dcos(e.z * k)};
    return multiply(qy, multiply(qx, qz));
}

schema::Vec3 scale_of(const scene::Mat4& m) noexcept {
    return {length({m.m[0], m.m[1], m.m[2]}), length({m.m[4], m.m[5], m.m[6]}), length({m.m[8], m.m[9], m.m[10]})};
}

schema::Quat rotation_of(const scene::Mat4& m) noexcept {
    const schema::Vec3 s = scale_of(m);
    const float ix = s.x > 0 ? 1 / s.x : 0, iy = s.y > 0 ? 1 / s.y : 0, iz = s.z > 0 ? 1 / s.z : 0;
    const float r00 = m.m[0] * ix, r10 = m.m[1] * ix, r20 = m.m[2] * ix, r01 = m.m[4] * iy, r11 = m.m[5] * iy, r21 = m.m[6] * iy, r02 = m.m[8] * iz, r12 = m.m[9] * iz, r22 = m.m[10] * iz;
    const float tr = r00 + r11 + r22;
    schema::Quat q;
    if (tr > 0) {
        const float s4 = std::sqrt(tr + 1) * 2;
        q = {(r21 - r12) / s4, (r02 - r20) / s4, (r10 - r01) / s4, s4 / 4};
    } else if (r00 > r11 && r00 > r22) {
        const float s4 = std::sqrt(1 + r00 - r11 - r22) * 2;
        q = {s4 / 4, (r01 + r10) / s4, (r02 + r20) / s4, (r21 - r12) / s4};
    } else if (r11 > r22) {
        const float s4 = std::sqrt(1 + r11 - r00 - r22) * 2;
        q = {(r01 + r10) / s4, s4 / 4, (r12 + r21) / s4, (r02 - r20) / s4};
    } else {
        const float s4 = std::sqrt(1 + r22 - r00 - r11) * 2;
        q = {(r02 + r20) / s4, (r12 + r21) / s4, s4 / 4, (r10 - r01) / s4};
    }
    return q;
}

schema::Vec3 transform_vector(const scene::Mat4& m, const schema::Vec3& v) noexcept {
    return {m.m[0] * v.x + m.m[4] * v.y + m.m[8] * v.z, m.m[1] * v.x + m.m[5] * v.y + m.m[9] * v.z, m.m[2] * v.x + m.m[6] * v.y + m.m[10] * v.z};
}

float curve_max(const ParticleCurve& c) noexcept {
    switch (c.mode) {
        case ParticleCurveMode::Constant: return std::fabs(c.constant);
        case ParticleCurveMode::TwoConstants: return std::max(std::fabs(c.constant), std::fabs(c.constant_min));
        default: break;
    }
    float m = 0;
    for (int k = 0; k <= 32; ++k) {
        const float t = static_cast<float>(k) / 32.0f;
        m = std::max({m, std::fabs(evaluate(c, t, 0)), std::fabs(evaluate(c, t, 1))});
    }
    return m;
}

bool curve_zero(const ParticleCurve& c) noexcept { return curve_max(c) == 0; }

schema::Color evaluate_keys(const ParticleGradientKeys& g, float t) noexcept {
    schema::Color out{1, 1, 1, 1};
    const std::uint32_t nc = std::min<std::uint32_t>(g.color_count, kGradientKeys), na = std::min<std::uint32_t>(g.alpha_count, kGradientKeys);
    if (nc > 0) {
        if (t <= g.colors[0].time || nc == 1) out = g.colors[0].color;
        else if (t >= g.colors[nc - 1].time) out = g.colors[nc - 1].color;
        else {
            std::uint32_t i = 0;
            while (i + 2 < nc && g.colors[i + 1].time < t) ++i;
            const float span = g.colors[i + 1].time - g.colors[i].time;
            const float f = g.stepped ? 1.0f : (span > 0 ? (t - g.colors[i].time) / span : 1.0f);
            out = lerp(g.colors[i].color, g.colors[i + 1].color, f);
        }
    }
    out.a = 1;
    if (na > 0) {
        if (t <= g.alphas[0].time || na == 1) out.a = g.alphas[0].alpha;
        else if (t >= g.alphas[na - 1].time) out.a = g.alphas[na - 1].alpha;
        else {
            std::uint32_t i = 0;
            while (i + 2 < na && g.alphas[i + 1].time < t) ++i;
            const float span = g.alphas[i + 1].time - g.alphas[i].time;
            const float f = g.stepped ? 1.0f : (span > 0 ? (t - g.alphas[i].time) / span : 1.0f);
            out.a = g.alphas[i].alpha + (g.alphas[i + 1].alpha - g.alphas[i].alpha) * f;
        }
    }
    return out;
}

schema::Color evaluate(const ParticleGradient& g, float t, float r) noexcept {
    switch (g.mode) {
        case ParticleGradientMode::Color: return g.color;
        case ParticleGradientMode::TwoColors: return lerp(g.color_min, g.color, r);
        case ParticleGradientMode::Gradient: return evaluate_keys(g.gradient, t);
        case ParticleGradientMode::TwoGradients: return lerp(evaluate_keys(g.gradient_min, t), evaluate_keys(g.gradient, t), r);
        case ParticleGradientMode::RandomColor: return evaluate_keys(g.gradient, r);
    }
    return g.color;
}

ParticleCurve constant(float v) noexcept { ParticleCurve c; c.mode = ParticleCurveMode::Constant; c.constant = v; return c; }
ParticleCurve between(float lo, float hi) noexcept { ParticleCurve c; c.mode = ParticleCurveMode::TwoConstants; c.constant_min = lo; c.constant = hi; return c; }
ParticleCurve curve(std::initializer_list<CurveKey> keys, float multiplier) noexcept {
    ParticleCurve c;
    c.mode = ParticleCurveMode::Curve;
    c.multiplier = multiplier;
    for (const CurveKey& k : keys) if (c.count < kCurveKeys) c.keys[c.count++] = k;
    return c;
}
ParticleCurve linear(float from, float to) noexcept { return curve({CurveKey{0, from, to - from, to - from}, CurveKey{1, to, to - from, to - from}}); }
ParticleGradient solid(const schema::Color& c) noexcept { ParticleGradient g; g.mode = ParticleGradientMode::Color; g.color = c; return g; }
ParticleGradient gradient(std::initializer_list<ColorKey> colors, std::initializer_list<ParticleAlphaKey> alphas) noexcept {
    ParticleGradient g;
    g.mode = ParticleGradientMode::Gradient;
    for (const ColorKey& k : colors) if (g.gradient.color_count < kGradientKeys) g.gradient.colors[g.gradient.color_count++] = k;
    for (const ParticleAlphaKey& k : alphas) if (g.gradient.alpha_count < kGradientKeys) g.gradient.alphas[g.gradient.alpha_count++] = k;
    return g;
}

namespace {
// hash32(a, b) as a ^ the hash of b: the corners of a cell share their b halves and their x and y prefixes
inline std::uint32_t mix_in(std::uint32_t a, std::uint32_t hashed_b) noexcept { return hash32(a ^ hashed_b); }
inline std::uint32_t hashed(std::uint32_t b) noexcept { return hash32(b + 0x9e3779b9u); }
inline float lattice_value(std::uint32_t h) noexcept { return static_cast<float>(h >> 8) * (2.0f / 16777216.0f) - 1.0f; }
inline float smooth(float t) noexcept { return t * t * (3 - 2 * t); }
struct Axis {
    std::uint32_t h[2];  // the hashed lattice index of the cell and of the next one
    float t;             // the smoothed fraction in the cell
};
inline Axis axis_of(float v) noexcept {
    const float f = std::floor(v);
    const auto i = static_cast<std::uint32_t>(lattice_index(static_cast<double>(f)));
    return Axis{{hashed(i), hashed(i + 1)}, smooth(v - f)};
}
inline Axis scrolled_axis(float z, std::int32_t cells_z, float scroll_z) noexcept {
    const float fz = std::floor(z);
    float rz = (z - fz) + scroll_z;  // both in [0, 1): the scroll adds to the cell's fraction, not to z
    std::uint32_t carry = 0;
    if (rz >= 1.0f) { rz -= 1.0f; carry = 1; }
    const std::uint32_t i = static_cast<std::uint32_t>(lattice_index(static_cast<double>(fz))) + static_cast<std::uint32_t>(cells_z) + carry;
    return Axis{{hashed(i), hashed(i + 1)}, smooth(std::isfinite(rz) ? rz : 0.0f)};
}
inline float noise_of(const Axis& x, const Axis& y, const Axis& z, std::uint32_t seed) noexcept {
    const std::uint32_t a_x = mix_in(seed, x.h[0]), b_x = mix_in(seed, x.h[1]);
    float c[2][2];
    for (int j = 0; j < 2; ++j) {
        const std::uint32_t a_y = mix_in(a_x, y.h[j]), b_y = mix_in(b_x, y.h[j]);
        for (int k = 0; k < 2; ++k) {
            const float a = lattice_value(mix_in(a_y, z.h[k])), b = lattice_value(mix_in(b_y, z.h[k]));
            c[j][k] = a + (b - a) * x.t;
        }
    }
    const float y0 = c[0][0] + (c[1][0] - c[0][0]) * y.t, y1 = c[0][1] + (c[1][1] - c[0][1]) * y.t;
    return y0 + (y1 - y0) * z.t;
}
}  // namespace

std::int32_t lattice_index(double floored) noexcept {
    if (!std::isfinite(floored)) return 0;
    if (floored >= -2147483648.0 && floored < 2147483648.0) return static_cast<std::int32_t>(floored);  // the same value without the fmod
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::int64_t>(std::fmod(floored, 4294967296.0))));
}

float noise3(float x, float y, float z, std::uint32_t seed) noexcept { return noise3(x, y, z, 0, 0.0f, seed); }

float noise3(float x, float y, float z, std::int32_t cells_z, float scroll_z, std::uint32_t seed) noexcept {
    return noise_of(axis_of(x), axis_of(y), scrolled_axis(z, cells_z, scroll_z), seed);
}

schema::Vec3 noise3_channels(float x, float y, float z, std::int32_t cells_z, float scroll_z, std::uint32_t seed) noexcept {
    const Axis ax = axis_of(x), ay = axis_of(y), az = scrolled_axis(z, cells_z, scroll_z);
    return {noise_of(ax, ay, az, seed ^ 0x1u), noise_of(axis_of(x + 31.4f), ay, az, seed ^ 0x2u), noise_of(ax, axis_of(y + 17.3f), az, seed ^ 0x3u)};
}

namespace {
#if defined(JAGE_VFX_NOISE_AVX2)
bool cpu_has_avx2() noexcept {
    unsigned r1[4] = {}, r7[4] = {};
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuidex(r, 1, 0);
    for (int i = 0; i < 4; ++i) r1[i] = static_cast<unsigned>(r[i]);
    __cpuidex(r, 7, 0);
    for (int i = 0; i < 4; ++i) r7[i] = static_cast<unsigned>(r[i]);
#else
    if (__get_cpuid_max(0, nullptr) < 7) return false;
    __get_cpuid(1, &r1[0], &r1[1], &r1[2], &r1[3]);
    __get_cpuid_count(7, 0, &r7[0], &r7[1], &r7[2], &r7[3]);
#endif
    const bool osxsave = ((r1[2] >> 27) & 1u) != 0, avx = ((r1[2] >> 28) & 1u) != 0, avx2 = ((r7[1] >> 5) & 1u) != 0;
    if (!osxsave || !avx || !avx2) return false;
    std::uint32_t lo = 0, hi = 0;
#if defined(_MSC_VER) && !defined(__clang__)
    const unsigned long long xcr0 = _xgetbv(0);
    lo = static_cast<std::uint32_t>(xcr0);
#else
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
#endif
    (void)hi;
    return (lo & 6u) == 6u;  // the OS saves the XMM and YMM registers
}

JAGE_AVX2_INLINE __m256i hash8(__m256i x) noexcept {
    x = _mm256_xor_si256(x, _mm256_srli_epi32(x, 16));
    x = _mm256_mullo_epi32(x, _mm256_set1_epi32(static_cast<int>(0x7feb352du)));
    x = _mm256_xor_si256(x, _mm256_srli_epi32(x, 15));
    x = _mm256_mullo_epi32(x, _mm256_set1_epi32(static_cast<int>(0x846ca68bu)));
    return _mm256_xor_si256(x, _mm256_srli_epi32(x, 16));
}
JAGE_AVX2_INLINE __m256i hashed8(__m256i i) noexcept { return hash8(_mm256_add_epi32(i, _mm256_set1_epi32(static_cast<int>(0x9e3779b9u)))); }
JAGE_AVX2_INLINE __m256 value8(__m256i h) noexcept {
    return _mm256_sub_ps(_mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(h, 8)), _mm256_set1_ps(2.0f / 16777216.0f)), _mm256_set1_ps(1.0f));
}
JAGE_AVX2_INLINE __m256 smooth8(__m256 t) noexcept {
    return _mm256_mul_ps(_mm256_mul_ps(t, t), _mm256_sub_ps(_mm256_set1_ps(3.0f), _mm256_mul_ps(_mm256_set1_ps(2.0f), t)));
}
JAGE_AVX2_INLINE __m256 lerp8(__m256 a, __m256 b, __m256 t) noexcept { return _mm256_add_ps(a, _mm256_mul_ps(_mm256_sub_ps(b, a), t)); }
struct Axis8 {
    __m256i h0, h1;
    __m256 t;
};
// a floored coordinate inside the int32 range: the lattice index is its plain conversion there
JAGE_AVX2_INLINE __m256 in_range8(__m256 f) noexcept {
    return _mm256_and_ps(_mm256_cmp_ps(f, _mm256_set1_ps(-2147483648.0f), _CMP_GE_OQ), _mm256_cmp_ps(f, _mm256_set1_ps(2147483648.0f), _CMP_LT_OQ));
}
JAGE_AVX2_INLINE Axis8 axis8(__m256 v, __m256& ok) noexcept {
    const __m256 f = _mm256_floor_ps(v);
    ok = _mm256_and_ps(ok, in_range8(f));
    const __m256i i = _mm256_cvttps_epi32(f);
    return Axis8{hashed8(i), hashed8(_mm256_add_epi32(i, _mm256_set1_epi32(1))), smooth8(_mm256_sub_ps(v, f))};
}
JAGE_AVX2_INLINE __m256 noise8(const Axis8& x, const Axis8& y, const Axis8& z, __m256i seed) noexcept {
    const __m256i a_x = hash8(_mm256_xor_si256(seed, x.h0)), b_x = hash8(_mm256_xor_si256(seed, x.h1));
    const __m256i hy[2] = {y.h0, y.h1}, hz[2] = {z.h0, z.h1};
    __m256 c[2][2];
    for (int j = 0; j < 2; ++j) {
        const __m256i a_y = hash8(_mm256_xor_si256(a_x, hy[j])), b_y = hash8(_mm256_xor_si256(b_x, hy[j]));
        for (int k = 0; k < 2; ++k) c[j][k] = lerp8(value8(hash8(_mm256_xor_si256(a_y, hz[k]))), value8(hash8(_mm256_xor_si256(b_y, hz[k]))), x.t);
    }
    return lerp8(lerp8(c[0][0], c[1][0], y.t), lerp8(c[0][1], c[1][1], y.t), z.t);
}
// eight points; false (and nothing written) when one of them leaves the range the plain conversion covers
JAGE_AVX2_TARGET bool channels8(const schema::Vec3* p, const std::int32_t* cells_z, const float* scroll_z, std::uint32_t seed, schema::Vec3* out) noexcept {
    alignas(32) float xs[8], ys[8], zs[8];
    for (int l = 0; l < 8; ++l) { xs[l] = p[l].x; ys[l] = p[l].y; zs[l] = p[l].z; }
    const __m256 x = _mm256_load_ps(xs), y = _mm256_load_ps(ys), z = _mm256_load_ps(zs);
    const __m256 scroll = _mm256_loadu_ps(scroll_z);
    const __m256 inf = _mm256_set1_ps(std::numeric_limits<float>::infinity());
    __m256 ok = _mm256_cmp_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.0f), scroll), inf, _CMP_LT_OQ);
    const Axis8 ax = axis8(x, ok), ay = axis8(y, ok), ax2 = axis8(_mm256_add_ps(x, _mm256_set1_ps(31.4f)), ok), ay2 = axis8(_mm256_add_ps(y, _mm256_set1_ps(17.3f)), ok);
    const __m256 fz = _mm256_floor_ps(z);
    ok = _mm256_and_ps(ok, in_range8(fz));
    if (_mm256_movemask_ps(ok) != 0xff) { _mm256_zeroupper(); return false; }
    __m256 rz = _mm256_add_ps(_mm256_sub_ps(z, fz), scroll);
    const __m256 carry = _mm256_cmp_ps(rz, _mm256_set1_ps(1.0f), _CMP_GE_OQ);
    rz = _mm256_sub_ps(rz, _mm256_and_ps(carry, _mm256_set1_ps(1.0f)));
    const __m256i iz = _mm256_sub_epi32(_mm256_add_epi32(_mm256_cvttps_epi32(fz), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cells_z))), _mm256_castps_si256(carry));
    const Axis8 az{hashed8(iz), hashed8(_mm256_add_epi32(iz, _mm256_set1_epi32(1))), smooth8(rz)};
    const __m256 n1 = noise8(ax, ay, az, _mm256_set1_epi32(static_cast<int>(seed ^ 0x1u))), n2 = noise8(ax2, ay, az, _mm256_set1_epi32(static_cast<int>(seed ^ 0x2u))),
                 n3 = noise8(ax, ay2, az, _mm256_set1_epi32(static_cast<int>(seed ^ 0x3u)));
    alignas(32) float o1[8], o2[8], o3[8];
    _mm256_store_ps(o1, n1);
    _mm256_store_ps(o2, n2);
    _mm256_store_ps(o3, n3);
    for (int l = 0; l < 8; ++l) out[l] = schema::Vec3{o1[l], o2[l], o3[l]};
    _mm256_zeroupper();
    return true;
}
#endif

bool detect_avx2() noexcept {
#if defined(JAGE_VFX_NOISE_AVX2)
    return cpu_has_avx2();
#else
    return false;
#endif
}
}  // namespace

bool noise_batch_vectorised() noexcept {
    static const bool v = detect_avx2();
    return v;
}

void noise3_channels(std::span<const schema::Vec3> points, std::span<const std::int32_t> cells_z, std::span<const float> scroll_z, std::uint32_t seed, std::span<schema::Vec3> out) noexcept {
    const std::size_t n = std::min({points.size(), cells_z.size(), scroll_z.size(), out.size()});
    std::size_t i = 0;
#if defined(JAGE_VFX_NOISE_AVX2)
    if (noise_batch_vectorised())
        for (; i + 8 <= n; i += 8)
            if (!channels8(points.data() + i, cells_z.data() + i, scroll_z.data() + i, seed, out.data() + i))
                for (std::size_t k = i; k < i + 8; ++k) out[k] = noise3_channels(points[k].x, points[k].y, points[k].z, cells_z[k], scroll_z[k], seed);
#endif
    for (; i < n; ++i) out[i] = noise3_channels(points[i].x, points[i].y, points[i].z, cells_z[i], scroll_z[i], seed);
}

}  // namespace jage::vfx
