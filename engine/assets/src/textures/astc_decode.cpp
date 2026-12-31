// ASTC LDR decoder for 2D blocks up to 12x12, own code after the Khronos Data Format Specification; it rounds as astcenc's reference decode.
#include <algorithm>
#include <cstring>

#include "jage/assets/texture.hpp"

#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

namespace jage::assets {
namespace {

struct Bits {
    const std::uint8_t* b;
    std::uint32_t at(std::uint32_t pos, std::uint32_t n) const {
        std::uint32_t v = 0;
        for (std::uint32_t i = 0; i < n; ++i) if (pos + i < 128) v |= static_cast<std::uint32_t>((b[(pos + i) >> 3] >> ((pos + i) & 7)) & 1u) << i;
        return v;
    }
};

// Integer sequence encodings: index -> (trits, quints, bits); levels 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 256.
struct Ise { std::uint8_t trits, quints, bits; };
constexpr Ise kIse[21] = {{0, 0, 1}, {1, 0, 0}, {0, 0, 2}, {0, 1, 0}, {1, 0, 1}, {0, 0, 3}, {0, 1, 1}, {1, 0, 2}, {0, 0, 4}, {0, 1, 2}, {1, 0, 3},
                          {0, 0, 5}, {0, 1, 3}, {1, 0, 4}, {0, 0, 6}, {0, 1, 4}, {1, 0, 5}, {0, 0, 7}, {0, 1, 5}, {1, 0, 6}, {0, 0, 8}};

std::uint32_t ise_bits(std::uint32_t count, std::uint32_t range) {
    const Ise& q = kIse[range];
    std::uint32_t n = count * q.bits;
    if (q.trits) n += (8 * count + 4) / 5;
    if (q.quints) n += (7 * count + 2) / 3;
    return n;
}

// Reads `count` values of `range` from `pos` on; bits past `pos + ise_bits` read as zero, as a truncated last group.
void ise_decode(const Bits& src, std::uint32_t pos, std::uint32_t count, std::uint32_t range, std::uint8_t* out_value, std::uint8_t* out_bits) {
    const Ise& q = kIse[range];
    const std::uint32_t end = pos + ise_bits(count, range);
    auto read = [&](std::uint32_t n) { std::uint32_t v = 0; for (std::uint32_t i = 0; i < n; ++i, ++pos) if (pos < end) v |= src.at(pos, 1) << i; return v; };
    if (q.trits) {
        for (std::uint32_t g = 0; g < count; g += 5) {
            std::uint32_t m[5], t = 0;
            m[0] = read(q.bits); t |= read(2);
            m[1] = read(q.bits); t |= read(2) << 2;
            m[2] = read(q.bits); t |= read(1) << 4;
            m[3] = read(q.bits); t |= read(2) << 5;
            m[4] = read(q.bits); t |= read(1) << 7;
            std::uint32_t c, tr[5];
            if (((t >> 2) & 7) == 7) { c = ((t >> 5) & 7) << 2 | (t & 3); tr[4] = 2; tr[3] = 2; }
            else {
                c = t & 0x1F;
                if (((t >> 5) & 3) == 3) { tr[4] = 2; tr[3] = (t >> 7) & 1; }
                else { tr[4] = (t >> 7) & 1; tr[3] = (t >> 5) & 3; }
            }
            if ((c & 3) == 3) { tr[2] = 2; tr[1] = (c >> 4) & 1; tr[0] = ((c >> 3) & 1) << 1 | ((c >> 2) & 1 & ~(c >> 3) & 1); }
            else if (((c >> 2) & 3) == 3) { tr[2] = 2; tr[1] = 2; tr[0] = c & 3; }
            else { tr[2] = (c >> 4) & 1; tr[1] = (c >> 2) & 3; tr[0] = ((c >> 1) & 1) << 1 | (c & 1 & ~(c >> 1) & 1); }
            for (std::uint32_t i = 0; i < 5 && g + i < count; ++i) { out_value[g + i] = static_cast<std::uint8_t>(tr[i]); out_bits[g + i] = static_cast<std::uint8_t>(m[i]); }
        }
    } else if (q.quints) {
        for (std::uint32_t g = 0; g < count; g += 3) {
            std::uint32_t m[3], t = 0;
            m[0] = read(q.bits); t |= read(3);
            m[1] = read(q.bits); t |= read(2) << 3;
            m[2] = read(q.bits); t |= read(2) << 5;
            std::uint32_t qu[3];
            if (((t >> 1) & 3) == 3 && ((t >> 5) & 3) == 0) {
                qu[2] = (t & 1) << 2 | (((t >> 4) & 1) & ~t & 1) << 1 | (((t >> 3) & 1) & ~t & 1);
                qu[1] = 4; qu[0] = 4;
            } else {
                std::uint32_t c;
                if (((t >> 1) & 3) == 3) { qu[2] = 4; c = ((t >> 3) & 3) << 3 | ((~(t >> 5)) & 3) << 1 | (t & 1); }
                else { qu[2] = (t >> 5) & 3; c = t & 0x1F; }
                if ((c & 7) == 5) { qu[1] = 4; qu[0] = (c >> 3) & 3; }
                else { qu[1] = (c >> 3) & 3; qu[0] = c & 7; }
            }
            for (std::uint32_t i = 0; i < 3 && g + i < count; ++i) { out_value[g + i] = static_cast<std::uint8_t>(qu[i]); out_bits[g + i] = static_cast<std::uint8_t>(m[i]); }
        }
    } else {
        for (std::uint32_t i = 0; i < count; ++i) { out_value[i] = 0; out_bits[i] = static_cast<std::uint8_t>(read(q.bits)); }
    }
}

std::uint32_t replicate(std::uint32_t v, std::uint32_t from, std::uint32_t to) {
    std::uint32_t out = 0;
    std::int32_t shift = static_cast<std::int32_t>(to) - static_cast<std::int32_t>(from);
    while (shift > -static_cast<std::int32_t>(from)) {
        out |= shift >= 0 ? v << shift : v >> -shift;
        shift -= static_cast<std::int32_t>(from);
    }
    return out & ((1u << to) - 1u);
}

// Colour endpoint values to 0..255 (section "Color endpoint unquantization").
std::uint32_t unquant_color(std::uint32_t range, std::uint32_t d, std::uint32_t m) {
    const Ise& q = kIse[range];
    if (!q.trits && !q.quints) return replicate(m, q.bits, 8);
    const std::uint32_t a = (m & 1) ? 0x1FFu : 0u, b = (m >> 1) & 1, c = (m >> 2) & 1, dd = (m >> 3) & 1, e = (m >> 4) & 1, f = (m >> 5) & 1;
    std::uint32_t bb = 0, cc = 0;
    if (q.trits) {
        switch (q.bits) {
            case 1: cc = 204; break;
            case 2: cc = 93; bb = b << 8 | b << 4 | b << 2 | b << 1; break;
            case 3: cc = 44; bb = c << 8 | b << 7 | c << 3 | b << 2 | c << 1 | b; break;
            case 4: cc = 22; bb = dd << 8 | c << 7 | b << 6 | dd << 2 | c << 1 | b; break;
            case 5: cc = 11; bb = e << 8 | dd << 7 | c << 6 | b << 5 | e << 1 | dd; break;
            default: cc = 5; bb = f << 8 | e << 7 | dd << 6 | c << 5 | b << 4 | f; break;
        }
    } else {
        switch (q.bits) {
            case 1: cc = 113; break;
            case 2: cc = 54; bb = b << 8 | b << 3 | b << 2; break;
            case 3: cc = 26; bb = c << 8 | b << 7 | c << 2 | b << 1 | c; break;
            case 4: cc = 13; bb = dd << 8 | c << 7 | b << 6 | dd << 1 | c; break;
            default: cc = 6; bb = e << 8 | dd << 7 | c << 6 | b << 5 | e; break;
        }
    }
    std::uint32_t t = d * cc + bb;
    t ^= a;
    return (a & 0x80u) | (t >> 2);
}

// Weights to 0..64 (section "Weight unquantization").
std::uint32_t unquant_weight(std::uint32_t range, std::uint32_t d, std::uint32_t m) {
    const Ise& q = kIse[range];
    std::uint32_t t;
    if (!q.trits && !q.quints) t = replicate(m, q.bits, 6);
    else if (q.bits == 0) t = q.trits ? (d == 0 ? 0u : d == 1 ? 32u : 63u) : (d == 0 ? 0u : d == 1 ? 16u : d == 2 ? 32u : d == 3 ? 47u : 63u);
    else {
        const std::uint32_t a = (m & 1) ? 0x7Fu : 0u, b = (m >> 1) & 1, c = (m >> 2) & 1;
        std::uint32_t bb = 0, cc = 0;
        if (q.trits) {
            if (q.bits == 1) cc = 50;
            else if (q.bits == 2) { cc = 23; bb = b << 6 | b << 2 | b; }
            else { cc = 11; bb = c << 6 | b << 5 | c << 1 | b; }
        } else {
            if (q.bits == 1) cc = 28;
            else { cc = 13; bb = b << 6 | b << 1; }
        }
        t = d * cc + bb;
        t ^= a;
        t = (a & 0x20u) | (t >> 2);
    }
    return t > 32 ? t + 1 : t;
}

std::uint32_t hash52(std::uint32_t p) {
    p ^= p >> 15; p -= p << 17; p += p << 7; p += p << 4;
    p ^= p >> 5; p += p << 16; p ^= p >> 7; p ^= p >> 3;
    p ^= p << 6; p ^= p >> 17;
    return p;
}

std::uint32_t select_partition(std::uint32_t seed, std::uint32_t x, std::uint32_t y, std::uint32_t count, bool few_texels) {
    if (few_texels) { x <<= 1; y <<= 1; }
    seed += (count - 1) * 1024;
    const std::uint32_t r = hash52(seed);
    std::uint32_t s[12] = {r & 0xF, (r >> 4) & 0xF, (r >> 8) & 0xF, (r >> 12) & 0xF, (r >> 16) & 0xF, (r >> 20) & 0xF,
                           (r >> 24) & 0xF, (r >> 28) & 0xF, (r >> 18) & 0xF, (r >> 22) & 0xF, (r >> 26) & 0xF, ((r >> 30) | (r << 2)) & 0xF};
    for (std::uint32_t& v : s) v *= v;
    std::uint32_t sh1, sh2;
    if (seed & 1) { sh1 = (seed & 2) ? 4 : 5; sh2 = count == 3 ? 6 : 5; }
    else { sh1 = count == 3 ? 6 : 5; sh2 = (seed & 2) ? 4 : 5; }
    const std::uint32_t sh3 = (seed & 0x10) ? sh1 : sh2;
    s[0] >>= sh1; s[1] >>= sh2; s[2] >>= sh1; s[3] >>= sh2; s[4] >>= sh1; s[5] >>= sh2; s[6] >>= sh1; s[7] >>= sh2;
    s[8] >>= sh3; s[9] >>= sh3; s[10] >>= sh3; s[11] >>= sh3;
    std::uint32_t a = (s[0] * x + s[1] * y + (r >> 14)) & 0x3F, b = (s[2] * x + s[3] * y + (r >> 10)) & 0x3F;
    std::uint32_t c = (s[4] * x + s[5] * y + (r >> 6)) & 0x3F, d = (s[6] * x + s[7] * y + (r >> 2)) & 0x3F;
    if (count < 4) d = 0;
    if (count < 3) c = 0;
    if (a >= b && a >= c && a >= d) return 0;
    if (b >= c && b >= d) return 1;
    if (c >= d) return 2;
    return 3;
}

void bit_transfer_signed(int& a, int& b) {
    b >>= 1;
    b |= a & 0x80;
    a >>= 1;
    a &= 0x3F;
    if (a & 0x20) a -= 0x40;
}
struct Rgba { int v[4]; };
Rgba blue_contract(int r, int g, int b, int a) { return {{(r + b) >> 1, (g + b) >> 1, b, a}}; }
int clamp8(int v) { return std::clamp(v, 0, 255); }

// The endpoints of one colour endpoint mode; false for an HDR mode, which an LDR decode shows as the error colour.
bool endpoints(std::uint32_t mode, const int* v, Rgba& e0, Rgba& e1) {
    switch (mode) {
        case 0: e0 = {{v[0], v[0], v[0], 255}}; e1 = {{v[1], v[1], v[1], 255}}; return true;
        case 1: {
            const int l0 = (v[0] >> 2) | (v[1] & 0xC0), l1 = std::min(l0 + (v[1] & 0x3F), 255);
            e0 = {{l0, l0, l0, 255}}; e1 = {{l1, l1, l1, 255}};
            return true;
        }
        case 4: e0 = {{v[0], v[0], v[0], v[2]}}; e1 = {{v[1], v[1], v[1], v[3]}}; return true;
        case 5: {
            int a0 = v[0], b0 = v[1], a2 = v[2], b2 = v[3];
            bit_transfer_signed(b0, a0); bit_transfer_signed(b2, a2);
            e0 = {{a0, a0, a0, a2}};
            e1 = {{clamp8(a0 + b0), clamp8(a0 + b0), clamp8(a0 + b0), clamp8(a2 + b2)}};
            return true;
        }
        case 6: e0 = {{(v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, 255}}; e1 = {{v[0], v[1], v[2], 255}}; return true;
        case 8: case 12: {
            const int a0 = mode == 12 ? v[6] : 255, a1 = mode == 12 ? v[7] : 255;
            if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) { e0 = {{v[0], v[2], v[4], a0}}; e1 = {{v[1], v[3], v[5], a1}}; }
            else { e0 = blue_contract(v[1], v[3], v[5], a1); e1 = blue_contract(v[0], v[2], v[4], a0); }
            return true;
        }
        case 9: case 13: {
            int w[8];
            for (int i = 0; i < 8; ++i) w[i] = mode == 13 || i < 6 ? v[i] : 0;
            bit_transfer_signed(w[1], w[0]); bit_transfer_signed(w[3], w[2]); bit_transfer_signed(w[5], w[4]);
            if (mode == 13) bit_transfer_signed(w[7], w[6]);
            const int a0 = mode == 13 ? w[6] : 255, a1 = mode == 13 ? w[6] + w[7] : 255;
            if (w[1] + w[3] + w[5] >= 0) { e0 = {{w[0], w[2], w[4], a0}}; e1 = {{w[0] + w[1], w[2] + w[3], w[4] + w[5], a1}}; }
            else { e0 = blue_contract(w[0] + w[1], w[2] + w[3], w[4] + w[5], a1); e1 = blue_contract(w[0], w[2], w[4], a0); }
            for (int c = 0; c < 4; ++c) { e0.v[c] = clamp8(e0.v[c]); e1.v[c] = clamp8(e1.v[c]); }
            return true;
        }
        case 10: e0 = {{(v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, v[4]}}; e1 = {{v[0], v[1], v[2], v[5]}}; return true;
        default: return false;
    }
}

void fill_error(std::uint32_t texels, std::uint8_t* rgba) {
    for (std::uint32_t i = 0; i < texels; ++i) { rgba[i * 4] = 255; rgba[i * 4 + 1] = 0; rgba[i * 4 + 2] = 255; rgba[i * 4 + 3] = 255; }
}

// Block mode to the weight grid, its range and the dual-plane flag; false for a reserved mode.
bool block_mode(std::uint32_t m, std::uint32_t& gw, std::uint32_t& gh, std::uint32_t& range, bool& dual) {
    std::uint32_t r, high = (m >> 9) & 1;
    dual = ((m >> 10) & 1) != 0;
    const std::uint32_t a = (m >> 5) & 3, b = (m >> 7) & 3;
    if ((m & 3) != 0) {
        r = ((m >> 4) & 1) | (m & 3) << 1;
        switch ((m >> 2) & 3) {
            case 0: gw = b + 4; gh = a + 2; break;
            case 1: gw = b + 8; gh = a + 2; break;
            case 2: gw = a + 2; gh = b + 8; break;
            default:
                if (((m >> 8) & 1) == 0) { gw = a + 2; gh = (b & 1) + 6; }
                else { gw = (b & 1) + 2; gh = a + 2; }
                break;
        }
    } else {
        r = ((m >> 4) & 1) | ((m >> 2) & 3) << 1;
        if ((m & 0xF) == 0) return false;
        switch ((m >> 7) & 3) {
            case 0: gw = 12; gh = a + 2; break;
            case 1: gw = a + 2; gh = 12; break;
            case 2: gw = a + 6; gh = ((m >> 9) & 3) + 6; dual = false; high = 0; break;
            default:
                if (a == 0) { gw = 6; gh = 10; }
                else if (a == 1) { gw = 10; gh = 6; }
                else return false;
                break;
        }
    }
    if (r < 2) return false;
    range = (r - 2) + 6 * high;
    return true;
}

}  // namespace

void decode_astc_block(const std::uint8_t* in, std::uint32_t bw, std::uint32_t bh, bool srgb, std::uint8_t* rgba) {
    const Bits src{in};
    const std::uint32_t texels = bw * bh;
    // the 8-bit decode (decode_unorm8, astcenc's 8-bit output): the top byte of the interpolated unorm16 value
    const auto to_u8 = [](std::uint32_t c) { return static_cast<std::uint8_t>(c >> 8); };
    const std::uint32_t mode = src.at(0, 11);
    if ((mode & 0x1FF) == 0x1FC) {
        // void extent: one colour, unorm16 per channel; an HDR one is the error colour here
        if ((mode & 0x200) != 0 || src.at(10, 2) != 3) { fill_error(texels, rgba); return; }
        const std::uint32_t ls = src.at(12, 13), hs = src.at(25, 13), lt = src.at(38, 13), ht = src.at(51, 13);
        if ((ls >= hs || lt >= ht) && !(ls == 0x1FFF && hs == 0x1FFF && lt == 0x1FFF && ht == 0x1FFF)) { fill_error(texels, rgba); return; }
        std::uint8_t c[4];
        for (int i = 0; i < 4; ++i) c[i] = to_u8(static_cast<std::uint32_t>(in[8 + 2 * i] | in[9 + 2 * i] << 8));
        for (std::uint32_t i = 0; i < texels; ++i) std::memcpy(rgba + i * 4, c, 4);
        return;
    }
    std::uint32_t gw = 0, gh = 0, wrange = 0;
    bool dual = false;
    if (!block_mode(mode, gw, gh, wrange, dual) || gw > bw || gh > bh) { fill_error(texels, rgba); return; }
    const std::uint32_t partitions = src.at(11, 2) + 1, weights = gw * gh * (dual ? 2u : 1u);
    const std::uint32_t weight_bits = ise_bits(weights, wrange);
    if (weights > 64 || weight_bits < 24 || weight_bits > 96 || (dual && partitions == 4)) { fill_error(texels, rgba); return; }
    std::uint32_t cem[4] = {}, below = 128 - weight_bits;
    if (partitions == 1) cem[0] = src.at(13, 4);
    else {
        const std::uint32_t field = src.at(23, 6), selector = field & 3;
        if (selector == 0) for (std::uint32_t& c : cem) c = (field >> 2) & 0xF;
        else {
            const std::uint32_t extra = 3 * partitions - 4;
            below -= extra;
            const std::uint32_t enc = field | src.at(below, extra) << 6;
            for (std::uint32_t p = 0; p < partitions; ++p) cem[p] = (((enc >> (2 + p)) & 1) + selector - 1) << 2 | ((enc >> (2 + partitions + 2 * p)) & 3);
        }
    }
    std::uint32_t ccs = 0;
    if (dual) { below -= 2; ccs = src.at(below, 2); }
    std::uint32_t values = 0;
    for (std::uint32_t p = 0; p < partitions; ++p) values += ((cem[p] >> 2) + 1) * 2;
    const std::uint32_t start = partitions == 1 ? 17u : 29u;
    if (values > 18 || below < start) { fill_error(texels, rgba); return; }
    std::int32_t crange = -1;
    for (std::int32_t r = 20; r >= 4; --r) if (ise_bits(values, static_cast<std::uint32_t>(r)) <= below - start) { crange = r; break; }
    if (crange < 0) { fill_error(texels, rgba); return; }
    std::uint8_t qv[64], qb[64];
    ise_decode(src, start, values, static_cast<std::uint32_t>(crange), qv, qb);
    int colors[18];
    for (std::uint32_t i = 0; i < values; ++i) colors[i] = static_cast<int>(unquant_color(static_cast<std::uint32_t>(crange), qv[i], qb[i]));
    std::uint32_t ep0[4][4], ep1[4][4];
    for (std::uint32_t p = 0, at = 0; p < partitions; ++p) {
        Rgba e0{}, e1{};
        if (!endpoints(cem[p], colors + at, e0, e1)) { e0 = {{255, 0, 255, 255}}; e1 = e0; }
        at += ((cem[p] >> 2) + 1) * 2;
        for (int c = 0; c < 4; ++c) {
            ep0[p][c] = srgb ? static_cast<std::uint32_t>(e0.v[c]) << 8 | 0x80u : static_cast<std::uint32_t>(e0.v[c]) * 257u;
            ep1[p][c] = srgb ? static_cast<std::uint32_t>(e1.v[c]) << 8 | 0x80u : static_cast<std::uint32_t>(e1.v[c]) * 257u;
        }
    }
    // the weights read from the block's top down: the reversed bit order
    std::uint8_t reversed[16];
    for (int i = 0; i < 16; ++i) { std::uint8_t v = in[15 - i], r = 0; for (int k = 0; k < 8; ++k) r = static_cast<std::uint8_t>(r | ((v >> k) & 1) << (7 - k)); reversed[i] = r; }
    ise_decode(Bits{reversed}, 0, weights, wrange, qv, qb);
    std::uint32_t grid[2][64];
    for (std::uint32_t i = 0; i < weights; ++i) grid[dual ? i & 1 : 0][dual ? i >> 1 : i] = unquant_weight(wrange, qv[i], qb[i]);
    const std::uint32_t ds = (1024 + bw / 2) / (bw - 1), dt = (1024 + bh / 2) / (bh - 1);
    const std::uint32_t partition_seed = partitions > 1 ? src.at(13, 10) : 0;
    const bool few_texels = texels < 31;
    for (std::uint32_t y = 0; y < bh; ++y) for (std::uint32_t x = 0; x < bw; ++x) {
        // the infill: the weight grid sampled bilinearly at the texel in fixed point
        const std::uint32_t gs = (ds * x * (gw - 1) + 32) >> 6, gt = (dt * y * (gh - 1) + 32) >> 6;
        const std::uint32_t js = gs >> 4, fs = gs & 0xF, jt = gt >> 4, ft = gt & 0xF;
        const std::uint32_t w11 = (fs * ft + 8) >> 4, w10 = ft - w11, w01 = fs - w11, w00 = 16 - fs - ft + w11;
        const std::uint32_t v0 = js + jt * gw;
        std::uint32_t w[2] = {0, 0};
        for (std::uint32_t plane = 0; plane < (dual ? 2u : 1u); ++plane) {
            const std::uint32_t* g = grid[plane];
            const std::uint32_t p00 = g[v0], p01 = w01 != 0 || w11 != 0 ? g[v0 + 1] : 0, p10 = w10 != 0 || w11 != 0 ? g[v0 + gw] : 0, p11 = w11 != 0 ? g[v0 + gw + 1] : 0;
            w[plane] = (p00 * w00 + p01 * w01 + p10 * w10 + p11 * w11 + 8) >> 4;
        }
        const std::uint32_t p = partitions > 1 ? select_partition(partition_seed, x, y, partitions, few_texels) : 0;
        std::uint8_t* out = rgba + (y * bw + x) * 4;
        for (std::uint32_t c = 0; c < 4; ++c) {
            const std::uint32_t wt = dual && c == ccs ? w[1] : w[0];
            out[c] = to_u8((ep0[p][c] * (64 - wt) + ep1[p][c] * wt + 32) >> 6);
        }
    }
}

}  // namespace jage::assets
