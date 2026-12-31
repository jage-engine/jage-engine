#include <cstdlib>
#include <cstring>
#include <string>

#include "image_header.hpp"
#include "jage/assets/image.hpp"

namespace jage::assets {
namespace {

std::uint32_t be32(const std::uint8_t* p) { return static_cast<std::uint32_t>(p[0]) << 24 | static_cast<std::uint32_t>(p[1]) << 16 | static_cast<std::uint32_t>(p[2]) << 8 | p[3]; }
void put32(std::vector<std::uint8_t>& o, std::uint32_t v) { o.push_back(static_cast<std::uint8_t>(v >> 24)); o.push_back(static_cast<std::uint8_t>(v >> 16)); o.push_back(static_cast<std::uint8_t>(v >> 8)); o.push_back(static_cast<std::uint8_t>(v)); }

int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

// Unfilters one pass of `h` rows of `row_bytes` with `bpp` bytes per pixel from `src` into `dst`.
bool unfilter(const std::uint8_t* src, std::uint8_t* dst, std::size_t rows, std::size_t row_bytes, std::size_t bpp) {
    std::vector<std::uint8_t> zero(row_bytes, 0);
    const std::uint8_t* prev = zero.data();
    for (std::size_t y = 0; y < rows; ++y) {
        const std::uint8_t type = src[y * (row_bytes + 1)];
        const std::uint8_t* line = src + y * (row_bytes + 1) + 1;
        std::uint8_t* out = dst + y * row_bytes;
        for (std::size_t x = 0; x < row_bytes; ++x) {
            const int a = x >= bpp ? out[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
            int v = line[x];
            switch (type) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += paeth(a, b, c); break;
                default: return false;
            }
            out[x] = static_cast<std::uint8_t>(v);
        }
        prev = out;
    }
    return true;
}

// The IHDR fields the decoder reads; `channels` from the colour type.
bool check_ihdr(bool have_ihdr, std::uint32_t w, std::uint32_t h, int depth, int ctype, int interlace, int& channels, std::string& error) {
    if (!have_ihdr || w == 0 || h == 0) { error = "png: missing IHDR"; return false; }
    if (w > 16384 || h > 16384) { error = "png: larger than 16384"; return false; }
    switch (ctype) { case 0: channels = 1; break; case 2: channels = 3; break; case 3: channels = 1; break; case 4: channels = 2; break; case 6: channels = 4; break; default: error = "png: bad colour type"; return false; }
    if (!(depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16) || (ctype != 0 && ctype != 3 && depth < 8) || (ctype == 3 && depth == 16)) { error = "png: bad bit depth"; return false; }
    if (interlace > 1) { error = "png: bad interlace method"; return false; }
    return true;
}

std::uint8_t png_channels(int type, std::size_t transparency_bytes) {
    return (type == 0 && transparency_bytes < 2) ? 1 : (type == 2 && transparency_bytes < 6) ? 3 : 4;
}

}  // namespace

bool png_header(std::span<const std::uint8_t> bytes, ImageHeader& out) {
    static constexpr std::uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), sig, 8) != 0) return false;
    std::size_t pos = 8;
    std::uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    bool have_ihdr = false;
    std::size_t transparency_bytes = 0;
    // every chunk header up to IEND, as the decoder walks them: the last IHDR is the one it reads
    while (pos + 8 <= bytes.size()) {
        const std::uint32_t len = be32(bytes.data() + pos);
        if (pos + 12 + len > bytes.size()) return false;
        const std::uint8_t* data = bytes.data() + pos + 8;
        if (std::memcmp(bytes.data() + pos + 4, "IHDR", 4) == 0) {
            if (len != 13) return false;
            w = be32(data); h = be32(data + 4); depth = data[8]; ctype = data[9]; interlace = data[12];
            have_ihdr = true;
        } else if (std::memcmp(bytes.data() + pos + 4, "tRNS", 4) == 0) transparency_bytes = len;
        else if (std::memcmp(bytes.data() + pos + 4, "IEND", 4) == 0) break;
        pos += 12 + len;
    }
    int channels = 0;
    std::string error;
    if (!check_ihdr(have_ihdr, w, h, depth, ctype, interlace, channels, error)) return false;
    out.width = w;
    out.height = h;
    out.channels = png_channels(ctype, transparency_bytes);
    out.format = depth == 16 ? PixelFormat::RGBA16 : PixelFormat::RGBA8;
    return true;
}

bool decode_png(std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    static constexpr std::uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), sig, 8) != 0) { error = "png: bad signature"; return false; }
    std::size_t pos = 8;
    std::uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    std::vector<std::uint8_t> idat, palette, trns;
    bool have_ihdr = false;
    while (pos + 8 <= bytes.size()) {
        const std::uint32_t len = be32(bytes.data() + pos);
        const char* type = reinterpret_cast<const char*>(bytes.data() + pos + 4);
        if (pos + 12 + len > bytes.size()) { error = "png: truncated chunk"; return false; }
        const std::uint8_t* data = bytes.data() + pos + 8;
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len != 13) { error = "png: bad IHDR"; return false; }
            w = be32(data); h = be32(data + 4); depth = data[8]; ctype = data[9]; interlace = data[12];
            have_ihdr = true;
        } else if (std::memcmp(type, "PLTE", 4) == 0) palette.assign(data, data + len);
        else if (std::memcmp(type, "tRNS", 4) == 0) trns.assign(data, data + len);
        else if (std::memcmp(type, "IDAT", 4) == 0) idat.insert(idat.end(), data, data + len);
        else if (std::memcmp(type, "IEND", 4) == 0) break;
        pos += 12 + len;
    }
    int channels = 0;
    if (!check_ihdr(have_ihdr, w, h, depth, ctype, interlace, channels, error)) return false;
    static constexpr int sx[7] = {0, 4, 0, 2, 0, 1, 0}, sy[7] = {0, 0, 4, 0, 2, 0, 1}, dx[7] = {8, 8, 4, 4, 2, 2, 1}, dy[7] = {8, 8, 8, 4, 4, 2, 2};
    auto pass_size = [&](int pass, std::uint32_t& pw, std::uint32_t& ph) {
        pw = interlace == 0 ? w : (w + static_cast<std::uint32_t>(dx[pass] - sx[pass] - 1)) / static_cast<std::uint32_t>(dx[pass]);
        ph = interlace == 0 ? h : (h + static_cast<std::uint32_t>(dy[pass] - sy[pass] - 1)) / static_cast<std::uint32_t>(dy[pass]);
        return (static_cast<std::size_t>(pw) * static_cast<std::size_t>(channels) * static_cast<std::size_t>(depth) + 7) / 8;
    };
    std::size_t needed = 0;
    for (int pass = 0; pass < (interlace == 0 ? 1 : 7); ++pass) {
        std::uint32_t pw = 0, ph = 0;
        const std::size_t row_bytes = pass_size(pass, pw, ph);
        if (pw != 0 && ph != 0) needed += (row_bytes + 1) * ph;
    }
    // what the header implies, with room for the padding some writers leave behind the rows
    std::vector<std::uint8_t> raw;
    if (!zlib_decompress(idat, raw, error, needed + 65536)) return false;
    if (raw.size() < needed) { error = interlace == 0 ? "png: image data too short" : "png: interlaced data too short"; return false; }
    const std::size_t bpp = std::max<std::size_t>(1, static_cast<std::size_t>(channels * depth) / 8);
    out.width = w; out.height = h;
    out.format = depth == 16 ? PixelFormat::RGBA16 : PixelFormat::RGBA8;
    out.srgb = true;
    out.channels = png_channels(ctype, trns.size());
    out.pixels.assign(static_cast<std::size_t>(w) * h * out.bytes_per_pixel(), 0);
    // sample fetch from an unfiltered scanline at pixel x
    auto emit = [&](const std::uint8_t* line, std::uint32_t x, std::uint32_t ox, std::uint32_t oy) {
        std::uint32_t c[4] = {0, 0, 0, depth == 16 ? 65535u : 255u};
        if (depth < 8) {
            const std::uint32_t bit = x * static_cast<std::uint32_t>(depth);
            std::uint32_t v = (line[bit / 8] >> (8 - static_cast<std::uint32_t>(depth) - (bit % 8))) & ((1u << depth) - 1u);
            if (ctype == 3) {
                if (v * 3 + 2 < palette.size()) { c[0] = palette[v * 3]; c[1] = palette[v * 3 + 1]; c[2] = palette[v * 3 + 2]; }
                if (v < trns.size()) c[3] = trns[v];
            } else {
                if (trns.size() >= 2 && v == (static_cast<std::uint32_t>(trns[0]) << 8 | trns[1])) c[3] = 0;  // the key is the raw sample
                v = v * 255u / ((1u << depth) - 1u); c[0] = c[1] = c[2] = v;
            }
        } else if (depth == 8) {
            const std::uint8_t* p = line + static_cast<std::size_t>(x) * static_cast<std::size_t>(channels);
            switch (ctype) {
                case 0: c[0] = c[1] = c[2] = p[0]; if (trns.size() >= 2 && p[0] == trns[1]) c[3] = 0; break;
                case 2: c[0] = p[0]; c[1] = p[1]; c[2] = p[2]; if (trns.size() >= 6 && p[0] == trns[1] && p[1] == trns[3] && p[2] == trns[5]) c[3] = 0; break;
                case 3: { const std::uint32_t v = p[0]; if (v * 3 + 2 < palette.size()) { c[0] = palette[v * 3]; c[1] = palette[v * 3 + 1]; c[2] = palette[v * 3 + 2]; } if (v < trns.size()) c[3] = trns[v]; break; }
                case 4: c[0] = c[1] = c[2] = p[0]; c[3] = p[1]; break;
                case 6: c[0] = p[0]; c[1] = p[1]; c[2] = p[2]; c[3] = p[3]; break;
                default: break;
            }
        } else {
            const std::uint8_t* p = line + static_cast<std::size_t>(x) * static_cast<std::size_t>(channels) * 2;
            auto s = [&](int i) { return static_cast<std::uint32_t>(p[i * 2]) << 8 | p[i * 2 + 1]; };
            auto key = [&](int i) { return static_cast<std::uint32_t>(trns[static_cast<std::size_t>(i) * 2]) << 8 | trns[static_cast<std::size_t>(i) * 2 + 1]; };
            switch (ctype) {
                case 0: c[0] = c[1] = c[2] = s(0); if (trns.size() >= 2 && s(0) == key(0)) c[3] = 0; break;
                case 2: c[0] = s(0); c[1] = s(1); c[2] = s(2); if (trns.size() >= 6 && s(0) == key(0) && s(1) == key(1) && s(2) == key(2)) c[3] = 0; break;
                case 4: c[0] = c[1] = c[2] = s(0); c[3] = s(1); break;
                case 6: c[0] = s(0); c[1] = s(1); c[2] = s(2); c[3] = s(3); break;
                default: break;
            }
        }
        if (depth == 16) {
            auto* dst = reinterpret_cast<std::uint16_t*>(out.pixels.data()) + (static_cast<std::size_t>(oy) * w + ox) * 4;
            for (int i = 0; i < 4; ++i) dst[i] = static_cast<std::uint16_t>(c[i]);
        } else {
            std::uint8_t* dst = out.pixels.data() + (static_cast<std::size_t>(oy) * w + ox) * 4;
            for (int i = 0; i < 4; ++i) dst[i] = static_cast<std::uint8_t>(c[i]);
        }
    };
    if (interlace == 0) {
        const std::size_t row_bytes = (static_cast<std::size_t>(w) * static_cast<std::size_t>(channels) * static_cast<std::size_t>(depth) + 7) / 8;
        std::vector<std::uint8_t> lines(row_bytes * h);
        if (!unfilter(raw.data(), lines.data(), h, row_bytes, bpp)) { error = "png: bad filter"; return false; }
        for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) emit(lines.data() + y * row_bytes, x, x, y);
    } else {
        std::size_t off = 0;
        for (int pass = 0; pass < 7; ++pass) {
            std::uint32_t pw = 0, ph = 0;
            const std::size_t row_bytes = pass_size(pass, pw, ph);
            if (pw == 0 || ph == 0) continue;
            std::vector<std::uint8_t> lines(row_bytes * ph);
            if (!unfilter(raw.data() + off, lines.data(), ph, row_bytes, bpp)) { error = "png: bad filter"; return false; }
            for (std::uint32_t y = 0; y < ph; ++y) for (std::uint32_t x = 0; x < pw; ++x) emit(lines.data() + y * row_bytes, x, static_cast<std::uint32_t>(sx[pass]) + x * static_cast<std::uint32_t>(dx[pass]), static_cast<std::uint32_t>(sy[pass]) + y * static_cast<std::uint32_t>(dy[pass]));
            off += (row_bytes + 1) * ph;
        }
    }
    return true;
}

namespace {
Image png_source(const Image& img) {
    Image rgba8;
    convert(img, PixelFormat::RGBA8, rgba8);
    return rgba8;
}
}  // namespace

std::vector<std::uint8_t> png_rows(const Image& img) {
    if (img.format != PixelFormat::RGBA8 && img.format != PixelFormat::RGBA16) return png_rows(png_source(img));
    const Image* src = &img;
    const bool sixteen = src->format == PixelFormat::RGBA16;
    const bool gray16 = sixteen && src->channels == 1;
    const std::size_t bpp = gray16 ? 2 : sixteen ? 8 : 4;
    const std::size_t row = static_cast<std::size_t>(src->width) * bpp;
    // each row as its samples (16-bit big-endian), then filtered None, Sub or Up, whichever sums the fewest signed bytes
    std::vector<std::uint8_t> raw, line(row), up(row, 0), cand[3];
    raw.reserve((row + 1) * src->height);
    for (std::uint32_t y = 0; y < src->height; ++y) {
        const std::uint8_t* in = src->pixels.data() + static_cast<std::size_t>(y) * src->width * (sixteen ? 8 : 4);
        if (gray16) { for (std::uint32_t x = 0; x < src->width; ++x) { line[x * 2] = in[x * 8 + 1]; line[x * 2 + 1] = in[x * 8]; } }
        else if (sixteen) { for (std::size_t i = 0; i < row; i += 2) { line[i] = in[i + 1]; line[i + 1] = in[i]; } }
        else std::memcpy(line.data(), in, row);
        for (std::vector<std::uint8_t>& c : cand) c.assign(row, 0);
        for (std::size_t x = 0; x < row; ++x) {
            cand[0][x] = line[x];
            cand[1][x] = static_cast<std::uint8_t>(line[x] - (x >= bpp ? line[x - bpp] : 0));
            cand[2][x] = static_cast<std::uint8_t>(line[x] - (y > 0 ? up[x] : 0));
        }
        int best = 0;
        std::uint64_t best_cost = ~0ull;
        for (int f = 0; f < 3; ++f) {
            std::uint64_t cost = 0;
            for (const std::uint8_t b : cand[f]) cost += b < 128 ? b : 256u - b;
            if (cost < best_cost) { best_cost = cost; best = f; }
        }
        raw.push_back(static_cast<std::uint8_t>(best));
        raw.insert(raw.end(), cand[best].begin(), cand[best].end());
        up.swap(line);
    }
    return raw;
}

std::vector<std::uint8_t> encode_png(const Image& img) {
    if (img.format != PixelFormat::RGBA8 && img.format != PixelFormat::RGBA16) return encode_png(png_source(img));
    const Image* src = &img;
    const bool sixteen = src->format == PixelFormat::RGBA16;
    const std::vector<std::uint8_t> z = zlib_deflate(png_rows(img));
    std::vector<std::uint8_t> out = {137, 80, 78, 71, 13, 10, 26, 10};
    auto chunk = [&](const char* type, std::span<const std::uint8_t> data) {
        put32(out, static_cast<std::uint32_t>(data.size()));
        std::vector<std::uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        out.insert(out.end(), body.begin(), body.end());
        put32(out, crc32(body));
    };
    std::uint8_t ihdr[13] = {};
    ihdr[0] = static_cast<std::uint8_t>(src->width >> 24); ihdr[1] = static_cast<std::uint8_t>(src->width >> 16); ihdr[2] = static_cast<std::uint8_t>(src->width >> 8); ihdr[3] = static_cast<std::uint8_t>(src->width);
    ihdr[4] = static_cast<std::uint8_t>(src->height >> 24); ihdr[5] = static_cast<std::uint8_t>(src->height >> 16); ihdr[6] = static_cast<std::uint8_t>(src->height >> 8); ihdr[7] = static_cast<std::uint8_t>(src->height);
    ihdr[8] = sixteen ? 16 : 8; ihdr[9] = (sixteen && src->channels == 1) ? 0 : 6;
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    return out;
}

}  // namespace jage::assets
