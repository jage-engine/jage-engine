#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <system_error>

#include "image_header.hpp"
#include "jage/assets/image.hpp"

namespace jage::assets {

namespace {

struct TgaLayout {
    std::uint8_t cmap_type = 0, cmap_bits = 0, bpp = 0, desc = 0;
    std::uint16_t cmap_start = 0, cmap_len = 0, w = 0, h = 0;
    bool rle = false;
    int base = 0;
    std::size_t pos = 0, cmap_at = 0, cmap_entry = 0, px_bytes = 0, pixels = 0;
};

// The header, colour map and the least bytes the pixels take: what the decoder checks before it sizes the image.
bool tga_layout(std::span<const std::uint8_t> b, TgaLayout& t, std::string& error) {
    if (b.size() < 18) { error = "tga: too short"; return false; }
    const std::uint8_t id_len = b[0];
    t.cmap_type = b[1];
    const std::uint8_t type = b[2];
    t.cmap_start = static_cast<std::uint16_t>(b[3] | b[4] << 8);
    t.cmap_len = static_cast<std::uint16_t>(b[5] | b[6] << 8);
    t.cmap_bits = b[7];
    t.w = static_cast<std::uint16_t>(b[12] | b[13] << 8);
    t.h = static_cast<std::uint16_t>(b[14] | b[15] << 8);
    t.bpp = b[16];
    t.desc = b[17];
    t.rle = type == 9 || type == 10 || type == 11;
    t.base = t.rle ? type - 8 : type;
    const std::uint8_t bpp = t.bpp;
    if (t.base < 1 || t.base > 3 || t.w == 0 || t.h == 0) { error = "tga: unsupported type"; return false; }
    if (!(bpp == 8 || bpp == 15 || bpp == 16 || bpp == 24 || bpp == 32)) { error = "tga: unsupported depth"; return false; }
    if ((t.base == 2 && bpp == 8) || (t.base != 2 && bpp != 8 && bpp != 16)) { error = "tga: " + std::to_string(bpp) + " bits per pixel in image type " + std::to_string(type); return false; }
    if (t.w > 16384 || t.h > 16384) { error = "tga: larger than 16384"; return false; }
    t.pos = 18 + std::size_t{id_len};
    t.cmap_entry = (t.cmap_bits + 7u) / 8u;
    if (t.cmap_type == 1 && t.base == 1 && !(t.cmap_bits == 15 || t.cmap_bits == 16 || t.cmap_bits == 24 || t.cmap_bits == 32)) { error = "tga: colour map entries of " + std::to_string(t.cmap_bits) + " bits"; return false; }
    if (t.cmap_type == 1) { t.cmap_at = t.pos; t.pos += static_cast<std::size_t>(t.cmap_len) * t.cmap_entry; }
    if (t.pos > b.size()) { error = "tga: truncated"; return false; }
    t.px_bytes = (bpp + 7u) / 8u;
    // raw pixels take px_bytes each, an RLE packet at least 1 + px_bytes for up to 128
    t.pixels = static_cast<std::size_t>(t.w) * t.h;
    const std::size_t least = t.rle ? (t.pixels + 127) / 128 * (1 + t.px_bytes) : t.pixels * t.px_bytes;
    if (b.size() - t.pos < least) { error = "tga: truncated"; return false; }
    return true;
}

}  // namespace

bool tga_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    TgaLayout t;
    std::string error;
    if (!tga_layout(b, t, error)) return false;
    out.width = t.w;
    out.height = t.h;
    out.format = PixelFormat::RGBA8;
    return true;
}

bool decode_tga(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    TgaLayout t;
    if (!tga_layout(b, t, error)) return false;
    const std::uint16_t cmap_start = t.cmap_start, cmap_len = t.cmap_len, w = t.w, h = t.h;
    const bool rle = t.rle;
    const int base = t.base;
    std::size_t pos = t.pos;
    const std::uint8_t* cmap = t.cmap_type == 1 ? b.data() + t.cmap_at : nullptr;
    const std::size_t cmap_entry = t.cmap_entry, px_bytes = t.px_bytes, pixels = t.pixels;
    const bool top_down = (t.desc & 0x20) != 0;
    out.width = w; out.height = h; out.format = PixelFormat::RGBA8; out.srgb = true;
    out.pixels.assign(pixels * 4, 255);
    auto decode_px = [&](const std::uint8_t* p, std::uint8_t* dst) {
        if (base == 1) {
            std::uint32_t idx = p[0];
            if (px_bytes == 2) idx |= static_cast<std::uint32_t>(p[1]) << 8;
            if (idx < cmap_start) idx = 0; else idx -= cmap_start;
            const std::uint8_t* e = cmap != nullptr && idx < cmap_len ? cmap + idx * cmap_entry : nullptr;
            if (e == nullptr) { dst[0] = dst[1] = dst[2] = 0; dst[3] = 255; return; }
            if (cmap_entry >= 3) { dst[0] = e[2]; dst[1] = e[1]; dst[2] = e[0]; dst[3] = cmap_entry == 4 ? e[3] : 255; }
            else { const std::uint16_t v = static_cast<std::uint16_t>(e[0] | e[1] << 8); dst[0] = static_cast<std::uint8_t>(((v >> 10) & 31) * 255 / 31); dst[1] = static_cast<std::uint8_t>(((v >> 5) & 31) * 255 / 31); dst[2] = static_cast<std::uint8_t>((v & 31) * 255 / 31); dst[3] = 255; }
        } else if (base == 3) { dst[0] = dst[1] = dst[2] = p[0]; dst[3] = px_bytes == 2 ? p[1] : 255; }
        else if (px_bytes == 2) { const std::uint16_t v = static_cast<std::uint16_t>(p[0] | p[1] << 8); dst[0] = static_cast<std::uint8_t>(((v >> 10) & 31) * 255 / 31); dst[1] = static_cast<std::uint8_t>(((v >> 5) & 31) * 255 / 31); dst[2] = static_cast<std::uint8_t>((v & 31) * 255 / 31); dst[3] = 255; }
        else { dst[0] = p[2]; dst[1] = p[1]; dst[2] = p[0]; dst[3] = px_bytes == 4 ? p[3] : 255; }
    };
    const std::size_t total = pixels;
    std::size_t i = 0;
    std::uint8_t px[4];
    while (i < total) {
        std::size_t run = 1;
        bool repeat = false;
        if (rle) {
            if (pos >= b.size()) { error = "tga: truncated"; return false; }
            const std::uint8_t hdr = b[pos++];
            run = static_cast<std::size_t>(hdr & 0x7F) + 1;
            repeat = (hdr & 0x80) != 0;
        }
        for (std::size_t k = 0; k < run && i < total; ++k) {
            if (!repeat || k == 0) {
                if (pos + px_bytes > b.size()) { error = "tga: truncated"; return false; }
                decode_px(b.data() + pos, px);
                pos += px_bytes;
            }
            const std::size_t y = i / w, x = i % w;
            const std::size_t oy = top_down ? y : h - 1 - y;
            std::memcpy(out.pixels.data() + (oy * w + x) * 4, px, 4);
            ++i;
        }
    }
    return true;
}

std::vector<std::uint8_t> encode_tga(const Image& img) {
    Image rgba8;
    const Image* src = &img;
    if (img.format != PixelFormat::RGBA8) { convert(img, PixelFormat::RGBA8, rgba8); src = &rgba8; }
    std::vector<std::uint8_t> out(18, 0);
    out[2] = 2;
    out[12] = static_cast<std::uint8_t>(src->width); out[13] = static_cast<std::uint8_t>(src->width >> 8);
    out[14] = static_cast<std::uint8_t>(src->height); out[15] = static_cast<std::uint8_t>(src->height >> 8);
    out[16] = 32; out[17] = 0x28;  // top-down, 8 alpha bits
    for (std::size_t i = 0; i < static_cast<std::size_t>(src->width) * src->height; ++i) {
        const std::uint8_t* p = src->pixels.data() + i * 4;
        out.push_back(p[2]); out.push_back(p[1]); out.push_back(p[0]); out.push_back(p[3]);
    }
    return out;
}

namespace {

// The resolution line and the least bytes its scanlines take; `pos` is left at the first scanline.
bool hdr_layout(std::span<const std::uint8_t> b, int& w, int& h, std::size_t& pos, std::string& error) {
    const std::string_view text(reinterpret_cast<const char*>(b.data()), b.size());
    if (text.substr(0, 10) != "#?RADIANCE" && text.substr(0, 6) != "#?RGBE") { error = "hdr: bad signature"; return false; }
    pos = text.find("\n\n");
    if (pos == std::string_view::npos) { error = "hdr: no header end"; return false; }
    pos += 2;
    const std::size_t eol = text.find('\n', pos);
    if (eol == std::string_view::npos) { error = "hdr: no resolution"; return false; }
    // "-Y <height> +X <width>": the only orientation read
    std::string_view line = text.substr(pos, eol - pos);
    auto side = [&](std::string_view axis, std::int64_t& v) {
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        if (line.substr(0, axis.size()) != axis) return false;
        line.remove_prefix(axis.size());
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        const auto r = std::from_chars(line.data(), line.data() + line.size(), v);
        if (r.ec == std::errc::result_out_of_range) v = INT64_MAX;
        else if (r.ec != std::errc{}) return false;
        line.remove_prefix(static_cast<std::size_t>(r.ptr - line.data()));
        return v > 0;
    };
    std::int64_t tall = 0, wide = 0;
    if (!side("-Y", tall) || !side("+X", wide) || line.find_first_not_of(" \r") != std::string_view::npos) { error = "hdr: unsupported orientation"; return false; }
    if (wide > 16384 || tall > 16384) { error = "hdr: larger than 16384"; return false; }
    w = static_cast<int>(wide);
    h = static_cast<int>(tall);
    pos = eol + 1;
    // a flat scanline holds 4 bytes a pixel, an RLE one at least 4 plus 2 per channel and 127 pixels
    const std::size_t flat = static_cast<std::size_t>(w) * 4, packed = w >= 8 ? 4 + 8 * ((static_cast<std::size_t>(w) + 126) / 127) : flat;
    if ((b.size() - pos) / std::min(flat, packed) < static_cast<std::size_t>(h)) { error = "hdr: truncated"; return false; }
    return true;
}

}  // namespace

bool hdr_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    int w = 0, h = 0;
    std::size_t pos = 0;
    std::string error;
    if (!hdr_layout(b, w, h, pos, error)) return false;
    out.width = static_cast<std::uint32_t>(w);
    out.height = static_cast<std::uint32_t>(h);
    out.format = PixelFormat::RGBA32F;
    return true;
}

bool decode_hdr(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    int w = 0, h = 0;
    std::size_t pos = 0;
    if (!hdr_layout(b, w, h, pos, error)) return false;
    out.width = static_cast<std::uint32_t>(w); out.height = static_cast<std::uint32_t>(h);
    out.format = PixelFormat::RGBA32F; out.srgb = false;
    out.pixels.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 16, 0);
    auto* px = reinterpret_cast<float*>(out.pixels.data());
    std::vector<std::uint8_t> scan(static_cast<std::size_t>(w) * 4);
    for (int y = 0; y < h; ++y) {
        if (pos + 4 > b.size()) { error = "hdr: truncated"; return false; }
        const bool new_rle = w >= 8 && w < 32768 && b[pos] == 2 && b[pos + 1] == 2 && (b[pos + 2] & 0x80) == 0;
        if (new_rle) {
            if ((b[pos + 2] << 8 | b[pos + 3]) != w) { error = "hdr: scanline width mismatch"; return false; }
            pos += 4;
            for (int c = 0; c < 4; ++c) {
                int x = 0;
                while (x < w) {
                    if (pos >= b.size()) { error = "hdr: truncated"; return false; }
                    int count = b[pos++];
                    if (count > 128) {
                        count -= 128;
                        if (pos >= b.size() || x + count > w) { error = "hdr: bad run"; return false; }
                        const std::uint8_t v = b[pos++];
                        for (int k = 0; k < count; ++k) scan[static_cast<std::size_t>(x++) * 4 + static_cast<std::size_t>(c)] = v;
                    } else {
                        if (count == 0 || pos + static_cast<std::size_t>(count) > b.size() || x + count > w) { error = "hdr: bad run"; return false; }
                        for (int k = 0; k < count; ++k) scan[static_cast<std::size_t>(x++) * 4 + static_cast<std::size_t>(c)] = b[pos++];
                    }
                }
            }
        } else {
            for (int x = 0; x < w; ++x) {
                if (pos + 4 > b.size()) { error = "hdr: truncated"; return false; }
                std::memcpy(scan.data() + static_cast<std::size_t>(x) * 4, b.data() + pos, 4);
                pos += 4;
            }
        }
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* e = scan.data() + static_cast<std::size_t>(x) * 4;
            float* d = px + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4;
            if (e[3] == 0) { d[0] = d[1] = d[2] = 0; }
            else { const float f = std::ldexp(1.0f, static_cast<int>(e[3]) - (128 + 8)); d[0] = static_cast<float>(e[0]) * f; d[1] = static_cast<float>(e[1]) * f; d[2] = static_cast<float>(e[2]) * f; }
            d[3] = 1.0f;
        }
    }
    return true;
}

std::vector<std::uint8_t> encode_hdr(const Image& img) {
    Image f32;
    const Image* src = &img;
    if (img.format != PixelFormat::RGBA32F) { convert(img, PixelFormat::RGBA32F, f32); src = &f32; }
    std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(src->height) + " +X " + std::to_string(src->width) + "\n";
    std::vector<std::uint8_t> out(header.begin(), header.end());
    const auto* px = reinterpret_cast<const float*>(src->pixels.data());
    for (std::size_t i = 0; i < static_cast<std::size_t>(src->width) * src->height; ++i) {
        const float r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
        const float m = std::max(r, std::max(g, b));
        if (m < 1e-32f) { out.insert(out.end(), {0, 0, 0, 0}); continue; }
        int e = 0;
        const float s = std::frexp(m, &e) * 256.0f / m;
        out.push_back(static_cast<std::uint8_t>(r * s)); out.push_back(static_cast<std::uint8_t>(g * s)); out.push_back(static_cast<std::uint8_t>(b * s)); out.push_back(static_cast<std::uint8_t>(e + 128));
    }
    return out;
}

}  // namespace jage::assets
