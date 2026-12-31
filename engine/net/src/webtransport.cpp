#include "jage/net/webtransport.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/time.hpp"
#include "web/host_name.hpp"

namespace jage::net {

using Bytes = std::vector<std::uint8_t>;

namespace h3 {
namespace {

struct HuffCode {
    std::uint32_t code;
    std::uint8_t bits;
};

// RFC 7541 appendix B: the code of each byte value, then EOS.
constexpr HuffCode kHuffman[257] = {
    {0x1ff8, 13}, {0x7fffd8, 23}, {0xfffffe2, 28}, {0xfffffe3, 28}, {0xfffffe4, 28}, {0xfffffe5, 28},
    {0xfffffe6, 28}, {0xfffffe7, 28}, {0xfffffe8, 28}, {0xffffea, 24}, {0x3ffffffc, 30}, {0xfffffe9, 28},
    {0xfffffea, 28}, {0x3ffffffd, 30}, {0xfffffeb, 28}, {0xfffffec, 28}, {0xfffffed, 28}, {0xfffffee, 28},
    {0xfffffef, 28}, {0xffffff0, 28}, {0xffffff1, 28}, {0xffffff2, 28}, {0x3ffffffe, 30}, {0xffffff3, 28},
    {0xffffff4, 28}, {0xffffff5, 28}, {0xffffff6, 28}, {0xffffff7, 28}, {0xffffff8, 28}, {0xffffff9, 28},
    {0xffffffa, 28}, {0xffffffb, 28}, {0x14, 6}, {0x3f8, 10}, {0x3f9, 10}, {0xffa, 12},
    {0x1ff9, 13}, {0x15, 6}, {0xf8, 8}, {0x7fa, 11}, {0x3fa, 10}, {0x3fb, 10},
    {0xf9, 8}, {0x7fb, 11}, {0xfa, 8}, {0x16, 6}, {0x17, 6}, {0x18, 6},
    {0x0, 5}, {0x1, 5}, {0x2, 5}, {0x19, 6}, {0x1a, 6}, {0x1b, 6},
    {0x1c, 6}, {0x1d, 6}, {0x1e, 6}, {0x1f, 6}, {0x5c, 7}, {0xfb, 8},
    {0x7ffc, 15}, {0x20, 6}, {0xffb, 12}, {0x3fc, 10}, {0x1ffa, 13}, {0x21, 6},
    {0x5d, 7}, {0x5e, 7}, {0x5f, 7}, {0x60, 7}, {0x61, 7}, {0x62, 7},
    {0x63, 7}, {0x64, 7}, {0x65, 7}, {0x66, 7}, {0x67, 7}, {0x68, 7},
    {0x69, 7}, {0x6a, 7}, {0x6b, 7}, {0x6c, 7}, {0x6d, 7}, {0x6e, 7},
    {0x6f, 7}, {0x70, 7}, {0x71, 7}, {0x72, 7}, {0xfc, 8}, {0x73, 7},
    {0xfd, 8}, {0x1ffb, 13}, {0x7fff0, 19}, {0x1ffc, 13}, {0x3ffc, 14}, {0x22, 6},
    {0x7ffd, 15}, {0x3, 5}, {0x23, 6}, {0x4, 5}, {0x24, 6}, {0x5, 5},
    {0x25, 6}, {0x26, 6}, {0x27, 6}, {0x6, 5}, {0x74, 7}, {0x75, 7},
    {0x28, 6}, {0x29, 6}, {0x2a, 6}, {0x7, 5}, {0x2b, 6}, {0x76, 7},
    {0x2c, 6}, {0x8, 5}, {0x9, 5}, {0x2d, 6}, {0x77, 7}, {0x78, 7},
    {0x79, 7}, {0x7a, 7}, {0x7b, 7}, {0x7ffe, 15}, {0x7fc, 11}, {0x3ffd, 14},
    {0x1ffd, 13}, {0xffffffc, 28}, {0xfffe6, 20}, {0x3fffd2, 22}, {0xfffe7, 20}, {0xfffe8, 20},
    {0x3fffd3, 22}, {0x3fffd4, 22}, {0x3fffd5, 22}, {0x7fffd9, 23}, {0x3fffd6, 22}, {0x7fffda, 23},
    {0x7fffdb, 23}, {0x7fffdc, 23}, {0x7fffdd, 23}, {0x7fffde, 23}, {0xffffeb, 24}, {0x7fffdf, 23},
    {0xffffec, 24}, {0xffffed, 24}, {0x3fffd7, 22}, {0x7fffe0, 23}, {0xffffee, 24}, {0x7fffe1, 23},
    {0x7fffe2, 23}, {0x7fffe3, 23}, {0x7fffe4, 23}, {0x1fffdc, 21}, {0x3fffd8, 22}, {0x7fffe5, 23},
    {0x3fffd9, 22}, {0x7fffe6, 23}, {0x7fffe7, 23}, {0xffffef, 24}, {0x3fffda, 22}, {0x1fffdd, 21},
    {0xfffe9, 20}, {0x3fffdb, 22}, {0x3fffdc, 22}, {0x7fffe8, 23}, {0x7fffe9, 23}, {0x1fffde, 21},
    {0x7fffea, 23}, {0x3fffdd, 22}, {0x3fffde, 22}, {0xfffff0, 24}, {0x1fffdf, 21}, {0x3fffdf, 22},
    {0x7fffeb, 23}, {0x7fffec, 23}, {0x1fffe0, 21}, {0x1fffe1, 21}, {0x3fffe0, 22}, {0x1fffe2, 21},
    {0x7fffed, 23}, {0x3fffe1, 22}, {0x7fffee, 23}, {0x7fffef, 23}, {0xfffea, 20}, {0x3fffe2, 22},
    {0x3fffe3, 22}, {0x3fffe4, 22}, {0x7ffff0, 23}, {0x3fffe5, 22}, {0x3fffe6, 22}, {0x7ffff1, 23},
    {0x3ffffe0, 26}, {0x3ffffe1, 26}, {0xfffeb, 20}, {0x7fff1, 19}, {0x3fffe7, 22}, {0x7ffff2, 23},
    {0x3fffe8, 22}, {0x1ffffec, 25}, {0x3ffffe2, 26}, {0x3ffffe3, 26}, {0x3ffffe4, 26}, {0x7ffffde, 27},
    {0x7ffffdf, 27}, {0x3ffffe5, 26}, {0xfffff1, 24}, {0x1ffffed, 25}, {0x7fff2, 19}, {0x1fffe3, 21},
    {0x3ffffe6, 26}, {0x7ffffe0, 27}, {0x7ffffe1, 27}, {0x3ffffe7, 26}, {0x7ffffe2, 27}, {0xfffff2, 24},
    {0x1fffe4, 21}, {0x1fffe5, 21}, {0x3ffffe8, 26}, {0x3ffffe9, 26}, {0xffffffd, 28}, {0x7ffffe3, 27},
    {0x7ffffe4, 27}, {0x7ffffe5, 27}, {0xfffec, 20}, {0xfffff3, 24}, {0xfffed, 20}, {0x1fffe6, 21},
    {0x3fffe9, 22}, {0x1fffe7, 21}, {0x1fffe8, 21}, {0x7ffff3, 23}, {0x3fffea, 22}, {0x3fffeb, 22},
    {0x1ffffee, 25}, {0x1ffffef, 25}, {0xfffff4, 24}, {0xfffff5, 24}, {0x3ffffea, 26}, {0x7ffff4, 23},
    {0x3ffffeb, 26}, {0x7ffffe6, 27}, {0x3ffffec, 26}, {0x3ffffed, 26}, {0x7ffffe7, 27}, {0x7ffffe8, 27},
    {0x7ffffe9, 27}, {0x7ffffea, 27}, {0x7ffffeb, 27}, {0xffffffe, 28}, {0x7ffffec, 27}, {0x7ffffed, 27},
    {0x7ffffee, 27}, {0x7ffffef, 27}, {0x7fffff0, 27}, {0x3ffffee, 26}, {0x3fffffff, 30},
};

struct HuffTree {
    std::int16_t next[257][2] = {};  // > 0: an inner node, < 0: the leaf for symbol -value - 1
    HuffTree() {
        int count = 1;
        for (int s = 0; s < 257; ++s) {
            const HuffCode c = kHuffman[s];
            int node = 0;
            for (int i = c.bits - 1; i >= 0; --i) {
                const int bit = static_cast<int>((c.code >> i) & 1u);
                if (i == 0) {
                    next[node][bit] = static_cast<std::int16_t>(-s - 1);
                } else {
                    if (next[node][bit] == 0) next[node][bit] = static_cast<std::int16_t>(count++);
                    node = next[node][bit];
                }
            }
        }
    }
};

const HuffTree& huff_tree() {
    static const HuffTree tree;
    return tree;
}

enum class IntStatus : std::uint8_t { Ok, Truncated, Overflow };
struct IntRead {
    IntStatus status = IntStatus::Truncated;
    std::size_t used = 0;
    std::uint64_t value = 0;
};
constexpr std::uint64_t kMaxInt = (std::uint64_t{1} << 62) - 1;

// RFC 7541 section 5.1 with QPACK's prefix sizes; values up to 62 bits.
IntRead read_prefixed(std::span<const std::uint8_t> in, unsigned prefix_bits) noexcept {
    IntRead r;
    if (in.empty()) return r;
    const std::uint64_t mask = (std::uint64_t{1} << prefix_bits) - 1;
    std::uint64_t v = in[0] & mask;
    r.used = 1;
    if (v < mask) {
        r.status = IntStatus::Ok;
        r.value = v;
        return r;
    }
    unsigned shift = 0;
    for (;;) {
        if (r.used >= in.size()) return r;
        const std::uint8_t b = in[r.used++];
        const std::uint64_t part = b & 0x7fu;
        if (shift >= 63 || (part != 0 && part > ((kMaxInt - v) >> shift))) {
            r.status = IntStatus::Overflow;
            return r;
        }
        v += part << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
    }
    r.status = IntStatus::Ok;
    r.value = v;
    return r;
}

void write_prefixed(Bytes& out, unsigned prefix_bits, unsigned first_bits, std::uint64_t v) {
    const std::uint64_t mask = (std::uint64_t{1} << prefix_bits) - 1;
    if (v < mask) {
        out.push_back(static_cast<std::uint8_t>(first_bits | static_cast<unsigned>(v)));
        return;
    }
    out.push_back(static_cast<std::uint8_t>(first_bits | static_cast<unsigned>(mask)));
    v -= mask;
    while (v >= 128) {
        out.push_back(static_cast<std::uint8_t>(0x80u | (v & 0x7fu)));
        v >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(v));
}

// A string literal whose first byte holds the Huffman flag at bit prefix_bits - 1 and the length below it.
QpackStatus read_string(std::span<const std::uint8_t> in, unsigned prefix_bits, std::size_t cap, std::string& out, std::size_t& used) {
    const IntRead len = read_prefixed(in, prefix_bits - 1);
    if (len.status == IntStatus::Truncated) return QpackStatus::Truncated;
    if (len.status == IntStatus::Overflow) return QpackStatus::Malformed;
    if (len.value > in.size() - len.used) return QpackStatus::Truncated;
    const bool huffman = ((in[0] >> (prefix_bits - 1)) & 1u) != 0;
    const std::span<const std::uint8_t> bytes = in.subspan(len.used, static_cast<std::size_t>(len.value));
    out.clear();
    if (huffman) {
        const HuffmanStatus s = huffman_decode(bytes, out, cap);
        if (s == HuffmanStatus::Invalid) return QpackStatus::Malformed;
        if (s == HuffmanStatus::TooLarge) return QpackStatus::TooLarge;
    } else {
        if (bytes.size() > cap) return QpackStatus::TooLarge;
        out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    used = len.used + bytes.size();
    return QpackStatus::Ok;
}

void write_string(Bytes& out, unsigned prefix_bits, unsigned first_bits, std::string_view text, bool huffman) {
    const std::size_t coded = huffman ? huffman_encoded_size(text) : text.size();
    const bool use = huffman && coded < text.size();
    write_prefixed(out, prefix_bits - 1, first_bits | (use ? 1u << (prefix_bits - 1) : 0u), use ? coded : text.size());
    if (use) huffman_encode(text, out);
    else out.insert(out.end(), text.begin(), text.end());
}

struct StaticEntry {
    std::string_view name, value;
};

// RFC 9204 appendix A.
constexpr StaticEntry kStatic[99] = {
    {":authority", ""},
    {":path", "/"},
    {"age", "0"},
    {"content-disposition", ""},
    {"content-length", "0"},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"referer", ""},
    {"set-cookie", ""},
    {":method", "CONNECT"},
    {":method", "DELETE"},
    {":method", "GET"},
    {":method", "HEAD"},
    {":method", "OPTIONS"},
    {":method", "POST"},
    {":method", "PUT"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "103"},
    {":status", "200"},
    {":status", "304"},
    {":status", "404"},
    {":status", "503"},
    {"accept", "*/*"},
    {"accept", "application/dns-message"},
    {"accept-encoding", "gzip, deflate, br"},
    {"accept-ranges", "bytes"},
    {"access-control-allow-headers", "cache-control"},
    {"access-control-allow-headers", "content-type"},
    {"access-control-allow-origin", "*"},
    {"cache-control", "max-age=0"},
    {"cache-control", "max-age=2592000"},
    {"cache-control", "max-age=604800"},
    {"cache-control", "no-cache"},
    {"cache-control", "no-store"},
    {"cache-control", "public, max-age=31536000"},
    {"content-encoding", "br"},
    {"content-encoding", "gzip"},
    {"content-type", "application/dns-message"},
    {"content-type", "application/javascript"},
    {"content-type", "application/json"},
    {"content-type", "application/x-www-form-urlencoded"},
    {"content-type", "image/gif"},
    {"content-type", "image/jpeg"},
    {"content-type", "image/png"},
    {"content-type", "text/css"},
    {"content-type", "text/html; charset=utf-8"},
    {"content-type", "text/plain"},
    {"content-type", "text/plain;charset=utf-8"},
    {"range", "bytes=0-"},
    {"strict-transport-security", "max-age=31536000"},
    {"strict-transport-security", "max-age=31536000; includesubdomains"},
    {"strict-transport-security", "max-age=31536000; includesubdomains; preload"},
    {"vary", "accept-encoding"},
    {"vary", "origin"},
    {"x-content-type-options", "nosniff"},
    {"x-xss-protection", "1; mode=block"},
    {":status", "100"},
    {":status", "204"},
    {":status", "206"},
    {":status", "302"},
    {":status", "400"},
    {":status", "403"},
    {":status", "421"},
    {":status", "425"},
    {":status", "500"},
    {"accept-language", ""},
    {"access-control-allow-credentials", "FALSE"},
    {"access-control-allow-credentials", "TRUE"},
    {"access-control-allow-headers", "*"},
    {"access-control-allow-methods", "get"},
    {"access-control-allow-methods", "get, post, options"},
    {"access-control-allow-methods", "options"},
    {"access-control-expose-headers", "content-length"},
    {"access-control-request-headers", "content-type"},
    {"access-control-request-method", "get"},
    {"access-control-request-method", "post"},
    {"alt-svc", "clear"},
    {"authorization", ""},
    {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"},
    {"early-data", "1"},
    {"expect-ct", ""},
    {"forwarded", ""},
    {"if-range", ""},
    {"origin", ""},
    {"purpose", "prefetch"},
    {"server", ""},
    {"timing-allow-origin", "*"},
    {"upgrade-insecure-requests", "1"},
    {"user-agent", ""},
    {"x-forwarded-for", ""},
    {"x-frame-options", "deny"},
    {"x-frame-options", "sameorigin"},
};

constexpr std::size_t kStaticCount = sizeof(kStatic) / sizeof(kStatic[0]);

}  // namespace

std::size_t varint_size(std::uint64_t v) noexcept {
    if (v < (std::uint64_t{1} << 6)) return 1;
    if (v < (std::uint64_t{1} << 14)) return 2;
    if (v < (std::uint64_t{1} << 30)) return 4;
    return v < (std::uint64_t{1} << 62) ? 8 : 0;
}

std::size_t write_varint(std::span<std::uint8_t> out, std::uint64_t v) noexcept {
    const std::size_t n = varint_size(v);
    if (n == 0 || out.size() < n) return 0;
    const std::uint64_t tag = n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
    const std::uint64_t x = v | (tag << (8 * n - 2));
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<std::uint8_t>(x >> (8 * (n - 1 - i)));
    return n;
}

std::size_t read_varint(std::span<const std::uint8_t> in, std::uint64_t& v) noexcept {
    if (in.empty()) return 0;
    const std::size_t n = std::size_t{1} << (in[0] >> 6);
    if (in.size() < n) return 0;
    std::uint64_t x = in[0] & 0x3fu;
    for (std::size_t i = 1; i < n; ++i) x = (x << 8) | in[i];
    v = x;
    return n;
}

void append_varint(Bytes& out, std::uint64_t v) {
    std::uint8_t tmp[8];
    const std::size_t n = write_varint(tmp, v);
    out.insert(out.end(), tmp, tmp + n);
}

void append_frame(Bytes& out, std::uint64_t type, std::span<const std::uint8_t> payload) {
    append_varint(out, type);
    append_varint(out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
}

namespace {
constexpr std::uint64_t kWtErrorFirst = 0x52e4a40fa8db, kWtErrorLast = 0x52e5ac983162;
}

std::uint64_t wt_error_to_http3(std::uint32_t error) noexcept { return kWtErrorFirst + error + error / 0x1e; }

bool http3_to_wt_error(std::uint64_t code, std::uint32_t& error) noexcept {
    if (code < kWtErrorFirst || code > kWtErrorLast || (code - 0x21) % 0x1f == 0) return false;
    const std::uint64_t shifted = code - kWtErrorFirst;
    error = static_cast<std::uint32_t>(shifted - shifted / 0x1f);
    return true;
}

HuffmanStatus huffman_decode(std::span<const std::uint8_t> in, std::string& out, std::size_t max_out) {
    const HuffTree& tree = huff_tree();
    int node = 0;
    unsigned pending_bits = 0;
    bool pending_ones = true;
    for (const std::uint8_t byte : in) {
        for (int b = 7; b >= 0; --b) {
            const int bit = (byte >> b) & 1;
            const int v = tree.next[node][bit];
            if (v < 0) {
                const int symbol = -v - 1;
                if (symbol == 256) return HuffmanStatus::Invalid;
                if (out.size() >= max_out) return HuffmanStatus::TooLarge;
                out.push_back(static_cast<char>(symbol));
                node = 0;
                pending_bits = 0;
                pending_ones = true;
            } else {
                node = v;
                ++pending_bits;
                pending_ones = pending_ones && bit == 1;
            }
        }
    }
    return pending_bits <= 7 && pending_ones ? HuffmanStatus::Ok : HuffmanStatus::Invalid;
}

std::size_t huffman_encoded_size(std::string_view text) noexcept {
    std::size_t bits = 0;
    for (const char c : text) bits += kHuffman[static_cast<std::uint8_t>(c)].bits;
    return (bits + 7) / 8;
}

void huffman_encode(std::string_view text, Bytes& out) {
    std::uint64_t acc = 0;
    unsigned have = 0;
    for (const char c : text) {
        const HuffCode h = kHuffman[static_cast<std::uint8_t>(c)];
        acc = (acc << h.bits) | h.code;
        have += h.bits;
        while (have >= 8) {
            have -= 8;
            out.push_back(static_cast<std::uint8_t>(acc >> have));
        }
        acc &= (std::uint64_t{1} << have) - 1;
    }
    if (have > 0) out.push_back(static_cast<std::uint8_t>((acc << (8 - have)) | ((1u << (8 - have)) - 1)));
}

QpackStatus qpack_decode(std::span<const std::uint8_t> block, std::vector<Field>& out, std::size_t max_section_bytes) {
    out.clear();
    const IntRead ric = read_prefixed(block, 8);
    if (ric.status == IntStatus::Truncated) return QpackStatus::Truncated;
    if (ric.status == IntStatus::Overflow) return QpackStatus::Malformed;
    if (ric.value != 0) return QpackStatus::DynamicTable;  // nothing was ever inserted
    std::size_t pos = ric.used;
    if (pos >= block.size()) return QpackStatus::Truncated;
    const bool negative = (block[pos] & 0x80u) != 0;
    const IntRead delta = read_prefixed(block.subspan(pos), 7);
    if (delta.status == IntStatus::Truncated) return QpackStatus::Truncated;
    if (delta.status == IntStatus::Overflow) return QpackStatus::Malformed;
    if (negative) return QpackStatus::Malformed;  // a negative base needs a Required Insert Count above the delta
    pos += delta.used;

    std::size_t section = 0;
    while (pos < block.size()) {
        const std::uint8_t b = block[pos];
        const std::span<const std::uint8_t> rest = block.subspan(pos);
        Field f;
        std::size_t used = 0;
        if ((b & 0x80u) != 0) {  // indexed field line
            if ((b & 0x40u) == 0) return QpackStatus::DynamicTable;
            const IntRead idx = read_prefixed(rest, 6);
            if (idx.status == IntStatus::Truncated) return QpackStatus::Truncated;
            if (idx.status == IntStatus::Overflow || idx.value >= kStaticCount) return QpackStatus::Malformed;
            f.name = kStatic[idx.value].name;
            f.value = kStatic[idx.value].value;
            used = idx.used;
        } else if ((b & 0x40u) != 0) {  // literal with a name reference
            if ((b & 0x10u) == 0) return QpackStatus::DynamicTable;
            const IntRead idx = read_prefixed(rest, 4);
            if (idx.status == IntStatus::Truncated) return QpackStatus::Truncated;
            if (idx.status == IntStatus::Overflow || idx.value >= kStaticCount) return QpackStatus::Malformed;
            f.name = kStatic[idx.value].name;
            std::size_t value_used = 0;
            const QpackStatus s = read_string(rest.subspan(idx.used), 8, max_section_bytes, f.value, value_used);
            if (s != QpackStatus::Ok) return s;
            used = idx.used + value_used;
        } else if ((b & 0x20u) != 0) {  // literal with a literal name
            std::size_t name_used = 0, value_used = 0;
            QpackStatus s = read_string(rest, 4, max_section_bytes, f.name, name_used);
            if (s != QpackStatus::Ok) return s;
            s = read_string(rest.subspan(name_used), 8, max_section_bytes, f.value, value_used);
            if (s != QpackStatus::Ok) return s;
            used = name_used + value_used;
        } else {
            return QpackStatus::DynamicTable;  // post-base index or post-base name reference
        }
        section += f.name.size() + f.value.size() + 32;
        if (section > max_section_bytes) return QpackStatus::TooLarge;
        out.push_back(std::move(f));
        pos += used;
    }
    return QpackStatus::Ok;
}

void qpack_encode(std::span<const Field> fields, Bytes& out, bool huffman) {
    out.push_back(0);  // Required Insert Count 0
    out.push_back(0);  // Base 0
    for (const Field& f : fields) {
        std::size_t name_match = kStaticCount, full_match = kStaticCount;
        for (std::size_t i = 0; i < kStaticCount; ++i) {
            if (kStatic[i].name != f.name) continue;
            if (name_match == kStaticCount) name_match = i;
            if (kStatic[i].value == f.value) {
                full_match = i;
                break;
            }
        }
        if (full_match != kStaticCount) {
            write_prefixed(out, 6, 0xc0, full_match);
        } else if (name_match != kStaticCount) {
            write_prefixed(out, 4, 0x50, name_match);
            write_string(out, 8, 0, f.value, huffman);
        } else {
            write_string(out, 4, 0x20, f.name, huffman);
            write_string(out, 8, 0, f.value, huffman);
        }
    }
}

}  // namespace h3

namespace {

struct MemStream {
    Bytes buffer;
    std::size_t head = 0;
    std::uint64_t read_offset = 0, reset_error = 0;
    bool fin = false, reset = false, receive_aborted = false, send_stopped = false, local_fin = false, local_reset = false;
    [[nodiscard]] std::size_t unread() const noexcept { return buffer.size() - head; }
};

struct MemEnd {
    MemoryQuicConfig cfg;
    std::map<QuicStreamId, MemStream> streams;
    std::deque<QuicStreamId> accept_queue;
    std::uint64_t opened_bidi = 0, opened_uni = 0;
    std::deque<Bytes> datagrams;
    Address peer;
};

struct MemShared {
    MemEnd end[2];  // 0: the client, 1: the server
    bool closed = false;
    std::uint64_t close_error = 0;
};

class MemQuic final : public QuicConnection {
public:
    MemQuic(std::shared_ptr<MemShared> shared, int index) : shared_(std::move(shared)), index_(index) {}
    ~MemQuic() override { close(0, "released"); }

    void poll(std::int64_t) override {}
    [[nodiscard]] bool established() const noexcept override { return true; }
    [[nodiscard]] bool closed() const noexcept override { return shared_->closed; }
    [[nodiscard]] std::uint64_t close_error() const noexcept override { return shared_->close_error; }
    void close(std::uint64_t application_error, std::string_view) override {
        if (shared_->closed) return;
        shared_->closed = true;
        shared_->close_error = application_error;
    }
    [[nodiscard]] bool is_server() const noexcept override { return index_ == 1; }
    [[nodiscard]] Address peer_address() const override { return me().peer; }

    bool open_stream(bool bidirectional, QuicStreamId& id) override {
        if (shared_->closed) return false;
        std::uint64_t& opened = bidirectional ? me().opened_bidi : me().opened_uni;
        const std::uint64_t limit = bidirectional ? peer().cfg.max_incoming_bidi_streams : peer().cfg.max_incoming_uni_streams;
        if (opened >= limit) return false;
        id = opened * 4 + static_cast<std::uint64_t>(index_) + (bidirectional ? 0 : 2);
        ++opened;
        me().streams[id];
        return true;
    }

    [[nodiscard]] bool accept_stream(QuicStreamId& id) override {
        if (shared_->closed || me().accept_queue.empty()) return false;
        id = me().accept_queue.front();
        me().accept_queue.pop_front();
        return true;
    }

    bool stream_write(QuicStreamId id, std::span<const std::uint8_t> data, bool fin) override {
        if (shared_->closed) return false;
        const bool mine = static_cast<int>(id & 1) == index_;
        if (!mine && !quic_stream_bidirectional(id)) return false;
        const auto it = me().streams.find(id);
        if (it == me().streams.end()) return false;
        MemStream& own = it->second;
        if (own.local_fin || own.local_reset || own.send_stopped) return false;
        MemStream& other = remote_stream(id, mine);
        if (!other.receive_aborted && !other.reset) {
            if (other.unread() + data.size() > peer().cfg.max_stream_buffer) return false;
            other.buffer.insert(other.buffer.end(), data.begin(), data.end());
        }
        if (fin) {
            own.local_fin = true;
            other.fin = true;
        }
        return true;
    }

    [[nodiscard]] QuicStreamRead stream_read(QuicStreamId id, std::span<std::uint8_t> out) override {
        QuicStreamRead r;
        const auto it = me().streams.find(id);
        if (it == me().streams.end()) {
            r.reset = true;
            return r;
        }
        MemStream& s = it->second;
        if (s.receive_aborted) {
            r.reset = true;
            return r;
        }
        const std::size_t n = std::min(s.unread(), out.size());
        if (n != 0) std::memcpy(out.data(), s.buffer.data() + s.head, n);
        s.head += n;
        s.read_offset += n;
        r.bytes = n;
        if (s.head == s.buffer.size()) {
            s.buffer.clear();
            s.head = 0;
            if (s.reset) {
                r.reset = true;
                r.error = s.reset_error;
            } else if (s.fin) {
                r.fin = true;
            }
        }
        return r;
    }

    void stream_reset(QuicStreamId id, std::uint64_t error, std::uint64_t reliable_size) override {
        const auto it = me().streams.find(id);
        if (it == me().streams.end() || it->second.local_reset) return;
        it->second.local_reset = true;
        MemStream& other = remote_stream(id, static_cast<int>(id & 1) == index_);
        if (other.reset || other.fin) return;
        other.reset = true;
        other.reset_error = error;
        const std::uint64_t keep = reliable_size > other.read_offset ? std::min<std::uint64_t>(reliable_size - other.read_offset, other.unread()) : 0;
        other.buffer.resize(other.head + static_cast<std::size_t>(keep));
    }

    void stream_stop_sending(QuicStreamId id, std::uint64_t) override {
        const auto it = me().streams.find(id);
        if (it == me().streams.end()) return;
        it->second.receive_aborted = true;
        it->second.buffer.clear();
        it->second.head = 0;
        const auto other = peer().streams.find(id);
        if (other != peer().streams.end()) other->second.send_stopped = true;
    }

    [[nodiscard]] std::size_t max_datagram_size() const noexcept override {
        return me().cfg.max_datagram_size == 0 || peer().cfg.max_datagram_size == 0 ? 0 : peer().cfg.max_datagram_size;
    }

    bool datagram_send(std::span<const std::uint8_t> payload) override {
        if (shared_->closed || payload.size() > max_datagram_size()) return false;
        if (peer().datagrams.size() < peer().cfg.max_datagram_queue) peer().datagrams.emplace_back(payload.begin(), payload.end());
        return true;
    }

    [[nodiscard]] bool datagram_receive(std::span<std::uint8_t> out, std::size_t& size) override {
        if (me().datagrams.empty()) return false;
        const Bytes& d = me().datagrams.front();
        size = d.size();
        std::copy_n(d.begin(), std::min(d.size(), out.size()), out.begin());  // an empty datagram has no data pointer
        me().datagrams.pop_front();
        return true;
    }

private:
    MemEnd& me() const noexcept { return shared_->end[index_]; }
    MemEnd& peer() const noexcept { return shared_->end[1 - index_]; }

    // the peer's view of a stream; a stream this end opened appears at the peer with its first write
    MemStream& remote_stream(QuicStreamId id, bool opened_here) {
        const auto it = peer().streams.find(id);
        if (it != peer().streams.end()) return it->second;
        if (opened_here) peer().accept_queue.push_back(id);
        return peer().streams[id];
    }

    std::shared_ptr<MemShared> shared_;
    int index_;
};

}  // namespace

MemoryQuicPair make_memory_quic_pair(const MemoryQuicConfig& client_side, const MemoryQuicConfig& server_side, const Address& client_address, const Address& server_address) {
    auto shared = std::make_shared<MemShared>();
    shared->end[0].cfg = client_side;
    shared->end[1].cfg = server_side;
    shared->end[0].peer = server_address;
    shared->end[1].peer = client_address;
    return {std::make_unique<MemQuic>(shared, 0), std::make_unique<MemQuic>(shared, 1)};
}

MemoryQuicListener::MemoryQuicListener(MemoryQuicConfig server_side, Address address) : server_side_(server_side), address_(address) {}

std::unique_ptr<QuicConnection> MemoryQuicListener::connect(const Address& client_address, const MemoryQuicConfig& client_side) {
    MemoryQuicPair pair = make_memory_quic_pair(client_side, server_side_, client_address, address_);
    waiting_.push_back(std::move(pair.server));
    return std::move(pair.client);
}

std::unique_ptr<QuicConnection> MemoryQuicListener::accept() {
    if (waiting_.empty()) return nullptr;
    std::unique_ptr<QuicConnection> c = std::move(waiting_.front());
    waiting_.pop_front();
    return c;
}

namespace {

constexpr std::size_t kMaxFieldSection = 8192;
constexpr std::size_t kMaxSettingsPayload = 1024;
constexpr std::size_t kMaxSettingPairs = 64;
constexpr std::size_t kMaxTrackedStreams = 64;
constexpr std::size_t kMaxPendingWtStreams = 8;
constexpr std::size_t kMaxBufferedDatagrams = 8;
constexpr std::size_t kMaxCloseCapsule = 4 + 1024;
constexpr std::size_t kStreamChunk = 1024;
constexpr std::size_t kStreamBudget = 16 * 1024;
constexpr std::size_t kAcceptBudget = 64;
constexpr std::size_t kDatagramBudget = 256;
constexpr std::size_t kDatagramBuffer = kMaxDatagram + 16;
constexpr std::uint64_t kStop = ~std::uint64_t{0};
constexpr std::uint8_t kDraftBit02 = 1, kDraftBit07 = 2, kDraftBit16 = 4;

struct Shared {
    WebTransportStats stats;
    std::function<std::int64_t()> clock;
    std::uint64_t warnings = 0;
    explicit Shared(std::function<std::int64_t()> c = {}) : clock(std::move(c)) {}
    [[nodiscard]] std::int64_t now() const { return clock ? clock() : platform::monotonic_ns(); }
    void warn(std::string_view message) noexcept {
        if (warnings++ < 64 || (warnings & 1023) == 0) core::emit(core::Severity::Warning, "net", message);
    }
};

struct VarintAcc {
    std::array<std::uint8_t, 8> b{};
    std::uint8_t have = 0;
    bool feed(std::uint8_t byte, std::uint64_t& v) noexcept {
        b[have++] = byte;
        const std::size_t need = std::size_t{1} << (b[0] >> 6);
        if (have < need) return false;
        std::uint64_t x = b[0] & 0x3fu;
        for (std::size_t i = 1; i < need; ++i) x = (x << 8) | b[i];
        v = x;
        have = 0;
        return true;
    }
    [[nodiscard]] bool empty() const noexcept { return have == 0; }
};

struct FrameDecision {
    enum class Action : std::uint8_t { Buffer, Skip, Stream };
    Action action = Action::Skip;
    std::uint64_t error = 0;
};

// Incremental HTTP/3 frames: a payload is buffered (bounded by the handler), skipped or streamed to the handler.
struct FrameParser {
    enum class Phase : std::uint8_t { Type, Length, Buffered, Skipped, Streamed };
    Phase phase = Phase::Type;
    VarintAcc acc;
    std::uint64_t type = 0, remaining = 0;
    Bytes payload;

    [[nodiscard]] bool mid_frame() const noexcept { return phase != Phase::Type || !acc.empty(); }

    template <class OnType, class OnHeader, class OnPayload, class OnData>
    std::uint64_t feed(std::span<const std::uint8_t> in, OnType&& on_type, OnHeader&& on_header, OnPayload&& on_payload, OnData&& on_data) {
        std::size_t i = 0;
        while (i < in.size()) {
            switch (phase) {
                case Phase::Type: {
                    std::uint64_t v = 0;
                    if (!acc.feed(in[i++], v)) break;
                    type = v;
                    if (const std::uint64_t e = on_type(v); e != 0) return e;
                    phase = Phase::Length;
                    break;
                }
                case Phase::Length: {
                    std::uint64_t len = 0;
                    if (!acc.feed(in[i++], len)) break;
                    const FrameDecision d = on_header(type, len);
                    if (d.error != 0) return d.error;
                    remaining = len;
                    payload.clear();
                    phase = d.action == FrameDecision::Action::Buffer ? Phase::Buffered : d.action == FrameDecision::Action::Skip ? Phase::Skipped : Phase::Streamed;
                    if (remaining == 0) {
                        const bool buffered = phase == Phase::Buffered;
                        phase = Phase::Type;
                        if (buffered) {
                            if (const std::uint64_t e = on_payload(type, std::span<const std::uint8_t>{}); e != 0) return e;
                        }
                    }
                    break;
                }
                case Phase::Buffered: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, in.size() - i));
                    payload.insert(payload.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + take));
                    i += take;
                    remaining -= take;
                    if (remaining == 0) {
                        phase = Phase::Type;
                        const std::uint64_t e = on_payload(type, std::span<const std::uint8_t>(payload));
                        payload.clear();
                        if (e != 0) return e;
                    }
                    break;
                }
                case Phase::Skipped: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, in.size() - i));
                    i += take;
                    remaining -= take;
                    if (remaining == 0) phase = Phase::Type;
                    break;
                }
                case Phase::Streamed: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, in.size() - i));
                    const std::uint64_t e = on_data(in.subspan(i, take));
                    i += take;
                    remaining -= take;
                    if (remaining == 0) phase = Phase::Type;
                    if (e != 0) return e;
                    break;
                }
            }
        }
        return 0;
    }
};

// The capsules on a CONNECT stream (RFC 9297): close and drain are parsed, every other type is skipped unbuffered.
struct CapsuleParser {
    enum class Phase : std::uint8_t { Type, Length, Value, Skip };
    Phase phase = Phase::Type;
    VarintAcc acc;
    std::uint64_t type = 0, remaining = 0;
    Bytes value;
    bool closed = false;

    // false: malformed
    template <class OnClose, class OnDrain>
    bool feed(std::span<const std::uint8_t> in, OnClose&& on_close, OnDrain&& on_drain) {
        std::size_t i = 0;
        while (i < in.size()) {
            if (closed) return false;
            switch (phase) {
                case Phase::Type: {
                    if (acc.feed(in[i++], type)) phase = Phase::Length;
                    break;
                }
                case Phase::Length: {
                    std::uint64_t len = 0;
                    if (!acc.feed(in[i++], len)) break;
                    remaining = len;
                    value.clear();
                    if (type == h3::kCapsuleCloseSession) {
                        if (len < 4 || len > kMaxCloseCapsule) return false;
                        phase = Phase::Value;
                    } else if (type == h3::kCapsuleDrainSession) {
                        if (len != 0) return false;
                        on_drain();
                        phase = Phase::Type;
                    } else {
                        phase = len == 0 ? Phase::Type : Phase::Skip;
                    }
                    break;
                }
                case Phase::Value: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, in.size() - i));
                    value.insert(value.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + take));
                    i += take;
                    remaining -= take;
                    if (remaining != 0) break;
                    phase = Phase::Type;
                    const std::uint32_t code = (std::uint32_t{value[0]} << 24) | (std::uint32_t{value[1]} << 16) | (std::uint32_t{value[2]} << 8) | value[3];
                    const std::string_view message(reinterpret_cast<const char*>(value.data()) + 4, value.size() - 4);
                    if (!core::valid_utf8(message)) return false;
                    closed = true;
                    on_close(code, message);
                    break;
                }
                case Phase::Skip: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, in.size() - i));
                    i += take;
                    remaining -= take;
                    if (remaining == 0) phase = Phase::Type;
                    break;
                }
            }
        }
        return true;
    }
};

class H3Conn;

struct WtStream {
    QuicStreamId id = 0;
    bool bidi = false, read_done = false, write_done = false;
};

struct SessionRec {
    enum class State : std::uint8_t { Pending, Open, Closed };
    State state = State::Pending;
    QuicStreamId stream = 0;  // the CONNECT stream; HTTP datagrams carry stream / 4
    std::uint64_t link_id = 0;
    std::string path, origin;
    std::int64_t opened = 0;
    bool joined = false, draining = false;
    std::size_t queued = 0;  // its datagrams that wait for the link's receive()
    std::uint32_t close_code = 0;
    std::string close_message;
    std::vector<WtStream> streams;
    std::deque<QuicStreamId> incoming;
    H3Conn* conn = nullptr;
};

class H3Observer {
public:
    virtual ~H3Observer() = default;
    virtual bool allow_session() = 0;
    virtual void session_opened(SessionRec& s) = 0;
    virtual void session_closed(SessionRec& s) = 0;
    virtual void datagram(SessionRec& s, std::span<const std::uint8_t> payload) = 0;
};

enum class Kind : std::uint8_t { New, Control, QpackEncoder, QpackDecoder, Request, WtPrefix, WtPending };

struct Stream {
    QuicStreamId id = 0;
    Kind kind = Kind::New;
    bool wt_bidi = false, wt_signal_pending = false;  // WtPrefix: a bidirectional stream still owes its 0x41 signal
    bool first_type_done = false, headers_done = false, dropped = false;
    bool cancel_continues = false;                    // QpackDecoder: inside a multi-byte stream id
    std::uint8_t cancel_bytes = 0;
    std::uint64_t wt_session = 0;                     // WtPending: the session the stream names
    std::int64_t since = 0;
    VarintAcc acc;
    FrameParser frames;
    CapsuleParser capsules;
};

struct PeerSettings {
    bool datagram = false, connect_protocol = false;
    std::uint8_t wt = 0;  // the draft bits the peer announced
    std::uint64_t max_sessions = 0, qpack_capacity = 0, max_field_section = 0;
};

struct BufferedDatagram {
    QuicStreamId stream = 0;
    std::size_t size = 0;
    std::array<std::uint8_t, kMaxDatagram> bytes{};
};

struct ParsedRequest {
    std::string method, scheme, authority, path, protocol, origin;
    bool draft02 = false;
};

std::string_view error_text(std::uint64_t code) noexcept {
    switch (code) {
        case h3::kGeneralProtocolError: return "HTTP/3 protocol error";
        case h3::kStreamCreationError: return "HTTP/3 stream creation error";
        case h3::kClosedCriticalStream: return "HTTP/3 critical stream closed";
        case h3::kFrameUnexpected: return "HTTP/3 frame unexpected";
        case h3::kFrameError: return "HTTP/3 frame error";
        case h3::kExcessiveLoad: return "HTTP/3 excessive load";
        case h3::kIdError: return "HTTP/3 id error";
        case h3::kSettingsError: return "HTTP/3 settings error";
        case h3::kMissingSettings: return "HTTP/3 missing settings";
        case h3::kMessageError: return "HTTP/3 message error";
        case h3::kDatagramError: return "HTTP datagram error";
        case h3::kQpackDecompressionFailed: return "QPACK decompression failed";
        case h3::kQpackEncoderStreamError: return "QPACK encoder stream error";
        case h3::kQpackDecoderStreamError: return "QPACK decoder stream error";
        case h3::kWtRequirementsNotMet: return "WebTransport requirements not met";
        default: return "HTTP/3 connection error";
    }
}

bool parse_request(const std::vector<h3::Field>& fields, ParsedRequest& r) {
    bool regular = false, origin_seen = false;
    unsigned seen = 0;
    for (const h3::Field& f : fields) {
        if (f.name.empty()) return false;
        for (const char c : f.name)
            if (c >= 'A' && c <= 'Z') return false;
        for (const char c : f.value)
            if (c == '\0' || c == '\r' || c == '\n') return false;
        if (f.name[0] == ':') {
            if (regular) return false;
            std::string* slot = nullptr;
            unsigned bit = 0;
            if (f.name == ":method") { slot = &r.method; bit = 1; }
            else if (f.name == ":scheme") { slot = &r.scheme; bit = 2; }
            else if (f.name == ":authority") { slot = &r.authority; bit = 4; }
            else if (f.name == ":path") { slot = &r.path; bit = 8; }
            else if (f.name == ":protocol") { slot = &r.protocol; bit = 16; }
            if (slot == nullptr || (seen & bit) != 0) return false;
            seen |= bit;
            *slot = f.value;
            continue;
        }
        regular = true;
        if (f.name == "origin") {
            if (origin_seen) return false;
            origin_seen = true;
            r.origin = f.value;
        } else if (f.name == "sec-webtransport-http3-draft02") {
            r.draft02 = f.value == "1";
        }
    }
    return true;
}

class H3Conn {
public:
    H3Conn(QuicConnection& q, Shared& shared, H3Observer& obs, const WebTransportServerConfig* server_config, const WebTransportClientConfig* client_config)
        : q_(q), shared_(shared), obs_(obs), sc_(server_config), cc_(client_config), server_(server_config != nullptr), created_(shared.now()), idle_since_(created_) {}
    H3Conn(const H3Conn&) = delete;
    H3Conn& operator=(const H3Conn&) = delete;

    [[nodiscard]] QuicConnection& quic() noexcept { return q_; }
    [[nodiscard]] bool dead() const noexcept { return dead_; }
    [[nodiscard]] int status() const noexcept { return status_; }
    [[nodiscard]] bool rejected() const noexcept { return rejected_; }
    [[nodiscard]] bool goaway() const noexcept { return goaway_; }
    [[nodiscard]] bool timed_out() const noexcept { return timed_out_; }
    [[nodiscard]] SessionRec* client_session() const noexcept { return csession_; }
    void give_way() {
        if (dead_) return;
        q_.close(h3::kExcessiveLoad, "another player needs the place");
        finalize();
    }
    // whether no client joined the game over this connection yet
    [[nodiscard]] bool waiting() const noexcept {
        return std::none_of(sessions_.begin(), sessions_.end(), [](const auto& s) { return s->joined && s->state == SessionRec::State::Open; });
    }
    [[nodiscard]] std::size_t open_sessions() const noexcept {
        return static_cast<std::size_t>(std::count_if(sessions_.begin(), sessions_.end(), [](const auto& s) { return s->state == SessionRec::State::Open; }));
    }

    void pump() {
        if (dead_) return;
        JAGE_PROFILE_ZONE("net.wt.pump", "net");
        const std::int64_t now = shared_.now();
        if (!server_) q_.poll(now);
        if (q_.closed()) {
            read_datagrams_of_open_sessions();
            read_streams(now);
            read_datagrams();
            finalize();
            return;
        }
        if (!started_) {
            if (q_.established()) start();
            if (dead_ || !started_) {
                expire(now);
                return;
            }
        }
        read_datagrams_of_open_sessions();
        accept_streams(now);
        read_streams(now);
        if (dead_) return;
        if (!server_) client_step();
        if (dead_) return;
        read_datagrams();
        expire(now);
        sweep();
    }

    void shutdown(std::uint32_t code, std::string_view message) {
        if (dead_) return;
        for (const auto& s : sessions_) close_session(*s, code, message);
        if (started_) {
            std::uint8_t id[8];
            const std::size_t n = h3::write_varint(id, server_ && any_request_ ? max_request_stream_ + 4 : 0);
            Bytes out;
            h3::append_frame(out, h3::kFrameGoaway, std::span<const std::uint8_t>(id, n));
            (void)q_.stream_write(control_out_, out, false);
        }
        q_.close(h3::kNoError, "shutdown");
        finalize();
    }

    bool send_datagram(SessionRec& s, std::span<const std::uint8_t> payload) {
        if (dead_ || s.state != SessionRec::State::Open || !peer_.datagram) return false;
        if (payload.empty()) {
            ++shared_.stats.dropped_empty;
            return false;
        }
        if (payload.size() > kMaxDatagram) {
            ++shared_.stats.dropped_oversize;
            return false;
        }
        std::array<std::uint8_t, kDatagramBuffer> buf;
        const std::size_t n = h3::write_varint(buf, s.stream / 4);
        std::copy_n(payload.begin(), payload.size(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        if (!q_.datagram_send(std::span<const std::uint8_t>(buf.data(), n + payload.size()))) {
            ++shared_.stats.send_failed;
            return false;
        }
        ++shared_.stats.datagrams_out;
        return true;
    }

    [[nodiscard]] std::size_t max_datagram_payload(const SessionRec& s) const noexcept {
        const std::size_t cap = q_.max_datagram_size();
        const std::size_t overhead = h3::varint_size(s.stream / 4);
        return cap > overhead ? std::min(cap - overhead, kMaxDatagram) : 0;
    }

    void close_session(SessionRec& s, std::uint32_t code, std::string_view message) {
        if (s.state != SessionRec::State::Open || dead_) return;
        s.close_code = code;
        s.close_message.assign(message.substr(0, core::utf8_prefix(message, 1024)));
        Bytes cap;
        h3::append_varint(cap, h3::kCapsuleCloseSession);
        h3::append_varint(cap, 4 + s.close_message.size());
        for (int shift = 24; shift >= 0; shift -= 8) cap.push_back(static_cast<std::uint8_t>(code >> shift));
        cap.insert(cap.end(), s.close_message.begin(), s.close_message.end());
        Bytes out;
        h3::append_frame(out, h3::kFrameData, cap);
        (void)q_.stream_write(s.stream, out, true);
        if (const auto it = streams_.find(s.stream); it != streams_.end()) it->second.dropped = true;
        end_session(s);
    }

    void drain_session(SessionRec& s) {
        if (s.state != SessionRec::State::Open || dead_) return;
        Bytes cap, out;
        h3::append_varint(cap, h3::kCapsuleDrainSession);
        h3::append_varint(cap, 0);
        h3::append_frame(out, h3::kFrameData, cap);
        (void)q_.stream_write(s.stream, out, false);
        s.draining = true;
    }

    bool open_stream(SessionRec& s, bool bidirectional, QuicStreamId& id) {
        if (dead_ || s.state != SessionRec::State::Open || s.streams.size() >= stream_limit()) return false;
        if (!q_.open_stream(bidirectional, id)) return false;
        Bytes prefix;
        h3::append_varint(prefix, bidirectional ? h3::kFrameWtStream : h3::kStreamWebTransport);
        h3::append_varint(prefix, s.stream);
        if (!q_.stream_write(id, prefix, false)) return false;
        s.streams.push_back({id, bidirectional, !bidirectional, false});
        return true;
    }

    bool accept_wt_stream(SessionRec& s, QuicStreamId& id) {
        if (s.incoming.empty()) return false;
        id = s.incoming.front();
        s.incoming.pop_front();
        return true;
    }

    bool write_wt_stream(SessionRec& s, QuicStreamId id, std::span<const std::uint8_t> data, bool fin) {
        WtStream* w = find_wt_stream(s, id);
        if (w == nullptr || w->write_done || dead_) return false;
        if (!q_.stream_write(id, data, fin)) return false;
        if (fin) {
            w->write_done = true;
            forget_if_done(s, id);
        }
        return true;
    }

    QuicStreamRead read_wt_stream(SessionRec& s, QuicStreamId id, std::span<std::uint8_t> out) {
        WtStream* w = find_wt_stream(s, id);
        if (w == nullptr || w->read_done || dead_) return QuicStreamRead{0, false, true, 0};
        const QuicStreamRead r = q_.stream_read(id, out);
        if (r.fin || r.reset) {
            w->read_done = true;
            forget_if_done(s, id);
        }
        return r;
    }

    void abort_wt_stream(SessionRec& s, QuicStreamId id, std::uint32_t error) {
        WtStream* w = find_wt_stream(s, id);
        if (w == nullptr || dead_) return;
        const std::uint64_t code = h3::wt_error_to_http3(error);
        if (!w->write_done) q_.stream_reset(id, code, h3::varint_size(w->bidi ? h3::kFrameWtStream : h3::kStreamWebTransport) + h3::varint_size(s.stream));
        if (!w->read_done) q_.stream_stop_sending(id, code);
        s.streams.erase(s.streams.begin() + (w - s.streams.data()));
    }

    [[nodiscard]] SessionRec* find_session(QuicStreamId stream) const noexcept {
        for (const auto& s : sessions_)
            if (s->stream == stream) return s.get();
        return nullptr;
    }

private:
    [[nodiscard]] std::size_t stream_limit() const noexcept { return server_ ? sc_->max_streams_per_session : cc_->max_streams; }

    static WtStream* find_wt_stream(SessionRec& s, QuicStreamId id) noexcept {
        for (WtStream& w : s.streams)
            if (w.id == id) return &w;
        return nullptr;
    }

    static void forget_if_done(SessionRec& s, QuicStreamId id) {
        std::erase_if(s.streams, [id](const WtStream& w) { return w.id == id && w.read_done && w.write_done; });
    }

    void fail(std::uint64_t code, std::string_view reason) {
        if (dead_) return;
        shared_.warn(reason);
        ++shared_.stats.connections_failed;
        q_.close(code, reason);
        finalize();
    }

    void fail(std::uint64_t code) { fail(code, error_text(code)); }

    void finalize() {
        dead_ = true;
        for (const auto& s : sessions_) end_session(*s);
    }

    void end_session(SessionRec& s) {
        if (s.state == SessionRec::State::Closed) return;
        const bool was_open = s.state == SessionRec::State::Open;
        s.state = SessionRec::State::Closed;
        for (const WtStream& w : s.streams) {
            if (!w.write_done) q_.stream_reset(w.id, h3::kWtSessionGone, 0);
            if (!w.read_done) q_.stream_stop_sending(w.id, h3::kWtSessionGone);
        }
        s.streams.clear();
        s.incoming.clear();
        if (was_open) {
            obs_.session_closed(s);
            ++shared_.stats.sessions_closed;
        }
        idle_since_ = shared_.now();
        swept_ = false;
    }

    void sweep() {
        std::erase_if(streams_, [](const auto& e) { return e.second.dropped; });
        if (swept_) return;
        swept_ = true;
        std::erase_if(sessions_, [this](const std::unique_ptr<SessionRec>& s) { return s->state == SessionRec::State::Closed && s.get() != csession_; });
    }

    bool write_critical(QuicStreamId id, std::span<const std::uint8_t> data, bool fin) {
        if (q_.stream_write(id, data, fin)) return true;
        fail(h3::kInternalError, "cannot write to a stream");
        return false;
    }

    // -------------------------------------------------------------- start

    [[nodiscard]] Bytes settings_payload() const {
        Bytes p;
        const auto put = [&p](std::uint64_t id, std::uint64_t v) {
            h3::append_varint(p, id);
            h3::append_varint(p, v);
        };
        put(h3::kSettingQpackMaxTableCapacity, 0);
        put(h3::kSettingMaxFieldSectionSize, kMaxFieldSection);
        put(h3::kSettingQpackBlockedStreams, 0);
        put(0x40, 0);  // a reserved identifier (0x1f * 1 + 0x21): peers must ignore it
        put(h3::kSettingH3Datagram, 1);
        if (server_) {
            put(h3::kSettingEnableConnectProtocol, 1);
            put(h3::kSettingWtDraft02, 1);
            put(h3::kSettingWtDraft07MaxSessions, sc_->max_sessions_per_connection);
            put(h3::kSettingWtEnabled, 1);
        } else if (cc_->draft == WebTransportDraft::Draft02) {
            put(h3::kSettingWtDraft02, 1);
        } else if (cc_->draft == WebTransportDraft::Draft07) {
            put(h3::kSettingWtDraft07MaxSessions, 1);
        } else {
            put(h3::kSettingWtEnabled, 1);
        }
        return p;
    }

    void start() {
        QuicStreamId id = 0;
        Bytes b;
        if (!q_.open_stream(false, id)) {
            fail(h3::kInternalError, "cannot open the control stream");
            return;
        }
        control_out_ = id;
        h3::append_varint(b, h3::kStreamControl);
        h3::append_frame(b, h3::kFrameSettings, settings_payload());
        if (!write_critical(id, b, false)) return;
        for (const std::uint64_t type : {h3::kStreamQpackEncoder, h3::kStreamQpackDecoder}) {
            b.clear();
            h3::append_varint(b, type);
            if (!q_.open_stream(false, id)) {
                fail(h3::kInternalError, "cannot open the QPACK streams");
                return;
            }
            if (!write_critical(id, b, false)) return;
        }
        started_ = true;
    }

    // -------------------------------------------------------------- streams

    void accept_streams(std::int64_t now) {
        QuicStreamId id = 0;
        for (std::size_t n = 0; n < kAcceptBudget && !dead_ && q_.accept_stream(id); ++n) {
            if (streams_.size() >= kMaxTrackedStreams) {
                fail(h3::kExcessiveLoad, "too many open streams");
                return;
            }
            if (quic_stream_client_initiated(id) != server_) {
                fail(h3::kStreamCreationError);
                return;
            }
            Stream st;
            st.id = id;
            st.since = now;
            if (quic_stream_bidirectional(id)) {
                if (server_) {
                    st.kind = Kind::Request;
                    any_request_ = true;
                    max_request_stream_ = std::max(max_request_stream_, id);
                } else {
                    st.kind = Kind::WtPrefix;
                    st.wt_bidi = true;
                    st.wt_signal_pending = true;
                }
            }
            streams_.emplace(id, std::move(st));
        }
    }

    void read_streams(std::int64_t now) {
        std::vector<QuicStreamId> ids;
        ids.reserve(streams_.size());
        for (const auto& e : streams_) ids.push_back(e.first);
        for (const bool requests : {false, true}) {  // the control streams first, so a request sees the settings of the same flight
            for (const QuicStreamId id : ids) {
                if (dead_) return;
                const auto it = streams_.find(id);
                if (it == streams_.end()) continue;
                Stream& st = it->second;
                if (st.dropped || st.kind == Kind::WtPending || (st.kind == Kind::Request) != requests) continue;
                if (requests && server_ && !peer_settings_) continue;  // a request waits for the client's SETTINGS
                read_stream(st);
            }
        }
        (void)now;
    }

    [[nodiscard]] static bool reads_single_bytes(const Stream& st) noexcept {
        return st.kind == Kind::New || st.kind == Kind::WtPrefix || (st.kind == Kind::Request && !st.first_type_done);
    }

    void read_stream(Stream& st) {
        std::array<std::uint8_t, kStreamChunk> chunk{};
        std::size_t budget = kStreamBudget;
        while (!dead_ && !st.dropped && st.kind != Kind::WtPending && budget != 0) {
            const std::size_t want = reads_single_bytes(st) ? 1 : std::min(chunk.size(), budget);
            const QuicStreamRead r = q_.stream_read(st.id, std::span<std::uint8_t>(chunk.data(), want));
            if (r.bytes != 0) {
                budget -= std::min(budget, r.bytes);
                feed(st, std::span<const std::uint8_t>(chunk.data(), r.bytes));
                if (dead_ || st.dropped || st.kind == Kind::WtPending) return;
            }
            if (r.reset) {
                stream_reset_received(st);
                return;
            }
            if (r.fin) {
                stream_finished(st);
                return;
            }
            if (r.bytes == 0) return;
        }
    }

    void feed(Stream& st, std::span<const std::uint8_t> in) {
        switch (st.kind) {
            case Kind::New:
                for (const std::uint8_t b : in) {
                    std::uint64_t type = 0;
                    if (st.acc.feed(b, type)) {
                        classify_unidirectional(st, type);
                        return;
                    }
                }
                return;
            case Kind::Control: feed_control(st, in); return;
            case Kind::QpackEncoder:
                for (const std::uint8_t b : in) {
                    if (b != 0x20) {  // only "set dynamic table capacity 0" is valid: nothing can be inserted
                        fail(h3::kQpackEncoderStreamError);
                        return;
                    }
                }
                return;
            case Kind::QpackDecoder: feed_qpack_decoder(st, in); return;
            case Kind::Request: feed_request(st, in); return;
            case Kind::WtPrefix: feed_wt_prefix(st, in); return;
            case Kind::WtPending: return;
        }
    }

    void classify_unidirectional(Stream& st, std::uint64_t type) {
        switch (type) {
            case h3::kStreamControl:
                if (control_in_) { fail(h3::kStreamCreationError); return; }
                control_in_ = true;
                st.kind = Kind::Control;
                return;
            case h3::kStreamQpackEncoder:
                if (qpack_encoder_in_) { fail(h3::kStreamCreationError); return; }
                qpack_encoder_in_ = true;
                st.kind = Kind::QpackEncoder;
                return;
            case h3::kStreamQpackDecoder:
                if (qpack_decoder_in_) { fail(h3::kStreamCreationError); return; }
                qpack_decoder_in_ = true;
                st.kind = Kind::QpackDecoder;
                return;
            case h3::kStreamPush:
                fail(server_ ? h3::kStreamCreationError : h3::kIdError);  // a client never pushes; a server has no push id
                return;
            case h3::kStreamWebTransport:
                st.kind = Kind::WtPrefix;
                st.wt_bidi = false;
                st.acc = VarintAcc{};
                return;
            default:
                q_.stream_stop_sending(st.id, h3::kStreamCreationError);  // unknown types are ignored
                st.dropped = true;
                return;
        }
    }

    void feed_qpack_decoder(Stream& st, std::span<const std::uint8_t> in) {
        for (const std::uint8_t b : in) {
            if (st.cancel_continues) {
                if (++st.cancel_bytes > 9) { fail(h3::kQpackDecoderStreamError); return; }
                if ((b & 0x80u) == 0) st.cancel_continues = false;
                continue;
            }
            if ((b & 0xc0u) == 0x40u) {  // stream cancellation is the one instruction a zero-capacity table allows
                if ((b & 0x3fu) == 0x3fu) {
                    st.cancel_continues = true;
                    st.cancel_bytes = 0;
                }
                continue;
            }
            fail(h3::kQpackDecoderStreamError);
            return;
        }
    }

    void stream_reset_received(Stream& st) {
        switch (st.kind) {
            case Kind::Control:
            case Kind::QpackEncoder:
            case Kind::QpackDecoder: fail(h3::kClosedCriticalStream); return;
            case Kind::Request:
                if (SessionRec* s = find_session(st.id); s != nullptr) end_session(*s);
                st.dropped = true;
                return;
            default: st.dropped = true; return;
        }
    }

    void stream_finished(Stream& st) {
        switch (st.kind) {
            case Kind::Control:
            case Kind::QpackEncoder:
            case Kind::QpackDecoder: fail(h3::kClosedCriticalStream); return;
            case Kind::Request:
                if (st.frames.mid_frame()) {
                    fail(h3::kFrameError);
                    return;
                }
                if (SessionRec* s = find_session(st.id); s != nullptr && s->state == SessionRec::State::Open) {
                    (void)q_.stream_write(st.id, std::span<const std::uint8_t>{}, true);
                    end_session(*s);
                } else if (!st.headers_done) {
                    q_.stream_reset(st.id, h3::kRequestIncomplete, 0);
                }
                st.dropped = true;
                return;
            default: st.dropped = true; return;
        }
    }

    // -------------------------------------------------------------- control stream

    void feed_control(Stream& st, std::span<const std::uint8_t> in) {
        const std::uint64_t e = st.frames.feed(
            in, [](std::uint64_t) -> std::uint64_t { return 0; },
            [this](std::uint64_t type, std::uint64_t len) { return control_header(type, len); },
            [this](std::uint64_t type, std::span<const std::uint8_t> payload) { return control_payload(type, payload); },
            [](std::span<const std::uint8_t>) -> std::uint64_t { return 0; });
        if (e != 0) fail(e);
    }

    [[nodiscard]] FrameDecision control_header(std::uint64_t type, std::uint64_t len) const {
        using A = FrameDecision::Action;
        if (!peer_settings_ && type != h3::kFrameSettings) return {A::Skip, h3::kMissingSettings};
        switch (type) {
            case h3::kFrameSettings:
                if (peer_settings_) return {A::Skip, h3::kFrameUnexpected};
                if (len > kMaxSettingsPayload) return {A::Skip, h3::kExcessiveLoad};
                return {A::Buffer, 0};
            case h3::kFrameGoaway:
            case h3::kFrameCancelPush:
            case h3::kFrameMaxPushId:
                if (len > 8) return {A::Skip, h3::kFrameError};
                return {A::Buffer, 0};
            case h3::kFrameData:
            case h3::kFrameHeaders:
            case h3::kFramePushPromise:
            case 0x02: case 0x06: case 0x08: case 0x09:  // HTTP/2 frame types with no HTTP/3 meaning
                return {A::Skip, h3::kFrameUnexpected};
            case h3::kFrameWtStream: return {A::Skip, h3::kFrameError};
            default: return {A::Skip, 0};
        }
    }

    std::uint64_t control_payload(std::uint64_t type, std::span<const std::uint8_t> payload) {
        if (type == h3::kFrameSettings) return parse_settings(payload);
        std::uint64_t v = 0;
        if (payload.empty() || h3::read_varint(payload, v) != payload.size()) return h3::kFrameError;
        if (type == h3::kFrameGoaway) {
            if (server_) return 0;  // a client's GOAWAY carries a push id
            if ((v & 3) != 0) return h3::kIdError;
            goaway_ = true;
        }
        return 0;
    }

    std::uint64_t parse_settings(std::span<const std::uint8_t> p) {
        std::vector<std::uint64_t> seen;
        PeerSettings ps;
        std::size_t pos = 0;
        while (pos < p.size()) {
            std::uint64_t id = 0, v = 0;
            std::size_t n = h3::read_varint(p.subspan(pos), id);
            if (n == 0) return h3::kFrameError;
            pos += n;
            n = h3::read_varint(p.subspan(pos), v);
            if (n == 0) return h3::kFrameError;
            pos += n;
            if (seen.size() >= kMaxSettingPairs) return h3::kExcessiveLoad;
            if (std::find(seen.begin(), seen.end(), id) != seen.end()) return h3::kSettingsError;
            seen.push_back(id);
            switch (id) {
                case 0x00: case 0x02: case 0x03: case 0x04: case 0x05: return h3::kSettingsError;  // HTTP/2 settings with no HTTP/3 meaning
                case h3::kSettingQpackMaxTableCapacity: ps.qpack_capacity = v; break;
                case h3::kSettingMaxFieldSectionSize: ps.max_field_section = v; break;
                case h3::kSettingEnableConnectProtocol:
                    if (v > 1) return h3::kSettingsError;
                    ps.connect_protocol = v == 1;
                    break;
                case h3::kSettingH3Datagram:
                    if (v > 1) return h3::kSettingsError;
                    ps.datagram = v == 1;
                    break;
                case h3::kSettingWtDraft02:
                    if (v > 1) return h3::kSettingsError;
                    if (v == 1) ps.wt |= kDraftBit02;
                    break;
                case h3::kSettingWtDraft07MaxSessions:
                    if (v > 0) {
                        ps.wt |= kDraftBit07;
                        ps.max_sessions = v;
                    }
                    break;
                case h3::kSettingWtEnabled:
                    if (v > 1) return h3::kSettingsError;
                    if (v == 1) ps.wt |= kDraftBit16;
                    break;
                default: break;
            }
        }
        peer_ = ps;
        peer_settings_ = true;
        return 0;
    }

    // -------------------------------------------------------------- request streams

    void feed_request(Stream& st, std::span<const std::uint8_t> in) {
        const std::uint64_t e = st.frames.feed(
            in,
            [this, &st](std::uint64_t type) -> std::uint64_t {
                if (st.first_type_done) return 0;
                st.first_type_done = true;
                if (server_ && type == h3::kFrameWtStream) {  // a client-initiated WebTransport stream
                    st.kind = Kind::WtPrefix;
                    st.wt_bidi = true;
                    st.acc = VarintAcc{};
                    return kStop;
                }
                return 0;
            },
            [this, &st](std::uint64_t type, std::uint64_t len) { return request_header(st, type, len); },
            [this, &st](std::uint64_t type, std::span<const std::uint8_t> payload) { return request_headers_block(st, type, payload); },
            [this, &st](std::span<const std::uint8_t> data) { return request_data(st, data); });
        if (e != 0 && e != kStop) fail(e);
    }

    FrameDecision request_header(Stream& st, std::uint64_t type, std::uint64_t len) {
        using A = FrameDecision::Action;
        switch (type) {
            case h3::kFrameHeaders:
                if (len > kMaxFieldSection) {
                    reject_stream(st, h3::kExcessiveLoad);
                    return {A::Skip, 0};
                }
                return {A::Buffer, 0};
            case h3::kFrameData:
                if (!st.headers_done) return {A::Skip, h3::kFrameUnexpected};
                return {st.dropped ? A::Skip : A::Stream, 0};
            case h3::kFrameSettings:
            case h3::kFramePushPromise:
            case h3::kFrameGoaway:
            case h3::kFrameCancelPush:
            case h3::kFrameMaxPushId:
            case 0x02: case 0x06: case 0x08: case 0x09:
                return {A::Skip, h3::kFrameUnexpected};
            case h3::kFrameWtStream: return {A::Skip, h3::kFrameError};
            default: return {A::Skip, 0};
        }
    }

    std::uint64_t request_headers_block(Stream& st, std::uint64_t, std::span<const std::uint8_t> payload) {
        if (st.dropped) return 0;
        return server_ ? server_request(st, payload) : client_response(st, payload);
    }

    std::uint64_t request_data(Stream& st, std::span<const std::uint8_t> data) {
        SessionRec* s = find_session(st.id);
        if (s == nullptr || s->state != SessionRec::State::Open) return 0;
        const bool ok = st.capsules.feed(
            data,
            [this, s, &st](std::uint32_t code, std::string_view message) {
                s->close_code = code;
                s->close_message.assign(message);
                (void)q_.stream_write(st.id, std::span<const std::uint8_t>{}, true);
                end_session(*s);
                st.dropped = true;
            },
            [s] { s->draining = true; });
        if (!ok) {
            reject_stream(st, h3::kMessageError);
            end_session(*s);
        }
        return 0;
    }

    void reject_stream(Stream& st, std::uint64_t error) {
        q_.stream_reset(st.id, error, 0);
        q_.stream_stop_sending(st.id, error);
        st.dropped = true;
    }

    void respond(Stream& st, int status, bool fin, bool draft02) {
        std::vector<h3::Field> fields;
        fields.push_back({":status", std::to_string(status)});
        if (draft02) fields.push_back({"sec-webtransport-http3-draft", "draft02"});
        Bytes block, out;
        h3::qpack_encode(fields, block, false);
        h3::append_frame(out, h3::kFrameHeaders, block);
        (void)q_.stream_write(st.id, out, fin);
        if (fin) {
            q_.stream_stop_sending(st.id, h3::kNoError);
            st.dropped = true;
        }
    }

    [[nodiscard]] bool origin_allowed(const std::string& origin) const {
        if (origin.empty() || sc_->allowed_origins.empty()) return true;
        return std::find(sc_->allowed_origins.begin(), sc_->allowed_origins.end(), origin) != sc_->allowed_origins.end();
    }

    std::uint64_t server_request(Stream& st, std::span<const std::uint8_t> block) {
        std::vector<h3::Field> fields;
        const h3::QpackStatus qs = h3::qpack_decode(block, fields, kMaxFieldSection);
        if (qs == h3::QpackStatus::TooLarge) {
            reject_stream(st, h3::kExcessiveLoad);
            return 0;
        }
        if (qs != h3::QpackStatus::Ok) return h3::kQpackDecompressionFailed;
        if (st.headers_done) return 0;  // trailers
        st.headers_done = true;
        ParsedRequest r;
        if (!parse_request(fields, r) || (r.method == "CONNECT" && !r.protocol.empty() && (r.scheme != "https" || r.authority.empty() || r.path.empty()))) {
            ++shared_.stats.sessions_rejected;
            reject_stream(st, h3::kMessageError);
            return 0;
        }
        const bool wt_token = r.protocol == "webtransport" || r.protocol == "webtransport-h3";
        std::string_view path = r.path;
        path = path.substr(0, path.find('?'));
        int status = 0;
        if (r.method != "CONNECT" || r.protocol.empty()) status = 405;
        else if (!wt_token) status = 501;
        else if (path != sc_->path) status = 404;
        else if (!jage::net::host_listed(sc_->allowed_hosts, r.authority)) status = 421;
        else if (!origin_allowed(r.origin)) status = 403;
        if (status != 0) {
            ++shared_.stats.sessions_rejected;
            respond(st, status, true, false);
            return 0;
        }
        if (!peer_.datagram || peer_.wt == 0) {
            ++shared_.stats.sessions_rejected;
            reject_stream(st, h3::kMessageError);  // the settings WebTransport needs are missing
            return 0;
        }
        if (q_.max_datagram_size() == 0) return h3::kWtRequirementsNotMet;
        if (open_sessions() >= sc_->max_sessions_per_connection) {
            ++shared_.stats.sessions_rejected;
            reject_stream(st, h3::kRequestRejected);
            return 0;
        }
        if (!obs_.allow_session()) {
            ++shared_.stats.sessions_rejected;
            respond(st, 503, true, false);
            return 0;
        }
        auto rec = std::make_unique<SessionRec>();
        rec->state = SessionRec::State::Open;
        rec->stream = st.id;
        rec->path = r.path;
        rec->origin = r.origin;
        rec->opened = shared_.now();
        rec->conn = this;
        SessionRec* s = rec.get();
        sessions_.push_back(std::move(rec));
        swept_ = false;
        respond(st, 200, false, r.draft02);
        ++shared_.stats.sessions_opened;
        obs_.session_opened(*s);
        deliver_buffered(*s);
        adopt_pending(*s);
        return 0;
    }

    // -------------------------------------------------------------- client

    void client_step() {
        if (connect_sent_ || !peer_settings_) return;
        const std::uint8_t bit = cc_->draft == WebTransportDraft::Draft02 ? kDraftBit02 : cc_->draft == WebTransportDraft::Draft07 ? kDraftBit07 : kDraftBit16;
        if (!peer_.datagram || !peer_.connect_protocol || (peer_.wt & bit) == 0 || q_.max_datagram_size() == 0) {
            rejected_ = true;
            fail(h3::kWtRequirementsNotMet);
            return;
        }
        QuicStreamId id = 0;
        if (!q_.open_stream(true, id)) {
            fail(h3::kInternalError, "cannot open the request stream");
            return;
        }
        std::vector<h3::Field> fields;
        fields.push_back({":method", "CONNECT"});
        fields.push_back({":scheme", "https"});
        fields.push_back({":authority", cc_->authority});
        fields.push_back({":path", cc_->path});
        fields.push_back({":protocol", cc_->draft == WebTransportDraft::Draft16 ? "webtransport-h3" : "webtransport"});
        if (!cc_->origin.empty()) fields.push_back({"origin", cc_->origin});
        if (cc_->draft == WebTransportDraft::Draft02) fields.push_back({"sec-webtransport-http3-draft02", "1"});
        Bytes block, out;
        h3::qpack_encode(fields, block, cc_->huffman);
        h3::append_frame(out, h3::kFrameHeaders, block);
        if (!write_critical(id, out, false)) return;
        auto rec = std::make_unique<SessionRec>();
        rec->stream = id;
        rec->path = cc_->path;
        rec->origin = cc_->origin;
        rec->conn = this;
        csession_ = rec.get();
        sessions_.push_back(std::move(rec));
        Stream st;
        st.id = id;
        st.kind = Kind::Request;
        st.first_type_done = true;
        streams_.emplace(id, std::move(st));
        connect_sent_ = true;
    }

    std::uint64_t client_response(Stream& st, std::span<const std::uint8_t> block) {
        std::vector<h3::Field> fields;
        const h3::QpackStatus qs = h3::qpack_decode(block, fields, kMaxFieldSection);
        if (qs != h3::QpackStatus::Ok && qs != h3::QpackStatus::TooLarge) return h3::kQpackDecompressionFailed;
        if (st.headers_done) return 0;  // trailers
        int code = 0;
        if (qs == h3::QpackStatus::Ok) {
            for (const h3::Field& f : fields) {
                if (f.name != ":status") continue;
                if (f.value.size() == 3 && std::all_of(f.value.begin(), f.value.end(), [](char c) { return c >= '0' && c <= '9'; }))
                    code = (f.value[0] - '0') * 100 + (f.value[1] - '0') * 10 + (f.value[2] - '0');
                break;
            }
        }
        if (code >= 100 && code < 200) return 0;  // an interim response
        st.headers_done = true;
        status_ = code == 0 ? -1 : code;
        SessionRec& s = *csession_;
        if (code < 200 || code > 299) {
            rejected_ = true;
            s.state = SessionRec::State::Closed;
            reject_stream(st, h3::kRequestCancelled);
            ++shared_.stats.sessions_rejected;
            return 0;
        }
        s.state = SessionRec::State::Open;
        ++shared_.stats.sessions_opened;
        obs_.session_opened(s);
        deliver_buffered(s);
        adopt_pending(s);
        return 0;
    }

    // -------------------------------------------------------------- WebTransport streams

    void feed_wt_prefix(Stream& st, std::span<const std::uint8_t> in) {
        for (const std::uint8_t b : in) {
            std::uint64_t v = 0;
            if (!st.acc.feed(b, v)) continue;
            if (st.wt_signal_pending) {
                st.wt_signal_pending = false;
                if (v != h3::kFrameWtStream) {
                    fail(h3::kStreamCreationError, "bidirectional stream without the WebTransport signal");
                    return;
                }
                continue;
            }
            route_wt_stream(st, v);
            return;
        }
    }

    void reject_buffered(Stream& st, std::uint64_t error) {
        q_.stream_stop_sending(st.id, error);
        if (st.wt_bidi) q_.stream_reset(st.id, error, 0);
        st.dropped = true;
        ++shared_.stats.streams_rejected;
    }

    void associate(Stream& st, SessionRec& s) {
        if (s.streams.size() >= stream_limit()) {
            reject_buffered(st, h3::kWtBufferedStreamRejected);
            return;
        }
        s.streams.push_back({st.id, st.wt_bidi, false, !st.wt_bidi});
        s.incoming.push_back(st.id);
        st.dropped = true;
    }

    [[nodiscard]] bool request_in_flight(std::uint64_t session) const {
        const auto it = streams_.find(session);
        return it != streams_.end() && it->second.kind == Kind::Request && !it->second.headers_done;
    }

    void route_wt_stream(Stream& st, std::uint64_t session_id) {
        if ((session_id & 3) != 0 || (!server_ && (csession_ == nullptr || session_id > csession_->stream))) {
            fail(h3::kIdError, "WebTransport stream names a stream that is not a request");
            return;
        }
        SessionRec* s = find_session(session_id);
        bool wait = false;
        if (s != nullptr && s->state == SessionRec::State::Open) {
            associate(st, *s);
            return;
        }
        if (s != nullptr) wait = s->state == SessionRec::State::Pending;
        else if (server_) wait = session_id > max_request_stream_ || request_in_flight(session_id);
        if (!wait) {
            reject_buffered(st, h3::kWtSessionGone);
            return;
        }
        const auto pending = static_cast<std::size_t>(std::count_if(streams_.begin(), streams_.end(), [](const auto& e) { return e.second.kind == Kind::WtPending; }));
        if (pending >= kMaxPendingWtStreams) {
            reject_buffered(st, h3::kWtBufferedStreamRejected);
            return;
        }
        st.kind = Kind::WtPending;
        st.wt_session = session_id;
    }

    void adopt_pending(SessionRec& s) {
        for (auto& e : streams_) {
            Stream& st = e.second;
            if (st.kind == Kind::WtPending && st.wt_session == s.stream) associate(st, s);
        }
    }

    // -------------------------------------------------------------- datagrams

    // Before the streams: a goodbye that arrives together with its session's close is still read.
    void read_datagrams_of_open_sessions() {
        if (open_sessions() != 0) read_datagrams();
    }

    void read_datagrams() {
        std::array<std::uint8_t, kDatagramBuffer> buf{};
        for (std::size_t n = 0; n < kDatagramBudget && !dead_; ++n) {
            std::size_t size = 0;
            if (!q_.datagram_receive(buf, size)) return;
            if (size > buf.size()) {
                ++shared_.stats.dropped_oversize;
                continue;
            }
            std::uint64_t quarter = 0;
            const std::size_t used = h3::read_varint(std::span<const std::uint8_t>(buf.data(), size), quarter);
            if (used == 0 || quarter > (std::uint64_t{1} << 60) - 1) {
                fail(h3::kDatagramError);
                return;
            }
            deliver_datagram(quarter * 4, std::span<const std::uint8_t>(buf.data() + used, size - used));
        }
    }

    void deliver_datagram(QuicStreamId stream, std::span<const std::uint8_t> payload) {
        if (payload.empty()) {
            ++shared_.stats.dropped_empty;
            return;
        }
        if (payload.size() > kMaxDatagram) {
            ++shared_.stats.dropped_oversize;
            return;
        }
        SessionRec* s = find_session(stream);
        if (s != nullptr && s->state == SessionRec::State::Open) {
            obs_.datagram(*s, payload);
            return;
        }
        const bool future = s != nullptr ? s->state == SessionRec::State::Pending : (server_ ? !any_request_ || stream > max_request_stream_ || request_in_flight(stream) : false);
        if (!future) {
            ++shared_.stats.dropped_unknown_session;
            return;
        }
        if (buffered_.size() >= kMaxBufferedDatagrams) {
            ++shared_.stats.dropped_unready;
            return;
        }
        BufferedDatagram d;
        d.stream = stream;
        d.size = payload.size();
        std::copy_n(payload.begin(), payload.size(), d.bytes.begin());
        buffered_.push_back(d);
    }

    void deliver_buffered(SessionRec& s) {
        for (auto it = buffered_.begin(); it != buffered_.end();) {
            if (it->stream != s.stream) {
                ++it;
                continue;
            }
            obs_.datagram(s, std::span<const std::uint8_t>(it->bytes.data(), it->size));
            it = buffered_.erase(it);
        }
    }

    // -------------------------------------------------------------- time

    void expire(std::int64_t now) {
        const std::int64_t timeout = server_ ? sc_->handshake_timeout_ns : cc_->handshake_timeout_ns;
        for (auto& e : streams_) {
            if (e.second.kind == Kind::WtPending && now - e.second.since >= timeout) reject_buffered(e.second, h3::kWtBufferedStreamRejected);
        }
        if (server_) {
            for (const auto& s : sessions_) {
                if (sc_->join_timeout_ns == 0 || s->joined || s->state != SessionRec::State::Open || now - s->opened < sc_->join_timeout_ns) continue;
                ++shared_.stats.never_joined;
                close_session(*s, 0, "no client joined the game");
            }
            if (open_sessions() == 0 && now - idle_since_ >= timeout) {
                q_.close(h3::kNoError, "no session");
                finalize();
            }
        } else if (csession_ == nullptr || csession_->state == SessionRec::State::Pending) {
            if (now - created_ >= timeout) {
                timed_out_ = true;
                q_.close(h3::kNoError, "handshake timeout");
                finalize();
            }
        }
    }

private:
    QuicConnection& q_;
    Shared& shared_;
    H3Observer& obs_;
    const WebTransportServerConfig* sc_;
    const WebTransportClientConfig* cc_;
    bool server_;
    std::int64_t created_, idle_since_;
    bool started_ = false, dead_ = false, swept_ = true, peer_settings_ = false, connect_sent_ = false, rejected_ = false, goaway_ = false, timed_out_ = false;
    bool control_in_ = false, qpack_encoder_in_ = false, qpack_decoder_in_ = false, any_request_ = false;
    int status_ = 0;
    QuicStreamId control_out_ = 0, max_request_stream_ = 0;
    PeerSettings peer_;
    std::map<QuicStreamId, Stream> streams_;
    std::vector<std::unique_ptr<SessionRec>> sessions_;
    SessionRec* csession_ = nullptr;
    std::deque<BufferedDatagram> buffered_;
};

}  // namespace

// ---------------------------------------------------------------- server link

struct WebTransportServerLink::Impl final : H3Observer {
    struct Rx {
        std::uint64_t session = 0;
        std::size_t size = 0;
        std::array<std::uint8_t, kMaxDatagram> bytes;
    };
    struct Conn {
        std::unique_ptr<QuicConnection> quic;
        std::unique_ptr<H3Conn> h3;
        Address source;
    };

    QuicListener& listener;
    WebTransportServerConfig cfg;
    Shared shared;
    std::vector<Conn> conns;
    std::unordered_map<std::uint64_t, SessionRec*> sessions;
    std::deque<Rx> rx;
    std::uint64_t next_session = 1;
    std::int64_t full_noted = 0;  // when a full link was last logged
    bool closed = false;

    Impl(QuicListener& l, WebTransportServerConfig c) : listener(l), cfg(std::move(c)), shared(cfg.clock) {}

    void pump() {
        if (closed) return;
        listener.poll(shared.now());
        for (std::size_t n = 0; n < 64; ++n) {
            std::unique_ptr<QuicConnection> q = listener.accept();
            if (!q) break;
            const Address source = jage::net::source_of(q->peer_address());
            if (cfg.max_waiting_per_source != 0 &&
                static_cast<std::size_t>(std::count_if(conns.begin(), conns.end(), [&](const Conn& c) { return c.source == source && c.h3->waiting(); })) >= cfg.max_waiting_per_source) {
                q->close(h3::kExcessiveLoad, "too many connections of one address");
                ++shared.stats.connections_refused;
                ++shared.stats.sources_refused;
                continue;
            }
            if (conns.size() >= cfg.max_connections && !make_room()) {
                q->close(h3::kExcessiveLoad, "too many connections");
                ++shared.stats.connections_refused;
                continue;
            }
            ++shared.stats.connections_accepted;
            Conn c;
            c.quic = std::move(q);
            c.h3 = std::make_unique<H3Conn>(*c.quic, shared, *this, &cfg, nullptr);
            c.source = source;
            conns.push_back(std::move(c));
        }
        for (Conn& c : conns) c.h3->pump();
        std::erase_if(conns, [](const Conn& c) { return c.h3->dead(); });
    }

    [[nodiscard]] SessionRec* find(const Address& a) const {
        if (a.kind != Address::Kind::Local || a.port != kWebTransportPort) return nullptr;
        const auto it = sessions.find(a.local_id());
        return it == sessions.end() ? nullptr : it->second;
    }

    void note_full(std::size_t limit, bool room) {
        const std::int64_t now = platform::monotonic_ns();
        if (full_noted != 0 && now - full_noted < 60'000'000'000) return;
        full_noted = now;
        core::emit(core::Severity::Warning, "net",
                   (room ? "webtransport: every session is taken, the oldest without a joined client closes for a new one: " : "webtransport: a player was refused, every session is taken: ") + std::to_string(limit));
    }

    // In a full link the oldest connection without a joined client gives up its place; false when there is none.
    [[nodiscard]] bool make_room() {
        const auto oldest = cfg.join_timeout_ns == 0 ? conns.end() : std::find_if(conns.begin(), conns.end(), [](const Conn& c) { return c.h3->waiting(); });
        note_full(cfg.max_connections, oldest != conns.end());
        if (oldest == conns.end()) return false;
        ++shared.stats.gave_way;
        oldest->h3->give_way();
        conns.erase(oldest);
        return true;
    }

    bool allow_session() override {
        if (sessions.size() < cfg.max_sessions) return true;
        note_full(cfg.max_sessions, false);
        return false;
    }
    void session_opened(SessionRec& s) override {
        s.link_id = next_session++;
        sessions[s.link_id] = &s;
    }
    void session_closed(SessionRec& s) override { sessions.erase(s.link_id); }
    void datagram(SessionRec& s, std::span<const std::uint8_t> payload) override {
        ++shared.stats.datagrams_in;
        if (s.queued >= cfg.max_queued_per_session) {
            ++shared.stats.dropped_queue_full;
            return;
        }
        ++s.queued;
        Rx& r = rx.emplace_back();
        r.session = s.link_id;
        r.size = payload.size();
        std::copy_n(payload.begin(), payload.size(), r.bytes.begin());
    }
};

WebTransportServerLink::WebTransportServerLink(QuicListener& listener, WebTransportServerConfig config) : impl_(std::make_unique<Impl>(listener, std::move(config))) {}

WebTransportServerLink::~WebTransportServerLink() {
    if (impl_) close();
}

bool WebTransportServerLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    Impl& m = *impl_;
    SessionRec* s = m.find(to);
    return s != nullptr && s->conn->send_datagram(*s, datagram);
}

std::ptrdiff_t WebTransportServerLink::receive(Address& from, std::span<std::uint8_t> out) {
    Impl& m = *impl_;
    if (m.closed) return -1;
    if (m.rx.empty()) m.pump();
    while (!m.rx.empty()) {
        const Impl::Rx& d = m.rx.front();
        if (const auto s = m.sessions.find(d.session); s != m.sessions.end()) --s->second->queued;
        if (d.size <= out.size()) {
            std::memcpy(out.data(), d.bytes.data(), d.size);
            from = Address::local(d.session, kWebTransportPort);
            const std::size_t n = d.size;
            m.rx.pop_front();
            return static_cast<std::ptrdiff_t>(n);
        }
        ++m.shared.stats.dropped_oversize;
        m.rx.pop_front();
    }
    return 0;
}

std::size_t WebTransportServerLink::session_count() const noexcept { return impl_->sessions.size(); }
std::size_t WebTransportServerLink::connection_count() const noexcept { return impl_->conns.size(); }
const WebTransportStats& WebTransportServerLink::stats() const noexcept JAGE_LIFETIMEBOUND { return impl_->shared.stats; }

bool WebTransportServerLink::session_info(const Address& session, WebTransportSessionInfo& out) const {
    const SessionRec* s = impl_->find(session);
    if (s == nullptr) return false;
    out.path = s->path;
    out.origin = s->origin;
    out.peer = s->conn->quic().peer_address();
    out.draining = s->draining;
    return true;
}

std::size_t WebTransportServerLink::max_datagram_payload(const Address& session) const noexcept {
    const SessionRec* s = impl_->find(session);
    return s == nullptr ? 0 : s->conn->max_datagram_payload(*s);
}

void WebTransportServerLink::joined(const Address& session) {
    if (SessionRec* s = impl_->find(session); s != nullptr) s->joined = true;
}

Address WebTransportServerLink::remote(const Address& session) const {
    const SessionRec* s = impl_->find(session);
    return s == nullptr ? session : jage::net::unmapped(s->conn->quic().peer_address());
}

Address WebTransportServerLink::source(const Address& session) const {
    const SessionRec* s = impl_->find(session);
    return s == nullptr ? session : jage::net::source_of(s->conn->quic().peer_address());
}

void WebTransportServerLink::drain_session(const Address& session) {
    if (SessionRec* s = impl_->find(session); s != nullptr) s->conn->drain_session(*s);
}

void WebTransportServerLink::close_session(const Address& session, std::uint32_t code, std::string_view message) {
    if (SessionRec* s = impl_->find(session); s != nullptr) s->conn->close_session(*s, code, message);
}

void WebTransportServerLink::close(std::uint32_t code, std::string_view message) {
    Impl& m = *impl_;
    if (m.closed) return;
    m.closed = true;
    for (Impl::Conn& c : m.conns) c.h3->shutdown(code, message);
    m.conns.clear();
}

bool WebTransportServerLink::open_stream(const Address& session, bool bidirectional, QuicStreamId& id) {
    SessionRec* s = impl_->find(session);
    return s != nullptr && s->conn->open_stream(*s, bidirectional, id);
}

bool WebTransportServerLink::accept_stream(const Address& session, QuicStreamId& id) {
    SessionRec* s = impl_->find(session);
    return s != nullptr && s->conn->accept_wt_stream(*s, id);
}

bool WebTransportServerLink::write_stream(const Address& session, QuicStreamId id, std::span<const std::uint8_t> data, bool fin) {
    SessionRec* s = impl_->find(session);
    return s != nullptr && s->conn->write_wt_stream(*s, id, data, fin);
}

QuicStreamRead WebTransportServerLink::read_stream(const Address& session, QuicStreamId id, std::span<std::uint8_t> out) {
    SessionRec* s = impl_->find(session);
    if (s == nullptr) return QuicStreamRead{0, false, true, 0};
    return s->conn->read_wt_stream(*s, id, out);
}

void WebTransportServerLink::abort_stream(const Address& session, QuicStreamId id, std::uint32_t error) {
    if (SessionRec* s = impl_->find(session); s != nullptr) s->conn->abort_wt_stream(*s, id, error);
}

// ---------------------------------------------------------------- client link

struct WebTransportClientLink::Impl final : H3Observer {
    struct Rx {
        std::size_t size = 0;
        std::array<std::uint8_t, kMaxDatagram> bytes;
    };

    WebTransportClientConfig cfg;
    Shared shared;
    H3Conn h3;
    std::deque<Rx> rx;
    std::deque<Bytes> pending;
    WebTransportState state = WebTransportState::Connecting;
    std::uint32_t close_code = 0;
    std::string close_message;

    Impl(QuicConnection& q, WebTransportClientConfig c) : cfg(std::move(c)), shared(cfg.clock), h3(q, shared, *this, nullptr, &cfg) {}

    void pump() {
        h3.pump();
        if (state == WebTransportState::Connecting && (h3.rejected() || h3.timed_out() || h3.dead())) state = WebTransportState::Failed;
    }

    [[nodiscard]] SessionRec* session() const noexcept {
        SessionRec* s = h3.client_session();
        return s != nullptr && s->state == SessionRec::State::Open ? s : nullptr;
    }

    bool allow_session() override { return true; }
    void session_opened(SessionRec& s) override {
        state = WebTransportState::Open;
        for (const Bytes& d : pending) (void)h3.send_datagram(s, d);
        pending.clear();
    }
    void session_closed(SessionRec& s) override {
        state = WebTransportState::Closed;
        close_code = s.close_code;
        close_message = s.close_message;
    }
    void datagram(SessionRec&, std::span<const std::uint8_t> payload) override {
        ++shared.stats.datagrams_in;
        if (rx.size() >= cfg.max_queued_datagrams) {
            ++shared.stats.dropped_queue_full;
            return;
        }
        Rx& r = rx.emplace_back();
        r.size = payload.size();
        std::copy_n(payload.begin(), payload.size(), r.bytes.begin());
    }
};

WebTransportClientLink::WebTransportClientLink(QuicConnection& connection, WebTransportClientConfig config) : impl_(std::make_unique<Impl>(connection, std::move(config))) {}

WebTransportClientLink::~WebTransportClientLink() = default;

bool WebTransportClientLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    Impl& m = *impl_;
    if (!(to == server_address()) || datagram.empty() || datagram.size() > kMaxDatagram) {
        if (datagram.size() > kMaxDatagram) ++m.shared.stats.dropped_oversize;
        return false;
    }
    if (m.state == WebTransportState::Connecting) {
        if (m.pending.size() >= m.cfg.max_pending_datagrams) {
            ++m.shared.stats.dropped_unready;
            return false;
        }
        m.pending.emplace_back(datagram.begin(), datagram.end());
        return true;
    }
    SessionRec* s = m.session();
    return s != nullptr && m.h3.send_datagram(*s, datagram);
}

std::ptrdiff_t WebTransportClientLink::receive(Address& from, std::span<std::uint8_t> out) {
    Impl& m = *impl_;
    if (m.rx.empty() && m.state != WebTransportState::Failed && m.state != WebTransportState::Closed) m.pump();
    while (!m.rx.empty()) {
        const Impl::Rx& d = m.rx.front();
        if (d.size <= out.size()) {
            std::memcpy(out.data(), d.bytes.data(), d.size);
            from = server_address();
            const std::size_t n = d.size;
            m.rx.pop_front();
            return static_cast<std::ptrdiff_t>(n);
        }
        ++m.shared.stats.dropped_oversize;
        m.rx.pop_front();
    }
    return m.state == WebTransportState::Failed || m.state == WebTransportState::Closed ? -1 : 0;
}

WebTransportState WebTransportClientLink::state() const noexcept { return impl_->state; }
int WebTransportClientLink::status() const noexcept { return impl_->h3.status(); }
bool WebTransportClientLink::draining() const noexcept {
    const SessionRec* s = impl_->h3.client_session();
    return impl_->h3.goaway() || (s != nullptr && s->draining);
}
std::uint32_t WebTransportClientLink::close_code() const noexcept { return impl_->close_code; }
const std::string& WebTransportClientLink::close_message() const noexcept JAGE_LIFETIMEBOUND { return impl_->close_message; }
const WebTransportStats& WebTransportClientLink::stats() const noexcept JAGE_LIFETIMEBOUND { return impl_->shared.stats; }

std::size_t WebTransportClientLink::max_datagram_payload() const noexcept {
    const SessionRec* s = impl_->h3.client_session();
    return s == nullptr ? 0 : impl_->h3.max_datagram_payload(*s);
}

void WebTransportClientLink::drain() {
    if (SessionRec* s = impl_->session(); s != nullptr) impl_->h3.drain_session(*s);
}

void WebTransportClientLink::close(std::uint32_t code, std::string_view message) {
    if (SessionRec* s = impl_->session(); s != nullptr) impl_->h3.close_session(*s, code, message);
}

bool WebTransportClientLink::open_stream(bool bidirectional, QuicStreamId& id) {
    SessionRec* s = impl_->session();
    return s != nullptr && impl_->h3.open_stream(*s, bidirectional, id);
}

bool WebTransportClientLink::accept_stream(QuicStreamId& id) {
    SessionRec* s = impl_->session();
    return s != nullptr && impl_->h3.accept_wt_stream(*s, id);
}

bool WebTransportClientLink::write_stream(QuicStreamId id, std::span<const std::uint8_t> data, bool fin) {
    SessionRec* s = impl_->session();
    return s != nullptr && impl_->h3.write_wt_stream(*s, id, data, fin);
}

QuicStreamRead WebTransportClientLink::read_stream(QuicStreamId id, std::span<std::uint8_t> out) {
    SessionRec* s = impl_->session();
    if (s == nullptr) return QuicStreamRead{0, false, true, 0};
    return impl_->h3.read_wt_stream(*s, id, out);
}

void WebTransportClientLink::abort_stream(QuicStreamId id, std::uint32_t error) {
    if (SessionRec* s = impl_->session(); s != nullptr) impl_->h3.abort_wt_stream(*s, id, error);
}

}  // namespace jage::net
