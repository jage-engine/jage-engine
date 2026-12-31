// ETC2 and EAC block compression codecs, own code: ETC2 RGB8 (all 5 modes), ETC2 RGBA8, EAC R11/RG11 UNORM.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

#include "jage/assets/texture.hpp"

namespace jage::assets {
namespace {

constexpr int kEtcModifier[8][4] = {
    { 2,   8,  -2,   -8},
    { 5,  17,  -5,  -17},
    { 9,  29,  -9,  -29},
    {13,  42, -13,  -42},
    {18,  60, -18,  -60},
    {24,  80, -24,  -80},
    {33, 106, -33, -106},
    {47, 183, -47, -183},
};

constexpr int kEtcDistance[8] = {3, 6, 11, 16, 23, 32, 41, 64};

constexpr int kEacModifier[16][8] = {
    {-3, -6,  -9, -15, 2, 5, 8, 14},
    {-3, -7, -10, -13, 2, 6, 9, 12},
    {-2, -5,  -8, -13, 1, 4, 7, 12},
    {-2, -4,  -6, -13, 1, 3, 5, 12},
    {-3, -6,  -8, -12, 2, 5, 7, 11},
    {-3, -7,  -9, -11, 2, 6, 8, 10},
    {-4, -7,  -8, -11, 3, 6, 7, 10},
    {-3, -5,  -8, -11, 2, 4, 7, 10},
    {-2, -6,  -8, -10, 1, 5, 7,  9},
    {-2, -5,  -8, -10, 1, 4, 7,  9},
    {-2, -4,  -8, -10, 1, 3, 7,  9},
    {-2, -5,  -7, -10, 1, 4, 6,  9},
    {-3, -4,  -7, -10, 2, 3, 6,  9},
    {-1, -2,  -3, -10, 0, 1, 2,  9},
    {-4, -6,  -8,  -9, 3, 5, 7,  8},
    {-3, -5,  -7,  -9, 2, 4, 6,  8},
};

constexpr std::uint8_t clamp8(int v) noexcept { return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); }
constexpr int clamp_i(int v, int lo, int hi) noexcept { return v < lo ? lo : v > hi ? hi : v; }
constexpr int sext3(std::uint32_t v) noexcept { return (v & 4u) != 0 ? static_cast<int>(v) - 8 : static_cast<int>(v); }
constexpr int exp4(int v) noexcept { return (v << 4) | v; }
constexpr int exp5(int v) noexcept { return (v << 3) | (v >> 2); }
constexpr int exp6(int v) noexcept { return (v << 2) | (v >> 4); }
constexpr int exp7(int v) noexcept { return (v << 1) | (v >> 6); }

std::uint32_t load_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}
void store_be32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::uint8_t>(v & 0xFFu);
}

int sq_rgb(int r0, int g0, int b0, int r1, int g1, int b1) noexcept {
    const int dr = r0 - r1, dg = g0 - g1, db = b0 - b1;
    return dr * dr + dg * dg + db * db;
}

void write_pixel_indices(std::uint32_t& w1, const std::uint8_t idx[16]) noexcept {
    std::uint32_t lsb = 0, msb = 0;
    for (int p = 0; p < 16; ++p) {
        const int x = p >> 2, y = p & 3;
        const std::uint32_t c = idx[y * 4 + x];
        lsb |= (c & 1u) << p;
        msb |= ((c >> 1) & 1u) << p;
    }
    w1 = (msb << 16) | lsb;
}

struct Etc2Candidate {
    std::uint64_t err = std::numeric_limits<std::uint64_t>::max();
    std::uint32_t w0 = 0, w1 = 0;
};

void consider(Etc2Candidate& best, std::uint64_t err, std::uint32_t w0, std::uint32_t w1) noexcept {
    if (err < best.err) { best.err = err; best.w0 = w0; best.w1 = w1; }
}

// Evaluates one 2x4 or 4x2 subblock base colour across all 8 modifier tables; returns best table, error and pixel indices.
std::uint64_t eval_subblock(const std::uint8_t* rgba, int flip, int sub, int br, int bg, int bb, int& out_table, std::uint8_t out_idx[16]) noexcept {
    std::uint64_t best_err = std::numeric_limits<std::uint64_t>::max();
    int best_t = 0;
    std::uint8_t tmp[16] = {};
    for (int t = 0; t < 8; ++t) {
        int pal[4][3];
        for (int k = 0; k < 4; ++k) {
            const int m = kEtcModifier[t][k];
            pal[k][0] = clamp_i(br + m, 0, 255);
            pal[k][1] = clamp_i(bg + m, 0, 255);
            pal[k][2] = clamp_i(bb + m, 0, 255);
        }
        std::uint64_t err = 0;
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                const int s = flip != 0 ? (y >> 1) : (x >> 1);
                if (s != sub) continue;
                const std::uint8_t* px = rgba + (y * 4 + x) * 4;
                int best_k = 0;
                int best_d = std::numeric_limits<int>::max();
                for (int k = 0; k < 4; ++k) {
                    const int d = sq_rgb(px[0], px[1], px[2], pal[k][0], pal[k][1], pal[k][2]);
                    if (d < best_d) { best_d = d; best_k = k; }
                }
                err += static_cast<std::uint64_t>(best_d);
                tmp[y * 4 + x] = static_cast<std::uint8_t>(best_k);
                if (err >= best_err) break;
            }
            if (err >= best_err) break;
        }
        if (err < best_err) {
            best_err = err;
            best_t = t;
            for (int i = 0; i < 16; ++i) {
                const int x = i & 3, y = i >> 2;
                if ((flip != 0 ? (y >> 1) : (x >> 1)) == sub) out_idx[i] = tmp[i];
            }
        }
    }
    out_table = best_t;
    return best_err;
}

void subblock_mean(const std::uint8_t* rgba, int flip, int sub, int out_rgb[3]) noexcept {
    int sr = 0, sg = 0, sb = 0;
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        if ((flip != 0 ? (y >> 1) : (x >> 1)) != sub) continue;
        const std::uint8_t* px = rgba + (y * 4 + x) * 4;
        sr += px[0]; sg += px[1]; sb += px[2];
    }
    out_rgb[0] = (sr + 4) >> 3;
    out_rgb[1] = (sg + 4) >> 3;
    out_rgb[2] = (sb + 4) >> 3;
}

// Quantises 0..255 to nearest n-bit value using exact integer rounding.
constexpr int quant4(int v) noexcept { return clamp_i((v * 15 + 127) / 255, 0, 15); }
constexpr int quant5(int v) noexcept { return clamp_i((v * 31 + 127) / 255, 0, 31); }
constexpr int quant6(int v) noexcept { return clamp_i((v * 63 + 127) / 255, 0, 63); }
constexpr int quant7(int v) noexcept { return clamp_i((v * 127 + 127) / 255, 0, 127); }

void try_individual(const std::uint8_t* rgba, int quality, Etc2Candidate& best) noexcept {
    for (int flip = 0; flip < 2; ++flip) {
        int m0[3], m1[3];
        subblock_mean(rgba, flip, 0, m0);
        subblock_mean(rgba, flip, 1, m1);
        int c[2][3] = {
            {quant4(m0[0]), quant4(m0[1]), quant4(m0[2])},
            {quant4(m1[0]), quant4(m1[1]), quant4(m1[2])},
        };
        int t[2] = {0, 0};
        std::uint8_t idx[16] = {};
        std::uint64_t e[2] = {
            eval_subblock(rgba, flip, 0, exp4(c[0][0]), exp4(c[0][1]), exp4(c[0][2]), t[0], idx),
            eval_subblock(rgba, flip, 1, exp4(c[1][0]), exp4(c[1][1]), exp4(c[1][2]), t[1], idx),
        };
        const int rounds = quality >= 2 ? 2 : quality == 1 ? 1 : 0;
        for (int pass = 0; pass < rounds; ++pass) {
            for (int s = 0; s < 2; ++s) {
                for (int ch = 0; ch < 3; ++ch) {
                    for (int step : {-1, 1}) {
                        const int nv = c[s][ch] + step;
                        if (nv < 0 || nv > 15) continue;
                        int cand[3] = {c[s][0], c[s][1], c[s][2]};
                        cand[ch] = nv;
                        int nt = 0;
                        std::uint8_t nidx[16] = {};
                        const std::uint64_t ne = eval_subblock(rgba, flip, s, exp4(cand[0]), exp4(cand[1]), exp4(cand[2]), nt, nidx);
                        if (ne < e[s]) {
                            e[s] = ne;
                            c[s][ch] = nv;
                            t[s] = nt;
                            for (int i = 0; i < 16; ++i) {
                                const int x = i & 3, y = i >> 2;
                                if ((flip != 0 ? (y >> 1) : (x >> 1)) == s) idx[i] = nidx[i];
                            }
                        }
                    }
                }
            }
        }
        const std::uint32_t w0 = (static_cast<std::uint32_t>(c[0][0]) << 28) | (static_cast<std::uint32_t>(c[1][0]) << 24) |
                                 (static_cast<std::uint32_t>(c[0][1]) << 20) | (static_cast<std::uint32_t>(c[1][1]) << 16) |
                                 (static_cast<std::uint32_t>(c[0][2]) << 12) | (static_cast<std::uint32_t>(c[1][2]) << 8) |
                                 (static_cast<std::uint32_t>(t[0]) << 5) | (static_cast<std::uint32_t>(t[1]) << 2) |
                                 static_cast<std::uint32_t>(flip);
        std::uint32_t w1 = 0;
        write_pixel_indices(w1, idx);
        consider(best, e[0] + e[1], w0, w1);
    }
}

void try_differential(const std::uint8_t* rgba, int quality, Etc2Candidate& best) noexcept {
    for (int flip = 0; flip < 2; ++flip) {
        int m0[3], m1[3];
        subblock_mean(rgba, flip, 0, m0);
        subblock_mean(rgba, flip, 1, m1);
        int c0[3] = {quant5(m0[0]), quant5(m0[1]), quant5(m0[2])};
        int c1[3] = {quant5(m1[0]), quant5(m1[1]), quant5(m1[2])};
        // Clamp delta into [-4, 3] so differential mode never overflows into T/H/Planar.
        int d[3];
        for (int ch = 0; ch < 3; ++ch) {
            d[ch] = clamp_i(c1[ch] - c0[ch], -4, 3);
            c1[ch] = clamp_i(c0[ch] + d[ch], 0, 31);
            d[ch] = c1[ch] - c0[ch];
        }
        int t0 = 0, t1 = 0;
        std::uint8_t idx[16] = {};
        std::uint64_t e0 = eval_subblock(rgba, flip, 0, exp5(c0[0]), exp5(c0[1]), exp5(c0[2]), t0, idx);
        std::uint64_t e1 = eval_subblock(rgba, flip, 1, exp5(c1[0]), exp5(c1[1]), exp5(c1[2]), t1, idx);
        const int rounds = quality >= 2 ? 2 : quality == 1 ? 1 : 0;
        for (int pass = 0; pass < rounds; ++pass) {
            for (int ch = 0; ch < 3; ++ch) {
                for (int step : {-1, 1}) {
                    const int nc0 = c0[ch] + step;
                    if (nc0 >= 0 && nc0 <= 31) {
                        const int nd = c1[ch] - nc0;
                        if (nd >= -4 && nd <= 3) {
                            int cand[3] = {c0[0], c0[1], c0[2]};
                            cand[ch] = nc0;
                            int nt = 0;
                            std::uint8_t nidx[16] = {};
                            const std::uint64_t ne = eval_subblock(rgba, flip, 0, exp5(cand[0]), exp5(cand[1]), exp5(cand[2]), nt, nidx);
                            if (ne < e0) {
                                e0 = ne; c0[ch] = nc0; d[ch] = nd; t0 = nt;
                                for (int i = 0; i < 16; ++i) if ((flip != 0 ? (i >> 3) : ((i & 3) >> 1)) == 0) idx[i] = nidx[i];
                            }
                        }
                    }
                    const int nc1 = c1[ch] + step;
                    if (nc1 >= 0 && nc1 <= 31) {
                        const int nd = nc1 - c0[ch];
                        if (nd >= -4 && nd <= 3) {
                            int cand[3] = {c1[0], c1[1], c1[2]};
                            cand[ch] = nc1;
                            int nt = 0;
                            std::uint8_t nidx[16] = {};
                            const std::uint64_t ne = eval_subblock(rgba, flip, 1, exp5(cand[0]), exp5(cand[1]), exp5(cand[2]), nt, nidx);
                            if (ne < e1) {
                                e1 = ne; c1[ch] = nc1; d[ch] = nd; t1 = nt;
                                for (int i = 0; i < 16; ++i) if ((flip != 0 ? (i >> 3) : ((i & 3) >> 1)) == 1) idx[i] = nidx[i];
                            }
                        }
                    }
                }
            }
        }
        const std::uint32_t w0 = (static_cast<std::uint32_t>(c0[0]) << 27) | (static_cast<std::uint32_t>(d[0] & 7) << 24) |
                                 (static_cast<std::uint32_t>(c0[1]) << 19) | (static_cast<std::uint32_t>(d[1] & 7) << 16) |
                                 (static_cast<std::uint32_t>(c0[2]) << 11) | (static_cast<std::uint32_t>(d[2] & 7) << 8) |
                                 (static_cast<std::uint32_t>(t0) << 5) | (static_cast<std::uint32_t>(t1) << 2) |
                                 2u | static_cast<std::uint32_t>(flip);
        std::uint32_t w1 = 0;
        write_pixel_indices(w1, idx);
        consider(best, e0 + e1, w0, w1);
    }
}

std::uint64_t eval_planar_rgb(const std::uint8_t* rgba, int ro, int go, int bo, int rh, int gh, int bh, int rv, int gv, int bv) noexcept {
    const int o[3] = {exp6(ro), exp7(go), exp6(bo)};
    const int h[3] = {exp6(rh), exp7(gh), exp6(bh)};
    const int v[3] = {exp6(rv), exp7(gv), exp6(bv)};
    std::uint64_t err = 0;
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        const std::uint8_t* px = rgba + (y * 4 + x) * 4;
        const int r = clamp_i((x * (h[0] - o[0]) + y * (v[0] - o[0]) + 4 * o[0] + 2) >> 2, 0, 255);
        const int g = clamp_i((x * (h[1] - o[1]) + y * (v[1] - o[1]) + 4 * o[1] + 2) >> 2, 0, 255);
        const int b = clamp_i((x * (h[2] - o[2]) + y * (v[2] - o[2]) + 4 * o[2] + 2) >> 2, 0, 255);
        err += static_cast<std::uint64_t>(sq_rgb(px[0], px[1], px[2], r, g, b));
    }
    return err;
}

void try_planar(const std::uint8_t* rgba, int quality, Etc2Candidate& best) noexcept {
    // Exact integer least-squares plane fit over x,y in {0,1,2,3}: sum(x)=24, sum(x^2)=56, sum(xy)=36.
    int o[3], h[3], v[3];
    for (int ch = 0; ch < 3; ++ch) {
        int s = 0, sx = 0, sy = 0;
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            const int c = rgba[(y * 4 + x) * 4 + ch];
            s += c;
            sx += x * c;
            sy += y * c;
        }
        // Normal equations: 16*a + 24*bx + 24*by = s; 24*a + 56*bx + 36*by = sx; 24*a + 36*bx + 56*by = sy.
        // Solution scaled by 80: bx80 = 4*sx - 6*s; by80 = 4*sy - 6*s; a80 = 5*s - 6*bx80/4... exact: a80 = 23*s - 6*sx - 6*sy.
        const int bx80 = 4 * sx - 6 * s;
        const int by80 = 4 * sy - 6 * s;
        const int a80 = 23 * s - 6 * sx - 6 * sy;
        const int o_val = (a80 + 40) / 80;
        const int h_val = (a80 + 4 * bx80 + 40) / 80;
        const int v_val = (a80 + 4 * by80 + 40) / 80;
        if (ch == 1) {
            o[ch] = quant7(o_val); h[ch] = quant7(h_val); v[ch] = quant7(v_val);
        } else {
            o[ch] = quant6(o_val); h[ch] = quant6(h_val); v[ch] = quant6(v_val);
        }
    }
    std::uint64_t err = eval_planar_rgb(rgba, o[0], o[1], o[2], h[0], h[1], h[2], v[0], v[1], v[2]);
    const int rounds = quality >= 2 ? 2 : quality == 1 ? 1 : 0;
    for (int pass = 0; pass < rounds; ++pass) {
        for (int ch = 0; ch < 3; ++ch) {
            const int lim = ch == 1 ? 127 : 63;
            int* const vars[3] = {&o[ch], &h[ch], &v[ch]};
            for (int vi = 0; vi < 3; ++vi) {
                for (int step : {-1, 1}) {
                    const int nv = *vars[vi] + step;
                    if (nv < 0 || nv > lim) continue;
                    const int old = *vars[vi];
                    *vars[vi] = nv;
                    const std::uint64_t ne = eval_planar_rgb(rgba, o[0], o[1], o[2], h[0], h[1], h[2], v[0], v[1], v[2]);
                    if (ne < err) err = ne;
                    else *vars[vi] = old;
                }
            }
        }
    }
    // Pack Planar w0/w1 forcing R+dR valid, G+dG valid, and B+dB overflow (diff = 1).
    const std::uint32_t ro = static_cast<std::uint32_t>(o[0]), go = static_cast<std::uint32_t>(o[1]), bo = static_cast<std::uint32_t>(o[2]);
    const std::uint32_t rh = static_cast<std::uint32_t>(h[0]), gh = static_cast<std::uint32_t>(h[1]), bh = static_cast<std::uint32_t>(h[2]);
    const std::uint32_t rv = static_cast<std::uint32_t>(v[0]), gv = static_cast<std::uint32_t>(v[1]), bv = static_cast<std::uint32_t>(v[2]);
    const std::uint32_t dr_sign = (ro >> 1) & 1u;   // bit 58 = ro[1] -> set R[4] (bit 63) = dr_sign so R+dR stays in [0..31]
    const std::uint32_t dg_sign = (go >> 1) & 1u;   // bit 50 = go[1] -> set G[4] (bit 55) = dg_sign so G+dG stays in [0..31]
    const std::uint32_t b_lo = (bo >> 3) & 3u;      // bits 44..43
    const std::uint32_t db_lo = (bo >> 1) & 3u;     // bits 41..40
    const bool neg_b = (b_lo + db_lo) < 4u;
    const std::uint32_t b_hi = neg_b ? 0u : 7u;     // bits 47..45
    const std::uint32_t db_sign = neg_b ? 1u : 0u;  // bit 42
    const std::uint32_t w0 = (dr_sign << 31) | (ro << 25) | ((go >> 6) << 24) | (dg_sign << 23) | ((go & 63u) << 17) |
                             ((bo >> 5) << 16) | (b_hi << 13) | (b_lo << 11) | (db_sign << 10) | ((bo & 7u) << 7) |
                             ((rh >> 1) << 2) | 2u | (rh & 1u);
    const std::uint32_t w1 = (gh << 25) | (bh << 19) | (rv << 13) | (gv << 6) | bv;
    consider(best, err, w0, w1);
}

std::uint64_t eval_palette4(const std::uint8_t* rgba, const int pal[4][3], std::uint8_t out_idx[16]) noexcept {
    std::uint64_t err = 0;
    for (int i = 0; i < 16; ++i) {
        const std::uint8_t* px = rgba + i * 4;
        int best_k = 0;
        int best_d = std::numeric_limits<int>::max();
        for (int k = 0; k < 4; ++k) {
            const int d = sq_rgb(px[0], px[1], px[2], pal[k][0], pal[k][1], pal[k][2]);
            if (d < best_d) { best_d = d; best_k = k; }
        }
        err += static_cast<std::uint64_t>(best_d);
        out_idx[i] = static_cast<std::uint8_t>(best_k);
    }
    return err;
}

// Finds two 4-bit cluster centres by exact integer 2-means split along the widest colour channel.
void find_two_clusters4(const std::uint8_t* rgba, int quality, int c0[3], int c1[3]) noexcept {
    int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
    for (int i = 0; i < 16; ++i) for (int ch = 0; ch < 3; ++ch) {
        lo[ch] = std::min<int>(lo[ch], rgba[i * 4 + ch]);
        hi[ch] = std::max<int>(hi[ch], rgba[i * 4 + ch]);
    }
    int axis = 0;
    if (hi[1] - lo[1] > hi[axis] - lo[axis]) axis = 1;
    if (hi[2] - lo[2] > hi[axis] - lo[axis]) axis = 2;
    const int mid = (lo[axis] + hi[axis]) >> 1;
    int sum[2][3] = {}, cnt[2] = {};
    for (int i = 0; i < 16; ++i) {
        const int g = rgba[i * 4 + axis] > mid ? 1 : 0;
        for (int ch = 0; ch < 3; ++ch) sum[g][ch] += rgba[i * 4 + ch];
        ++cnt[g];
    }
    int m[2][3];
    for (int g = 0; g < 2; ++g) {
        for (int ch = 0; ch < 3; ++ch) m[g][ch] = cnt[g] > 0 ? (sum[g][ch] + (cnt[g] >> 1)) / cnt[g] : lo[ch];
    }
    const int iters = quality >= 1 ? 3 : 1;
    for (int it = 0; it < iters; ++it) {
        int ns[2][3] = {}, nc[2] = {};
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t* px = rgba + i * 4;
            const int d0 = sq_rgb(px[0], px[1], px[2], m[0][0], m[0][1], m[0][2]);
            const int d1 = sq_rgb(px[0], px[1], px[2], m[1][0], m[1][1], m[1][2]);
            const int g = d1 < d0 ? 1 : 0;
            for (int ch = 0; ch < 3; ++ch) ns[g][ch] += px[ch];
            ++nc[g];
        }
        if (nc[0] == 0 || nc[1] == 0) break;
        for (int g = 0; g < 2; ++g) for (int ch = 0; ch < 3; ++ch) m[g][ch] = (ns[g][ch] + (nc[g] >> 1)) / nc[g];
    }
    for (int ch = 0; ch < 3; ++ch) { c0[ch] = quant4(m[0][ch]); c1[ch] = quant4(m[1][ch]); }
}

void try_t_and_h(const std::uint8_t* rgba, int quality, Etc2Candidate& best) noexcept {
    int c0[3], c1[3];
    find_two_clusters4(rgba, quality, c0, c1);
    // Try both orientations of (c0, c1) for T mode (c0 is standalone, c1 gets +/- d) and H mode.
    for (int swap = 0; swap < 2; ++swap) {
        const int* a = swap == 0 ? c0 : c1;
        const int* b = swap == 0 ? c1 : c0;
        const int ar = exp4(a[0]), ag = exp4(a[1]), ab = exp4(a[2]);
        const int br = exp4(b[0]), bg = exp4(b[1]), bb = exp4(b[2]);
        // T mode
        for (int di = 0; di < 8; ++di) {
            const int d = kEtcDistance[di];
            const int pal[4][3] = {
                {ar, ag, ab},
                {clamp_i(br + d, 0, 255), clamp_i(bg + d, 0, 255), clamp_i(bb + d, 0, 255)},
                {br, bg, bb},
                {clamp_i(br - d, 0, 255), clamp_i(bg - d, 0, 255), clamp_i(bb - d, 0, 255)},
            };
            std::uint8_t idx[16] = {};
            const std::uint64_t err = eval_palette4(rgba, pal, idx);
            if (err < best.err) {
                const std::uint32_t r1a = static_cast<std::uint32_t>(a[0] >> 2) & 3u;
                const std::uint32_t r1b = static_cast<std::uint32_t>(a[0]) & 3u;
                const bool neg_r = (r1a + r1b) < 4u;
                const std::uint32_t r_hi = neg_r ? 0u : 7u;
                const std::uint32_t dr_sign = neg_r ? 1u : 0u;
                const std::uint32_t w0 = (r_hi << 29) | (r1a << 27) | (dr_sign << 26) | (r1b << 24) |
                                         (static_cast<std::uint32_t>(a[1]) << 20) | (static_cast<std::uint32_t>(a[2]) << 16) |
                                         (static_cast<std::uint32_t>(b[0]) << 12) | (static_cast<std::uint32_t>(b[1]) << 8) |
                                         (static_cast<std::uint32_t>(b[2]) << 4) | (static_cast<std::uint32_t>(di >> 1) << 2) |
                                         2u | static_cast<std::uint32_t>(di & 1);
                std::uint32_t w1 = 0;
                write_pixel_indices(w1, idx);
                consider(best, err, w0, w1);
            }
        }
        // H mode (LSB of distance index is (a_val >= b_val) ? 1 : 0)
        const int a_val = (a[0] << 8) | (a[1] << 4) | a[2];
        const int b_val = (b[0] << 8) | (b[1] << 4) | b[2];
        const int d_lsb = a_val >= b_val ? 1 : 0;
        for (int di_hi = 0; di_hi < 4; ++di_hi) {
            const int di = (di_hi << 1) | d_lsb;
            const int d = kEtcDistance[di];
            const int pal[4][3] = {
                {clamp_i(ar + d, 0, 255), clamp_i(ag + d, 0, 255), clamp_i(ab + d, 0, 255)},
                {clamp_i(ar - d, 0, 255), clamp_i(ag - d, 0, 255), clamp_i(ab - d, 0, 255)},
                {clamp_i(br + d, 0, 255), clamp_i(bg + d, 0, 255), clamp_i(bb + d, 0, 255)},
                {clamp_i(br - d, 0, 255), clamp_i(bg - d, 0, 255), clamp_i(bb - d, 0, 255)},
            };
            std::uint8_t idx[16] = {};
            const std::uint64_t err = eval_palette4(rgba, pal, idx);
            if (err < best.err) {
                const std::uint32_t r1 = static_cast<std::uint32_t>(a[0]);
                const std::uint32_t g1a = static_cast<std::uint32_t>(a[1] >> 1) & 7u;
                const std::uint32_t g1b = static_cast<std::uint32_t>(a[1]) & 1u;
                const std::uint32_t b1a = static_cast<std::uint32_t>(a[2] >> 3) & 1u;
                const std::uint32_t b1b = static_cast<std::uint32_t>(a[2]) & 7u;
                const std::uint32_t dr_sign = (g1a >> 2) & 1u;   // R[4] = dR[2] keeps R+dR valid
                const std::uint32_t g_lo = (g1b << 1) | b1a;     // bits 52..51
                const std::uint32_t dg_lo = (b1b >> 1) & 3u;     // bits 49..48
                const bool neg_g = (g_lo + dg_lo) < 4u;
                const std::uint32_t g_hi = neg_g ? 0u : 7u;      // bits 55..53
                const std::uint32_t dg_sign = neg_g ? 1u : 0u;   // bit 50
                const std::uint32_t da = static_cast<std::uint32_t>(di_hi >> 1) & 1u;
                const std::uint32_t db = static_cast<std::uint32_t>(di_hi) & 1u;
                const std::uint32_t w0 = (dr_sign << 31) | (r1 << 27) | (g1a << 24) | (g_hi << 21) | (g1b << 20) |
                                         (b1a << 19) | (dg_sign << 18) | (b1b << 15) |
                                         (static_cast<std::uint32_t>(b[0]) << 11) | (static_cast<std::uint32_t>(b[1]) << 7) |
                                         (static_cast<std::uint32_t>(b[2]) << 3) | (da << 2) | 2u | db;
                std::uint32_t w1 = 0;
                write_pixel_indices(w1, idx);
                consider(best, err, w0, w1);
            }
        }
    }
}

void pack_eac_block(std::uint8_t base, int mult, int table, const std::uint8_t idx[16], std::uint8_t* out8) noexcept {
    out8[0] = base;
    out8[1] = static_cast<std::uint8_t>(((mult & 15) << 4) | (table & 15));
    std::uint64_t bits = 0;
    for (int p = 0; p < 16; ++p) {
        const int x = p >> 2, y = p & 3;
        bits = (bits << 3) | static_cast<std::uint64_t>(idx[y * 4 + x] & 7u);
    }
    for (int i = 0; i < 6; ++i) out8[2 + i] = static_cast<std::uint8_t>((bits >> (40 - 8 * i)) & 0xFFu);
}

// Encodes 16 8-bit values into an EAC 8-bit alpha block (for ETC2 RGBA8).
void encode_eac_alpha8(const std::uint8_t vals[16], std::uint8_t* out8, int quality) noexcept {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) { lo = std::min<int>(lo, vals[i]); hi = std::max<int>(hi, vals[i]); }
    if (lo == hi) {
        const std::uint8_t zeros[16] = {};
        pack_eac_block(static_cast<std::uint8_t>(lo), 0, 0, zeros, out8);
        return;
    }
    std::uint64_t best_err = std::numeric_limits<std::uint64_t>::max();
    int best_base = lo, best_mult = 1, best_tab = 0;
    std::uint8_t best_idx[16] = {};
    const int span = hi - lo;
    const int mult_pad = quality >= 2 ? 15 : quality == 1 ? 2 : 1;
    for (int tab = 0; tab < 16; ++tab) {
        const int min_m = kEacModifier[tab][3], max_m = kEacModifier[tab][7];
        const int range_m = max_m - min_m;
        const int est_mult = clamp_i((span + (range_m >> 1)) / range_m, 1, 15);
        const int m_lo = quality >= 2 ? 1 : std::max(1, est_mult - mult_pad);
        const int m_hi = quality >= 2 ? 15 : std::min(15, est_mult + mult_pad);
        for (int mult = m_lo; mult <= m_hi; ++mult) {
            const int base0 = clamp_i((lo * max_m - hi * min_m + (range_m >> 1)) / range_m, 0, 255);
            const int b_lo = quality >= 1 ? std::max(0, base0 - 2) : base0;
            const int b_hi = quality >= 1 ? std::min(255, base0 + 2) : base0;
            for (int base = b_lo; base <= b_hi; ++base) {
                int pal[8];
                for (int k = 0; k < 8; ++k) pal[k] = clamp_i(base + kEacModifier[tab][k] * mult, 0, 255);
                std::uint64_t err = 0;
                std::uint8_t idx[16] = {};
                for (int i = 0; i < 16; ++i) {
                    int bk = 0, bd = 1 << 20;
                    for (int k = 0; k < 8; ++k) {
                        const int diff = static_cast<int>(vals[i]) - pal[k];
                        const int d = diff * diff;
                        if (d < bd) { bd = d; bk = k; }
                    }
                    err += static_cast<std::uint64_t>(bd);
                    idx[i] = static_cast<std::uint8_t>(bk);
                    if (err >= best_err) break;
                }
                if (err < best_err) {
                    best_err = err;
                    best_base = base;
                    best_mult = mult;
                    best_tab = tab;
                    std::memcpy(best_idx, idx, 16);
                    if (best_err == 0) { pack_eac_block(static_cast<std::uint8_t>(best_base), best_mult, best_tab, best_idx, out8); return; }
                }
            }
        }
    }
    pack_eac_block(static_cast<std::uint8_t>(best_base), best_mult, best_tab, best_idx, out8);
}

void decode_eac_alpha8(const std::uint8_t* in8, std::uint8_t out[16]) noexcept {
    const int base = in8[0];
    const int mult = (in8[1] >> 4) & 15;
    const int tab = in8[1] & 15;
    std::uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits = (bits << 8) | in8[2 + i];
    for (int p = 0; p < 16; ++p) {
        const int x = p >> 2, y = p & 3;
        const int idx = static_cast<int>((bits >> (45 - 3 * p)) & 7u);
        out[y * 4 + x] = clamp8(base + kEacModifier[tab][idx] * mult);
    }
}

void decode_eac_r11_u16(const std::uint8_t* in8, std::uint16_t out11[16]) noexcept {
    const int base8 = static_cast<int>(in8[0]) * 8 + 4;
    const int mult = (in8[1] >> 4) & 15;
    const int tab = in8[1] & 15;
    const int scale = mult == 0 ? 1 : mult * 8;
    std::uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits = (bits << 8) | in8[2 + i];
    for (int p = 0; p < 16; ++p) {
        const int x = p >> 2, y = p & 3;
        const int idx = static_cast<int>((bits >> (45 - 3 * p)) & 7u);
        out11[y * 4 + x] = static_cast<std::uint16_t>(clamp_i(base8 + kEacModifier[tab][idx] * scale, 0, 2047));
    }
}

}  // namespace

void encode_etc2_rgb_block(const std::uint8_t* rgba, std::uint8_t* out8, int quality) {
    Etc2Candidate best;
    try_differential(rgba, quality, best);
    if (best.err > 0) try_planar(rgba, quality, best);
    if (best.err > 0) try_individual(rgba, quality, best);
    if (best.err > 0) try_t_and_h(rgba, quality, best);
    store_be32(out8, best.w0);
    store_be32(out8 + 4, best.w1);
}

void decode_etc2_rgb_block(const std::uint8_t* in8, std::uint8_t* rgba) {
    const std::uint32_t w0 = load_be32(in8);
    const std::uint32_t w1 = load_be32(in8 + 4);
    const bool diff = ((w0 >> 1) & 1u) != 0;
    if (diff) {
        const int r = static_cast<int>((w0 >> 27) & 31u), dr = sext3((w0 >> 24) & 7u);
        const int g = static_cast<int>((w0 >> 19) & 31u), dg = sext3((w0 >> 16) & 7u);
        const int b = static_cast<int>((w0 >> 11) & 31u), db = sext3((w0 >> 8) & 7u);
        if (r + dr < 0 || r + dr > 31) {
            // T mode
            const int r1 = static_cast<int>((((w0 >> 27) & 3u) << 2) | ((w0 >> 24) & 3u));
            const int g1 = static_cast<int>((w0 >> 20) & 15u), b1 = static_cast<int>((w0 >> 16) & 15u);
            const int r2 = static_cast<int>((w0 >> 12) & 15u), g2 = static_cast<int>((w0 >> 8) & 15u), b2 = static_cast<int>((w0 >> 4) & 15u);
            const int d = kEtcDistance[(((w0 >> 2) & 3u) << 1) | (w0 & 1u)];
            const int c0[3] = {exp4(r1), exp4(g1), exp4(b1)}, c1[3] = {exp4(r2), exp4(g2), exp4(b2)};
            const std::uint8_t pal[4][3] = {
                {clamp8(c0[0]), clamp8(c0[1]), clamp8(c0[2])},
                {clamp8(c1[0] + d), clamp8(c1[1] + d), clamp8(c1[2] + d)},
                {clamp8(c1[0]), clamp8(c1[1]), clamp8(c1[2])},
                {clamp8(c1[0] - d), clamp8(c1[1] - d), clamp8(c1[2] - d)},
            };
            for (int p = 0; p < 16; ++p) {
                const int x = p >> 2, y = p & 3;
                const std::uint32_t idx = (((w1 >> (p + 16)) & 1u) << 1) | ((w1 >> p) & 1u);
                std::uint8_t* dst = rgba + (y * 4 + x) * 4;
                dst[0] = pal[idx][0]; dst[1] = pal[idx][1]; dst[2] = pal[idx][2]; dst[3] = 255;
            }
            return;
        }
        if (g + dg < 0 || g + dg > 31) {
            // H mode
            const int r1 = static_cast<int>((w0 >> 27) & 15u);
            const int g1 = static_cast<int>((((w0 >> 24) & 7u) << 1) | ((w0 >> 20) & 1u));
            const int b1 = static_cast<int>((((w0 >> 19) & 1u) << 3) | ((w0 >> 15) & 7u));
            const int r2 = static_cast<int>((w0 >> 11) & 15u), g2 = static_cast<int>((w0 >> 7) & 15u), b2 = static_cast<int>((w0 >> 3) & 15u);
            const int c0_v = (r1 << 8) | (g1 << 4) | b1, c1_v = (r2 << 8) | (g2 << 4) | b2;
            const std::uint32_t di = (((w0 >> 2) & 1u) << 2) | ((w0 & 1u) << 1) | (c0_v >= c1_v ? 1u : 0u);
            const int d = kEtcDistance[di];
            const int c0[3] = {exp4(r1), exp4(g1), exp4(b1)}, c1[3] = {exp4(r2), exp4(g2), exp4(b2)};
            const std::uint8_t pal[4][3] = {
                {clamp8(c0[0] + d), clamp8(c0[1] + d), clamp8(c0[2] + d)},
                {clamp8(c0[0] - d), clamp8(c0[1] - d), clamp8(c0[2] - d)},
                {clamp8(c1[0] + d), clamp8(c1[1] + d), clamp8(c1[2] + d)},
                {clamp8(c1[0] - d), clamp8(c1[1] - d), clamp8(c1[2] - d)},
            };
            for (int p = 0; p < 16; ++p) {
                const int x = p >> 2, y = p & 3;
                const std::uint32_t idx = (((w1 >> (p + 16)) & 1u) << 1) | ((w1 >> p) & 1u);
                std::uint8_t* dst = rgba + (y * 4 + x) * 4;
                dst[0] = pal[idx][0]; dst[1] = pal[idx][1]; dst[2] = pal[idx][2]; dst[3] = 255;
            }
            return;
        }
        if (b + db < 0 || b + db > 31) {
            // Planar mode
            const int ro = exp6(static_cast<int>((w0 >> 25) & 63u));
            const int go = exp7(static_cast<int>((((w0 >> 24) & 1u) << 6) | ((w0 >> 17) & 63u)));
            const int bo = exp6(static_cast<int>((((w0 >> 16) & 1u) << 5) | (((w0 >> 11) & 3u) << 3) | ((w0 >> 7) & 7u)));
            const int rh = exp6(static_cast<int>((((w0 >> 2) & 31u) << 1) | (w0 & 1u)));
            const int gh = exp7(static_cast<int>((w1 >> 25) & 127u));
            const int bh = exp6(static_cast<int>((w1 >> 19) & 63u));
            const int rv = exp6(static_cast<int>((w1 >> 13) & 63u));
            const int gv = exp7(static_cast<int>((w1 >> 6) & 127u));
            const int bv = exp6(static_cast<int>(w1 & 63u));
            for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
                std::uint8_t* dst = rgba + (y * 4 + x) * 4;
                dst[0] = clamp8((x * (rh - ro) + y * (rv - ro) + 4 * ro + 2) >> 2);
                dst[1] = clamp8((x * (gh - go) + y * (gv - go) + 4 * go + 2) >> 2);
                dst[2] = clamp8((x * (bh - bo) + y * (bv - bo) + 4 * bo + 2) >> 2);
                dst[3] = 255;
            }
            return;
        }
        // Differential mode
        const int base[2][3] = {
            {exp5(r), exp5(g), exp5(b)},
            {exp5(r + dr), exp5(g + dg), exp5(b + db)},
        };
        const int tab[2] = {static_cast<int>((w0 >> 5) & 7u), static_cast<int>((w0 >> 2) & 7u)};
        const bool flip = (w0 & 1u) != 0;
        for (int p = 0; p < 16; ++p) {
            const int x = p >> 2, y = p & 3;
            const int s = flip ? (y >> 1) : (x >> 1);
            const std::uint32_t idx = (((w1 >> (p + 16)) & 1u) << 1) | ((w1 >> p) & 1u);
            const int m = kEtcModifier[tab[s]][idx];
            std::uint8_t* dst = rgba + (y * 4 + x) * 4;
            dst[0] = clamp8(base[s][0] + m); dst[1] = clamp8(base[s][1] + m); dst[2] = clamp8(base[s][2] + m); dst[3] = 255;
        }
        return;
    }
    // Individual mode
    const int base[2][3] = {
        {exp4(static_cast<int>((w0 >> 28) & 15u)), exp4(static_cast<int>((w0 >> 20) & 15u)), exp4(static_cast<int>((w0 >> 12) & 15u))},
        {exp4(static_cast<int>((w0 >> 24) & 15u)), exp4(static_cast<int>((w0 >> 16) & 15u)), exp4(static_cast<int>((w0 >> 8) & 15u))},
    };
    const int tab[2] = {static_cast<int>((w0 >> 5) & 7u), static_cast<int>((w0 >> 2) & 7u)};
    const bool flip = (w0 & 1u) != 0;
    for (int p = 0; p < 16; ++p) {
        const int x = p >> 2, y = p & 3;
        const int s = flip ? (y >> 1) : (x >> 1);
        const std::uint32_t idx = (((w1 >> (p + 16)) & 1u) << 1) | ((w1 >> p) & 1u);
        const int m = kEtcModifier[tab[s]][idx];
        std::uint8_t* dst = rgba + (y * 4 + x) * 4;
        dst[0] = clamp8(base[s][0] + m); dst[1] = clamp8(base[s][1] + m); dst[2] = clamp8(base[s][2] + m); dst[3] = 255;
    }
}

void encode_etc2_rgba_block(const std::uint8_t* rgba, std::uint8_t* out16, int quality) {
    std::uint8_t a[16];
    for (int i = 0; i < 16; ++i) a[i] = rgba[i * 4 + 3];
    encode_eac_alpha8(a, out16, quality);
    encode_etc2_rgb_block(rgba, out16 + 8, quality);
}

void decode_etc2_rgba_block(const std::uint8_t* in16, std::uint8_t* rgba) {
    std::uint8_t a[16];
    decode_eac_alpha8(in16, a);
    decode_etc2_rgb_block(in16 + 8, rgba);
    for (int i = 0; i < 16; ++i) rgba[i * 4 + 3] = a[i];
}

void encode_eac_r11_block(const std::uint8_t* r, std::uint8_t* out8, int quality) {
    int vals[16];
    int lo = 2047, hi = 0;
    for (int i = 0; i < 16; ++i) {
        // Exact 8-bit to 11-bit UNORM expansion: ((r * 8 + (r >> 5)) * 255 + 1023) / 2047 == r for all 0..255.
        vals[i] = (static_cast<int>(r[i]) << 3) | (static_cast<int>(r[i]) >> 5);
        lo = std::min(lo, vals[i]);
        hi = std::max(hi, vals[i]);
    }
    std::uint64_t best_err = std::numeric_limits<std::uint64_t>::max();
    int best_base = 0, best_mult = 0, best_tab = 0;
    std::uint8_t best_idx[16] = {};
    // Always test mult == 0 (unit steps around base*8+4): exact for flat and very low-contrast blocks.
    {
        const int base = clamp_i(((lo + hi) / 2 - 4 + 4) / 8, 0, 255);
        const int base8 = base * 8 + 4;
        for (int tab = 0; tab < 16; ++tab) {
            std::uint64_t err = 0;
            std::uint8_t idx[16] = {};
            for (int i = 0; i < 16; ++i) {
                int bk = 0, bd = 1 << 24;
                for (int k = 0; k < 8; ++k) {
                    const int v = clamp_i(base8 + kEacModifier[tab][k], 0, 2047);
                    const int d = (vals[i] - v) * (vals[i] - v);
                    if (d < bd) { bd = d; bk = k; }
                }
                err += static_cast<std::uint64_t>(bd);
                idx[i] = static_cast<std::uint8_t>(bk);
                if (err >= best_err) break;
            }
            if (err < best_err) {
                best_err = err; best_base = base; best_mult = 0; best_tab = tab;
                std::memcpy(best_idx, idx, 16);
                if (best_err == 0) { pack_eac_block(static_cast<std::uint8_t>(best_base), 0, best_tab, best_idx, out8); return; }
            }
        }
    }
    if (hi > lo) {
        const int span = hi - lo;
        const int mult_pad = quality >= 2 ? 15 : quality == 1 ? 2 : 1;
        for (int tab = 0; tab < 16; ++tab) {
            const int min_m = kEacModifier[tab][3] * 8, max_m = kEacModifier[tab][7] * 8;
            const int range_m = max_m - min_m;
            const int est_mult = clamp_i((span + (range_m >> 1)) / range_m, 1, 15);
            const int m_lo = quality >= 2 ? 1 : std::max(1, est_mult - mult_pad);
            const int m_hi = quality >= 2 ? 15 : std::min(15, est_mult + mult_pad);
            for (int mult = m_lo; mult <= m_hi; ++mult) {
                const int target_b8 = (lo * kEacModifier[tab][7] - hi * kEacModifier[tab][3]) / (kEacModifier[tab][7] - kEacModifier[tab][3]);
                const int base0 = clamp_i((target_b8 - 4 + 4) / 8, 0, 255);
                const int b_lo = quality >= 1 ? std::max(0, base0 - 2) : base0;
                const int b_hi = quality >= 1 ? std::min(255, base0 + 2) : base0;
                for (int base = b_lo; base <= b_hi; ++base) {
                    const int base8 = base * 8 + 4;
                    int pal[8];
                    for (int k = 0; k < 8; ++k) pal[k] = clamp_i(base8 + kEacModifier[tab][k] * mult * 8, 0, 2047);
                    std::uint64_t err = 0;
                    std::uint8_t idx[16] = {};
                    for (int i = 0; i < 16; ++i) {
                        int bk = 0, bd = 1 << 24;
                        for (int k = 0; k < 8; ++k) {
                            const int diff = vals[i] - pal[k];
                            const int d = diff * diff;
                            if (d < bd) { bd = d; bk = k; }
                        }
                        err += static_cast<std::uint64_t>(bd);
                        idx[i] = static_cast<std::uint8_t>(bk);
                        if (err >= best_err) break;
                    }
                    if (err < best_err) {
                        best_err = err; best_base = base; best_mult = mult; best_tab = tab;
                        std::memcpy(best_idx, idx, 16);
                        if (best_err == 0) { pack_eac_block(static_cast<std::uint8_t>(best_base), best_mult, best_tab, best_idx, out8); return; }
                    }
                }
            }
        }
    }
    pack_eac_block(static_cast<std::uint8_t>(best_base), best_mult, best_tab, best_idx, out8);
}

void decode_eac_r11_block(const std::uint8_t* in8, std::uint8_t* r_out) {
    std::uint16_t u11[16];
    decode_eac_r11_u16(in8, u11);
    for (int i = 0; i < 16; ++i) r_out[i] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(u11[i]) * 255u + 1023u) / 2047u);
}

}  // namespace jage::assets
