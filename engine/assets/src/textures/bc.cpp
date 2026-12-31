// Block compression codecs, own code: BC1/3/4/5 per S3TC and RGTC, BC7 modes 1/3/5/6/7 encode and 0..7 decode, BC6H mode 11.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "jage/assets/texture.hpp"
#include "jage/core/saturate.hpp"

// No fused multiply-adds: the encoders' least-squares fits round every operation, so bytes match on arm64 and x86-64.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace {

// ---- bit writer / reader for the 128-bit formats -------------------------------------------
struct Bits128 {
    std::uint8_t* b;
    int pos = 0;
    void put(std::uint32_t v, int n) { for (int i = 0; i < n; ++i, ++pos) if ((v >> i) & 1) b[pos >> 3] |= static_cast<std::uint8_t>(1u << (pos & 7)); }
};
struct Read128 {
    const std::uint8_t* b;
    int pos = 0;
    std::uint32_t get(int n) { std::uint32_t v = 0; for (int i = 0; i < n; ++i, ++pos) v |= static_cast<std::uint32_t>((b[pos >> 3] >> (pos & 7)) & 1) << i; return v; }
};

constexpr std::uint8_t kWeights2[4] = {0, 21, 43, 64};
constexpr std::uint8_t kWeights3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr std::uint8_t kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

int interp(int a, int b, int w) { return (a * (64 - w) + b * w + 32) >> 6; }

// ---- BC1 -----------------------------------------------------------------------------------
std::uint16_t pack565(int r, int g, int b) { return static_cast<std::uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }
void unpack565(std::uint16_t c, int* rgb) { rgb[0] = ((c >> 11) & 31) * 255 / 31; rgb[1] = ((c >> 5) & 63) * 255 / 63; rgb[2] = (c & 31) * 255 / 31; }

// PCA endpoints over the block's colours, then refinement by least squares over the assignment.
void fit_line(const float* pts, int n, int dims, float* lo, float* hi) {
    float mean[4] = {}, bmin[4] = {}, bmax[4] = {};
    for (int d = 0; d < dims; ++d) bmin[d] = bmax[d] = pts[d];
    for (int i = 0; i < n; ++i) for (int d = 0; d < dims; ++d) {
        const float v = pts[i * dims + d];
        mean[d] += v;
        bmin[d] = std::min(bmin[d], v);
        bmax[d] = std::max(bmax[d], v);
    }
    for (int d = 0; d < dims; ++d) mean[d] /= static_cast<float>(n);
    float cov[16] = {};
    for (int i = 0; i < n; ++i) for (int a = 0; a < dims; ++a) for (int b = 0; b < dims; ++b) cov[a * 4 + b] += (pts[i * dims + a] - mean[a]) * (pts[i * dims + b] - mean[b]);
    // start power iteration on the extent axis, falling back to the largest-variance channel when orthogonal or weaker
    float ext[4] = {}, ext_sq = 0;
    for (int d = 0; d < dims; ++d) { ext[d] = bmax[d] - bmin[d]; ext_sq += ext[d] * ext[d]; }
    int best_d = 0;
    for (int d = 1; d < dims; ++d) if (cov[d * 4 + d] > cov[best_d * 4 + best_d]) best_d = d;
    float ext_rayleigh = -1.0f;
    if (ext_sq >= 1e-16f) {
        float c_ext = 0;
        for (int a = 0; a < dims; ++a) for (int b = 0; b < dims; ++b) c_ext += ext[a] * cov[a * 4 + b] * ext[b];
        ext_rayleigh = c_ext / ext_sq;
    }
    float dir[4] = {};
    if (ext_rayleigh > cov[best_d * 4 + best_d] && ext_rayleigh >= 1e-8f) {
        const float elen = std::sqrt(ext_sq);
        for (int d = 0; d < dims; ++d) dir[d] = ext[d] / elen;
    } else {
        dir[best_d] = 1.0f;
    }
    for (int it = 0; it < 8; ++it) {
        float nd[4] = {};
        for (int a = 0; a < dims; ++a) for (int b = 0; b < dims; ++b) nd[a] += cov[a * 4 + b] * dir[b];
        float len = 0;
        for (int d = 0; d < dims; ++d) len += nd[d] * nd[d];
        len = std::sqrt(len);
        if (len < 1e-8f) break;
        for (int d = 0; d < dims; ++d) dir[d] = nd[d] / len;
    }
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < n; ++i) {
        float t = 0;
        for (int d = 0; d < dims; ++d) t += (pts[i * dims + d] - mean[d]) * dir[d];
        tmin = std::min(tmin, t);
        tmax = std::max(tmax, t);
    }
    for (int d = 0; d < dims; ++d) { lo[d] = mean[d] + dir[d] * tmin; hi[d] = mean[d] + dir[d] * tmax; }
}

// Given endpoints and the palette weights, assigns indices and re-solves the endpoints.
void refine(const float* pts, int n, int dims, const std::uint8_t* weights, int levels, float* lo, float* hi, std::uint8_t* idx, int iterations) {
    float best_lo[4], best_hi[4], best_total = 1e30f;
    for (int d = 0; d < dims; ++d) { best_lo[d] = lo[d]; best_hi[d] = hi[d]; }
    float pal[16][4];
    for (int it = 0; it <= iterations; ++it) {
        for (int k = 0; k < levels; ++k) {
            const float w = static_cast<float>(weights[k]);
            for (int d = 0; d < dims; ++d) pal[k][d] = lo[d] + (hi[d] - lo[d]) * w / 64.0f;
        }
        float total = 0;
        for (int i = 0; i < n; ++i) {
            float best = 1e30f;
            int bi = 0;
            const float* pt = pts + i * dims;
            for (int k = 0; k < levels; ++k) {
                float e = 0;
                for (int d = 0; d < dims; ++d) { const float diff = pal[k][d] - pt[d]; e += diff * diff; }
                if (e < best) { best = e; bi = k; }
            }
            idx[i] = static_cast<std::uint8_t>(bi);
            total += best;
        }
        if (total < best_total) { best_total = total; for (int d = 0; d < dims; ++d) { best_lo[d] = lo[d]; best_hi[d] = hi[d]; } }
        if (it == iterations) break;
        // least squares: minimise sum |lo*(1-w) + hi*w - p|^2
        float a00 = 0, a01 = 0, a11 = 0, bx[4] = {}, by[4] = {};
        for (int i = 0; i < n; ++i) {
            const float w = static_cast<float>(weights[idx[i]]) / 64.0f, u = 1.0f - w;
            a00 += u * u; a01 += u * w; a11 += w * w;
            for (int d = 0; d < dims; ++d) { bx[d] += u * pts[i * dims + d]; by[d] += w * pts[i * dims + d]; }
        }
        const float det = a00 * a11 - a01 * a01;
        if (std::fabs(det) < 1e-6f) break;
        for (int d = 0; d < dims; ++d) {
            const float l = (a11 * bx[d] - a01 * by[d]) / det, h = (a00 * by[d] - a01 * bx[d]) / det;
            lo[d] = std::clamp(l, 0.0f, 255.0f);
            hi[d] = std::clamp(h, 0.0f, 255.0f);
        }
    }
    for (int d = 0; d < dims; ++d) { lo[d] = best_lo[d]; hi[d] = best_hi[d]; }
}

}  // namespace

void encode_bc1_block(const std::uint8_t* rgba, std::uint8_t* out, int quality) {
    float pts[48];
    for (int i = 0; i < 16; ++i) for (int d = 0; d < 3; ++d) pts[i * 3 + d] = rgba[i * 4 + d];
    float lo[4], hi[4];
    fit_line(pts, 16, 3, lo, hi);
    std::uint8_t idx[16];
    static constexpr std::uint8_t w4[4] = {0, 21, 43, 64};
    refine(pts, 16, 3, w4, 4, lo, hi, idx, quality >= 2 ? 6 : quality == 1 ? 3 : 1);
    std::uint16_t c0 = pack565(static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[0]))), static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[1]))), static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[2]))));
    std::uint16_t c1 = pack565(static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[0]))), static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[1]))), static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[2]))));
    if (c0 == c1) { std::memset(out, 0, 8); out[0] = static_cast<std::uint8_t>(c0); out[1] = static_cast<std::uint8_t>(c0 >> 8); out[2] = out[0]; out[3] = out[1]; return; }
    bool swap = c0 < c1;
    if (swap) std::swap(c0, c1);
    // four-colour mode: palette c0, c1, 2/3 c0 + 1/3 c1, 1/3 c0 + 2/3 c1; pick indices by distance
    int p[4][3];
    unpack565(c0, p[0]); unpack565(c1, p[1]);
    for (int d = 0; d < 3; ++d) { p[2][d] = (2 * p[0][d] + p[1][d]) / 3; p[3][d] = (p[0][d] + 2 * p[1][d]) / 3; }
    std::uint32_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        int be = 1 << 30;
        for (int k = 0; k < 4; ++k) { int e = 0; for (int d = 0; d < 3; ++d) { const int diff = p[k][d] - rgba[i * 4 + d]; e += diff * diff; } if (e < be) { be = e; best = k; } }
        bits |= static_cast<std::uint32_t>(best) << (i * 2);
    }
    out[0] = static_cast<std::uint8_t>(c0); out[1] = static_cast<std::uint8_t>(c0 >> 8); out[2] = static_cast<std::uint8_t>(c1); out[3] = static_cast<std::uint8_t>(c1 >> 8);
    for (int i = 0; i < 4; ++i) out[4 + i] = static_cast<std::uint8_t>(bits >> (i * 8));
}

void decode_bc1_block(const std::uint8_t* in, std::uint8_t* rgba) {
    const std::uint16_t c0 = static_cast<std::uint16_t>(in[0] | in[1] << 8), c1 = static_cast<std::uint16_t>(in[2] | in[3] << 8);
    int p[4][4];
    unpack565(c0, p[0]); unpack565(c1, p[1]);
    p[0][3] = p[1][3] = p[2][3] = 255;
    if (c0 > c1) { for (int d = 0; d < 3; ++d) { p[2][d] = (2 * p[0][d] + p[1][d]) / 3; p[3][d] = (p[0][d] + 2 * p[1][d]) / 3; } p[3][3] = 255; }
    else { for (int d = 0; d < 3; ++d) { p[2][d] = (p[0][d] + p[1][d]) / 2; p[3][d] = 0; } p[3][3] = 0; }
    const std::uint32_t bits = static_cast<std::uint32_t>(in[4]) | static_cast<std::uint32_t>(in[5]) << 8 | static_cast<std::uint32_t>(in[6]) << 16 | static_cast<std::uint32_t>(in[7]) << 24;
    for (int i = 0; i < 16; ++i) { const int k = static_cast<int>((bits >> (i * 2)) & 3); for (int d = 0; d < 4; ++d) rgba[i * 4 + d] = static_cast<std::uint8_t>(p[k][d]); }
}

void encode_bc4_block(const std::uint8_t* v, std::uint8_t* out) {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) { lo = std::min(lo, static_cast<int>(v[i])); hi = std::max(hi, static_cast<int>(v[i])); }
    // eight-value mode (e0 > e1); a flat block becomes e0 == e1 with all indices 0
    std::uint8_t e0 = static_cast<std::uint8_t>(hi), e1 = static_cast<std::uint8_t>(lo);
    int pal[8];
    pal[0] = e0; pal[1] = e1;
    for (int k = 1; k < 7; ++k) pal[k + 1] = ((7 - k) * e0 + k * e1) / 7;
    std::uint64_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0, be = 1 << 30;
        if (e0 != e1) for (int k = 0; k < 8; ++k) { const int e = std::abs(pal[k] - v[i]); if (e < be) { be = e; best = k; } }
        bits |= static_cast<std::uint64_t>(best) << (i * 3);
    }
    out[0] = e0; out[1] = e1;
    for (int i = 0; i < 6; ++i) out[2 + i] = static_cast<std::uint8_t>(bits >> (i * 8));
}

void encode_bc4_sentinel_block(const std::uint8_t* v, std::uint8_t* out) {
    bool has_zero = false;
    int min_nz = 255, max_nz = 0, max_lt255 = 0;
    for (int i = 0; i < 16; ++i) {
        const int x = v[i];
        if (x == 0) { has_zero = true; continue; }
        min_nz = std::min(min_nz, x);
        max_nz = std::max(max_nz, x);
        if (x < 255) max_lt255 = std::max(max_lt255, x);
    }
    // all empty or all covered: standard eight-value mode preserves exact 0 and keeps all covered codes >= 1
    if (!has_zero || max_nz == 0) { encode_bc4_block(v, out); return; }
    // mixed block: six-value mode (e0 <= e1) maps index 6 to exact 0 and fits endpoints strictly to covered texels
    int best_e0 = min_nz, best_e1 = max_nz, best_err = 1 << 30;
    std::uint64_t best_bits = 0;
    const int e1_candidates[2] = {max_nz, (max_nz == 255 && max_lt255 > 0) ? max_lt255 : max_nz};
    const int n_cand = e1_candidates[1] != e1_candidates[0] ? 2 : 1;
    for (int ci = 0; ci < n_cand; ++ci) {
        const int e0 = min_nz, e1 = e1_candidates[ci];
        int pal[8];
        pal[0] = e0; pal[1] = e1;
        for (int k = 1; k < 5; ++k) pal[k + 1] = ((5 - k) * e0 + k * e1) / 5;
        pal[6] = 0; pal[7] = 255;
        int err = 0;
        std::uint64_t bits = 0;
        for (int i = 0; i < 16; ++i) {
            if (v[i] == 0) { bits |= std::uint64_t{6} << (i * 3); continue; }
            int pick = 0, pe = 1 << 30;
            for (const int k : {0, 1, 2, 3, 4, 5, 7}) {
                const int d = std::abs(pal[k] - static_cast<int>(v[i]));
                if (d < pe) { pe = d; pick = k; }
            }
            err += pe;
            bits |= static_cast<std::uint64_t>(pick) << (i * 3);
        }
        if (err < best_err) { best_err = err; best_e0 = e0; best_e1 = e1; best_bits = bits; }
    }
    out[0] = static_cast<std::uint8_t>(best_e0);
    out[1] = static_cast<std::uint8_t>(best_e1);
    for (int i = 0; i < 6; ++i) out[2 + i] = static_cast<std::uint8_t>(best_bits >> (i * 8));
}

void decode_bc4_block(const std::uint8_t* in, std::uint8_t* v) {
    const int e0 = in[0], e1 = in[1];
    int pal[8];
    pal[0] = e0; pal[1] = e1;
    if (e0 > e1) for (int k = 1; k < 7; ++k) pal[k + 1] = ((7 - k) * e0 + k * e1) / 7;
    else { for (int k = 1; k < 5; ++k) pal[k + 1] = ((5 - k) * e0 + k * e1) / 5; pal[6] = 0; pal[7] = 255; }
    std::uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= static_cast<std::uint64_t>(in[2 + i]) << (i * 8);
    for (int i = 0; i < 16; ++i) v[i] = static_cast<std::uint8_t>(pal[(bits >> (i * 3)) & 7]);
}

// ---- BC7 -----------------------------------------------------------------------------------
namespace {
// Khronos / D3D11 BC7 2-subset partition masks: bit i is the subset (0 or 1) of texel i (row-major).
constexpr std::uint16_t kPart2[64] = {
    0xCCCCu, 0x8888u, 0xEEEEu, 0xECC8u, 0xC880u, 0xFEECu, 0xFEC8u, 0xEC80u,
    0xC800u, 0xFFECu, 0xFE80u, 0xE800u, 0xFFE8u, 0xFF00u, 0xFFF0u, 0xF000u,
    0xF710u, 0x008Eu, 0x7100u, 0x08CEu, 0x008Cu, 0x7310u, 0x3100u, 0x8CCEu,
    0x088Cu, 0x3110u, 0x6666u, 0x366Cu, 0x17E8u, 0x0FF0u, 0x718Eu, 0x399Cu,
    0xAAAAu, 0xF0F0u, 0x5A5Au, 0x33CCu, 0x3C3Cu, 0x55AAu, 0x9696u, 0xA55Au,
    0x73CEu, 0x13C8u, 0x324Cu, 0x3BDCu, 0x6996u, 0xC33Cu, 0x9966u, 0x0660u,
    0x0272u, 0x04E4u, 0x4E40u, 0x2720u, 0xC936u, 0x936Cu, 0x39C6u, 0x639Cu,
    0x9336u, 0x9CC6u, 0x817Eu, 0xE718u, 0xCCF0u, 0x0FCCu, 0x7744u, 0xEE22u,
};
// Second anchor index (subset 1) for each of the 64 2-subset partitions; subset 0 anchor is always 0.
constexpr std::uint8_t kAnchor2[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15,  2,  8,  2,  2,  8,  8, 15,  2,  8,  2,  2,  8,  8,  2,  2,
    15, 15,  6,  8,  2,  8, 15, 15,  2,  8,  2,  2,  2, 15, 15,  6,
     6,  2,  6,  8, 15, 15,  2,  2, 15, 15, 15, 15, 15,  2,  2, 15,
};
// Khronos / D3D11 BC7 3-subset partition masks: 2 bits per texel (subset 0, 1 or 2) in row-major order.
constexpr std::uint32_t kPart3[64] = {
    0xAA685050u, 0x6A5A5040u, 0x5A5A4200u, 0x5450A0A8u, 0xA5A50000u, 0xA0A05050u, 0x5555A0A0u, 0x5A5A5050u,
    0xAA550000u, 0xAA555500u, 0xAAAA5500u, 0x90909090u, 0x94949494u, 0xA4A4A4A4u, 0xA9A59450u, 0x2A0A4250u,
    0xA5945040u, 0x0A425054u, 0xA5A5A500u, 0x55A0A0A0u, 0xA8A85454u, 0x6A6A4040u, 0xA4A45000u, 0x1A1A0500u,
    0x0050A4A4u, 0xAAA59090u, 0x14696914u, 0x69691400u, 0xA08585A0u, 0xAA821414u, 0x50A4A450u, 0x6A5A0200u,
    0xA9A58000u, 0x5090A0A8u, 0xA8A09050u, 0x24242424u, 0x00AA5500u, 0x24924924u, 0x24499224u, 0x50A50A50u,
    0x500AA550u, 0xAAAA4444u, 0x66660000u, 0xA5A0A5A0u, 0x50A050A0u, 0x69286928u, 0x44AAAA44u, 0x66666600u,
    0xAA444444u, 0x54A854A8u, 0x95809580u, 0x96969600u, 0xA85454A8u, 0x80959580u, 0xAA141414u, 0x96960000u,
    0xAAAA1414u, 0xA05050A0u, 0xA0A5A5A0u, 0x96000000u, 0x40804080u, 0xA9A8A9A8u, 0xAAAAAA44u, 0x2A4A5254u,
};
// Second and third anchor indices (subsets 1 and 2) for each of the 64 3-subset partitions; subset 0 anchor is 0.
constexpr std::uint8_t kAnchor3_1[64] = {
     3,  3, 15, 15,  8,  3, 15, 15,  8,  8,  6,  6,  6,  5,  3,  3,
     3,  3,  8, 15,  3,  3,  6, 10,  5,  8,  8,  6,  8,  5, 15, 15,
     8, 15,  3,  5,  6, 10,  8, 15, 15,  3, 15,  5, 15, 15, 15, 15,
     3, 15,  5,  5,  5,  8,  5, 10,  5, 10,  8, 13, 15, 12,  3,  3,
};
constexpr std::uint8_t kAnchor3_2[64] = {
    15,  8,  8,  3, 15, 15,  3,  8, 15, 15, 15, 15, 15, 15, 15,  8,
    15,  8, 15,  3, 15,  8, 15,  8,  3, 15,  6, 10, 15, 15, 10,  8,
    15,  3, 15, 10, 10,  8,  9, 10,  6, 15,  8, 15,  3,  6,  6,  8,
    15,  3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,  3, 15, 15,  8,
};
// Exact scaled reciprocals lcm(1..16) / c = 720720 / c for integer partition variance ranking.
constexpr std::int64_t kInvCount[17] = {
    0, 720720, 360360, 240240, 180180, 144144, 120120, 102960, 90090,
    80080, 72072, 65520, 60060, 55440, 51480, 48048, 45045,
};

std::uint8_t unquant4p(int v, int p) noexcept { const int u = (v << 1) | p; return static_cast<std::uint8_t>((u << 3) | (u >> 2)); }
std::uint8_t unquant5(int v) noexcept { return static_cast<std::uint8_t>((v << 3) | (v >> 2)); }
std::uint8_t unquant5p(int v, int p) noexcept { const int u = (v << 1) | p; return static_cast<std::uint8_t>((u << 2) | (u >> 4)); }
std::uint8_t unquant6(int v) noexcept { return static_cast<std::uint8_t>((v << 2) | (v >> 4)); }
std::uint8_t unquant6p(int v, int p) noexcept { const int u = (v << 1) | p; return static_cast<std::uint8_t>((u << 1) | (u >> 6)); }
std::uint8_t unquant7(int v) noexcept { return static_cast<std::uint8_t>((v << 1) | (v >> 6)); }
std::uint8_t unquant7p(int v, int p) noexcept { return static_cast<std::uint8_t>((v << 1) | p); }

int quant5p(int target, int p) noexcept {
    const int base = std::clamp((target - (p << 2)) >> 3, 0, 31);
    int bestq = base, beste = 1 << 30;
    for (int dq = -1; dq <= 1; ++dq) {
        const int q = std::clamp(base + dq, 0, 31);
        const int e = std::abs(static_cast<int>(unquant5p(q, p)) - target);
        if (e < beste) { beste = e; bestq = q; }
    }
    return bestq;
}

int quant6p(int target, int p) noexcept {
    const int base = std::clamp((target - (p << 1)) >> 2, 0, 63);
    int bestq = base, beste = 1 << 30;
    for (int dq = -1; dq <= 1; ++dq) {
        const int q = std::clamp(base + dq, 0, 63);
        const int e = std::abs(static_cast<int>(unquant6p(q, p)) - target);
        if (e < beste) { beste = e; bestq = q; }
    }
    return bestq;
}

int quant7(int target) noexcept {
    const int base = std::clamp(target >> 1, 0, 127);
    int bestq = base, beste = 1 << 30;
    for (int dq = -1; dq <= 1; ++dq) {
        const int q = std::clamp(base + dq, 0, 127);
        const int e = std::abs(static_cast<int>(unquant7(q)) - target);
        if (e < beste) { beste = e; bestq = q; }
    }
    return bestq;
}

int quant7p(int target, int p) noexcept {
    return std::clamp((target - p) >> 1, 0, 127);
}

// Ranks all 64 2-subset partitions by exact integer between-subset variance (dims = 3 for RGB, 4 for RGBA).
void rank_partitions_2(const std::uint8_t* rgba, int dims, int* top_out, int top_n) noexcept {
    std::int64_t tot[4] = {};
    for (int i = 0; i < 16; ++i)
        for (int d = 0; d < dims; ++d) tot[d] += rgba[i * 4 + d];
    std::int64_t best_score[16];
    int count = 0;
    for (int p = 0; p < 64; ++p) {
        std::uint16_t mask = kPart2[p];
        std::int64_t s1[4] = {};
        int c1 = 0;
        while (mask != 0u) {
            const int i = std::countr_zero(mask);
            mask &= static_cast<std::uint16_t>(mask - 1u);
            ++c1;
            const std::uint8_t* px = rgba + i * 4;
            for (int d = 0; d < dims; ++d) s1[d] += px[d];
        }
        const int c0 = 16 - c1;
        std::int64_t n0 = 0, n1 = 0;
        for (int d = 0; d < dims; ++d) {
            const std::int64_t s0 = tot[d] - s1[d];
            n0 += s0 * s0;
            n1 += s1[d] * s1[d];
        }
        const std::int64_t score = n0 * kInvCount[c0] + n1 * kInvCount[c1];
        if (count < top_n || score > best_score[count - 1]) {
            int pos = count < top_n ? count++ : top_n - 1;
            while (pos > 0 && score > best_score[pos - 1]) {
                best_score[pos] = best_score[pos - 1];
                top_out[pos] = top_out[pos - 1];
                --pos;
            }
            best_score[pos] = score;
            top_out[pos] = p;
        }
    }
}

std::uint64_t bc7_mode6_eval(const std::uint8_t* rgba, int quality, std::uint8_t* out) {
    float pts[64];
    for (int i = 0; i < 64; ++i) pts[i] = rgba[i];
    float lo[4], hi[4];
    fit_line(pts, 16, 4, lo, hi);
    std::uint8_t idx[16];
    refine(pts, 16, 4, kWeights4, 16, lo, hi, idx, quality >= 2 ? 8 : quality == 1 ? 4 : 2);
    int e[2][4], pb[2];
    for (int ep = 0; ep < 2; ++ep) {
        const float* src = ep == 0 ? lo : hi;
        int best_err = 1 << 30;
        for (int p = 0; p < 2; ++p) {
            int cand[4], err = 0;
            for (int d = 0; d < 4; ++d) {
                const int target = static_cast<int>(jage::core::saturate_cast<long>(std::round(src[d])));
                cand[d] = quant7p(target, p);
                const int diff = static_cast<int>(unquant7p(cand[d], p)) - target;
                err += diff * diff;
            }
            if (err < best_err) { best_err = err; pb[ep] = p; for (int d = 0; d < 4; ++d) e[ep][d] = cand[d]; }
        }
    }
    int pal[16][4];
    for (int k = 0; k < 16; ++k)
        for (int d = 0; d < 4; ++d) pal[k][d] = interp(unquant7p(e[0][d], pb[0]), unquant7p(e[1][d], pb[1]), kWeights4[k]);
    std::uint64_t total_err = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0, be = 1 << 30;
        for (int k = 0; k < 16; ++k) {
            int er = 0;
            for (int d = 0; d < 4; ++d) { const int diff = pal[k][d] - rgba[i * 4 + d]; er += diff * diff; }
            if (er < be) { be = er; best = k; }
        }
        idx[i] = static_cast<std::uint8_t>(best);
        total_err += static_cast<std::uint64_t>(be);
    }
    if (idx[0] >= 8) {
        std::swap(e[0], e[1]);
        std::swap(pb[0], pb[1]);
        for (int i = 0; i < 16; ++i) idx[i] = static_cast<std::uint8_t>(15 - idx[i]);
    }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(1u << 6, 7);
    for (int d = 0; d < 4; ++d) { w.put(static_cast<std::uint32_t>(e[0][d]), 7); w.put(static_cast<std::uint32_t>(e[1][d]), 7); }
    w.put(static_cast<std::uint32_t>(pb[0]), 1);
    w.put(static_cast<std::uint32_t>(pb[1]), 1);
    w.put(idx[0], 3);
    for (int i = 1; i < 16; ++i) w.put(idx[i], 4);
    return total_err;
}

std::uint64_t bc7_mode5_eval(const std::uint8_t* rgba, int rot, int iters, std::uint8_t* out) {
    std::uint8_t rot_px[64];
    for (int i = 0; i < 16; ++i) {
        for (int d = 0; d < 4; ++d) rot_px[i * 4 + d] = rgba[i * 4 + d];
        if (rot == 1) std::swap(rot_px[i * 4 + 0], rot_px[i * 4 + 3]);
        else if (rot == 2) std::swap(rot_px[i * 4 + 1], rot_px[i * 4 + 3]);
        else if (rot == 3) std::swap(rot_px[i * 4 + 2], rot_px[i * 4 + 3]);
    }
    float cpts[48], apts[16];
    for (int i = 0; i < 16; ++i) {
        for (int d = 0; d < 3; ++d) cpts[i * 3 + d] = rot_px[i * 4 + d];
        apts[i] = rot_px[i * 4 + 3];
    }
    float clo[4], chi[4];
    fit_line(cpts, 16, 3, clo, chi);
    std::uint8_t ci[16], ai[16];
    refine(cpts, 16, 3, kWeights2, 4, clo, chi, ci, iters);
    float alo[4] = {apts[0]}, ahi[4] = {apts[0]};
    for (int i = 1; i < 16; ++i) { alo[0] = std::min(alo[0], apts[i]); ahi[0] = std::max(ahi[0], apts[i]); }
    refine(apts, 16, 1, kWeights2, 4, alo, ahi, ai, iters);

    int ce[2][3], ae[2];
    for (int d = 0; d < 3; ++d) {
        ce[0][d] = quant7(std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(clo[d]))), 0, 255));
        ce[1][d] = quant7(std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(chi[d]))), 0, 255));
    }
    ae[0] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(alo[0]))), 0, 255);
    ae[1] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(ahi[0]))), 0, 255);

    int cpal[4][3], apal[4];
    for (int k = 0; k < 4; ++k) {
        for (int d = 0; d < 3; ++d) cpal[k][d] = interp(unquant7(ce[0][d]), unquant7(ce[1][d]), kWeights2[k]);
        apal[k] = interp(ae[0], ae[1], kWeights2[k]);
    }
    std::uint64_t total_err = 0;
    for (int i = 0; i < 16; ++i) {
        int bc = 0, bce = 1 << 30;
        for (int k = 0; k < 4; ++k) {
            int er = 0;
            for (int d = 0; d < 3; ++d) { const int diff = cpal[k][d] - rot_px[i * 4 + d]; er += diff * diff; }
            if (er < bce) { bce = er; bc = k; }
        }
        ci[i] = static_cast<std::uint8_t>(bc);
        int ba = 0, bae = 1 << 30;
        for (int k = 0; k < 4; ++k) {
            const int diff = apal[k] - rot_px[i * 4 + 3];
            const int er = diff * diff;
            if (er < bae) { bae = er; ba = k; }
        }
        ai[i] = static_cast<std::uint8_t>(ba);
        total_err += static_cast<std::uint64_t>(bce + bae);
    }
    if (ci[0] >= 2) {
        std::swap(ce[0], ce[1]);
        for (int i = 0; i < 16; ++i) ci[i] = static_cast<std::uint8_t>(3 - ci[i]);
    }
    if (ai[0] >= 2) {
        std::swap(ae[0], ae[1]);
        for (int i = 0; i < 16; ++i) ai[i] = static_cast<std::uint8_t>(3 - ai[i]);
    }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(1u << 5, 6);
    w.put(static_cast<std::uint32_t>(rot), 2);
    for (int d = 0; d < 3; ++d) { w.put(static_cast<std::uint32_t>(ce[0][d]), 7); w.put(static_cast<std::uint32_t>(ce[1][d]), 7); }
    w.put(static_cast<std::uint32_t>(ae[0]), 8);
    w.put(static_cast<std::uint32_t>(ae[1]), 8);
    w.put(ci[0], 1);
    for (int i = 1; i < 16; ++i) w.put(ci[i], 2);
    w.put(ai[0], 1);
    for (int i = 1; i < 16; ++i) w.put(ai[i], 2);
    return total_err;
}

std::uint64_t bc7_mode1_eval(const std::uint8_t* rgba, int part, int iters, std::uint8_t* out) {
    const std::uint16_t mask = kPart2[part];
    int e[4][3], pb[2];
    std::uint8_t idx[16] = {};
    std::uint64_t total_err = 0;
    for (int s = 0; s < 2; ++s) {
        float pts[48];
        int map[16], n = 0;
        for (int i = 0; i < 16; ++i) {
            if (static_cast<int>((mask >> i) & 1u) != s) continue;
            for (int d = 0; d < 3; ++d) pts[n * 3 + d] = rgba[i * 4 + d];
            map[n++] = i;
        }
        float lo[4], hi[4];
        std::uint8_t sidx[16];
        if (n == 1) {
            for (int d = 0; d < 3; ++d) lo[d] = hi[d] = pts[d];
        } else {
            fit_line(pts, n, 3, lo, hi);
            refine(pts, n, 3, kWeights3, 8, lo, hi, sidx, iters);
        }
        int tlo[3], thi[3];
        for (int d = 0; d < 3; ++d) {
            tlo[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[d]))), 0, 255);
            thi[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[d]))), 0, 255);
        }
        std::uint64_t best_sub = UINT64_MAX;
        int best_p = 0, best_e0[3] = {}, best_e1[3] = {};
        std::uint8_t best_si[16] = {};
        for (int p = 0; p < 2; ++p) {
            int q0[3], q1[3], pal[8][3];
            for (int d = 0; d < 3; ++d) { q0[d] = quant6p(tlo[d], p); q1[d] = quant6p(thi[d], p); }
            for (int k = 0; k < 8; ++k)
                for (int d = 0; d < 3; ++d) pal[k][d] = interp(unquant6p(q0[d], p), unquant6p(q1[d], p), kWeights3[k]);
            std::uint64_t serr = 0;
            std::uint8_t cand_si[16];
            for (int j = 0; j < n; ++j) {
                const std::uint8_t* px = rgba + map[j] * 4;
                int bk = 0, be = 1 << 30;
                for (int k = 0; k < 8; ++k) {
                    int er = 0;
                    for (int d = 0; d < 3; ++d) { const int diff = pal[k][d] - px[d]; er += diff * diff; }
                    if (er < be) { be = er; bk = k; }
                }
                cand_si[j] = static_cast<std::uint8_t>(bk);
                serr += static_cast<std::uint64_t>(be);
            }
            if (serr < best_sub) {
                best_sub = serr; best_p = p;
                for (int d = 0; d < 3; ++d) { best_e0[d] = q0[d]; best_e1[d] = q1[d]; }
                for (int j = 0; j < n; ++j) best_si[j] = cand_si[j];
            }
        }
        pb[s] = best_p;
        for (int d = 0; d < 3; ++d) { e[s * 2][d] = best_e0[d]; e[s * 2 + 1][d] = best_e1[d]; }
        for (int j = 0; j < n; ++j) idx[map[j]] = best_si[j];
        total_err += best_sub;
    }
    const int a1 = kAnchor2[part];
    if (idx[0] >= 4) {
        std::swap(e[0], e[1]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 0u) idx[i] = static_cast<std::uint8_t>(7 - idx[i]);
    }
    if (idx[a1] >= 4) {
        std::swap(e[2], e[3]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 1u) idx[i] = static_cast<std::uint8_t>(7 - idx[i]);
    }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(1u << 1, 2);
    w.put(static_cast<std::uint32_t>(part), 6);
    for (int d = 0; d < 3; ++d)
        for (int ep = 0; ep < 4; ++ep) w.put(static_cast<std::uint32_t>(e[ep][d]), 6);
    w.put(static_cast<std::uint32_t>(pb[0]), 1);
    w.put(static_cast<std::uint32_t>(pb[1]), 1);
    for (int i = 0; i < 16; ++i) w.put(idx[i], (i == 0 || i == a1) ? 2 : 3);
    return total_err;
}

std::uint64_t bc7_mode3_eval(const std::uint8_t* rgba, int part, int iters, std::uint8_t* out) {
    const std::uint16_t mask = kPart2[part];
    int e[4][3], pb[4];
    std::uint8_t idx[16] = {};
    std::uint64_t total_err = 0;
    for (int s = 0; s < 2; ++s) {
        float pts[48];
        int map[16], n = 0;
        for (int i = 0; i < 16; ++i) {
            if (static_cast<int>((mask >> i) & 1u) != s) continue;
            for (int d = 0; d < 3; ++d) pts[n * 3 + d] = rgba[i * 4 + d];
            map[n++] = i;
        }
        float lo[4], hi[4];
        std::uint8_t sidx[16];
        if (n == 1) {
            for (int d = 0; d < 3; ++d) lo[d] = hi[d] = pts[d];
        } else {
            fit_line(pts, n, 3, lo, hi);
            refine(pts, n, 3, kWeights2, 4, lo, hi, sidx, iters);
        }
        int tlo[3], thi[3];
        for (int d = 0; d < 3; ++d) {
            tlo[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[d]))), 0, 255);
            thi[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[d]))), 0, 255);
        }
        std::uint64_t best_sub = UINT64_MAX;
        int bp0 = 0, bp1 = 0, best_e0[3] = {}, best_e1[3] = {};
        std::uint8_t best_si[16] = {};
        for (int p0 = 0; p0 < 2; ++p0) for (int p1 = 0; p1 < 2; ++p1) {
            int q0[3], q1[3], pal[4][3];
            for (int d = 0; d < 3; ++d) { q0[d] = quant7p(tlo[d], p0); q1[d] = quant7p(thi[d], p1); }
            for (int k = 0; k < 4; ++k)
                for (int d = 0; d < 3; ++d) pal[k][d] = interp(unquant7p(q0[d], p0), unquant7p(q1[d], p1), kWeights2[k]);
            std::uint64_t serr = 0;
            std::uint8_t cand_si[16];
            for (int j = 0; j < n; ++j) {
                const std::uint8_t* px = rgba + map[j] * 4;
                int bk = 0, be = 1 << 30;
                for (int k = 0; k < 4; ++k) {
                    int er = 0;
                    for (int d = 0; d < 3; ++d) { const int diff = pal[k][d] - px[d]; er += diff * diff; }
                    if (er < be) { be = er; bk = k; }
                }
                cand_si[j] = static_cast<std::uint8_t>(bk);
                serr += static_cast<std::uint64_t>(be);
            }
            if (serr < best_sub) {
                best_sub = serr; bp0 = p0; bp1 = p1;
                for (int d = 0; d < 3; ++d) { best_e0[d] = q0[d]; best_e1[d] = q1[d]; }
                for (int j = 0; j < n; ++j) best_si[j] = cand_si[j];
            }
        }
        pb[s * 2] = bp0; pb[s * 2 + 1] = bp1;
        for (int d = 0; d < 3; ++d) { e[s * 2][d] = best_e0[d]; e[s * 2 + 1][d] = best_e1[d]; }
        for (int j = 0; j < n; ++j) idx[map[j]] = best_si[j];
        total_err += best_sub;
    }
    const int a1 = kAnchor2[part];
    if (idx[0] >= 2) {
        std::swap(e[0], e[1]); std::swap(pb[0], pb[1]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 0u) idx[i] = static_cast<std::uint8_t>(3 - idx[i]);
    }
    if (idx[a1] >= 2) {
        std::swap(e[2], e[3]); std::swap(pb[2], pb[3]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 1u) idx[i] = static_cast<std::uint8_t>(3 - idx[i]);
    }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(1u << 3, 4);
    w.put(static_cast<std::uint32_t>(part), 6);
    for (int d = 0; d < 3; ++d)
        for (int ep = 0; ep < 4; ++ep) w.put(static_cast<std::uint32_t>(e[ep][d]), 7);
    for (int ep = 0; ep < 4; ++ep) w.put(static_cast<std::uint32_t>(pb[ep]), 1);
    for (int i = 0; i < 16; ++i) w.put(idx[i], (i == 0 || i == a1) ? 1 : 2);
    return total_err;
}

std::uint64_t bc7_mode7_eval(const std::uint8_t* rgba, int part, int iters, std::uint8_t* out) {
    const std::uint16_t mask = kPart2[part];
    int e[4][4], pb[4];
    std::uint8_t idx[16] = {};
    std::uint64_t total_err = 0;
    for (int s = 0; s < 2; ++s) {
        float pts[64];
        int map[16], n = 0;
        for (int i = 0; i < 16; ++i) {
            if (static_cast<int>((mask >> i) & 1u) != s) continue;
            for (int d = 0; d < 4; ++d) pts[n * 4 + d] = rgba[i * 4 + d];
            map[n++] = i;
        }
        float lo[4], hi[4];
        std::uint8_t sidx[16];
        if (n == 1) {
            for (int d = 0; d < 4; ++d) lo[d] = hi[d] = pts[d];
        } else {
            fit_line(pts, n, 4, lo, hi);
            refine(pts, n, 4, kWeights2, 4, lo, hi, sidx, iters);
        }
        int tlo[4], thi[4];
        for (int d = 0; d < 4; ++d) {
            tlo[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[d]))), 0, 255);
            thi[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[d]))), 0, 255);
        }
        std::uint64_t best_sub = UINT64_MAX;
        int bp0 = 0, bp1 = 0, best_e0[4] = {}, best_e1[4] = {};
        std::uint8_t best_si[16] = {};
        for (int p0 = 0; p0 < 2; ++p0) for (int p1 = 0; p1 < 2; ++p1) {
            int q0[4], q1[4], pal[4][4];
            for (int d = 0; d < 4; ++d) { q0[d] = quant5p(tlo[d], p0); q1[d] = quant5p(thi[d], p1); }
            for (int k = 0; k < 4; ++k)
                for (int d = 0; d < 4; ++d) pal[k][d] = interp(unquant5p(q0[d], p0), unquant5p(q1[d], p1), kWeights2[k]);
            std::uint64_t serr = 0;
            std::uint8_t cand_si[16];
            for (int j = 0; j < n; ++j) {
                const std::uint8_t* px = rgba + map[j] * 4;
                int bk = 0, be = 1 << 30;
                for (int k = 0; k < 4; ++k) {
                    int er = 0;
                    for (int d = 0; d < 4; ++d) { const int diff = pal[k][d] - px[d]; er += diff * diff; }
                    if (er < be) { be = er; bk = k; }
                }
                cand_si[j] = static_cast<std::uint8_t>(bk);
                serr += static_cast<std::uint64_t>(be);
            }
            if (serr < best_sub) {
                best_sub = serr; bp0 = p0; bp1 = p1;
                for (int d = 0; d < 4; ++d) { best_e0[d] = q0[d]; best_e1[d] = q1[d]; }
                for (int j = 0; j < n; ++j) best_si[j] = cand_si[j];
            }
        }
        pb[s * 2] = bp0; pb[s * 2 + 1] = bp1;
        for (int d = 0; d < 4; ++d) { e[s * 2][d] = best_e0[d]; e[s * 2 + 1][d] = best_e1[d]; }
        for (int j = 0; j < n; ++j) idx[map[j]] = best_si[j];
        total_err += best_sub;
    }
    const int a1 = kAnchor2[part];
    if (idx[0] >= 2) {
        std::swap(e[0], e[1]); std::swap(pb[0], pb[1]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 0u) idx[i] = static_cast<std::uint8_t>(3 - idx[i]);
    }
    if (idx[a1] >= 2) {
        std::swap(e[2], e[3]); std::swap(pb[2], pb[3]);
        for (int i = 0; i < 16; ++i) if (((mask >> i) & 1u) == 1u) idx[i] = static_cast<std::uint8_t>(3 - idx[i]);
    }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(1u << 7, 8);
    w.put(static_cast<std::uint32_t>(part), 6);
    for (int d = 0; d < 4; ++d)
        for (int ep = 0; ep < 4; ++ep) w.put(static_cast<std::uint32_t>(e[ep][d]), 5);
    for (int ep = 0; ep < 4; ++ep) w.put(static_cast<std::uint32_t>(pb[ep]), 1);
    for (int i = 0; i < 16; ++i) w.put(idx[i], (i == 0 || i == a1) ? 1 : 2);
    return total_err;
}
}  // namespace

void encode_bc7_block(const std::uint8_t* rgba, std::uint8_t* out, int quality) {
    bool all_opaque = true;
    for (int i = 0; i < 16; ++i)
        if (rgba[i * 4 + 3] != 255) { all_opaque = false; break; }

    std::uint8_t best[16], cand[16];
    std::uint64_t best_err = bc7_mode6_eval(rgba, quality, best);
    if (best_err == 0) { std::memcpy(out, best, 16); return; }

    const int sub_iters = quality >= 2 ? 4 : 1;
    // Early-out at Low/Normal when Mode 6 or Mode 5 already reaches low per-texel error (High keeps full search).
    const std::uint64_t skip_thresh = quality >= 2 ? 0u : quality == 1 ? 256u : 512u;
    if (!all_opaque) {
        if (best_err > skip_thresh) {
            const int max_rot = quality >= 1 ? 4 : 1;
            for (int rot = 0; rot < max_rot; ++rot) {
                const std::uint64_t err = bc7_mode5_eval(rgba, rot, sub_iters, cand);
                if (err < best_err) { best_err = err; std::memcpy(best, cand, 16); }
                if (best_err <= skip_thresh) break;
            }
        }
        if (best_err > skip_thresh) {
            const int k7 = quality >= 2 ? 16 : quality == 1 ? 3 : 2;
            int parts[16];
            rank_partitions_2(rgba, 4, parts, k7);
            for (int pi = 0; pi < k7 && best_err > 0; ++pi) {
                const std::uint64_t err = bc7_mode7_eval(rgba, parts[pi], sub_iters, cand);
                if (err < best_err) { best_err = err; std::memcpy(best, cand, 16); }
            }
        }
    } else {
        if (quality >= 2) {
            for (int rot = 1; rot < 4 && best_err > 0; ++rot) {
                const std::uint64_t err = bc7_mode5_eval(rgba, rot, sub_iters, cand);
                if (err < best_err) { best_err = err; std::memcpy(best, cand, 16); }
            }
        }
        if (best_err > skip_thresh) {
            const int k1 = quality >= 2 ? 16 : quality == 1 ? 3 : 2;
            const int k3 = quality >= 2 ? 16 : 1;
            const int kn = std::max(k1, k3);
            int parts[16];
            rank_partitions_2(rgba, 3, parts, kn);
            for (int pi = 0; pi < k1 && best_err > 0; ++pi) {
                const std::uint64_t err = bc7_mode1_eval(rgba, parts[pi], sub_iters, cand);
                if (err < best_err) { best_err = err; std::memcpy(best, cand, 16); }
            }
            for (int pi = 0; pi < k3 && best_err > 0; ++pi) {
                const std::uint64_t err = bc7_mode3_eval(rgba, parts[pi], sub_iters, cand);
                if (err < best_err) { best_err = err; std::memcpy(best, cand, 16); }
            }
        }
    }
    std::memcpy(out, best, 16);
}

void decode_bc7_block(const std::uint8_t* in, std::uint8_t* rgba) {
    Read128 r{in};
    int mode = 0;
    while (mode < 8 && r.get(1) == 0) ++mode;
    if (mode == 0) {
        const int part = static_cast<int>(r.get(4));
        int e[6][3], pb[6];
        for (int d = 0; d < 3; ++d)
            for (int ep = 0; ep < 6; ++ep) e[ep][d] = static_cast<int>(r.get(4));
        for (int ep = 0; ep < 6; ++ep) pb[ep] = static_cast<int>(r.get(1));
        const std::uint32_t mask = kPart3[part];
        const int a1 = kAnchor3_1[part], a2 = kAnchor3_2[part];
        for (int i = 0; i < 16; ++i) {
            const int idx = static_cast<int>(r.get((i == 0 || i == a1 || i == a2) ? 2 : 3));
            const int s = static_cast<int>((mask >> (i * 2)) & 3u);
            for (int d = 0; d < 3; ++d)
                rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant4p(e[s * 2][d], pb[s * 2]), unquant4p(e[s * 2 + 1][d], pb[s * 2 + 1]), kWeights3[idx]));
            rgba[i * 4 + 3] = 255;
        }
        return;
    }
    if (mode == 1) {
        const int part = static_cast<int>(r.get(6));
        int e[4][3], pb[2];
        for (int d = 0; d < 3; ++d)
            for (int ep = 0; ep < 4; ++ep) e[ep][d] = static_cast<int>(r.get(6));
        pb[0] = static_cast<int>(r.get(1));
        pb[1] = static_cast<int>(r.get(1));
        const std::uint16_t mask = kPart2[part];
        const int a1 = kAnchor2[part];
        for (int i = 0; i < 16; ++i) {
            const int idx = static_cast<int>(r.get((i == 0 || i == a1) ? 2 : 3));
            const int s = (mask >> i) & 1;
            for (int d = 0; d < 3; ++d)
                rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant6p(e[s * 2][d], pb[s]), unquant6p(e[s * 2 + 1][d], pb[s]), kWeights3[idx]));
            rgba[i * 4 + 3] = 255;
        }
        return;
    }
    if (mode == 2) {
        const int part = static_cast<int>(r.get(6));
        int e[6][3];
        for (int d = 0; d < 3; ++d)
            for (int ep = 0; ep < 6; ++ep) e[ep][d] = static_cast<int>(r.get(5));
        const std::uint32_t mask = kPart3[part];
        const int a1 = kAnchor3_1[part], a2 = kAnchor3_2[part];
        for (int i = 0; i < 16; ++i) {
            const int idx = static_cast<int>(r.get((i == 0 || i == a1 || i == a2) ? 1 : 2));
            const int s = static_cast<int>((mask >> (i * 2)) & 3u);
            for (int d = 0; d < 3; ++d)
                rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant5(e[s * 2][d]), unquant5(e[s * 2 + 1][d]), kWeights2[idx]));
            rgba[i * 4 + 3] = 255;
        }
        return;
    }
    if (mode == 3) {
        const int part = static_cast<int>(r.get(6));
        int e[4][3], pb[4];
        for (int d = 0; d < 3; ++d)
            for (int ep = 0; ep < 4; ++ep) e[ep][d] = static_cast<int>(r.get(7));
        for (int ep = 0; ep < 4; ++ep) pb[ep] = static_cast<int>(r.get(1));
        const std::uint16_t mask = kPart2[part];
        const int a1 = kAnchor2[part];
        for (int i = 0; i < 16; ++i) {
            const int idx = static_cast<int>(r.get((i == 0 || i == a1) ? 1 : 2));
            const int s = (mask >> i) & 1;
            for (int d = 0; d < 3; ++d)
                rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant7p(e[s * 2][d], pb[s * 2]), unquant7p(e[s * 2 + 1][d], pb[s * 2 + 1]), kWeights2[idx]));
            rgba[i * 4 + 3] = 255;
        }
        return;
    }
    if (mode == 4) {
        const int rot = static_cast<int>(r.get(2));
        const int idx_mode = static_cast<int>(r.get(1));
        int e[2][4];
        for (int d = 0; d < 3; ++d) { e[0][d] = static_cast<int>(r.get(5)); e[1][d] = static_cast<int>(r.get(5)); }
        e[0][3] = static_cast<int>(r.get(6)); e[1][3] = static_cast<int>(r.get(6));
        std::uint8_t i2[16], i3[16];
        i2[0] = static_cast<std::uint8_t>(r.get(1));
        for (int i = 1; i < 16; ++i) i2[i] = static_cast<std::uint8_t>(r.get(2));
        i3[0] = static_cast<std::uint8_t>(r.get(2));
        for (int i = 1; i < 16; ++i) i3[i] = static_cast<std::uint8_t>(r.get(3));
        for (int i = 0; i < 16; ++i) {
            const int cw = idx_mode == 0 ? kWeights2[i2[i]] : kWeights3[i3[i]];
            const int aw = idx_mode == 0 ? kWeights3[i3[i]] : kWeights2[i2[i]];
            int px[4];
            for (int d = 0; d < 3; ++d) px[d] = interp(unquant5(e[0][d]), unquant5(e[1][d]), cw);
            px[3] = interp(unquant6(e[0][3]), unquant6(e[1][3]), aw);
            if (rot == 1) std::swap(px[0], px[3]); else if (rot == 2) std::swap(px[1], px[3]); else if (rot == 3) std::swap(px[2], px[3]);
            for (int d = 0; d < 4; ++d) rgba[i * 4 + d] = static_cast<std::uint8_t>(px[d]);
        }
        return;
    }
    if (mode == 5) {
        const int rot = static_cast<int>(r.get(2));
        int e[2][4];
        for (int d = 0; d < 3; ++d) { e[0][d] = static_cast<int>(r.get(7)); e[1][d] = static_cast<int>(r.get(7)); }
        e[0][3] = static_cast<int>(r.get(8)); e[1][3] = static_cast<int>(r.get(8));
        std::uint8_t ci[16], ai[16];
        ci[0] = static_cast<std::uint8_t>(r.get(1));
        for (int i = 1; i < 16; ++i) ci[i] = static_cast<std::uint8_t>(r.get(2));
        ai[0] = static_cast<std::uint8_t>(r.get(1));
        for (int i = 1; i < 16; ++i) ai[i] = static_cast<std::uint8_t>(r.get(2));
        for (int i = 0; i < 16; ++i) {
            int px[4];
            for (int d = 0; d < 3; ++d) px[d] = interp(unquant7(e[0][d]), unquant7(e[1][d]), kWeights2[ci[i]]);
            px[3] = interp(e[0][3], e[1][3], kWeights2[ai[i]]);
            if (rot == 1) std::swap(px[0], px[3]); else if (rot == 2) std::swap(px[1], px[3]); else if (rot == 3) std::swap(px[2], px[3]);
            for (int d = 0; d < 4; ++d) rgba[i * 4 + d] = static_cast<std::uint8_t>(px[d]);
        }
        return;
    }
    if (mode == 6) {
        int e[2][4], pb[2];
        for (int d = 0; d < 4; ++d) { e[0][d] = static_cast<int>(r.get(7)); e[1][d] = static_cast<int>(r.get(7)); }
        pb[0] = static_cast<int>(r.get(1)); pb[1] = static_cast<int>(r.get(1));
        std::uint8_t idx[16];
        idx[0] = static_cast<std::uint8_t>(r.get(3));
        for (int i = 1; i < 16; ++i) idx[i] = static_cast<std::uint8_t>(r.get(4));
        for (int i = 0; i < 16; ++i) for (int d = 0; d < 4; ++d) rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant7p(e[0][d], pb[0]), unquant7p(e[1][d], pb[1]), kWeights4[idx[i]]));
        return;
    }
    if (mode == 7) {
        const int part = static_cast<int>(r.get(6));
        int e[4][4], pb[4];
        for (int d = 0; d < 4; ++d)
            for (int ep = 0; ep < 4; ++ep) e[ep][d] = static_cast<int>(r.get(5));
        for (int ep = 0; ep < 4; ++ep) pb[ep] = static_cast<int>(r.get(1));
        const std::uint16_t mask = kPart2[part];
        const int a1 = kAnchor2[part];
        for (int i = 0; i < 16; ++i) {
            const int idx = static_cast<int>(r.get((i == 0 || i == a1) ? 1 : 2));
            const int s = (mask >> i) & 1;
            for (int d = 0; d < 4; ++d)
                rgba[i * 4 + d] = static_cast<std::uint8_t>(interp(unquant5p(e[s * 2][d], pb[s * 2]), unquant5p(e[s * 2 + 1][d], pb[s * 2 + 1]), kWeights2[idx]));
        }
        return;
    }
    // reserved mode (byte 0 == 0x00): Khronos / D3D11 BC7 decodes to transparent black (0, 0, 0, 0)
    std::memset(rgba, 0, 64);
}

// ---- BC6H mode 11 (unsigned) ---------------------------------------------------------------
namespace {
std::uint16_t float_to_half(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int exp = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
    std::uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) { if (exp < -10) return static_cast<std::uint16_t>(sign); mant |= 0x800000u; const int shift = 14 - exp; return static_cast<std::uint16_t>(sign | (mant >> shift)); }
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7C00u);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
}
float half_to_float_bc6(std::uint16_t h) {
    const std::uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    std::uint32_t bits;
    if (e == 0) { if (m == 0) bits = s << 31; else { float f = static_cast<float>(m) / 1024.0f * std::ldexp(1.0f, -14); if (s) f = -f; return f; } }
    else if (e == 31) bits = (s << 31) | 0x7F800000u | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
// unsigned BC6H: endpoints are 10-bit quantised halves; interpolation happens on the unquantised 16-bit value
int unquant_u(int v) { if (v == 0) return 0; if (v == 1023) return 0xFFFF; return ((v << 16) + 0x8000) >> 10; }
float finish_u(int v) { return half_to_float_bc6(static_cast<std::uint16_t>((v * 31) >> 6)); }
}  // namespace

void encode_bc6h_block(const float* rgb, std::uint8_t* out) {
    constexpr float kMaxHalf = 65504.0f;
    float pts[48];
    for (int i = 0; i < 48; i += 3) {
        float texel[3];
        for (int d = 0; d < 3; ++d) texel[d] = std::max(0.0f, rgb[i + d]);
        const float peak = std::max({texel[0], texel[1], texel[2]});
        if (peak > kMaxHalf && std::isfinite(peak)) {
            const float scale = kMaxHalf / peak;
            for (float& channel : texel) channel *= scale;
        }
        // Clamp positive infinity before mapping half bits to the 10-bit endpoint domain.
        for (int d = 0; d < 3; ++d) pts[i + d] = static_cast<float>(float_to_half(std::min(texel[d], kMaxHalf))) / 31.0f;
    }
    float lo[4], hi[4];
    fit_line(pts, 16, 3, lo, hi);
    std::uint8_t idx[16];
    static constexpr std::uint8_t w4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    // refinement in the 10-bit domain
    for (int it = 0; it < 4; ++it) {
        for (int i = 0; i < 16; ++i) { float best = 1e30f; int bi = 0; for (int k = 0; k < 16; ++k) { float e = 0; for (int d = 0; d < 3; ++d) { const float p = lo[d] + (hi[d] - lo[d]) * static_cast<float>(w4[k]) / 64.0f; const float diff = p - pts[i * 3 + d]; e += diff * diff; } if (e < best) { best = e; bi = k; } } idx[i] = static_cast<std::uint8_t>(bi); }
        float a00 = 0, a01 = 0, a11 = 0, bx[3] = {}, by[3] = {};
        for (int i = 0; i < 16; ++i) { const float w = static_cast<float>(w4[idx[i]]) / 64.0f, u = 1.0f - w; a00 += u * u; a01 += u * w; a11 += w * w; for (int d = 0; d < 3; ++d) { bx[d] += u * pts[i * 3 + d]; by[d] += w * pts[i * 3 + d]; } }
        const float det = a00 * a11 - a01 * a01;
        if (std::fabs(det) < 1e-6f) break;
        for (int d = 0; d < 3; ++d) { lo[d] = std::clamp((a11 * bx[d] - a01 * by[d]) / det, 0.0f, 1023.0f); hi[d] = std::clamp((a00 * by[d] - a01 * bx[d]) / det, 0.0f, 1023.0f); }
    }
    int e0[3], e1[3];
    for (int d = 0; d < 3; ++d) { e0[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(lo[d]))), 0, 1023); e1[d] = std::clamp(static_cast<int>(jage::core::saturate_cast<long>(std::round(hi[d]))), 0, 1023); }
    // indices against the quantised palette
    for (int i = 0; i < 16; ++i) {
        int best = 0; float be = 1e30f;
        for (int k = 0; k < 16; ++k) { float er = 0; for (int d = 0; d < 3; ++d) { const float p = static_cast<float>(interp(unquant_u(e0[d]), unquant_u(e1[d]), w4[k])) / 64.0f; const float diff = p - pts[i * 3 + d]; er += diff * diff; } if (er < be) { be = er; best = k; } }
        idx[i] = static_cast<std::uint8_t>(best);
    }
    if (idx[0] >= 8) { std::swap(e0, e1); for (int i = 0; i < 16; ++i) idx[i] = static_cast<std::uint8_t>(15 - idx[i]); }
    std::memset(out, 0, 16);
    Bits128 w{out};
    w.put(0x03, 5);  // mode 11
    w.put(static_cast<std::uint32_t>(e0[0]), 10); w.put(static_cast<std::uint32_t>(e0[1]), 10); w.put(static_cast<std::uint32_t>(e0[2]), 10);
    w.put(static_cast<std::uint32_t>(e1[0]), 10); w.put(static_cast<std::uint32_t>(e1[1]), 10); w.put(static_cast<std::uint32_t>(e1[2]), 10);
    w.put(idx[0], 3);
    for (int i = 1; i < 16; ++i) w.put(idx[i], 4);
}

void decode_bc6h_block(const std::uint8_t* in, float* rgb) {
    Read128 r{in};
    const std::uint32_t mode = r.get(5);
    if (mode != 0x03) { for (int i = 0; i < 48; ++i) rgb[i] = 0; return; }  // only mode 11 is produced here
    int e0[3], e1[3];
    for (int d = 0; d < 3; ++d) e0[d] = static_cast<int>(r.get(10));
    for (int d = 0; d < 3; ++d) e1[d] = static_cast<int>(r.get(10));
    std::uint8_t idx[16];
    idx[0] = static_cast<std::uint8_t>(r.get(3));
    for (int i = 1; i < 16; ++i) idx[i] = static_cast<std::uint8_t>(r.get(4));
    for (int i = 0; i < 16; ++i) for (int d = 0; d < 3; ++d) rgb[i * 3 + d] = finish_u(interp(unquant_u(e0[d]), unquant_u(e1[d]), kWeights4[idx[i]]));
}

}  // namespace jage::assets
