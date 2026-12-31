// JPEG decoder, own code: baseline, extended and progressive Huffman, 1, 3 (YCbCr) or 4 (Adobe CMYK) components.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "image_header.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

namespace jage::assets {
namespace {

struct Huff {
    std::uint8_t bits[17] = {};
    std::uint8_t vals[256] = {};
    std::int32_t maxcode[18] = {};
    std::int32_t valptr[17] = {};
    std::int32_t mincode[17] = {};
    bool present = false;
    void build() {
        int code = 0, k = 0;
        for (int l = 1; l <= 16; ++l) {
            valptr[l] = k;
            mincode[l] = code;
            code += bits[l];
            k += bits[l];
            maxcode[l] = bits[l] != 0 ? code - 1 : -1;
            code <<= 1;
        }
        maxcode[17] = 0x7FFFFFFF;
        present = true;
    }
};

struct Component {
    int id = 0, h = 1, v = 1, tq = 0;
    int td = 0, ta = 0;
    int bw = 0, bh = 0;              // blocks per line and column (padded to the MCU grid)
    std::vector<std::int16_t> coef;  // bw * bh * 64
    int dc_pred = 0;
};

struct Decoder {
    std::span<const std::uint8_t> in;
    std::size_t pos = 0;
    std::uint32_t bits = 0;
    int nbits = 0;
    bool marker_hit = false;
    std::size_t padded = 0;
    std::uint16_t qt[4][64] = {};
    Huff dc[4], ac[4];
    Component comp[4];
    int ncomp = 0;
    int width = 0, height = 0;
    bool progressive = false;
    int restart = 0;
    int hmax = 1, vmax = 1, mcux = 0, mcuy = 0;
    bool adobe = false;
    int adobe_transform = -1;
    int eobrun = 0;
    std::string error;

    static constexpr std::uint8_t zigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

    void fill() {
        while (nbits <= 24) {
            std::uint32_t b = 0;
            if (!marker_hit && pos < in.size()) {
                b = in[pos];
                if (b == 0xFF) {
                    if (pos + 1 < in.size() && in[pos + 1] == 0x00) pos += 2;
                    else { marker_hit = true; b = 0; ++padded; }
                } else ++pos;
            } else {
                ++padded;
            }
            bits |= b << (24 - nbits);
            nbits += 8;
        }
    }
    int bit() { fill(); const int v = static_cast<int>(bits >> 31); bits <<= 1; --nbits; return v; }
    int get(int n) { if (n == 0) return 0; fill(); const int v = static_cast<int>(bits >> (32 - n)); bits <<= n; nbits -= n; return v; }
    int receive_extend(int s) { if (s == 0) return 0; int v = get(s); if (v < (1 << (s - 1))) v += (-1 << s) + 1; return v; }
    // A DC category is at most 15 bits; the running prediction stays in the 16 bits a coefficient has.
    static int advance_dc(int prediction, int delta) { return std::clamp(prediction + delta, -32768, 32767); }
    int decode_huff(const Huff& h) {
        int code = 0;
        for (int l = 1; l <= 16; ++l) {
            code = (code << 1) | bit();
            if (h.maxcode[l] >= 0 && code <= h.maxcode[l]) return h.vals[h.valptr[l] + code - h.mincode[l]];
        }
        return -1;
    }
    void reset_bits() { bits = 0; nbits = 0; marker_hit = false; padded = 0; }
    // a scan pads its last byte with 1 bits, so a block that read a whole byte past its data was cut short
    bool past_end() const { return static_cast<std::ptrdiff_t>(padded) * 8 - nbits > 8; }
    bool cut_short() { if (!past_end()) return false; error = "jpeg: scan data ends before its last block"; return true; }

    bool decode_block_baseline(Component& c, std::int16_t* blk) {
        std::memset(blk, 0, 64 * sizeof(std::int16_t));
        const int t = decode_huff(dc[c.td]);
        if (t < 0 || t > 15) { error = "jpeg: bad DC code"; return false; }
        c.dc_pred = advance_dc(c.dc_pred, receive_extend(t));
        blk[0] = static_cast<std::int16_t>(c.dc_pred);
        for (int k = 1; k < 64;) {
            const int rs = decode_huff(ac[c.ta]);
            if (rs < 0) { error = "jpeg: bad AC code"; return false; }
            const int r = rs >> 4, s = rs & 15;
            if (s == 0) { if (r == 15) { k += 16; continue; } break; }
            k += r;
            if (k > 63) { error = "jpeg: AC overflow"; return false; }
            blk[zigzag[k]] = static_cast<std::int16_t>(receive_extend(s));
            ++k;
        }
        return true;
    }
    bool decode_dc_progressive(Component& c, std::int16_t* blk, int ah, int al) {
        if (ah == 0) {
            const int t = decode_huff(dc[c.td]);
            if (t < 0 || t > 15) { error = "jpeg: bad DC code"; return false; }
            c.dc_pred = advance_dc(c.dc_pred, receive_extend(t));
            blk[0] = static_cast<std::int16_t>(c.dc_pred * (1 << al));
        } else if (bit()) {
            blk[0] = static_cast<std::int16_t>(blk[0] + (1 << al));
        }
        return true;
    }
    bool decode_ac_first(Component& c, std::int16_t* blk, int ss, int se, int al) {
        if (eobrun > 0) { --eobrun; return true; }
        for (int k = ss; k <= se;) {
            const int rs = decode_huff(ac[c.ta]);
            if (rs < 0) { error = "jpeg: bad AC code"; return false; }
            const int r = rs >> 4, s = rs & 15;
            if (s == 0) {
                if (r < 15) { eobrun = (1 << r) - 1; if (r > 0) eobrun += get(r); break; }
                k += 16;
                continue;
            }
            k += r;
            if (k > 63) { error = "jpeg: AC overflow"; return false; }
            blk[zigzag[k]] = static_cast<std::int16_t>(receive_extend(s) * (1 << al));
            ++k;
        }
        return true;
    }
    bool decode_ac_refine(Component& c, std::int16_t* blk, int ss, int se, int al) {
        const int p1 = 1 << al, m1 = -1 << al;
        int k = ss;
        if (eobrun <= 0) {
            for (; k <= se;) {
                const int rs = decode_huff(ac[c.ta]);
                if (rs < 0) { error = "jpeg: bad AC code"; return false; }
                int r = rs >> 4;
                const int s = rs & 15;
                int value = 0;
                if (s == 0) {
                    if (r < 15) { eobrun = (1 << r); if (r > 0) eobrun += get(r); break; }
                } else {
                    value = bit() ? p1 : m1;
                }
                while (k <= se) {
                    std::int16_t& coef = blk[zigzag[k++]];
                    if (coef != 0) {
                        if (bit() && (coef & p1) == 0) coef = static_cast<std::int16_t>(coef >= 0 ? coef + p1 : coef + m1);
                    } else {
                        if (r == 0) { if (value != 0) coef = static_cast<std::int16_t>(value); break; }
                        --r;
                    }
                }
            }
        }
        if (eobrun > 0) {
            for (; k <= se; ++k) {
                std::int16_t& coef = blk[zigzag[k]];
                if (coef != 0 && bit() && (coef & p1) == 0) coef = static_cast<std::int16_t>(coef >= 0 ? coef + p1 : coef + m1);
            }
            --eobrun;
        }
        return true;
    }

    void idct(const std::int16_t* blk, const std::uint16_t* q, std::uint8_t* out, int stride) {
        float tmp[64];
        struct CosTable { float v[8][8]; };
        static const CosTable table = [] {
            CosTable t{};
            for (int x = 0; x < 8; ++x) for (int u = 0; u < 8; ++u) t.v[x][u] = static_cast<float>(jage::core::detmath::cos(static_cast<double>((2.0f * static_cast<float>(x) + 1.0f) * static_cast<float>(u) * 3.14159265f / 16.0f))) * (u == 0 ? 0.70710678f : 1.0f);
            return t;
        }();
        const auto& cosv = table.v;
        float deq[64];
        for (int i = 0; i < 64; ++i) deq[i] = static_cast<float>(blk[i]) * static_cast<float>(q[i]);
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) { float s = 0; for (int u = 0; u < 8; ++u) s += cosv[x][u] * deq[y * 8 + u]; tmp[y * 8 + x] = s / 2.0f; }
        for (int x = 0; x < 8; ++x) for (int y = 0; y < 8; ++y) {
            float s = 0;
            for (int v = 0; v < 8; ++v) s += cosv[y][v] * tmp[v * 8 + x];
            const int val = static_cast<int>(jage::core::saturate_cast<long>(std::round(s / 2.0f + 128.0f)));
            out[y * stride + x] = static_cast<std::uint8_t>(val < 0 ? 0 : val > 255 ? 255 : val);
        }
    }

    bool handle_restart(int& mcu_count) {
        if (restart == 0) return true;
        if (++mcu_count < restart) return true;
        mcu_count = 0;
        // expect RSTn
        reset_bits();
        while (pos + 1 < in.size() && !(in[pos] == 0xFF && in[pos + 1] >= 0xD0 && in[pos + 1] <= 0xD7)) ++pos;
        if (pos + 1 < in.size()) pos += 2;
        for (int i = 0; i < ncomp; ++i) comp[i].dc_pred = 0;
        eobrun = 0;
        return true;
    }

    bool decode_scan(int ns, const int* ids, int ss, int se, int ah, int al) {
        reset_bits();
        eobrun = 0;
        for (int i = 0; i < ncomp; ++i) comp[i].dc_pred = 0;
        int mcu_count = 0;
        if (ns == 1) {
            Component& c = comp[ids[0]];
            const int bw = (width * c.h / hmax + 7) / 8, bh = (height * c.v / vmax + 7) / 8;
            for (int by = 0; by < bh; ++by) for (int bx = 0; bx < bw; ++bx) {
                std::int16_t* blk = c.coef.data() + (static_cast<std::size_t>(by) * static_cast<std::size_t>(c.bw) + static_cast<std::size_t>(bx)) * 64;
                bool ok;
                if (!progressive) ok = decode_block_baseline(c, blk);
                else if (ss == 0) ok = decode_dc_progressive(c, blk, ah, al);
                else if (ah == 0) ok = decode_ac_first(c, blk, ss, se, al);
                else ok = decode_ac_refine(c, blk, ss, se, al);
                if (!ok || cut_short()) return false;
                (void)handle_restart(mcu_count);
            }
            return true;
        }
        for (int my = 0; my < mcuy; ++my) for (int mx = 0; mx < mcux; ++mx) {
            for (int s = 0; s < ns; ++s) {
                Component& c = comp[ids[s]];
                for (int v = 0; v < c.v; ++v) for (int h = 0; h < c.h; ++h) {
                    const int bx = mx * c.h + h, by = my * c.v + v;
                    std::int16_t* blk = c.coef.data() + (static_cast<std::size_t>(by) * static_cast<std::size_t>(c.bw) + static_cast<std::size_t>(bx)) * 64;
                    const bool ok = progressive ? decode_dc_progressive(c, blk, ah, al) : decode_block_baseline(c, blk);
                    if (!ok || cut_short()) return false;
                }
            }
            (void)handle_restart(mcu_count);
        }
        return true;
    }
};

// A table, frame or restart segment `m` with body `s` of `n` bytes into `d`; every other segment but a scan is skipped.
bool segment(Decoder& d, std::uint8_t m, const std::uint8_t* s, std::size_t n, bool& frame, std::string& error) {
    switch (m) {
        case 0xDB: {  // DQT
            std::size_t i = 0;
            while (i < n) {
                const int pq = s[i] >> 4, tq = s[i] & 15;
                ++i;
                if (tq > 3 || pq > 1) { error = "jpeg: bad quant table"; return false; }
                if (n - i < (pq != 0 ? 128u : 64u)) { error = "jpeg: DQT segment shorter than its tables"; return false; }
                for (int k = 0; k < 64; ++k) { if (pq) { d.qt[tq][Decoder::zigzag[k]] = static_cast<std::uint16_t>(s[i] << 8 | s[i + 1]); i += 2; } else d.qt[tq][Decoder::zigzag[k]] = s[i++]; }
            }
            break;
        }
        case 0xC4: {  // DHT
            std::size_t i = 0;
            while (i + 17 <= n) {
                const int tc = s[i] >> 4, th = s[i] & 15;
                ++i;
                if (th > 3 || tc > 1) { error = "jpeg: bad huffman table"; return false; }
                Huff& h = tc == 0 ? d.dc[th] : d.ac[th];
                int total = 0;
                for (int l = 1; l <= 16; ++l) { h.bits[l] = s[i++]; total += h.bits[l]; }
                if (total > 256 || i + static_cast<std::size_t>(total) > n) { error = "jpeg: bad huffman table"; return false; }
                for (int k = 0; k < total; ++k) h.vals[k] = s[i++];
                h.build();
            }
            break;
        }
        case 0xC0: case 0xC1: case 0xC2: {  // SOF
            if (frame) { error = "jpeg: more than one frame"; return false; }
            if (n < 6 || n < 6 + static_cast<std::size_t>(s[5]) * 3) { error = "jpeg: SOF segment shorter than its components"; return false; }
            d.progressive = m == 0xC2;
            if (s[0] != 8) { error = "jpeg: only 8-bit samples"; return false; }
            d.height = s[1] << 8 | s[2];
            d.width = s[3] << 8 | s[4];
            d.ncomp = s[5];
            if (d.width == 0 || d.height == 0 || !(d.ncomp == 1 || d.ncomp == 3 || d.ncomp == 4)) { error = "jpeg: unsupported frame"; return false; }
            if (d.width > 16384 || d.height > 16384) { error = "jpeg: larger than 16384"; return false; }
            for (int i = 0; i < d.ncomp; ++i) {
                d.comp[i].id = s[6 + i * 3];
                d.comp[i].h = s[7 + i * 3] >> 4;
                d.comp[i].v = s[7 + i * 3] & 15;
                d.comp[i].tq = s[8 + i * 3];
                if (d.comp[i].h < 1 || d.comp[i].h > 4 || d.comp[i].v < 1 || d.comp[i].v > 4 || d.comp[i].tq > 3) { error = "jpeg: bad sampling"; return false; }
                d.hmax = std::max(d.hmax, d.comp[i].h);
                d.vmax = std::max(d.vmax, d.comp[i].v);
            }
            d.mcux = (d.width + 8 * d.hmax - 1) / (8 * d.hmax);
            d.mcuy = (d.height + 8 * d.vmax - 1) / (8 * d.vmax);
            for (int i = 0; i < d.ncomp; ++i) {
                d.comp[i].bw = d.mcux * d.comp[i].h;
                d.comp[i].bh = d.mcuy * d.comp[i].v;
            }
            frame = true;
            break;
        }
        case 0xC3: case 0xC5: case 0xC6: case 0xC7: case 0xC9: case 0xCA: case 0xCB: case 0xCD: case 0xCE: case 0xCF:
            error = "jpeg: lossless and arithmetic coding are not supported";
            return false;
        case 0xDD:
            if (n < 2) { error = "jpeg: DRI segment too short"; return false; }
            d.restart = s[0] << 8 | s[1];
            break;
        case 0xEE: if (n >= 12 && std::memcmp(s, "Adobe", 5) == 0) { d.adobe = true; d.adobe_transform = s[11]; } break;
        default: break;
    }
    return true;
}

enum class Step : std::uint8_t { Segment, End, Error };

// The next marker segment from `p`, which is left at its length field, skipping fill bytes, SOI and RSTn; End at EOI or the last byte.
Step next_segment(std::span<const std::uint8_t> b, std::size_t& p, std::uint8_t& m, std::size_t& len, std::string& error) {
    while (p + 4 <= b.size()) {
        if (b[p] != 0xFF) { ++p; continue; }
        m = b[p + 1];
        if (m == 0xFF) { ++p; continue; }
        p += 2;
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9) return Step::End;
        if (p + 2 > b.size()) { error = "jpeg: truncated"; return Step::Error; }
        len = static_cast<std::size_t>(b[p] << 8 | b[p + 1]);
        if (len < 2 || p + len > b.size()) { error = "jpeg: bad segment length"; return Step::Error; }
        return Step::Segment;
    }
    return Step::End;
}

}  // namespace

bool jpeg_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    if (b.size() < 4 || b[0] != 0xFF || b[1] != 0xD8) return false;
    Decoder d;
    std::string error;
    std::size_t p = 2;
    bool frame = false;
    for (;;) {
        std::uint8_t m = 0;
        std::size_t len = 0;
        if (next_segment(b, p, m, len, error) != Step::Segment || m == 0xDA) return false;
        if (!segment(d, m, b.data() + p + 2, len - 2, frame, error)) return false;
        if (frame) break;
        p += len;
    }
    out.width = static_cast<std::uint32_t>(d.width);
    out.height = static_cast<std::uint32_t>(d.height);
    out.format = PixelFormat::RGBA8;
    return true;
}

bool decode_jpeg(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    if (b.size() < 4 || b[0] != 0xFF || b[1] != 0xD8) { error = "jpeg: bad signature"; return false; }
    Decoder d;
    d.in = b;
    std::size_t p = 2;
    bool frame = false, scanned = false;
    for (;;) {
        std::uint8_t m = 0;
        std::size_t len = 0;
        const Step step = next_segment(b, p, m, len, error);
        if (step == Step::Error) return false;
        if (step == Step::End) break;
        const std::uint8_t* s = b.data() + p + 2;
        const std::size_t n = len - 2;
        if (m != 0xDA) {
            if (!segment(d, m, s, n, frame, error)) return false;
            p += len;
            continue;
        }
        if (!frame) { error = "jpeg: scan before frame"; return false; }
        if (n < 1) { error = "jpeg: scan header shorter than its components"; return false; }
        const int ns = s[0];
        if (ns < 1 || ns > d.ncomp) { error = "jpeg: scan names " + std::to_string(ns) + " components of a frame of " + std::to_string(d.ncomp); return false; }
        if (n < 4 + static_cast<std::size_t>(ns) * 2) { error = "jpeg: scan header shorter than its components"; return false; }
        const int ss = s[1 + ns * 2], se = s[2 + ns * 2], ah = s[3 + ns * 2] >> 4, al = s[3 + ns * 2] & 15;
        if (d.progressive && (se > 63 || ss > se || (ss == 0) != (se == 0) || (ss > 0 && ns != 1) || ah > 13 || al > 13)) { error = "jpeg: bad spectral selection or approximation"; return false; }
        const bool needs_dc = !d.progressive || (ss == 0 && ah == 0), needs_ac = !d.progressive || ss > 0;
        int ids[4] = {};
        for (int i = 0; i < ns; ++i) {
            const int cid = s[1 + i * 2];
            int ci = -1;
            for (int k = 0; k < d.ncomp; ++k) if (d.comp[k].id == cid) ci = k;
            if (ci < 0) { error = "jpeg: scan names an unknown component"; return false; }
            for (int k = 0; k < i; ++k) if (ids[k] == ci) { error = "jpeg: scan names a component twice"; return false; }
            ids[i] = ci;
            const int td = s[2 + i * 2] >> 4, ta = s[2 + i * 2] & 15;
            if ((needs_dc && (td > 3 || !d.dc[td].present)) || (needs_ac && (ta > 3 || !d.ac[ta].present))) { error = "jpeg: scan names an undefined Huffman table"; return false; }
            d.comp[ci].td = td & 3;
            d.comp[ci].ta = ta & 3;
        }
        // a component's coefficients are allocated when a scan first names it, and only when the rest of the input can code
        // that scan: every block of a legal first scan takes at least one bit
        bool allocates = false;
        for (int i = 0; i < ns; ++i) allocates = allocates || d.comp[ids[i]].coef.empty();
        if (allocates) {
            std::size_t blocks = 0;
            if (ns == 1) {
                const Component& c = d.comp[ids[0]];
                blocks = static_cast<std::size_t>((d.width * c.h / d.hmax + 7) / 8) * static_cast<std::size_t>((d.height * c.v / d.vmax + 7) / 8);
            } else {
                std::size_t per_mcu = 0;
                for (int i = 0; i < ns; ++i) per_mcu += static_cast<std::size_t>(d.comp[ids[i]].h) * static_cast<std::size_t>(d.comp[ids[i]].v);
                blocks = static_cast<std::size_t>(d.mcux) * static_cast<std::size_t>(d.mcuy) * per_mcu;
            }
            if ((b.size() - (p + len)) * 8 < blocks) { error = "jpeg: scan data shorter than its blocks"; return false; }
            for (int i = 0; i < ns; ++i) {
                Component& c = d.comp[ids[i]];
                if (c.coef.empty()) c.coef.assign(static_cast<std::size_t>(c.bw) * static_cast<std::size_t>(c.bh) * 64, 0);
            }
        }
        scanned = true;
        d.pos = p + len;
        if (!d.decode_scan(ns, ids, ss, se, ah, al)) { error = d.error; return false; }
        // continue after the entropy-coded data at the next marker
        p = d.pos;
        while (p + 1 < b.size() && !(b[p] == 0xFF && b[p + 1] != 0 && !(b[p + 1] >= 0xD0 && b[p + 1] <= 0xD7))) ++p;
    }
    if (!frame) { error = "jpeg: no frame"; return false; }
    if (!scanned) { error = "jpeg: no scan"; return false; }
    for (int i = 0; i < d.ncomp; ++i)
        if (d.comp[i].coef.empty()) { error = "jpeg: component " + std::to_string(d.comp[i].id) + " is in no scan"; return false; }
    // dequantise and inverse transform into component planes, then upsample and convert
    std::vector<std::vector<std::uint8_t>> planes(static_cast<std::size_t>(d.ncomp));
    for (int i = 0; i < d.ncomp; ++i) {
        Component& c = d.comp[i];
        const int pw = c.bw * 8, ph = c.bh * 8;
        planes[static_cast<std::size_t>(i)].assign(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
        for (int by = 0; by < c.bh; ++by) for (int bx = 0; bx < c.bw; ++bx)
            d.idct(c.coef.data() + (static_cast<std::size_t>(by) * static_cast<std::size_t>(c.bw) + static_cast<std::size_t>(bx)) * 64, d.qt[c.tq], planes[static_cast<std::size_t>(i)].data() + static_cast<std::size_t>(by) * 8 * static_cast<std::size_t>(pw) + static_cast<std::size_t>(bx) * 8, pw);
    }
    out.width = static_cast<std::uint32_t>(d.width);
    out.height = static_cast<std::uint32_t>(d.height);
    out.format = PixelFormat::RGBA8;
    out.srgb = true;
    out.pixels.resize(static_cast<std::size_t>(d.width) * static_cast<std::size_t>(d.height) * 4);
    auto sample = [&](int ci, int x, int y) {
        const Component& c = d.comp[ci];
        const int sx = x * c.h / d.hmax, sy = y * c.v / d.vmax;
        return planes[static_cast<std::size_t>(ci)][static_cast<std::size_t>(sy) * static_cast<std::size_t>(c.bw) * 8 + static_cast<std::size_t>(sx)];
    };
    for (int y = 0; y < d.height; ++y) for (int x = 0; x < d.width; ++x) {
        std::uint8_t* px = out.pixels.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(d.width) + static_cast<std::size_t>(x)) * 4;
        if (d.ncomp == 1) { px[0] = px[1] = px[2] = sample(0, x, y); px[3] = 255; continue; }
        const float Y = sample(0, x, y), cb = static_cast<float>(sample(1, x, y)) - 128.0f, cr = static_cast<float>(sample(2, x, y)) - 128.0f;
        float r, g, bl;
        if (d.ncomp == 3 || d.adobe_transform != 0) { r = Y + 1.402f * cr; g = Y - 0.344136f * cb - 0.714136f * cr; bl = Y + 1.772f * cb; }
        else { r = Y; g = static_cast<float>(sample(1, x, y)); bl = static_cast<float>(sample(2, x, y)); }
        auto clamp = [](float v) { return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f); };
        if (d.ncomp == 4) {
            const float k = sample(3, x, y);
            // Adobe CMYK is stored inverted
            px[0] = clamp(r * k / 255.0f); px[1] = clamp(g * k / 255.0f); px[2] = clamp(bl * k / 255.0f); px[3] = 255;
        } else { px[0] = clamp(r); px[1] = clamp(g); px[2] = clamp(bl); px[3] = 255; }
    }
    return true;
}

namespace {

constexpr std::uint8_t kEncZigzag[64] = {
    0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// source: ITU-T T.81 (1992), Annex K, Table K.1 (luminance)
constexpr std::uint8_t kLumQuant[64] = {
    16, 11, 10, 16,  24,  40,  51,  61,  12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,  14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,  24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,  72, 92, 95, 98, 112, 100, 103,  99,
};

// source: ITU-T T.81 (1992), Annex K, Table K.2 (chrominance)
constexpr std::uint8_t kChrQuant[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

constexpr std::uint8_t kDcLumBits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
constexpr std::uint8_t kDcLumVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr std::uint8_t kDcChrBits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
constexpr std::uint8_t kDcChrVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

constexpr std::uint8_t kAcLumBits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125};
constexpr std::uint8_t kAcLumVals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

constexpr std::uint8_t kAcChrBits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119};
constexpr std::uint8_t kAcChrVals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

// Correctly rounded IEEE-754 double values of cos((2*x + 1) * u * pi / 16)
constexpr double kJpegCos[64] = {
    1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0,
    0.9807852804032304, 0.8314696123025452, 0.5555702330196022, 0.19509032201612828, -0.19509032201612828, -0.5555702330196022, -0.8314696123025452, -0.9807852804032304,
    0.9238795325112867, 0.3826834323650898, -0.3826834323650898, -0.9238795325112867, -0.9238795325112867, -0.3826834323650898, 0.3826834323650898, 0.9238795325112867,
    0.8314696123025452, -0.19509032201612828, -0.9807852804032304, -0.5555702330196022, 0.5555702330196022, 0.9807852804032304, 0.19509032201612828, -0.8314696123025452,
    0.7071067811865476, -0.7071067811865476, -0.7071067811865476, 0.7071067811865476, 0.7071067811865476, -0.7071067811865476, -0.7071067811865476, 0.7071067811865476,
    0.5555702330196022, -0.9807852804032304, 0.19509032201612828, 0.8314696123025452, -0.8314696123025452, -0.19509032201612828, 0.9807852804032304, -0.5555702330196022,
    0.3826834323650898, -0.9238795325112867, 0.9238795325112867, -0.3826834323650898, -0.3826834323650898, 0.9238795325112867, -0.9238795325112867, 0.3826834323650898,
    0.19509032201612828, -0.5555702330196022, 0.8314696123025452, -0.9807852804032304, 0.9807852804032304, -0.8314696123025452, 0.5555702330196022, -0.19509032201612828,
};

struct JpegHuff {
    std::uint16_t code[256] = {};
    std::uint8_t size[256] = {};
    void build(const std::uint8_t bits[16], const std::uint8_t* vals) noexcept {
        std::uint32_t c = 0;
        std::size_t k = 0;
        for (int len = 1; len <= 16; ++len) {
            for (int i = 0; i < bits[len - 1]; ++i) {
                const std::uint8_t sym = vals[k++];
                code[sym] = static_cast<std::uint16_t>(c++);
                size[sym] = static_cast<std::uint8_t>(len);
            }
            c <<= 1;
        }
    }
};

struct JpegBits {
    std::vector<std::uint8_t>& out;
    std::uint32_t buf = 0;
    int count = 0;
    void put(std::uint32_t bits, int n) {
        buf = (buf << n) | (bits & ((1u << n) - 1u));
        count += n;
        while (count >= 8) {
            count -= 8;
            const auto byte = static_cast<std::uint8_t>((buf >> count) & 0xFFu);
            out.push_back(byte);
            if (byte == 0xFF) out.push_back(0x00);
        }
    }
    void flush() {
        if (count > 0) put((1u << (8 - count)) - 1u, 8 - count);
    }
};

int jpeg_category(int v) noexcept {
    int a = v < 0 ? -v : v;
    int s = 0;
    while (a > 0) { a >>= 1; ++s; }
    return s;
}

void write_jpeg_block(const double in[64], const std::uint8_t qz[64], const JpegHuff& dc_h, const JpegHuff& ac_h, int& dc_pred, JpegBits& bw) {
    double tmp[64];
    for (int y = 0; y < 8; ++y) {
        for (int u = 0; u < 8; ++u) {
            double s = 0.0;
            for (int x = 0; x < 8; ++x) s += in[y * 8 + x] * kJpegCos[u * 8 + x];
            tmp[y * 8 + u] = s;
        }
    }
    int qcoef[64];
    for (int k = 0; k < 64; ++k) {
        const int idx = kEncZigzag[k];
        const int v = idx / 8, u = idx % 8;
        double s = 0.0;
        for (int y = 0; y < 8; ++y) s += tmp[y * 8 + u] * kJpegCos[v * 8 + y];
        const double cu = u == 0 ? 0.7071067811865476 : 1.0;
        const double cv = v == 0 ? 0.7071067811865476 : 1.0;
        qcoef[k] = core::saturate_cast<int>(std::round((0.25 * cu * cv * s) / static_cast<double>(qz[k])));
    }
    const int diff = qcoef[0] - dc_pred;
    dc_pred = qcoef[0];
    const int dcat = jpeg_category(diff);
    bw.put(dc_h.code[dcat], dc_h.size[dcat]);
    if (dcat > 0) bw.put(static_cast<std::uint32_t>(diff < 0 ? diff + ((1 << dcat) - 1) : diff), dcat);
    int last = 63;
    while (last > 0 && qcoef[last] == 0) --last;
    int zeros = 0;
    for (int k = 1; k <= last; ++k) {
        const int v = qcoef[k];
        if (v == 0) { ++zeros; continue; }
        while (zeros >= 16) { bw.put(ac_h.code[0xF0], ac_h.size[0xF0]); zeros -= 16; }
        const int cat = jpeg_category(v);
        const int sym = (zeros << 4) | cat;
        bw.put(ac_h.code[sym], ac_h.size[sym]);
        bw.put(static_cast<std::uint32_t>(v < 0 ? v + ((1 << cat) - 1) : v), cat);
        zeros = 0;
    }
    if (last < 63) bw.put(ac_h.code[0x00], ac_h.size[0x00]);
}

void write_u16_be(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void write_dht(std::vector<std::uint8_t>& out, std::uint8_t tc_th, const std::uint8_t bits[16], const std::uint8_t* vals, std::size_t nvals) {
    out.push_back(0xFF); out.push_back(0xC4);
    write_u16_be(out, static_cast<std::uint16_t>(2 + 1 + 16 + nvals));
    out.push_back(tc_th);
    out.insert(out.end(), bits, bits + 16);
    out.insert(out.end(), vals, vals + nvals);
}

}  // namespace

std::vector<std::uint8_t> encode_jpeg(const Image& img, int quality) {
    if (img.width == 0 || img.height == 0) return {};
    if (img.width > 65535 || img.height > 65535) return {};
    Image rgba;
    const Image* src = &img;
    if (img.format != PixelFormat::RGBA8) { convert(img, PixelFormat::RGBA8, rgba); src = &rgba; }
    if (src->pixels.size() < static_cast<std::size_t>(src->width) * src->height * 4u) return {};
    // source: Independent JPEG Group README and usage.txt (-quality), Kornblum (2008), equations 1 and 2
    const int q = std::clamp(quality, 1, 100);
    const int scale = q < 50 ? 5000 / q : 200 - q * 2;
    std::uint8_t qlum[64], qchr[64];
    for (int k = 0; k < 64; ++k) {
        const int idx = kEncZigzag[k];
        qlum[k] = static_cast<std::uint8_t>(std::clamp((static_cast<int>(kLumQuant[idx]) * scale + 50) / 100, 1, 255));
        qchr[k] = static_cast<std::uint8_t>(std::clamp((static_cast<int>(kChrQuant[idx]) * scale + 50) / 100, 1, 255));
    }
    JpegHuff dc_lum, ac_lum, dc_chr, ac_chr;
    dc_lum.build(kDcLumBits, kDcLumVals);
    ac_lum.build(kAcLumBits, kAcLumVals);
    dc_chr.build(kDcChrBits, kDcChrVals);
    ac_chr.build(kAcChrBits, kAcChrVals);
    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(src->width) * src->height / 2 + 1024);
    out.push_back(0xFF); out.push_back(0xD8);
    const std::uint8_t app0[] = {0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    out.insert(out.end(), std::begin(app0), std::end(app0));
    out.push_back(0xFF); out.push_back(0xDB);
    write_u16_be(out, 2 + 2 * 65);
    out.push_back(0x00); out.insert(out.end(), qlum, qlum + 64);
    out.push_back(0x01); out.insert(out.end(), qchr, qchr + 64);
    out.push_back(0xFF); out.push_back(0xC0);
    write_u16_be(out, 17);
    out.push_back(8);
    write_u16_be(out, static_cast<std::uint16_t>(src->height));
    write_u16_be(out, static_cast<std::uint16_t>(src->width));
    out.push_back(3);
    out.push_back(1); out.push_back(0x11); out.push_back(0);
    out.push_back(2); out.push_back(0x11); out.push_back(1);
    out.push_back(3); out.push_back(0x11); out.push_back(1);
    write_dht(out, 0x00, kDcLumBits, kDcLumVals, sizeof kDcLumVals);
    write_dht(out, 0x10, kAcLumBits, kAcLumVals, sizeof kAcLumVals);
    write_dht(out, 0x01, kDcChrBits, kDcChrVals, sizeof kDcChrVals);
    write_dht(out, 0x11, kAcChrBits, kAcChrVals, sizeof kAcChrVals);
    out.push_back(0xFF); out.push_back(0xDA);
    write_u16_be(out, 12);
    out.push_back(3);
    out.push_back(1); out.push_back(0x00);
    out.push_back(2); out.push_back(0x11);
    out.push_back(3); out.push_back(0x11);
    out.push_back(0); out.push_back(63); out.push_back(0);
    JpegBits bw{out};
    int pred_y = 0, pred_cb = 0, pred_cr = 0;
    double by[64], bcb[64], bcr[64];
    for (std::uint32_t my = 0; my < src->height; my += 8) {
        for (std::uint32_t mx = 0; mx < src->width; mx += 8) {
            for (std::uint32_t dy = 0; dy < 8; ++dy) {
                const std::uint32_t sy = std::min(my + dy, src->height - 1);
                for (std::uint32_t dx = 0; dx < 8; ++dx) {
                    const std::uint32_t sx = std::min(mx + dx, src->width - 1);
                    const std::uint8_t* p = src->pixels.data() + (static_cast<std::size_t>(sy) * src->width + sx) * 4u;
                    const double r = static_cast<double>(p[0]), g = static_cast<double>(p[1]), b = static_cast<double>(p[2]);
                    const std::size_t i = static_cast<std::size_t>(dy) * 8 + dx;
                    by[i] = 0.299 * r + 0.587 * g + 0.114 * b - 128.0;
                    bcb[i] = -0.168736 * r - 0.331264 * g + 0.5 * b;
                    bcr[i] = 0.5 * r - 0.418688 * g - 0.081312 * b;
                }
            }
            write_jpeg_block(by, qlum, dc_lum, ac_lum, pred_y, bw);
            write_jpeg_block(bcb, qchr, dc_chr, ac_chr, pred_cb, bw);
            write_jpeg_block(bcr, qchr, dc_chr, ac_chr, pred_cr, bw);
        }
    }
    bw.flush();
    out.push_back(0xFF); out.push_back(0xD9);
    return out;
}

}  // namespace jage::assets
