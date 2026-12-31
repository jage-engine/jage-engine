// OpenEXR PIZ blocks, adapted from ImfHuf.cpp and ImfWav.cpp of OpenEXR v3.5.5 (docs/licensing/third-party/OpenEXR-LICENSE.txt).
// SPDX-License-Identifier: BSD-3-Clause; Copyright (c) Contributors to the OpenEXR Project.
#include "exr_piz.hpp"

#include <algorithm>
#include <cstring>

namespace jage::assets {
namespace {

constexpr std::uint32_t kBitmapBytes = 8192, kSymbols = 65537, kMaxLength = 58, kFastBits = 12;

std::uint32_t le16(const std::uint8_t* p) { return p[0] | static_cast<std::uint32_t>(p[1]) << 8; }
std::uint32_t le32(const std::uint8_t* p) { return le16(p) | le16(p + 2) << 16; }

// bits from the most significant end of each byte; past the bytes they read 0
struct Bits {
    std::span<const std::uint8_t> bytes;
    std::uint64_t pos = 0, end = 0;
    [[nodiscard]] std::uint64_t left() const { return end - pos; }
    [[nodiscard]] std::uint32_t peek(std::uint64_t at, std::uint32_t n) const {  // n <= 24
        const std::uint64_t first = at >> 3;
        std::uint32_t v = 0;
        for (std::uint64_t k = 0; k < 4; ++k) v = (v << 8) | (first + k < bytes.size() ? bytes[static_cast<std::size_t>(first + k)] : 0u);
        return (v >> (32u - static_cast<std::uint32_t>(at & 7u) - n)) & ((1u << n) - 1u);
    }
    std::uint32_t take(std::uint32_t n) { const std::uint32_t v = peek(pos, n); pos += n; return v; }
};

// six bits per symbol: a code length up to 58, 59 to 62 a run of 2 to 5 unused symbols, 63 a run of 6 plus the next byte
bool read_lengths(Bits& in, std::uint32_t first, std::uint32_t last, std::vector<std::uint8_t>& length, std::string& error) {
    for (std::uint32_t s = first; s <= last;) {
        if (in.left() < 6) { error = "exr: piz: truncated code table"; return false; }
        const std::uint32_t l = in.take(6);
        if (l <= kMaxLength) { length[s++] = static_cast<std::uint8_t>(l); continue; }
        std::uint32_t run = l - 57;
        if (l == 63) {
            if (in.left() < 8) { error = "exr: piz: truncated code table"; return false; }
            run = in.take(8) + 6;
        }
        if (run > last + 1 - s) { error = "exr: piz: code table run past its last symbol"; return false; }
        s += run;
    }
    return true;
}

struct Code {
    std::uint64_t first[kMaxLength + 1] = {};   // the lowest code of each length
    std::uint32_t count[kMaxLength + 1] = {};
    std::uint32_t offset[kMaxLength + 1] = {};  // of the length's symbols in `symbols`
    std::vector<std::uint32_t> symbols;         // by length, then by value
    std::vector<std::uint32_t> fast;            // by the next kFastBits bits: symbol << 6 | length, 0 for a longer code
};

// the longest codes count up from 0, each shorter length goes on at half the end of the length below
bool build_code(const std::vector<std::uint8_t>& length, std::uint32_t first, std::uint32_t last, Code& code, std::string& error) {
    std::uint32_t used = 0;
    for (std::uint32_t s = first; s <= last; ++s) if (length[s] != 0) { ++code.count[length[s]]; ++used; }
    std::uint64_t next = 0;
    std::uint32_t shorter = used;
    for (std::uint32_t l = kMaxLength; l >= 1; --l) {
        code.first[l] = next;
        const std::uint64_t end = next + code.count[l];
        shorter -= code.count[l];
        if (end > (std::uint64_t{1} << l) || ((end & 1u) != 0 && shorter != 0)) { error = "exr: piz: code lengths that are no prefix code"; return false; }
        next = end >> 1;
    }
    std::uint32_t at = 0;
    for (std::uint32_t l = 1; l <= kMaxLength; ++l) { code.offset[l] = at; at += code.count[l]; }
    code.symbols.resize(used);
    code.fast.assign(std::size_t{1} << kFastBits, 0);
    std::uint32_t placed[kMaxLength + 1] = {};
    for (std::uint32_t s = first; s <= last; ++s) {
        const std::uint32_t l = length[s];
        if (l == 0) continue;
        const std::uint32_t k = placed[l]++;
        code.symbols[code.offset[l] + k] = s;
        if (l > kFastBits) continue;
        const std::size_t base = static_cast<std::size_t>(code.first[l] + k) << (kFastBits - l);
        std::fill_n(code.fast.begin() + static_cast<std::ptrdiff_t>(base), std::size_t{1} << (kFastBits - l), (s << 6) | l);
    }
    return true;
}

// values until the bits end; the run symbol repeats the value before it as often as the byte after it says
bool read_values(Bits& in, const Code& code, std::uint32_t run_symbol, std::vector<std::uint16_t>& out, std::string& error) {
    std::size_t n = 0;
    while (in.left() != 0) {
        std::uint32_t symbol = 0, l = 0;
        if (const std::uint32_t e = code.fast[in.peek(in.pos, kFastBits)]; e != 0) { symbol = e >> 6; l = e & 63u; }
        else {
            std::uint64_t c = in.peek(in.pos, kFastBits);
            for (l = kFastBits + 1; l <= kMaxLength; ++l) {
                c = (c << 1) | in.peek(in.pos + l - 1, 1);
                if (c >= code.first[l] && c - code.first[l] < code.count[l]) { symbol = code.symbols[code.offset[l] + static_cast<std::uint32_t>(c - code.first[l])]; break; }
            }
            if (l > kMaxLength) { error = "exr: piz: bits that are no code"; return false; }
        }
        if (l > in.left()) { error = "exr: piz: a code past the end of its bits"; return false; }
        in.pos += l;
        if (symbol != run_symbol) {
            if (n == out.size()) { error = "exr: piz: more values than its block holds"; return false; }
            out[n++] = static_cast<std::uint16_t>(symbol);
            continue;
        }
        if (in.left() < 8) { error = "exr: piz: a code past the end of its bits"; return false; }
        const std::uint32_t run = in.take(8);
        if (n == 0) { error = "exr: piz: a run before the first value"; return false; }
        if (run > out.size() - n) { error = "exr: piz: more values than its block holds"; return false; }
        std::fill_n(out.begin() + static_cast<std::ptrdiff_t>(n), run, out[n - 1]);
        n += run;
    }
    if (n != out.size()) { error = "exr: piz: fewer values than its block holds"; return false; }
    return true;
}

// an average and a difference back to their pair: signed on 14 bits, modulo 65536 on 16
void unpair14(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const std::int32_t m = static_cast<std::int16_t>(l), d = static_cast<std::int16_t>(h);
    const std::int32_t x = m + (d & 1) + (d >> 1);
    a = static_cast<std::uint16_t>(x);
    b = static_cast<std::uint16_t>(x - d);
}
void unpair16(std::uint16_t l, std::uint16_t h, std::uint16_t& a, std::uint16_t& b) {
    const std::int32_t m = l, d = h;
    const std::int32_t y = (m - (d >> 1)) & 0xFFFF;
    a = static_cast<std::uint16_t>((d + y - 0x8000) & 0xFFFF);
    b = static_cast<std::uint16_t>(y);
}

// the inverse wavelet of OpenEXR ImfWav.cpp, coarsest level first; ox and oy are the steps of a column and a row in `v`
void unwavelet(std::uint16_t* v, std::uint32_t nx, std::size_t ox, std::uint32_t ny, std::size_t oy, bool wide) {
    const auto unpair = wide ? &unpair16 : &unpair14;
    std::uint32_t p2 = 1;
    while (p2 * 2 <= std::min(nx, ny)) p2 *= 2;
    for (std::uint32_t p = p2 / 2; p >= 1; p2 = p, p /= 2) {
        std::uint32_t y = 0;
        for (; y + p2 <= ny; y += p2) {
            std::uint16_t* row = v + y * oy;
            std::uint32_t x = 0;
            for (; x + p2 <= nx; x += p2) {
                std::uint16_t &c00 = row[x * ox], &c01 = row[(x + p) * ox], &c10 = row[x * ox + p * oy], &c11 = row[(x + p) * ox + p * oy];
                std::uint16_t i00, i01, i10, i11;
                unpair(c00, c10, i00, i10);
                unpair(c01, c11, i01, i11);
                unpair(i00, i01, c00, c01);
                unpair(i10, i11, c10, c11);
            }
            if ((nx & p) != 0) { std::uint16_t i00; unpair(row[x * ox], row[x * ox + p * oy], i00, row[x * ox + p * oy]); row[x * ox] = i00; }
        }
        if ((ny & p) == 0) continue;
        std::uint16_t* row = v + y * oy;
        for (std::uint32_t x = 0; x + p2 <= nx; x += p2) { std::uint16_t i00; unpair(row[x * ox], row[(x + p) * ox], i00, row[(x + p) * ox]); row[x * ox] = i00; }
    }
}

}  // namespace

bool piz_decode(std::span<const std::uint8_t> block, std::span<const std::uint8_t> words, std::uint32_t width, std::uint32_t lines, std::vector<std::uint8_t>& out, std::string& error) {
    std::size_t per_pixel = 0;
    for (const std::uint8_t w : words) per_pixel += w;
    const std::size_t total = per_pixel * width * lines;
    if (block.size() < 4) { error = "exr: piz: truncated block"; return false; }
    const std::uint32_t low = le16(block.data()), high = le16(block.data() + 2);
    std::size_t p = 4;
    if (high >= kBitmapBytes) { error = "exr: piz: value table past its 8192 bytes"; return false; }
    if (low <= high && high - low + 1 > block.size() - p) { error = "exr: piz: truncated value table"; return false; }
    // the values in use in ascending order, 0 always among them
    std::vector<std::uint16_t> value(65536, 0);
    std::uint32_t values = 1;
    for (std::uint32_t byte = low; byte <= high; ++byte)
        for (std::uint32_t bit = 0; bit < 8; ++bit)
            if ((block[p + byte - low] >> bit & 1u) != 0 && byte * 8 + bit != 0) value[values++] = static_cast<std::uint16_t>(byte * 8 + bit);
    if (low <= high) p += high - low + 1;
    if (block.size() - p < 4) { error = "exr: piz: truncated block"; return false; }
    const std::uint32_t coded = le32(block.data() + p);
    p += 4;
    if (coded > block.size() - p) { error = "exr: piz: code data past its block"; return false; }
    if (coded < 20) { error = "exr: piz: truncated code data"; return false; }
    const std::uint8_t* h = block.data() + p;
    const std::uint32_t first = le32(h), last = le32(h + 4), bit_count = le32(h + 12);
    if (first > last || last >= kSymbols) { error = "exr: piz: bad code table range"; return false; }
    Bits table{block.subspan(p + 20, coded - 20), 0, static_cast<std::uint64_t>(coded - 20) * 8};
    std::vector<std::uint8_t> length(kSymbols, 0);
    if (!read_lengths(table, first, last, length, error)) return false;
    const std::size_t table_bytes = static_cast<std::size_t>((table.pos + 7) / 8);
    Bits data{block.subspan(p + 20 + table_bytes, coded - 20 - table_bytes), 0, bit_count};
    if (bit_count > data.bytes.size() * 8) { error = "exr: piz: more bits than its code data holds"; return false; }
    // a value takes a bit at least, a run of 255 more ten
    if (total > (static_cast<std::uint64_t>(bit_count) / 10 + 1) * 256) { error = "exr: piz: fewer bits than its block needs"; return false; }
    Code code;
    if (!build_code(length, first, last, code, error)) return false;
    std::vector<std::uint16_t> v(total);
    if (!read_values(data, code, last, v, error)) return false;
    std::size_t start = 0;
    for (const std::uint8_t w : words) {
        for (std::size_t j = 0; j < w; ++j) unwavelet(v.data() + start + j, width, w, lines, static_cast<std::size_t>(width) * w, values - 1 >= (1u << 14));
        start += static_cast<std::size_t>(w) * width * lines;
    }
    for (std::uint16_t& x : v) x = value[x];
    // channel by channel in the block, line by line in the file
    out.resize(total * 2);
    std::size_t at = 0;
    for (std::uint32_t y = 0; y < lines; ++y) {
        start = 0;
        for (const std::uint8_t w : words) {
            const std::size_t row = static_cast<std::size_t>(w) * width;
            std::memcpy(out.data() + at, v.data() + start + y * row, row * 2);
            at += row * 2;
            start += row * lines;
        }
    }
    return true;
}

}  // namespace jage::assets
