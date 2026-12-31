#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "deflate_tables.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/inflate.hpp"

namespace jage::assets {
namespace {

// The input as pieces from the reader; a read failure keeps the reader's own message.
struct Source {
    explicit Source(const InflateRead& r) : read(r) {}
    const InflateRead& read;
    std::span<const std::uint8_t> piece;
    std::size_t pos = 0;
    bool ended = false, failed = false;
    std::string read_error;
    bool more() {
        while (pos >= piece.size()) {
            if (ended || failed) return false;
            std::span<const std::uint8_t> next;
            if (!read(next, read_error)) { failed = true; return false; }
            if (next.empty()) { ended = true; return false; }
            piece = next;
            pos = 0;
        }
        return true;
    }
    bool byte(std::uint8_t& b) {
        if (!more()) return false;
        b = piece[pos++];
        return true;
    }
};

struct BitReader {
    explicit BitReader(Source& s) : src(s) {}
    Source& src;
    std::uint32_t bits = 0;
    int count = 0;
    bool overrun = false;
    std::uint32_t get(int n) {
        while (count < n) {
            std::uint8_t b = 0;
            if (!src.byte(b)) { overrun = true; return 0; }
            bits |= static_cast<std::uint32_t>(b) << count;
            count += 8;
        }
        const std::uint32_t v = bits & ((1u << n) - 1u);
        bits >>= n;
        count -= n;
        return v;
    }
    void align() { bits = 0; count = 0; }
};

// The window and the output piece: the last 32 KiB stay for back references, the rest goes to the writer.
struct Output {
    static constexpr std::size_t kHistory = 32768;
    Output(const InflateWrite& w, std::uint64_t max) : write(w), max_size(max) {}
    const InflateWrite& write;
    std::uint64_t max_size;
    std::vector<std::uint8_t> buf = std::vector<std::uint8_t>(kHistory + kInflatePiece);
    std::size_t n = 0, flushed = 0;
    std::uint64_t produced = 0;
    std::uint32_t crc = 0;
    bool want_crc = false;  // the gzip framing checks it; a raw stream's caller computes its own
    bool failed = false;
    std::string write_error;
    bool flush() {
        if (n > flushed) {
            const std::span<const std::uint8_t> bytes(buf.data() + flushed, n - flushed);
            if (want_crc) crc = crc32(bytes, crc);
            if (!write(bytes, write_error)) { failed = true; return false; }
        }
        flushed = n;
        return true;
    }
    // afterwards fewer than kInflatePiece bytes wait for the writer and the buffer has room
    bool make_room() {
        if ((n - flushed >= kInflatePiece || n == buf.size()) && !flush()) return false;
        if (n == buf.size()) {
            std::memmove(buf.data(), buf.data() + n - kHistory, kHistory);
            n = flushed = kHistory;
        }
        return true;
    }
    bool put(std::uint8_t b) {
        if (!make_room()) return false;
        buf[n++] = b;
        ++produced;
        return true;
    }
};

struct Huffman {
    std::uint16_t counts[16] = {};
    std::uint16_t symbols[320] = {};
    bool build(const std::uint8_t* lengths, int n) {
        std::memset(counts, 0, sizeof counts);
        for (int i = 0; i < n; ++i) counts[lengths[i]]++;
        counts[0] = 0;
        std::uint16_t offsets[16];
        offsets[1] = 0;
        for (int i = 1; i < 15; ++i) offsets[i + 1] = static_cast<std::uint16_t>(offsets[i] + counts[i]);
        for (int i = 0; i < n; ++i) if (lengths[i] != 0) symbols[offsets[lengths[i]]++] = static_cast<std::uint16_t>(i);
        return true;
    }
    int decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            code |= static_cast<int>(br.get(1));
            if (br.overrun) return -1;
            const int count = counts[len];
            if (code - count < first) return symbols[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

// the fixed tables of deflate block type 1
struct FixedHuffman {
    Huffman lit, dist;
    FixedHuffman() {
        std::uint8_t l[288];
        for (int i = 0; i < 144; ++i) l[i] = 8;
        for (int i = 144; i < 256; ++i) l[i] = 9;
        for (int i = 256; i < 280; ++i) l[i] = 7;
        for (int i = 280; i < 288; ++i) l[i] = 8;
        lit.build(l, 288);
        std::uint8_t d[30];
        for (int i = 0; i < 30; ++i) d[i] = 5;
        dist.build(d, 30);
    }
};

bool inflate_block(BitReader& br, const Huffman& lit, const Huffman& dist, Output& out, std::uint64_t stream_start, std::string& error) {
    while (true) {
        const int sym = lit.decode(br);
        if (sym < 0) { error = br.overrun ? "deflate: truncated" : "deflate: bad literal code"; return false; }
        if (out.produced >= out.max_size && sym != 256) { error = "deflate: output over its limit"; return false; }
        if (sym < 256) { if (!out.put(static_cast<std::uint8_t>(sym))) return false; continue; }
        if (sym == 256) return true;
        const int li = sym - 257;
        if (li >= 29) { error = "deflate: bad length"; return false; }
        const std::size_t len = kLenBase[li] + br.get(kLenExtra[li]);
        const int di = dist.decode(br);
        if (di < 0 || di >= 30) { error = br.overrun ? "deflate: truncated" : "deflate: bad distance code"; return false; }
        const std::size_t d = kDistBase[di] + br.get(kDistExtra[di]);
        if (d > out.produced - stream_start) { error = "deflate: distance beyond output"; return false; }
        if (len > out.max_size - out.produced) { error = "deflate: output over its limit"; return false; }
        for (std::size_t i = 0; i < len; ++i) {
            if (!out.make_room()) return false;
            out.buf[out.n] = out.buf[out.n - d];
            ++out.n;
            ++out.produced;
        }
        if (br.overrun) { error = "deflate: truncated"; return false; }
    }
}

// One deflate stream into `out`; a reader's or writer's failure leaves its own message in `error`.
bool inflate_raw(Source& src, Output& out, std::string& error) {
    BitReader br(src);
    const std::uint64_t stream_start = out.produced;
    bool last = false;
    bool ok = true;
    while (ok && !last) {
        last = br.get(1) != 0;
        const std::uint32_t type = br.get(2);
        if (br.overrun) { error = "deflate: truncated"; ok = false; break; }
        if (type == 0) {
            br.align();
            std::uint8_t h[4];
            bool whole = true;
            for (std::uint8_t& b : h) whole = whole && src.byte(b);
            if (!whole) { error = "deflate: truncated stored block"; ok = false; break; }
            const std::uint32_t len = h[0] | static_cast<std::uint32_t>(h[1]) << 8;
            const std::uint32_t nlen = h[2] | static_cast<std::uint32_t>(h[3]) << 8;
            if ((len ^ 0xFFFFu) != nlen) { error = "deflate: bad stored block"; ok = false; break; }
            if (len > out.max_size - out.produced) { error = "deflate: output over its limit"; ok = false; break; }
            std::uint32_t left = len;
            while (ok && left > 0) {
                if (!src.more()) { error = "deflate: bad stored block"; ok = false; break; }
                if (!out.make_room()) { ok = false; break; }
                const std::size_t take = std::min<std::size_t>({left, src.piece.size() - src.pos, out.buf.size() - out.n, kInflatePiece - (out.n - out.flushed)});
                std::memcpy(out.buf.data() + out.n, src.piece.data() + src.pos, take);
                src.pos += take;
                out.n += take;
                out.produced += take;
                left -= static_cast<std::uint32_t>(take);
            }
        } else if (type == 1) {
            static const FixedHuffman fixed;  // built once, on whichever thread gets here first
            ok = inflate_block(br, fixed.lit, fixed.dist, out, stream_start, error);
        } else if (type == 2) {
            const int hlit = static_cast<int>(br.get(5)) + 257, hdist = static_cast<int>(br.get(5)) + 1, hclen = static_cast<int>(br.get(4)) + 4;
            static constexpr std::uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            std::uint8_t clens[19] = {};
            for (int i = 0; i < hclen; ++i) clens[order[i]] = static_cast<std::uint8_t>(br.get(3));
            Huffman clh;
            clh.build(clens, 19);
            std::uint8_t lengths[320] = {};
            int n = 0;
            while (ok && n < hlit + hdist) {
                const int sym = clh.decode(br);
                if (sym < 0) { error = br.overrun ? "deflate: truncated" : "deflate: bad code length code"; ok = false; break; }
                if (sym < 16) { lengths[n++] = static_cast<std::uint8_t>(sym); continue; }
                int repeat = 0;
                std::uint8_t value = 0;
                if (sym == 16) {
                    if (n == 0) { error = "deflate: repeat without previous"; ok = false; break; }
                    value = lengths[n - 1];
                    repeat = 3 + static_cast<int>(br.get(2));
                } else if (sym == 17) {
                    repeat = 3 + static_cast<int>(br.get(3));
                } else {
                    repeat = 11 + static_cast<int>(br.get(7));
                }
                if (n + repeat > hlit + hdist) { error = "deflate: code lengths overflow"; ok = false; break; }
                while (repeat-- > 0) lengths[n++] = value;
            }
            if (!ok) break;
            Huffman lit, dist;
            lit.build(lengths, hlit);
            dist.build(lengths + hlit, hdist);
            ok = inflate_block(br, lit, dist, out, stream_start, error);
        } else {
            error = "deflate: reserved block type";
            ok = false;
        }
        if (ok && br.overrun) { error = "deflate: truncated"; ok = false; }
    }
    if (src.failed) error = src.read_error;
    else if (out.failed) error = out.write_error;
    return ok && !src.failed && !out.failed;
}

bool read_le(Source& src, int bytes, std::uint32_t& out) {
    out = 0;
    for (int i = 0; i < bytes; ++i) {
        std::uint8_t b = 0;
        if (!src.byte(b)) return false;
        out |= static_cast<std::uint32_t>(b) << (8 * i);
    }
    return true;
}

bool skip_zero_terminated(Source& src) {
    for (;;) {
        std::uint8_t b = 0;
        if (!src.byte(b)) return false;
        if (b == 0) return true;
    }
}

// A member's header after its first byte, which the caller read.
bool gzip_header(Source& src, std::string& error) {
    std::uint8_t id2 = 0, method = 0, flags = 0;
    std::uint32_t ignored = 0;
    if (!src.byte(id2) || !src.byte(method) || !src.byte(flags) || !read_le(src, 4, ignored) || !read_le(src, 2, ignored)) { error = "gzip: truncated header"; return false; }
    if (id2 != 0x8B) { error = "gzip: not a gzip file"; return false; }
    if (method != 8) { error = "gzip: compression method " + std::to_string(method) + " is not deflate"; return false; }
    if ((flags & 0xE0) != 0) { error = "gzip: reserved header flags"; return false; }
    if ((flags & 0x04) != 0) {
        std::uint32_t xlen = 0;
        if (!read_le(src, 2, xlen)) { error = "gzip: truncated header"; return false; }
        for (std::uint32_t i = 0; i < xlen; ++i) { std::uint8_t b = 0; if (!src.byte(b)) { error = "gzip: truncated header"; return false; } }
    }
    if ((flags & 0x08) != 0 && !skip_zero_terminated(src)) { error = "gzip: truncated header"; return false; }
    if ((flags & 0x10) != 0 && !skip_zero_terminated(src)) { error = "gzip: truncated header"; return false; }
    if ((flags & 0x02) != 0 && !read_le(src, 2, ignored)) { error = "gzip: truncated header"; return false; }
    return true;
}

}  // namespace

bool inflate_stream(const InflateRead& read, const InflateWrite& write, std::uint64_t max_size, std::string& error) {
    Source src(read);
    Output out(write, max_size);
    if (!inflate_raw(src, out, error)) return false;
    if (!out.flush()) { error = out.write_error; return false; }
    return true;
}

bool gunzip_stream(const InflateRead& read, const InflateWrite& write, std::uint64_t max_size, std::string& error) {
    Source src(read);
    std::uint64_t total = 0;
    bool first = true;
    for (;;) {
        std::uint8_t id1 = 0;
        if (!src.byte(id1)) {
            if (src.failed) { error = src.read_error; return false; }
            if (first) { error = "gzip: empty input"; return false; }
            return true;
        }
        if (!first && id1 == 0) {
            while (src.byte(id1) && id1 == 0) {}
            if (src.failed) { error = src.read_error; return false; }
            if (src.ended) return true;
            error = "gzip: bytes after the last member";
            return false;
        }
        if (id1 != 0x1F) { error = first ? "gzip: not a gzip file" : "gzip: bytes after the last member"; return false; }
        if (!gzip_header(src, error)) { if (src.failed) error = src.read_error; return false; }
        Output out(write, max_size - total);
        out.want_crc = true;
        if (!inflate_raw(src, out, error) || !out.flush()) { if (out.failed) error = out.write_error; return false; }
        std::uint32_t crc = 0, size = 0;
        if (!read_le(src, 4, crc) || !read_le(src, 4, size)) { error = src.failed ? src.read_error : "gzip: truncated trailer"; return false; }
        if (crc != out.crc) { error = "gzip: CRC-32 mismatch"; return false; }
        if (size != static_cast<std::uint32_t>(out.produced)) { error = "gzip: length mismatch"; return false; }
        total += out.produced;
        first = false;
    }
}

bool inflate(std::span<const std::uint8_t> in, std::vector<std::uint8_t>& out, std::string& error, std::size_t max_size) {
    bool given = false;
    const InflateRead read = [&](std::span<const std::uint8_t>& piece, std::string&) {
        piece = given ? std::span<const std::uint8_t>() : in;
        given = true;
        return true;
    };
    const InflateWrite write = [&](std::span<const std::uint8_t> bytes, std::string&) {
        out.insert(out.end(), bytes.begin(), bytes.end());
        return true;
    };
    return inflate_stream(read, write, max_size - std::min(max_size, out.size()), error);
}


std::uint32_t adler32(std::span<const std::uint8_t> bytes) noexcept {
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t c : bytes) { a = (a + c) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}

bool zlib_decompress(std::span<const std::uint8_t> in, std::vector<std::uint8_t>& out, std::string& error, std::size_t max_size) {
    if (in.size() < 6) { error = "zlib: too short"; return false; }
    if ((in[0] & 0x0F) != 8 || ((static_cast<std::uint32_t>(in[0]) << 8 | in[1]) % 31) != 0) { error = "zlib: bad header"; return false; }
    if (in[1] & 0x20) { error = "zlib: preset dictionary"; return false; }
    if (!inflate(in.subspan(2, in.size() - 6), out, error, max_size)) return false;
    const std::uint32_t expect = static_cast<std::uint32_t>(in[in.size() - 4]) << 24 | static_cast<std::uint32_t>(in[in.size() - 3]) << 16 | static_cast<std::uint32_t>(in[in.size() - 2]) << 8 | in[in.size() - 1];
    if (adler32(out) != expect) { error = "zlib: checksum mismatch"; return false; }
    return true;
}

std::vector<std::uint8_t> zlib_store(std::span<const std::uint8_t> bytes) {
    std::vector<std::uint8_t> out{0x78, 0x01};
    std::size_t pos = 0;
    do {
        const std::size_t n = std::min<std::size_t>(65535, bytes.size() - pos);
        const bool last = pos + n >= bytes.size();
        out.push_back(last ? 1 : 0);
        out.push_back(static_cast<std::uint8_t>(n & 0xFF));
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(~n & 0xFF));
        out.push_back(static_cast<std::uint8_t>((~n >> 8) & 0xFF));
        out.insert(out.end(), bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < bytes.size());
    const std::uint32_t a = adler32(bytes);
    out.push_back(static_cast<std::uint8_t>(a >> 24)); out.push_back(static_cast<std::uint8_t>(a >> 16)); out.push_back(static_cast<std::uint8_t>(a >> 8)); out.push_back(static_cast<std::uint8_t>(a));
    return out;
}

namespace {

// ---- deflate: fixed Huffman codes, greedy LZ77 over a hash chain ----

struct BitWriter {
    std::vector<std::uint8_t>& out;
    std::uint64_t acc = 0;
    int bits = 0;
    explicit BitWriter(std::vector<std::uint8_t>& o) : out(o) {}
    void put(std::uint32_t value, int count) {  // least significant bit first
        acc |= static_cast<std::uint64_t>(value) << bits;
        bits += count;
        while (bits >= 8) { out.push_back(static_cast<std::uint8_t>(acc)); acc >>= 8; bits -= 8; }
    }
    void put_code(std::uint32_t code, int length) {  // Huffman codes go most significant bit first
        std::uint32_t r = 0;
        for (int i = 0; i < length; ++i) r |= ((code >> i) & 1u) << (length - 1 - i);
        put(r, length);
    }
    void flush() { if (bits > 0) { out.push_back(static_cast<std::uint8_t>(acc)); acc = 0; bits = 0; } }
};

void put_symbol(BitWriter& w, std::uint32_t sym) {  // fixed literal/length code (RFC 1951 section 3.2.6)
    if (sym < 144) w.put_code(0x30 + sym, 8);
    else if (sym < 256) w.put_code(0x190 + (sym - 144), 9);
    else if (sym < 280) w.put_code(sym - 256, 7);
    else w.put_code(0xC0 + (sym - 280), 8);
}

}  // namespace

std::vector<std::uint8_t> zlib_deflate(std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> out = {0x78, 0x9C};
    BitWriter w(out);
    w.put(1, 1);  // BFINAL
    w.put(1, 2);  // fixed Huffman
    constexpr std::size_t kWindow = 32768, kChain = 48, kHashSize = 1u << 15;
    std::vector<std::int32_t> head(kHashSize, -1), prev(data.size(), -1);
    auto hash = [&](std::size_t i) -> std::size_t { return ((static_cast<std::uint32_t>(data[i]) << 10) ^ (static_cast<std::uint32_t>(data[i + 1]) << 5) ^ data[i + 2]) & (kHashSize - 1); };
    auto insert = [&](std::size_t i) { if (i + 2 < data.size()) { const std::size_t h = hash(i); prev[i] = head[h]; head[h] = static_cast<std::int32_t>(i); } };
    std::size_t i = 0;
    while (i < data.size()) {
        std::size_t best_len = 0, best_dist = 0;
        if (i + 2 < data.size()) {
            const std::size_t max_len = std::min<std::size_t>(258, data.size() - i);
            std::int32_t cand = head[hash(i)];
            for (std::size_t chain = 0; cand >= 0 && chain < kChain; ++chain, cand = prev[static_cast<std::size_t>(cand)]) {
                const std::size_t c = static_cast<std::size_t>(cand);
                if (i - c > kWindow) break;
                std::size_t len = 0;
                while (len < max_len && data[c + len] == data[i + len]) ++len;
                if (len > best_len) { best_len = len; best_dist = i - c; if (len == max_len) break; }
            }
        }
        if (best_len >= 3) {
            std::uint32_t lc = 0;
            while (lc + 1 < 29 && kLenBase[lc + 1] <= best_len) ++lc;
            put_symbol(w, 257 + lc);
            if (kLenExtra[lc] != 0) w.put(static_cast<std::uint32_t>(best_len - kLenBase[lc]), kLenExtra[lc]);
            std::uint32_t dc = 0;
            while (dc + 1 < 30 && kDistBase[dc + 1] <= best_dist) ++dc;
            w.put_code(dc, 5);
            if (kDistExtra[dc] != 0) w.put(static_cast<std::uint32_t>(best_dist - kDistBase[dc]), kDistExtra[dc]);
            for (std::size_t k = 0; k < best_len; ++k) insert(i + k);
            i += best_len;
        } else {
            put_symbol(w, data[i]);
            insert(i);
            ++i;
        }
    }
    put_symbol(w, 256);
    w.flush();
    const std::uint32_t a = adler32(data);
    for (int sh = 24; sh >= 0; sh -= 8) out.push_back(static_cast<std::uint8_t>(a >> sh));
    return out;
}

namespace {
// built at compile time, so threads that call crc32 first at once share nothing they write
constexpr std::array<std::uint32_t, 256> kCrcTable = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) { std::uint32_t c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
    return t;
}();
}  // namespace

std::uint32_t crc32(std::span<const std::uint8_t> bytes, std::uint32_t seed) noexcept {
    const std::array<std::uint32_t, 256>& table = kCrcTable;
    std::uint32_t c = seed ^ 0xFFFFFFFFu;
    for (const std::uint8_t b : bytes) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

}  // namespace jage::assets
