// FLAC decoder, own code: all four subframe types, Rice residuals, mid-side stereo, 8 to 24 bit samples.
#include <algorithm>
#include <cstring>

#include "jage/assets/audio.hpp"

namespace jage::assets {
namespace {

struct Bits {
    std::span<const std::uint8_t> in;
    std::size_t pos = 0;  // bit position
    bool overrun = false;
    std::uint32_t get(int n) {
        std::uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if (pos >= in.size() * 8) { overrun = true; return 0; }
            v = (v << 1) | static_cast<std::uint32_t>((in[pos >> 3] >> (7 - (pos & 7))) & 1);
            ++pos;
        }
        return v;
    }
    std::int32_t get_signed(int n) { if (n == 0) return 0; const std::uint32_t v = get(n); return static_cast<std::int32_t>(v << (32 - n)) >> (32 - n); }
    std::uint32_t unary() { std::uint32_t n = 0; while (!overrun && get(1) == 0) ++n; return n; }
    void align() { pos = (pos + 7) & ~std::size_t{7}; }
    std::uint64_t utf8() {
        const std::uint32_t b0 = get(8);
        int extra = 0;
        std::uint64_t v;
        if (b0 < 0x80) return b0;
        if ((b0 & 0xE0) == 0xC0) { extra = 1; v = b0 & 0x1F; } else if ((b0 & 0xF0) == 0xE0) { extra = 2; v = b0 & 0x0F; } else if ((b0 & 0xF8) == 0xF0) { extra = 3; v = b0 & 0x07; }
        else if ((b0 & 0xFC) == 0xF8) { extra = 4; v = b0 & 0x03; } else if ((b0 & 0xFE) == 0xFC) { extra = 5; v = b0 & 0x01; } else { extra = 6; v = 0; }
        for (int i = 0; i < extra; ++i) v = (v << 6) | (get(8) & 0x3F);
        return v;
    }
};

bool decode_residual(Bits& br, std::uint32_t block, int order, std::int32_t* out) {
    const std::uint32_t method = br.get(2);
    if (method > 1) return false;
    const int pbits = method == 0 ? 4 : 5;
    const std::uint32_t porder = br.get(4);
    const std::uint32_t partitions = 1u << porder;
    const std::uint32_t psize = block >> porder;
    std::uint32_t idx = static_cast<std::uint32_t>(order);
    for (std::uint32_t p = 0; p < partitions; ++p) {
        const std::uint32_t count = (p == 0 ? psize - static_cast<std::uint32_t>(order) : psize);
        if (p == 0 && psize < static_cast<std::uint32_t>(order)) return false;
        const std::uint32_t param = br.get(pbits);
        if (param == (method == 0 ? 15u : 31u)) {
            const std::uint32_t bits = br.get(5);
            for (std::uint32_t i = 0; i < count; ++i) out[idx++] = br.get_signed(static_cast<int>(bits));
        } else {
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t q = br.unary();
                const std::uint32_t r = br.get(static_cast<int>(param));
                const std::uint32_t v = (q << param) | r;
                out[idx++] = static_cast<std::int32_t>(v >> 1) ^ -static_cast<std::int32_t>(v & 1);
            }
        }
        if (br.overrun) return false;
    }
    return true;
}

bool decode_subframe(Bits& br, std::uint32_t block, int bps, std::int32_t* out, std::string& error) {
    auto fail = [&](const char* what) { error = br.overrun ? "flac: truncated frame" : what; return false; };
    if (br.get(1) != 0) return fail("flac: bad subframe");
    const std::uint32_t type = br.get(6);
    int wasted = 0;
    if (br.get(1)) { wasted = 1; while (br.get(1) == 0 && !br.overrun) if (wasted < bps) ++wasted; }
    if (br.overrun) return fail("flac: truncated frame");
    if (wasted >= bps) return fail("flac: wasted bits of the sample size or more");
    bps -= wasted;
    if (type == 0) { const std::int32_t v = br.get_signed(bps); for (std::uint32_t i = 0; i < block; ++i) out[i] = v; }
    else if (type == 1) { for (std::uint32_t i = 0; i < block; ++i) out[i] = br.get_signed(bps); }
    else if (type >= 8 && type <= 12) {
        const int order = static_cast<int>(type - 8);
        if (static_cast<std::uint32_t>(order) > block) return fail("flac: predictor order above the block size");
        for (int i = 0; i < order; ++i) out[i] = br.get_signed(bps);
        if (!decode_residual(br, block, order, out)) return fail("flac: bad residual");
        for (std::uint32_t i = static_cast<std::uint32_t>(order); i < block; ++i) {
            std::int64_t pred = 0;
            switch (order) {
                case 0: pred = 0; break;
                case 1: pred = out[i - 1]; break;
                case 2: pred = 2 * static_cast<std::int64_t>(out[i - 1]) - out[i - 2]; break;
                case 3: pred = 3 * static_cast<std::int64_t>(out[i - 1]) - 3 * static_cast<std::int64_t>(out[i - 2]) + out[i - 3]; break;
                default: pred = 4 * static_cast<std::int64_t>(out[i - 1]) - 6 * static_cast<std::int64_t>(out[i - 2]) + 4 * static_cast<std::int64_t>(out[i - 3]) - out[i - 4]; break;
            }
            out[i] = static_cast<std::int32_t>(pred + out[i]);
        }
    } else if (type >= 32) {
        const int order = static_cast<int>(type - 31);
        if (static_cast<std::uint32_t>(order) > block) return fail("flac: predictor order above the block size");
        for (int i = 0; i < order; ++i) out[i] = br.get_signed(bps);
        const int precision = static_cast<int>(br.get(4)) + 1;
        if (precision == 16) return fail("flac: bad LPC precision");
        const int shift = br.get_signed(5);
        if (shift < 0) return fail("flac: negative LPC shift");
        std::int32_t coef[32];
        for (int i = 0; i < order; ++i) coef[i] = br.get_signed(precision);
        if (!decode_residual(br, block, order, out)) return fail("flac: bad residual");
        for (std::uint32_t i = static_cast<std::uint32_t>(order); i < block; ++i) {
            std::int64_t sum = 0;
            for (int j = 0; j < order; ++j) sum += static_cast<std::int64_t>(coef[j]) * out[i - 1 - static_cast<std::uint32_t>(j)];
            out[i] = static_cast<std::int32_t>((sum >> shift) + out[i]);
        }
    } else return fail("flac: reserved subframe type");
    if (wasted > 0) for (std::uint32_t i = 0; i < block; ++i) out[i] = static_cast<std::int32_t>(static_cast<std::uint32_t>(out[i]) << wasted);
    return !br.overrun || fail("flac: truncated frame");
}

}  // namespace

bool probe_flac(std::span<const std::uint8_t> b, AudioHeader& out, std::string& error) {
    if (b.size() < 42 || std::memcmp(b.data(), "fLaC", 4) != 0) { error = "flac: bad signature"; return false; }
    if ((b[4] & 0x7F) != 0) { error = "flac: missing STREAMINFO"; return false; }
    const std::uint32_t len = static_cast<std::uint32_t>(b[5]) << 16 | static_cast<std::uint32_t>(b[6]) << 8 | b[7];
    if (len < 34) { error = "flac: STREAMINFO shorter than 34 bytes"; return false; }
    const std::uint8_t* s = b.data() + 8;
    out.sample_rate = static_cast<std::uint32_t>(s[10]) << 12 | static_cast<std::uint32_t>(s[11]) << 4 | (s[12] >> 4);
    out.channels = static_cast<std::uint16_t>(((s[12] >> 1) & 7) + 1);
    out.frames = (static_cast<std::uint64_t>(s[13] & 0x0F) << 32) | static_cast<std::uint64_t>(s[14]) << 24 | static_cast<std::uint64_t>(s[15]) << 16 | static_cast<std::uint64_t>(s[16]) << 8 | s[17];
    if (out.sample_rate == 0) { error = "flac: missing STREAMINFO"; return false; }
    return true;
}

bool decode_flac(std::span<const std::uint8_t> b, AudioClip& out, std::string& error, std::size_t max_samples) {
    const std::string over = "flac: more than " + std::to_string(max_samples) + " samples, the decode limit";
    if (b.size() < 42 || std::memcmp(b.data(), "fLaC", 4) != 0) { error = "flac: bad signature"; return false; }
    std::size_t p = 4;
    std::uint32_t rate = 0;
    int channels = 0, bps = 0;
    std::uint64_t total = 0;
    bool last = false;
    while (!last && p + 4 <= b.size()) {
        last = (b[p] & 0x80) != 0;
        const int type = b[p] & 0x7F;
        const std::uint32_t len = static_cast<std::uint32_t>(b[p + 1]) << 16 | static_cast<std::uint32_t>(b[p + 2]) << 8 | b[p + 3];
        p += 4;
        if (p + len > b.size()) { error = "flac: truncated metadata"; return false; }
        if (type == 0) {
            if (len < 34) { error = "flac: STREAMINFO shorter than 34 bytes"; return false; }
            const std::uint8_t* s = b.data() + p;
            rate = static_cast<std::uint32_t>(s[10]) << 12 | static_cast<std::uint32_t>(s[11]) << 4 | (s[12] >> 4);
            channels = ((s[12] >> 1) & 7) + 1;
            bps = ((s[12] & 1) << 4 | (s[13] >> 4)) + 1;
            total = (static_cast<std::uint64_t>(s[13] & 0x0F) << 32) | static_cast<std::uint64_t>(s[14]) << 24 | static_cast<std::uint64_t>(s[15]) << 16 | static_cast<std::uint64_t>(s[16]) << 8 | s[17];
        }
        p += len;
    }
    if (rate == 0 || channels == 0 || bps == 0) { error = "flac: missing STREAMINFO"; return false; }
    if (bps > 24) { error = "flac: more than 24 bits per sample"; return false; }
    if (total > max_samples / static_cast<std::size_t>(channels)) { error = over; return false; }
    out.sample_rate = rate; out.channels = static_cast<std::uint16_t>(channels);
    out.samples.clear();
    if (total != 0) out.samples.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(total * static_cast<std::uint64_t>(channels), std::uint64_t{b.size()} * 4)));
    Bits br{b, p * 8};
    std::vector<std::int32_t> ch[8];
    const float scale = 1.0f / static_cast<float>(1u << (bps - 1));
    while (br.pos + 32 <= b.size() * 8) {
        // frame header: sync 0xFFF8 or 0xFFF9
        if (br.get(14) != 0x3FFE) { error = "flac: lost sync"; return false; }
        br.get(1);
        const int blocking = static_cast<int>(br.get(1));
        const std::uint32_t bs_code = br.get(4), sr_code = br.get(4), ch_code = br.get(4), bps_code = br.get(3);
        br.get(1);
        (void)blocking;
        (void)br.utf8();
        std::uint32_t block = 0;
        switch (bs_code) { case 1: block = 192; break; case 6: block = br.get(8) + 1; break; case 7: block = br.get(16) + 1; break; default: block = bs_code >= 2 && bs_code <= 5 ? 576u << (bs_code - 2) : bs_code >= 8 ? 256u << (bs_code - 8) : 0; }
        if (sr_code == 12) br.get(8); else if (sr_code == 13 || sr_code == 14) br.get(16);
        int fbps = bps;
        switch (bps_code) { case 1: fbps = 8; break; case 2: fbps = 12; break; case 4: fbps = 16; break; case 5: fbps = 20; break; case 6: fbps = 24; break; default: break; }
        br.get(8);  // header crc
        if (block == 0 || block > 65536) { error = "flac: bad block size"; return false; }
        int nch = channels;
        int mode = 0;  // 0 independent, 1 left-side, 2 right-side, 3 mid-side
        if (ch_code <= 7) nch = static_cast<int>(ch_code) + 1; else if (ch_code == 8) { nch = 2; mode = 1; } else if (ch_code == 9) { nch = 2; mode = 2; } else if (ch_code == 10) { nch = 2; mode = 3; } else { error = "flac: bad channel assignment"; return false; }
        if (nch != channels) { error = "flac: a frame of " + std::to_string(nch) + " channels in a stream of " + std::to_string(channels); return false; }
        if (std::size_t{block} * static_cast<std::size_t>(nch) > max_samples - out.samples.size()) { error = over; return false; }
        for (int c = 0; c < nch; ++c) {
            ch[c].assign(block, 0);
            const int sub_bps = fbps + ((mode == 1 && c == 1) || (mode == 2 && c == 0) || (mode == 3 && c == 1) ? 1 : 0);
            if (!decode_subframe(br, block, sub_bps, ch[c].data(), error)) return false;
        }
        br.align();
        br.get(16);  // frame crc
        if (mode == 1) for (std::uint32_t i = 0; i < block; ++i) ch[1][i] = static_cast<std::int32_t>(static_cast<std::int64_t>(ch[0][i]) - ch[1][i]);
        else if (mode == 2) for (std::uint32_t i = 0; i < block; ++i) ch[0][i] = static_cast<std::int32_t>(static_cast<std::int64_t>(ch[1][i]) + ch[0][i]);
        else if (mode == 3) for (std::uint32_t i = 0; i < block; ++i) { const std::int64_t side = ch[1][i], mid = static_cast<std::int64_t>(static_cast<std::uint64_t>(static_cast<std::int64_t>(ch[0][i])) << 1) | (side & 1); ch[0][i] = static_cast<std::int32_t>((mid + side) >> 1); ch[1][i] = static_cast<std::int32_t>((mid - side) >> 1); }
        for (std::uint32_t i = 0; i < block; ++i) for (int c = 0; c < nch; ++c) out.samples.push_back(static_cast<float>(ch[c][i]) * scale);
        if (br.overrun) { error = "flac: truncated frame"; return false; }
        if (total != 0 && out.frames() >= total) break;
    }
    if (total != 0 && out.frames() > total) out.samples.resize(static_cast<std::size_t>(total) * static_cast<std::size_t>(channels));
    return true;
}

}  // namespace jage::assets
