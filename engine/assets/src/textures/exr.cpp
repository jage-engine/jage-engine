// OpenEXR scanline images, own code: single part, R G B A or Y in half, float or uint; NONE, RLE, ZIPS, ZIP; PIZ in exr_piz.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "exr_piz.hpp"
#include "image_header.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/bounds.hpp"

namespace jage::assets {
namespace {

float half_to_float(std::uint16_t h) {
    const std::uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    std::uint32_t bits;
    if (e == 0) {
        if (m == 0) bits = s << 31;
        else { float f = static_cast<float>(m) / 1024.0f * std::ldexp(1.0f, -14); if (s) f = -f; return f; }
    } else if (e == 31) bits = (s << 31) | 0x7F800000u | (m << 13);
    else bits = (s << 31) | ((e + 112) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

struct Channel { std::string name; int type = 1; };  // 0 uint, 1 half, 2 float

// EXR's zip and rle payloads are predictor-coded and interleaved in two halves.
void reconstruct(std::vector<std::uint8_t>& d) {
    for (std::size_t i = 1; i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(d[i - 1] + d[i] - 128);
    std::vector<std::uint8_t> out(d.size());
    const std::size_t half = (d.size() + 1) / 2;
    for (std::size_t i = 0, a = 0, b = half; i < d.size(); ++i) out[i] = (i % 2 == 0) ? d[a++] : d[b++];
    d.swap(out);
}
bool rle_decode(const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out, std::size_t max_size) {
    std::size_t i = 0;
    while (i < n) {
        const int c = static_cast<std::int8_t>(src[i++]);
        const std::size_t k = c < 0 ? static_cast<std::size_t>(-c) : static_cast<std::size_t>(c) + 1;
        if (k > max_size - out.size()) return false;
        if (c < 0) { if (k > n - i) return false; out.insert(out.end(), src + i, src + i + k); i += k; }
        else { if (i >= n) return false; out.insert(out.end(), k, src[i++]); }
    }
    return true;
}
std::uint32_t le32(const std::uint8_t* p) { return p[0] | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24; }

struct Layout {
    std::vector<Channel> channels;
    int compression = 0, lines_per_chunk = 1;
    std::int32_t xmin = 0, ymin = 0, xmax = -1, ymax = -1;
    std::uint32_t w = 0, h = 0, chunks = 0;
    std::size_t p = 0;
};

// The header up to the offset table: channels, compression, data window, chunk count; `p` is left at the offset table.
bool read_layout(std::span<const std::uint8_t> b, Layout& L, std::string& error) {
    if (b.size() < 8 || !(b[0] == 0x76 && b[1] == 0x2F && b[2] == 0x31 && b[3] == 0x01)) { error = "exr: bad signature"; return false; }
    const std::uint32_t version = b[4] | static_cast<std::uint32_t>(b[5]) << 8 | static_cast<std::uint32_t>(b[6]) << 16 | static_cast<std::uint32_t>(b[7]) << 24;
    if ((version & 0xFF) != 2) { error = "exr: unsupported version"; return false; }
    if (version & 0x200) { error = "exr: tiled images are not supported"; return false; }
    if (version & 0x1800) { error = "exr: deep and multi-part files are not supported"; return false; }
    std::size_t& p = L.p;
    p = 8;
    std::vector<Channel>& channels = L.channels;
    int& compression = L.compression;
    std::int32_t &xmin = L.xmin, &ymin = L.ymin, &xmax = L.xmax, &ymax = L.ymax;
    auto cstr = [&](std::string& s) { const std::size_t start = p; while (p < b.size() && b[p] != 0) ++p; if (p >= b.size()) return false; s.assign(reinterpret_cast<const char*>(b.data() + start), p - start); ++p; return true; };
    while (p < b.size() && b[p] != 0) {
        std::string name, type;
        if (!cstr(name) || !cstr(type) || !core::in_bounds(b.size(), p, std::size_t{4})) { error = "exr: bad header"; return false; }
        const std::uint32_t size = b[p] | static_cast<std::uint32_t>(b[p + 1]) << 8 | static_cast<std::uint32_t>(b[p + 2]) << 16 | static_cast<std::uint32_t>(b[p + 3]) << 24;
        p += 4;
        if (!core::in_bounds(b.size(), p, std::size_t{size})) { error = "exr: bad attribute"; return false; }
        const std::uint8_t* v = b.data() + p;
        if (name == "channels" && type == "chlist") {
            std::size_t q = 0;
            while (q < size && v[q] != 0) {
                Channel c;
                const std::size_t s = q;
                while (q < size && v[q] != 0) ++q;
                c.name.assign(reinterpret_cast<const char*>(v + s), q - s);
                ++q;
                if (!core::in_bounds(std::size_t{size}, q, std::size_t{16})) break;
                c.type = static_cast<int>(le32(v + q));
                if (c.type > 2) { error = "exr: channel " + c.name + " of unknown type " + std::to_string(c.type); return false; }
                q += 16;
                channels.push_back(c);
            }
        } else if ((name == "compression" && type == "compression") || (name == "lineOrder" && type == "lineOrder")) {
            if (size < 1) { error = "exr: attribute " + name + " shorter than its type"; return false; }
            if (name == "compression") compression = v[0];
        } else if (name == "dataWindow" && type == "box2i") {
            if (size < 16) { error = "exr: attribute dataWindow shorter than its type"; return false; }
            std::memcpy(&xmin, v, 4); std::memcpy(&ymin, v + 4, 4); std::memcpy(&xmax, v + 8, 4); std::memcpy(&ymax, v + 12, 4);
        }
        p += size;
    }
    if (p >= b.size()) { error = "exr: bad header"; return false; }
    ++p;  // header terminator
    if (channels.empty() || xmax < xmin || ymax < ymin) { error = "exr: missing channels or data window"; return false; }
    int& lines_per_chunk = L.lines_per_chunk;
    switch (compression) { case 0: lines_per_chunk = 1; break; case 1: lines_per_chunk = 1; break; case 2: lines_per_chunk = 1; break; case 3: lines_per_chunk = 16; break; case 4: lines_per_chunk = 32; break; default: error = "exr: compression " + std::to_string(compression) + " (PXR24, B44, DWA) is not supported"; return false; }
    const std::int64_t wide = static_cast<std::int64_t>(xmax) - xmin + 1, tall = static_cast<std::int64_t>(ymax) - ymin + 1;
    if (wide > 16384 || tall > 16384) { error = "exr: larger than 16384"; return false; }
    L.w = static_cast<std::uint32_t>(wide);
    L.h = static_cast<std::uint32_t>(tall);
    L.chunks = (L.h + static_cast<std::uint32_t>(lines_per_chunk) - 1) / static_cast<std::uint32_t>(lines_per_chunk);
    if (static_cast<std::size_t>(L.chunks) * 8 > b.size() - p) { error = "exr: truncated offset table"; return false; }
    return true;
}

}  // namespace

bool exr_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    Layout L;
    std::string error;
    if (!read_layout(b, L, error)) return false;
    out.width = L.w;
    out.height = L.h;
    out.format = PixelFormat::RGBA32F;
    return true;
}

bool decode_exr(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    Layout L;
    if (!read_layout(b, L, error)) return false;
    const std::vector<Channel>& channels = L.channels;
    const int compression = L.compression, lines_per_chunk = L.lines_per_chunk;
    const std::int32_t ymin = L.ymin, ymax = L.ymax;
    const std::uint32_t w = L.w, h = L.h, chunks = L.chunks;
    std::size_t p = L.p;
    std::vector<std::uint64_t> offsets(chunks);
    for (std::uint32_t i = 0; i < chunks; ++i) { std::memcpy(&offsets[i], b.data() + p, 8); p += 8; }
    // every chunk header inside the data and on its row of the window before the pixels are sized
    for (std::uint32_t k = 0; k < chunks; ++k) {
        const std::uint64_t off = offsets[k];
        if (off > b.size() || b.size() - off < 8) { error = "exr: bad chunk offset"; return false; }
        std::int32_t y0;
        std::memcpy(&y0, b.data() + off, 4);
        if (y0 < ymin || y0 > ymax) { error = "exr: chunk outside the data window"; return false; }
        if (static_cast<std::int64_t>(y0) != static_cast<std::int64_t>(ymin) + static_cast<std::int64_t>(k) * lines_per_chunk) { error = "exr: chunk " + std::to_string(k) + " starts at row " + std::to_string(y0) + ", not its place in the window"; return false; }
        if (le32(b.data() + off + 4) > b.size() - off - 8) { error = "exr: truncated chunk"; return false; }
    }
    out.width = w; out.height = h; out.format = PixelFormat::RGBA32F; out.srgb = false;
    out.pixels.assign(static_cast<std::size_t>(w) * h * 16, 0);
    auto* px = reinterpret_cast<float*>(out.pixels.data());
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) px[i * 4 + 3] = 1.0f;
    int ci[4] = {-1, -1, -1, -1};  // R G B A -> channel index
    int yi = -1;
    for (std::size_t i = 0; i < channels.size(); ++i) {
        if (channels[i].name == "R") ci[0] = static_cast<int>(i); else if (channels[i].name == "G") ci[1] = static_cast<int>(i); else if (channels[i].name == "B") ci[2] = static_cast<int>(i);
        else if (channels[i].name == "A") ci[3] = static_cast<int>(i); else if (channels[i].name == "Y") yi = static_cast<int>(i);
    }
    std::size_t line_bytes = 0;
    for (const Channel& c : channels) line_bytes += static_cast<std::size_t>(w) * (c.type == 1 ? 2 : 4);
    std::vector<std::uint8_t> words;
    for (const Channel& c : channels) words.push_back(c.type == 1 ? 1 : 2);
    for (std::uint32_t k = 0; k < chunks; ++k) {
        const std::uint64_t off = offsets[k];
        std::int32_t y0;
        std::memcpy(&y0, b.data() + off, 4);
        const std::uint32_t size = le32(b.data() + off + 4);
        const std::uint32_t lines = static_cast<std::uint32_t>(std::min<std::int64_t>(lines_per_chunk, static_cast<std::int64_t>(ymax) - y0 + 1));
        const std::size_t expect = line_bytes * lines;
        std::vector<std::uint8_t> data;
        const std::uint8_t* raw = b.data() + off + 8;
        if (compression == 0 || size == expect) data.assign(raw, raw + size);
        else if (compression == 4) { if (!piz_decode(std::span<const std::uint8_t>(raw, size), words, w, lines, data, error)) return false; }
        else if (compression == 1) { if (!rle_decode(raw, size, data, expect)) { error = "exr: bad rle"; return false; } reconstruct(data); }
        else { if (!zlib_decompress(std::span<const std::uint8_t>(raw, size), data, error, expect)) { error = "exr: " + error; return false; } reconstruct(data); }
        if (data.size() < expect) { error = "exr: chunk too short"; return false; }
        for (std::uint32_t l = 0; l < lines; ++l) {
            const std::int32_t y = y0 + static_cast<std::int32_t>(l);
            const std::uint32_t oy = static_cast<std::uint32_t>(y - ymin);
            const std::uint8_t* line = data.data() + static_cast<std::size_t>(l) * line_bytes;
            std::size_t cofs = 0;
            for (std::size_t c = 0; c < channels.size(); ++c) {
                const std::size_t bytes = channels[c].type == 1 ? 2 : 4;
                int dst = -1;
                for (int t = 0; t < 4; ++t) if (ci[t] == static_cast<int>(c)) dst = t;
                if (dst >= 0 || static_cast<int>(c) == yi) {
                    for (std::uint32_t x = 0; x < w; ++x) {
                        const std::uint8_t* s = line + cofs + static_cast<std::size_t>(x) * bytes;
                        float v;
                        if (channels[c].type == 1) { std::uint16_t hv; std::memcpy(&hv, s, 2); v = half_to_float(hv); }
                        else if (channels[c].type == 2) std::memcpy(&v, s, 4);
                        else { std::uint32_t u; std::memcpy(&u, s, 4); v = static_cast<float>(u); }
                        float* o = px + (static_cast<std::size_t>(oy) * w + x) * 4;
                        if (dst >= 0) o[dst] = v; else { o[0] = o[1] = o[2] = v; }
                    }
                }
                cofs += static_cast<std::size_t>(w) * bytes;
            }
        }
    }
    return true;
}

std::uint16_t half_from_float(float v) noexcept {
    std::uint32_t f;
    std::memcpy(&f, &v, 4);
    const std::uint32_t sign = (f >> 16) & 0x8000u;
    const std::int32_t exp = static_cast<std::int32_t>((f >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = f & 0x7FFFFFu;
    if (((f >> 23) & 0xFFu) == 0xFFu) return static_cast<std::uint16_t>(sign | 0x7C00u | (mant != 0 ? 0x200u : 0u));  // inf, nan
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x800000u;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
        std::uint32_t h = mant >> shift;
        const std::uint32_t rest = mant & ((1u << shift) - 1u), half = 1u << (shift - 1u);
        if (rest > half || (rest == half && (h & 1u) != 0)) ++h;
        return static_cast<std::uint16_t>(sign | h);
    }
    std::uint32_t h = (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13);
    const std::uint32_t rest = mant & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u) != 0)) ++h;  // a carry into the exponent is the correct rounding
    return static_cast<std::uint16_t>(sign | h);
}

std::vector<std::uint8_t> encode_exr(const Image& img) {
    Image f32;
    const Image* src = &img;
    if (img.format != PixelFormat::RGBA32F) { convert(img, PixelFormat::RGBA32F, f32); src = &f32; }
    std::vector<std::uint8_t> out;
    auto u8 = [&](std::uint8_t v) { out.push_back(v); };
    auto i32 = [&](std::int32_t v) { std::uint8_t b[4]; std::memcpy(b, &v, 4); out.insert(out.end(), b, b + 4); };
    auto f32v = [&](float v) { std::uint8_t b[4]; std::memcpy(b, &v, 4); out.insert(out.end(), b, b + 4); };
    auto str = [&](std::string_view s) { out.insert(out.end(), s.begin(), s.end()); out.push_back(0); };
    auto attr = [&](std::string_view name, std::string_view type, std::int32_t size) { str(name); str(type); i32(size); };
    const std::int32_t w = static_cast<std::int32_t>(src->width), h = static_cast<std::int32_t>(src->height);
    i32(20000630);  // magic 76 2f 31 01
    i32(2);         // version 2, single-part scanline
    static const char* const kChannels[4] = {"A", "B", "G", "R"};
    attr("channels", "chlist", 4 * (2 + 16) + 1);
    for (const char* c : kChannels) { str(c); i32(1); u8(0); u8(0); u8(0); u8(0); i32(1); i32(1); }  // HALF, linear 0, sampling 1 1
    u8(0);
    attr("compression", "compression", 1); u8(0);
    attr("dataWindow", "box2i", 16); i32(0); i32(0); i32(w - 1); i32(h - 1);
    attr("displayWindow", "box2i", 16); i32(0); i32(0); i32(w - 1); i32(h - 1);
    attr("lineOrder", "lineOrder", 1); u8(0);
    attr("pixelAspectRatio", "float", 4); f32v(1.0f);
    attr("screenWindowCenter", "v2f", 8); f32v(0.0f); f32v(0.0f);
    attr("screenWindowWidth", "float", 4); f32v(1.0f);
    u8(0);
    const std::size_t table = out.size();
    const std::size_t line_bytes = static_cast<std::size_t>(w) * 4 * 2;
    out.resize(table + static_cast<std::size_t>(h) * 8);
    const auto* px = reinterpret_cast<const float*>(src->pixels.data());
    for (std::int32_t y = 0; y < h; ++y) {
        const std::uint64_t offset = out.size();
        std::memcpy(out.data() + table + static_cast<std::size_t>(y) * 8, &offset, 8);
        i32(y);
        i32(static_cast<std::int32_t>(line_bytes));
        for (const int channel : {3, 2, 1, 0})  // A, B, G, R
            for (std::int32_t x = 0; x < w; ++x) {
                const std::uint16_t hv = half_from_float(px[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(channel)]);
                out.push_back(static_cast<std::uint8_t>(hv & 0xFFu)); out.push_back(static_cast<std::uint8_t>(hv >> 8));
            }
    }
    return out;
}

}  // namespace jage::assets
