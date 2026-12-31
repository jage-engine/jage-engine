// EXT_meshopt_compression decoders from the public glTF extension text and the meshoptimizer bitstream (MIT, Arseny Kapoulkine, github.com/zeux/meshoptimizer).
// Own code: attribute codec version 0, the triangle and index sequence codecs and the octahedral, quaternion and exponential filters.
#include "meshopt.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace jage::assets::meshopt {
namespace {

constexpr std::size_t kMaxDecodedBytes = std::size_t{1} << 30;
constexpr std::size_t kGroup = 16;
constexpr std::size_t kBlockBytes = 8192;
constexpr std::size_t kBlockElementsMax = 256;

bool fail(std::string& error, std::string message) {
    error = std::move(message);
    return false;
}

std::string hex(std::uint8_t b) {
    char s[8];
    std::snprintf(s, sizeof s, "0x%02x", static_cast<unsigned>(b));
    return s;
}

// A group of 16 deltas: mode 0 is all zero, 1 and 2 are 2-bit and 4-bit codes whose all-ones value names an escape byte, 3 is 16 raw bytes.
bool read_group(const std::uint8_t* in, std::size_t& pos, std::size_t end, unsigned mode, std::uint8_t* d) {
    if (mode == 0) {
        std::memset(d, 0, kGroup);
        return true;
    }
    if (mode == 3) {
        if (end - pos < kGroup) return false;
        std::memcpy(d, in + pos, kGroup);
        pos += kGroup;
        return true;
    }
    const unsigned bits = mode == 1 ? 2u : 4u;
    const unsigned per_byte = 8u / bits, sentinel = (1u << bits) - 1u;
    const std::size_t packed = kGroup / per_byte;
    if (end - pos < packed) return false;
    const std::uint8_t* codes = in + pos;
    pos += packed;
    for (unsigned m = 0; m < kGroup; ++m) {
        const unsigned shift = 8u - bits - (m % per_byte) * bits;
        unsigned v = (static_cast<unsigned>(codes[m / per_byte]) >> shift) & sentinel;
        if (v == sentinel) {
            if (pos >= end) return false;
            v = in[pos++];
        }
        d[m] = static_cast<std::uint8_t>(v);
    }
    return true;
}

std::size_t header_bytes(std::size_t elements) { return ((elements + kGroup - 1) / kGroup + 3) / 4; }

void store_index(std::vector<std::uint8_t>& out, std::size_t stride, std::size_t i, std::uint32_t v) {
    if (stride == 2) {
        const auto s = static_cast<std::uint16_t>(v);
        std::memcpy(out.data() + i * 2, &s, 2);
    } else {
        std::memcpy(out.data() + i * 4, &v, 4);
    }
}

std::uint32_t snap(float f) {
    const float biased = f + 12582912.0f;  // 3 << 22: the sum holds the rounded integer in its low mantissa bits
    return std::bit_cast<std::uint32_t>(biased);
}

template <typename T>
void octahedral(std::uint8_t* data, std::size_t count) {
    constexpr float range = sizeof(T) == 2 ? 32767.0f : 127.0f;
    for (std::size_t i = 0; i < count; ++i) {
        T c[4];
        std::memcpy(c, data + i * sizeof c, sizeof c);
        float x = static_cast<float>(c[0]);
        float y = static_cast<float>(c[1]);
        float one = static_cast<float>(c[2]);
        if constexpr (sizeof(T) == 2) one = static_cast<float>(c[2] & 0x7FFF);  // the 1.0 marker is unsigned
        const float z = one - (std::fabs(x) + std::fabs(y));
        const float t = z < 0.0f ? z : 0.0f;
        x = x + (x >= 0.0f ? t : -t);
        y = y + (y >= 0.0f ? t : -t);
        const float xx = x * x, yy = y * y, zz = z * z;
        const float yz = yy + zz;
        const float ll = xx + yz;
        const float s = range / std::sqrt(ll);
        const float xs = x * s, ys = y * s, zs = z * s;
        c[0] = static_cast<T>(snap(xs));
        c[1] = static_cast<T>(snap(ys));
        c[2] = static_cast<T>(snap(zs));
        std::memcpy(data + i * sizeof c, c, sizeof c);
    }
}

void quaternion(std::uint8_t* data, std::size_t count) {
    const float scale = 32767.0f / std::sqrt(2.0f);
    for (std::size_t i = 0; i < count; ++i) {
        std::int16_t c[4];
        std::memcpy(c, data + i * sizeof c, sizeof c);
        const float s = static_cast<float>(static_cast<std::int32_t>(c[3]) | 3);
        const float x = static_cast<float>(c[0]), y = static_cast<float>(c[1]), z = static_cast<float>(c[2]);
        const float ws = s * s;
        const float xx = x * x, yy = y * y, zz = z * z;
        const float yz = yy + zz;
        const float sum = xx + yz;
        const float ww = (ws + ws) - sum;
        const float w = std::sqrt(ww > 0.0f ? ww : 0.0f);
        const float ss = scale / s;
        const float xs = x * ss, ys = y * ss, zs = z * ss, wsc = w * ss;
        const unsigned largest = static_cast<unsigned>(static_cast<std::uint16_t>(c[3])) & 3u;
        std::int16_t r[4];
        r[(largest + 1) & 3] = static_cast<std::int16_t>(snap(xs));
        r[(largest + 2) & 3] = static_cast<std::int16_t>(snap(ys));
        r[(largest + 3) & 3] = static_cast<std::int16_t>(snap(zs));
        r[largest] = static_cast<std::int16_t>(snap(wsc));
        std::memcpy(data + i * sizeof r, r, sizeof r);
    }
}

void exponential(std::uint8_t* data, std::size_t words) {
    for (std::size_t i = 0; i < words; ++i) {
        std::uint32_t v;
        std::memcpy(&v, data + i * 4, 4);
        const std::int32_t m = static_cast<std::int32_t>(v << 8) >> 8;
        const std::int32_t e = static_cast<std::int32_t>(v) >> 24;
        const float power = std::bit_cast<float>(static_cast<std::uint32_t>(e + 127) << 23);
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(power * static_cast<float>(m));
        std::memcpy(data + i * 4, &bits, 4);
    }
}

bool decode_attributes(std::span<const std::uint8_t> in, Filter filter, std::size_t count, std::size_t stride, std::vector<std::uint8_t>& out, std::string& error) {
    const std::size_t tail = std::max<std::size_t>(stride, 32);
    if (in.size() < 1 + tail) return fail(error, "meshopt: attribute stream of " + std::to_string(in.size()) + " bytes is shorter than its header and tail");
    if ((in[0] & 0xF0) != 0xA0) return fail(error, "meshopt: attribute stream starts with " + hex(in[0]) + ", expected the 0xa0 header");
    if (in[0] != 0xA0) return fail(error, "meshopt: attribute codec version byte " + hex(in[0]) + " is not supported (only 0xa0, version 0)");
    const std::size_t block_max = std::min<std::size_t>((kBlockBytes / stride) & ~(kGroup - 1), kBlockElementsMax);
    const std::size_t end = in.size() - tail;
    const std::size_t full = count / block_max, rest = count % block_max;
    const std::size_t needed = 1 + tail + stride * (full * header_bytes(block_max) + (rest != 0 ? header_bytes(rest) : 0));
    if (in.size() < needed) return fail(error, "meshopt: attribute stream of " + std::to_string(in.size()) + " bytes cannot hold " + std::to_string(count) + " elements");
    out.assign(count * stride, 0);
    std::array<std::uint8_t, 256> last;
    std::memcpy(last.data(), in.data() + in.size() - stride, stride);
    std::array<std::uint8_t, kBlockBytes> deltas;
    std::size_t pos = 1;
    for (std::size_t base = 0; base < count; base += block_max) {
        const std::size_t n = std::min(block_max, count - base);
        const std::size_t groups = (n + kGroup - 1) / kGroup, aligned = groups * kGroup, header = header_bytes(n);
        for (std::size_t b = 0; b < stride; ++b) {
            if (end - pos < header) return fail(error, "meshopt: attribute stream is truncated");
            const std::uint8_t* bits = in.data() + pos;
            pos += header;
            for (std::size_t g = 0; g < groups; ++g) {
                const unsigned mode = (static_cast<unsigned>(bits[g >> 2]) >> ((g & 3) * 2)) & 3u;
                if (!read_group(in.data(), pos, end, mode, deltas.data() + b * aligned + g * kGroup)) return fail(error, "meshopt: attribute stream is truncated");
            }
        }
        for (std::size_t e = 0; e < n; ++e) {
            std::uint8_t* dst = out.data() + (base + e) * stride;
            for (std::size_t b = 0; b < stride; ++b) {
                const unsigned v = deltas[b * aligned + e];
                last[b] = static_cast<std::uint8_t>(last[b] + ((v >> 1) ^ (0u - (v & 1u))));
                dst[b] = last[b];
            }
        }
    }
    if (pos != end) return fail(error, "meshopt: attribute stream leaves " + std::to_string(end - pos) + " bytes unread before its tail");
    if (filter == Filter::Octahedral) {
        if (stride == 4) octahedral<std::int8_t>(out.data(), count);
        else octahedral<std::int16_t>(out.data(), count);
    } else if (filter == Filter::Quaternion) {
        quaternion(out.data(), count);
    } else if (filter == Filter::Exponential) {
        exponential(out.data(), count * stride / 4);
    }
    return true;
}

bool read_varint(std::span<const std::uint8_t> in, std::size_t& pos, std::size_t limit, std::uint32_t& v) {
    if (pos >= limit) return false;
    const std::uint32_t lead = in[pos++];
    if (lead < 128) {
        v = lead;
        return true;
    }
    std::uint32_t result = lead & 127u;
    unsigned shift = 7;
    for (int i = 0; i < 4; ++i) {
        if (pos >= limit) return false;
        const std::uint32_t group = in[pos++];
        result |= (group & 127u) << shift;
        shift += 7;
        if (group < 128) break;
    }
    v = result;
    return true;
}

struct EdgeFifo {
    std::uint32_t first[16] = {}, second[16] = {};
    unsigned head = 0;
    void push(std::uint32_t a, std::uint32_t b) { first[head] = a; second[head] = b; head = (head + 1) & 15u; }
    std::uint32_t a(unsigned n) const { return first[(head - 1 - n) & 15u]; }
    std::uint32_t b(unsigned n) const { return second[(head - 1 - n) & 15u]; }
};
struct VertexFifo {
    std::uint32_t item[16] = {};
    unsigned head = 0;
    void push(std::uint32_t v) { item[head] = v; head = (head + 1) & 15u; }
    std::uint32_t get(unsigned n) const { return item[(head - 1 - n) & 15u]; }
};

bool decode_triangles(std::span<const std::uint8_t> in, std::size_t count, std::size_t stride, std::vector<std::uint8_t>& out, std::string& error) {
    const std::size_t tris = count / 3;
    if (in.size() < 1 + tris + 16) return fail(error, "meshopt: triangle stream of " + std::to_string(in.size()) + " bytes cannot hold " + std::to_string(tris) + " triangles");
    if (in[0] != 0xE1) return fail(error, "meshopt: triangle stream starts with " + hex(in[0]) + ", expected the 0xe1 header");
    out.assign(count * stride, 0);
    const std::size_t table = in.size() - 16;
    std::size_t code = 1, data = 1 + tris;
    EdgeFifo edges;
    VertexFifo verts;
    std::uint32_t next = 0, last = 0;
    const auto explicit_index = [&](std::uint32_t& index) {
        std::uint32_t v;
        if (!read_varint(in, data, table, v)) return false;
        last += (v >> 1) ^ (0u - (v & 1u));
        index = last;
        return true;
    };
    for (std::size_t t = 0; t < tris; ++t) {
        const unsigned codetri = in[code++];
        std::uint32_t a, b, c;
        if (codetri < 0xF0) {
            const unsigned fe = codetri >> 4, fec = codetri & 15u;
            a = edges.a(fe);
            b = edges.b(fe);
            if (fec == 0) {
                c = next++;
                verts.push(c);
            } else if (fec < 13) {
                c = verts.get(fec);
            } else if (fec < 15) {
                last = last + (fec == 13 ? 0xFFFFFFFFu : 1u);
                c = last;
                verts.push(c);
            } else {
                if (!explicit_index(c)) return fail(error, "meshopt: triangle stream is truncated");
                verts.push(c);
            }
            edges.push(c, b);
            edges.push(a, c);
        } else {
            unsigned feb, fec;
            bool explicit_a = false;
            if (codetri < 0xFE) {
                const unsigned aux = in[table + (codetri & 15u)];
                feb = aux >> 4;
                fec = aux & 15u;
                if (feb == 15 || fec == 15) return fail(error, "meshopt: triangle stream refers to a free index through its code table");
            } else {
                if (data >= table) return fail(error, "meshopt: triangle stream is truncated");
                const unsigned aux = in[data++];
                feb = aux >> 4;
                fec = aux & 15u;
                explicit_a = codetri == 0xFF;
                if (aux == 0) next = 0;
            }
            a = explicit_a ? 0 : next++;
            b = feb == 0 ? next++ : (feb == 15 ? 0 : verts.get(feb - 1));
            c = fec == 0 ? next++ : (fec == 15 ? 0 : verts.get(fec - 1));
            if ((explicit_a && !explicit_index(a)) || (feb == 15 && !explicit_index(b)) || (fec == 15 && !explicit_index(c))) return fail(error, "meshopt: triangle stream is truncated");
            verts.push(a);
            if (feb == 0 || feb == 15) verts.push(b);
            if (fec == 0 || fec == 15) verts.push(c);
            edges.push(b, a);
            edges.push(c, b);
            edges.push(a, c);
        }
        store_index(out, stride, t * 3, a);
        store_index(out, stride, t * 3 + 1, b);
        store_index(out, stride, t * 3 + 2, c);
    }
    if (data != table) return fail(error, "meshopt: triangle stream leaves " + std::to_string(table - data) + " bytes unread before its code table");
    return true;
}

bool decode_indices(std::span<const std::uint8_t> in, std::size_t count, std::size_t stride, std::vector<std::uint8_t>& out, std::string& error) {
    if (in.size() < 1 + count + 4) return fail(error, "meshopt: index stream of " + std::to_string(in.size()) + " bytes cannot hold " + std::to_string(count) + " indices");
    if (in[0] != 0xD1) return fail(error, "meshopt: index stream starts with " + hex(in[0]) + ", expected the 0xd1 header");
    out.assign(count * stride, 0);
    const std::size_t limit = in.size() - 4;
    std::size_t pos = 1;
    std::uint32_t last[2] = {0, 0};
    for (std::size_t i = 0; i < count; ++i) {
        std::uint32_t v;
        if (!read_varint(in, pos, limit, v)) return fail(error, "meshopt: index stream is truncated");
        const unsigned baseline = v & 1u;
        v >>= 1;
        last[baseline] += (v >> 1) ^ (0u - (v & 1u));
        store_index(out, stride, i, last[baseline]);
    }
    if (pos != limit) return fail(error, "meshopt: index stream leaves " + std::to_string(limit - pos) + " bytes unread before its tail");
    return true;
}

}  // namespace

bool decode(std::span<const std::uint8_t> stream, Mode mode, Filter filter, std::size_t count, std::size_t stride, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (mode == Mode::Attributes) {
        if (stride < 4 || stride > 256 || stride % 4 != 0) return fail(error, "meshopt: ATTRIBUTES byteStride " + std::to_string(stride) + " must be a multiple of 4 up to 256");
        if (filter == Filter::Octahedral && stride != 4 && stride != 8) return fail(error, "meshopt: OCTAHEDRAL needs byteStride 4 or 8");
        if (filter == Filter::Quaternion && stride != 8) return fail(error, "meshopt: QUATERNION needs byteStride 8");
    } else {
        if (stride != 2 && stride != 4) return fail(error, "meshopt: index byteStride " + std::to_string(stride) + " must be 2 or 4");
        if (filter != Filter::None) return fail(error, "meshopt: TRIANGLES and INDICES take no filter");
        if (mode == Mode::Triangles && count % 3 != 0) return fail(error, "meshopt: TRIANGLES count " + std::to_string(count) + " is not a multiple of 3");
    }
    if (count > kMaxDecodedBytes / stride) return fail(error, "meshopt: " + std::to_string(count) + " elements of " + std::to_string(stride) + " bytes exceed the 1 GiB decode limit");
    if (mode == Mode::Attributes) return decode_attributes(stream, filter, count, stride, out, error);
    if (mode == Mode::Triangles) return decode_triangles(stream, count, stride, out, error);
    return decode_indices(stream, count, stride, out, error);
}

}  // namespace jage::assets::meshopt
