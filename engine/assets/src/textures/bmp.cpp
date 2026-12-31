// BMP reader (manual 10): the core, info, V2, V3, V4 and V5 headers, 1 to 32 bits, RLE4, RLE8 and bit fields.
#include <algorithm>
#include <bit>
#include <cstring>
#include <string>
#include <vector>

#include "image_header.hpp"
#include "jage/assets/image.hpp"

namespace jage::assets {
namespace {

std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) { return static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24; }
std::uint16_t le16(std::span<const std::uint8_t> b, std::size_t at) { return static_cast<std::uint16_t>(b[at] | b[at + 1] << 8); }

// A channel of a bit-field pixel scaled to 8 bits: x * 255 / max truncated below 8 bits (5-5-5 and 5-6-5),
// the top 8 bits from 8 bits on; a zero mask reads 0
std::uint8_t field(std::uint32_t v, std::uint32_t mask) {
    if (mask == 0) return 0;
    const int shift = std::countr_zero(mask), width = std::popcount(mask);
    const std::uint32_t x = (v & mask) >> shift;
    if (width >= 8) return static_cast<std::uint8_t>(x >> (width - 8));
    return static_cast<std::uint8_t>(x * 255u / ((1u << width) - 1));
}
// one run of set bits, or none
bool contiguous(std::uint32_t mask) { return mask == 0 || std::has_single_bit((mask >> std::countr_zero(mask)) + 1u) || mask >> std::countr_zero(mask) == 0xFFFFFFFFu; }

struct BmpLayout {
    std::uint32_t data_at = 0, header = 0, bpp = 0, compression = 0, width = 0, height = 0;
    bool top_down = false, alpha_mask = false, rle = false;
    std::uint32_t masks[4] = {0, 0, 0, 0};
    std::size_t entry = 0, entries = 0, tables = 0, stride = 0;
};

// The headers, bit-field masks, palette place and the bytes the rows take: what the decoder checks before it sizes the image.
bool bmp_layout(std::span<const std::uint8_t> b, BmpLayout& l, std::string& error) {
    if (b.size() < 26 || b[0] != 'B' || b[1] != 'M') { error = "bmp: no BM signature"; return false; }
    const std::uint32_t data_at = le32(b, 10), header = le32(b, 14);
    l.data_at = data_at;
    l.header = header;
    if (header != 12 && header != 40 && header != 52 && header != 56 && header != 108 && header != 124) { error = "bmp: header of " + std::to_string(header) + " bytes is not read"; return false; }
    if (b.size() < 14 + std::size_t{header}) { error = "bmp: truncated header"; return false; }
    std::int64_t w = 0, h = 0;
    std::uint32_t bpp = 0, compression = 0, colours = 0;
    if (header == 12) { w = le16(b, 18); h = le16(b, 20); bpp = le16(b, 24); }
    else {
        w = static_cast<std::int32_t>(le32(b, 18));
        h = static_cast<std::int32_t>(le32(b, 22));
        bpp = le16(b, 28);
        compression = le32(b, 30);
        colours = le32(b, 46);
    }
    const bool top_down = h < 0;
    if (top_down) h = -h;
    if (w <= 0 || h <= 0) { error = "bmp: no image size"; return false; }
    if (w > 16384 || h > 16384) { error = "bmp: larger than 16384"; return false; }
    if (compression == 4 || compression == 5) { error = std::string("bmp: ") + (compression == 4 ? "JPEG" : "PNG") + " inside a BMP is not read"; return false; }
    if (compression > 6 || (compression == 1 && bpp != 8) || (compression == 2 && bpp != 4)) { error = "bmp: compression " + std::to_string(compression) + " at " + std::to_string(bpp) + " bits is not read"; return false; }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) { error = "bmp: " + std::to_string(bpp) + " bits per pixel are not read"; return false; }
    if (top_down && (compression == 1 || compression == 2)) { error = "bmp: a top-down RLE bitmap is not valid"; return false; }
    // bit-field masks follow a 40-byte header or sit in the larger ones; 16 bits default to 5-5-5 and 32 to 8-8-8 without alpha
    std::uint32_t* masks = l.masks;
    if (compression == 3 || compression == 6) {
        const std::size_t n = compression == 6 || header >= 56 ? 4 : 3;
        if (b.size() < 54 + n * 4) { error = "bmp: truncated bit-field masks"; return false; }
        for (std::size_t i = 0; i < n; ++i) masks[i] = le32(b, 54 + i * 4);
        l.alpha_mask = n == 4 && masks[3] != 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (!contiguous(masks[i])) { error = "bmp: bit-field mask " + std::to_string(masks[i]) + " is not one run of bits"; return false; }
            for (std::size_t j = i + 1; j < n; ++j) if ((masks[i] & masks[j]) != 0) { error = "bmp: bit-field masks " + std::to_string(masks[i]) + " and " + std::to_string(masks[j]) + " overlap"; return false; }
        }
    } else if (bpp == 16) { masks[0] = 0x7C00; masks[1] = 0x03E0; masks[2] = 0x001F; }
    else if (bpp == 32) { masks[0] = 0xFF0000; masks[1] = 0xFF00; masks[2] = 0xFF; }
    // the palette: four bytes per entry (blue, green, red, unused), three after the core header
    l.entry = header == 12 ? 3 : 4;
    l.entries = bpp > 8 ? 0 : colours != 0 ? std::min<std::size_t>(colours, std::size_t{1} << bpp) : std::size_t{1} << bpp;
    l.tables = 14 + std::size_t{header} + (compression == 3 && header == 40 ? 12 : compression == 6 && header == 40 ? 16 : 0);
    if (data_at < l.tables + l.entries * l.entry) { error = "bmp: the pixel data offset " + std::to_string(data_at) + " lies inside the header or the palette"; return false; }
    if (bpp <= 8 && l.tables + l.entry > b.size()) { error = "bmp: a palette image without a palette"; return false; }
    if (data_at >= b.size()) { error = "bmp: the pixel data lies outside the file"; return false; }
    l.width = static_cast<std::uint32_t>(w);
    l.height = static_cast<std::uint32_t>(h);
    l.bpp = bpp;
    l.compression = compression;
    l.top_down = top_down;
    l.rle = compression == 1 || compression == 2;
    l.stride = (std::size_t{l.width} * bpp + 31) / 32 * 4;
    const std::size_t data = b.size() - data_at;
    if (!l.rle && data < l.stride * (l.height - 1) + (std::size_t{l.width} * bpp + 7) / 8) { error = "bmp: truncated pixel data"; return false; }
    return true;
}

}  // namespace

bool bmp_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    BmpLayout l;
    std::string error;
    if (!bmp_layout(b, l, error)) return false;
    out.width = l.width;
    out.height = l.height;
    out.format = PixelFormat::RGBA8;
    return true;
}

bool decode_bmp(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    BmpLayout l;
    if (!bmp_layout(b, l, error)) return false;
    const std::uint32_t bpp = l.bpp, compression = l.compression, width = l.width, height = l.height;
    const bool top_down = l.top_down, alpha_mask = l.alpha_mask, rle = l.rle;
    const std::uint32_t* masks = l.masks;
    const std::size_t stride = l.stride;
    std::vector<std::uint8_t> palette;
    if (bpp <= 8) {
        std::size_t at = l.tables;
        for (std::size_t i = 0; i < l.entries && at + l.entry <= b.size(); ++i, at += l.entry) { palette.push_back(b[at + 2]); palette.push_back(b[at + 1]); palette.push_back(b[at]); }
    }
    const std::span<const std::uint8_t> data = b.subspan(l.data_at);
    // RLE: a few bytes may stand for the whole image (the rest transparent black), so its buffer is sized by the 16384 limit alone
    out.width = width;
    out.height = height;
    out.format = PixelFormat::RGBA8;
    out.srgb = true;
    out.pixels.assign(std::size_t{width} * height * 4, 0);
    auto put_index = [&](std::uint32_t x, std::uint32_t row, std::uint32_t index) {
        const std::uint32_t y = top_down ? row : height - 1 - row;
        std::uint8_t* p = out.pixels.data() + (std::size_t{y} * width + x) * 4;
        const std::size_t k = index * 3 < palette.size() ? index * 3 : 0;
        p[0] = palette[k]; p[1] = palette[k + 1]; p[2] = palette[k + 2]; p[3] = 255;
    };
    if (rle) {
        // runs and absolute groups; pixels a delta or an early end of line skips stay transparent black
        std::size_t i = 0;
        std::uint32_t x = 0, row = 0;
        const bool four = compression == 2;
        while (i + 1 < data.size() && row < height) {
            const std::uint8_t n = data[i], v = data[i + 1];
            i += 2;
            if (n > 0) { for (std::uint32_t k = 0; k < n && x < width; ++k, ++x) put_index(x, row, four ? (k % 2 == 0 ? v >> 4 : v & 15) : v); continue; }
            if (v == 0) { x = 0; ++row; continue; }
            if (v == 1) break;
            if (v == 2) { if (i + 1 >= data.size()) break; x += data[i]; row += data[i + 1]; i += 2; continue; }
            const std::size_t bytes = four ? (v + 1u) / 2u : v;
            if (i + bytes > data.size()) { error = "bmp: truncated RLE data"; return false; }
            for (std::uint32_t k = 0; k < v && x < width; ++k, ++x) put_index(x, row, four ? (k % 2 == 0 ? data[i + k / 2] >> 4 : data[i + k / 2] & 15) : data[i + k]);
            i += (bytes + 1) & ~std::size_t{1};  // absolute groups end on a word
        }
        return true;
    }
    // 32 bits without bit fields: the unused byte is alpha when any pixel sets it, as writers that store alpha there do
    const bool byte_alpha = bpp == 32 && compression == 0;
    bool any_alpha = false;
    for (std::uint32_t row = 0; row < height; ++row) {
        const std::uint8_t* src = data.data() + row * stride;
        const std::uint32_t y = top_down ? row : height - 1 - row;
        for (std::uint32_t x = 0; x < width; ++x) {
            if (bpp <= 8) { const std::uint32_t bit = x * bpp; put_index(x, row, (src[bit / 8] >> (8 - bpp - bit % 8)) & ((1u << bpp) - 1)); continue; }
            std::uint8_t* p = out.pixels.data() + (std::size_t{y} * width + x) * 4;
            if (bpp == 24) { p[0] = src[x * 3 + 2]; p[1] = src[x * 3 + 1]; p[2] = src[x * 3]; p[3] = 255; continue; }
            const std::uint32_t v = bpp == 16 ? static_cast<std::uint32_t>(src[x * 2] | src[x * 2 + 1] << 8) : le32(std::span<const std::uint8_t>(src + x * 4, 4), 0);
            p[0] = field(v, masks[0]); p[1] = field(v, masks[1]); p[2] = field(v, masks[2]);
            p[3] = alpha_mask ? field(v, masks[3]) : byte_alpha ? static_cast<std::uint8_t>(v >> 24) : 255;
            any_alpha = any_alpha || p[3] != 0;
        }
    }
    if (byte_alpha && !any_alpha) for (std::size_t i = 3; i < out.pixels.size(); i += 4) out.pixels[i] = 255;
    return true;
}

}  // namespace jage::assets
