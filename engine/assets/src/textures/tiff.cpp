// TIFF reader from the TIFF 6.0 specification (manual 10): strips and tiles, none, PackBits, LZW and Deflate, 8 and 16 bits.
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "image_header.hpp"
#include "jage/assets/image.hpp"

namespace jage::assets {
namespace {

constexpr std::uint32_t kMaxSide = 16384;
constexpr std::uint32_t kMaxSamples = 8;  // RGBA and four extra samples

struct Reader {
    std::span<const std::uint8_t> b;
    bool big = false;
    [[nodiscard]] bool has(std::uint64_t at, std::uint64_t n) const { return at <= b.size() && n <= b.size() - at; }
    [[nodiscard]] std::uint16_t u16(std::size_t at) const { return static_cast<std::uint16_t>(big ? b[at] << 8 | b[at + 1] : b[at] | b[at + 1] << 8); }
    [[nodiscard]] std::uint32_t u32(std::size_t at) const {
        const std::uint32_t v0 = b[at], v1 = b[at + 1], v2 = b[at + 2], v3 = b[at + 3];
        return big ? v0 << 24 | v1 << 16 | v2 << 8 | v3 : v3 << 24 | v2 << 16 | v1 << 8 | v0;
    }
};

struct Entry { std::uint16_t type = 0; std::uint32_t count = 0; std::size_t at = 0; };  // `at`: where the values are
using Tags = std::map<std::uint16_t, Entry>;

std::size_t type_size(std::uint16_t type) {
    switch (type) {
        case 1: case 2: case 6: case 7: return 1;
        case 3: case 8: return 2;
        case 4: case 9: case 11: case 13: return 4;
        case 5: case 10: case 12: return 8;
        default: return 0;
    }
}

bool read_ifd(const Reader& r, std::uint32_t offset, Tags& tags, std::uint32_t& next, std::string& error) {
    if (!r.has(offset, 2)) { error = "tiff: the image directory lies outside the file"; return false; }
    const std::uint16_t n = r.u16(offset);
    if (!r.has(offset + 2, std::uint64_t{n} * 12 + 4)) { error = "tiff: truncated image directory"; return false; }
    for (std::uint16_t i = 0; i < n; ++i) {
        const std::size_t e = offset + 2 + std::size_t{i} * 12;
        Entry entry{r.u16(e + 2), r.u32(e + 4), e + 8};
        const std::uint64_t bytes = std::uint64_t{type_size(entry.type)} * entry.count;
        if (bytes > 4) entry.at = r.u32(e + 8);
        if (type_size(entry.type) != 0 && !r.has(entry.at, bytes)) { error = "tiff: tag " + std::to_string(r.u16(e)) + " lies outside the file"; return false; }
        tags[r.u16(e)] = entry;
    }
    next = r.u32(offset + 2 + std::size_t{n} * 12);
    return true;
}

// The first `cap` values of a BYTE, SHORT or LONG tag.
std::vector<std::uint32_t> values(const Reader& r, const Tags& tags, std::uint16_t tag, std::uint64_t cap) {
    std::vector<std::uint32_t> out;
    const auto it = tags.find(tag);
    if (it == tags.end()) return out;
    const Entry& e = it->second;
    for (std::uint32_t i = 0; i < e.count && i < cap; ++i) {
        if (e.type == 1) out.push_back(r.b[e.at + i]);
        else if (e.type == 3) out.push_back(r.u16(e.at + std::size_t{i} * 2));
        else if (e.type == 4) out.push_back(r.u32(e.at + std::size_t{i} * 4));
        else break;
    }
    return out;
}

std::uint32_t value(const Reader& r, const Tags& tags, std::uint16_t tag, std::uint32_t fallback) {
    const std::vector<std::uint32_t> v = values(r, tags, tag, 1);
    return v.empty() ? fallback : v.front();
}

// The most bytes a chunk of n bytes decodes to: n stored, 128 per 2 bytes of PackBits, 4096 per 9-bit LZW code, 1032 per byte of Deflate.
std::uint64_t most_decoded(std::uint32_t compression, std::uint64_t n) {
    switch (compression) {
        case 1: return n;
        case 32773: return n * 64;
        case 5: return n * 8 / 9 * 4096;
        default: return n * 1032 + 1032;
    }
}

bool start(std::span<const std::uint8_t> b, Reader& r, std::uint32_t& first, std::string& error) {
    if (b.size() < 8 || !((b[0] == 'I' && b[1] == 'I') || (b[0] == 'M' && b[1] == 'M'))) { error = "tiff: no byte order mark"; return false; }
    r = Reader{b, b[0] == 'M'};
    const std::uint16_t magic = r.u16(2);
    if (magic == 43) { error = "tiff: BigTIFF is not read"; return false; }
    if (magic != 42) { error = "tiff: bad magic number"; return false; }
    first = r.u32(4);
    return true;
}

bool packbits(std::span<const std::uint8_t> in, std::vector<std::uint8_t>& out, std::size_t expected) {
    std::size_t i = 0;
    while (i < in.size() && out.size() < expected) {
        const int n = static_cast<std::int8_t>(in[i++]);
        if (n >= 0) {
            const std::size_t count = static_cast<std::size_t>(n) + 1;
            if (i + count > in.size()) return false;
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + count));
            i += count;
        } else if (n != -128) {
            if (i >= in.size()) return false;
            out.insert(out.end(), static_cast<std::size_t>(1 - n), in[i++]);
        }
    }
    return true;
}

// TIFF's LZW: codes most significant bit first, 9 to 12 bits wide, Clear 256 and EndOfInformation 257, the width growing one code early
bool lzw(std::span<const std::uint8_t> in, std::vector<std::uint8_t>& out, std::size_t expected, std::string& error) {
    if (in.size() >= 2 && in[0] == 0 && (in[1] & 1) != 0) { error = "tiff: old-style LZW (before TIFF 5.0) is not read"; return false; }
    struct Code { std::uint16_t prefix; std::uint8_t byte; std::uint16_t length; };
    std::vector<Code> table(4096);
    for (std::uint16_t i = 0; i < 256; ++i) table[i] = Code{0xFFFF, static_cast<std::uint8_t>(i), 1};
    std::size_t bit = 0;
    unsigned width = 9;
    std::uint32_t next = 258;
    int prev = -1;
    std::vector<std::uint8_t> word;
    auto emit = [&](std::uint32_t code) {
        word.resize(table[code].length);
        for (std::size_t k = word.size(); k-- > 0;) { word[k] = table[code].byte; code = table[code].prefix; }
        out.insert(out.end(), word.begin(), word.end());
    };
    while (out.size() < expected) {
        if ((bit + width + 7) / 8 > in.size()) break;  // a strip may end without EndOfInformation
        std::uint32_t code = 0;
        for (unsigned k = 0; k < width; ++k, ++bit) code = code << 1 | ((in[bit / 8] >> (7 - bit % 8)) & 1u);
        if (code == 256) { width = 9; next = 258; prev = -1; continue; }
        if (code == 257) break;
        if (prev < 0) {
            if (code > 255) { error = "tiff: LZW starts with code " + std::to_string(code); return false; }
            emit(code);
            prev = static_cast<int>(code);
            continue;
        }
        // past a full table libtiff keeps decoding for 1023 more codes whose entries nothing can name, then fails
        if (next >= 4096 + 1023) { error = "tiff: the LZW table overflows without a Clear code"; return false; }
        if (code > next) { error = "tiff: LZW code " + std::to_string(code) + " is not in the table"; return false; }
        std::uint32_t head = code < next ? code : static_cast<std::uint32_t>(prev);
        while (table[head].prefix != 0xFFFF) head = table[head].prefix;
        if (next < 4096) table[next] = Code{static_cast<std::uint16_t>(prev), table[head].byte, static_cast<std::uint16_t>(table[static_cast<std::size_t>(prev)].length + 1)};
        emit(code);
        ++next;
        if (next >= (1u << width) - 1 && width < 12) ++width;
        prev = static_cast<int>(code);
    }
    return true;
}

// The decoded samples of the whole image, chunky, in the file's sample order (T: 8 or 16 bits).
template <typename T>
bool read_samples(const Reader& r, const Tags& tags, std::uint32_t w, std::uint32_t h, std::uint32_t spp, std::uint32_t compression, bool planar, bool predictor, std::vector<T>& samples, std::string& error) {
    const bool tiled = tags.contains(322);
    const std::uint32_t cw = tiled ? value(r, tags, 322, 0) : w;
    const std::uint32_t ch = tiled ? value(r, tags, 323, 0) : std::min(value(r, tags, 278, h), h);
    if (cw == 0 || ch == 0) { error = "tiff: zero tile or strip size"; return false; }
    const std::uint32_t across = (w + cw - 1) / cw, down = (h + ch - 1) / ch, planes = planar ? spp : 1;
    const std::uint64_t chunks = std::uint64_t{across} * down * planes;
    const std::string kind = tiled ? "tile" : "strip";
    const std::uint16_t offsets_tag = tiled ? 324 : 273, counts_tag = tiled ? 325 : 279;
    if (!tags.contains(offsets_tag)) { error = "tiff: no " + kind + " offsets (tag " + std::to_string(offsets_tag) + ")"; return false; }
    if (!tags.contains(counts_tag)) { error = "tiff: no " + kind + " byte counts (tag " + std::to_string(counts_tag) + ")"; return false; }
    const std::vector<std::uint32_t> offsets = values(r, tags, offsets_tag, chunks), counts = values(r, tags, counts_tag, chunks);
    if (offsets.size() < chunks) { error = "tiff: " + std::to_string(offsets.size()) + " " + kind + " offsets for " + std::to_string(chunks) + " " + kind + "s"; return false; }
    if (counts.size() < chunks) { error = "tiff: " + std::to_string(counts.size()) + " " + kind + " byte counts for " + std::to_string(chunks) + " " + kind + "s"; return false; }
    const std::uint32_t nsp = planar ? 1 : spp;  // samples per pixel inside a chunk
    auto rows_of = [&](std::uint64_t c) { const std::uint32_t y0 = static_cast<std::uint32_t>(c % (std::uint64_t{across} * down) / across) * ch; return tiled ? ch : std::min(ch, h - y0); };
    // every chunk lies inside the file and its bytes can decode to its pixels before anything is sized from the header
    for (std::size_t c = 0; c < offsets.size() && c < chunks; ++c) {
        if (!r.has(offsets[c], counts[c])) { error = "tiff: " + kind + " " + std::to_string(c) + " lies outside the file"; return false; }
        const std::uint64_t expected = std::uint64_t{cw} * rows_of(c) * nsp * sizeof(T);
        if (most_decoded(compression, counts[c]) < expected) { error = "tiff: " + kind + " " + std::to_string(c) + " holds " + std::to_string(counts[c]) + " bytes, too few for its " + std::to_string(expected); return false; }
    }
    samples.assign(std::size_t{w} * h * spp, 0);
    std::vector<std::uint8_t> raw;
    std::vector<T> chunk;
    for (std::size_t c = 0; c < offsets.size() && c < chunks; ++c) {
        const std::uint32_t plane = static_cast<std::uint32_t>(c / (std::uint64_t{across} * down)), index = static_cast<std::uint32_t>(c % (std::uint64_t{across} * down));
        const std::uint32_t x0 = (index % across) * cw, y0 = (index / across) * ch;
        const std::uint32_t rows = rows_of(c);
        const std::size_t expected = std::size_t{cw} * rows * nsp * sizeof(T);
        const std::span<const std::uint8_t> in = r.b.subspan(offsets[c], counts[c]);
        raw.clear();
        bool ok = true;
        if (compression == 1) raw.assign(in.begin(), in.end());
        else if (compression == 32773) ok = packbits(in, raw, expected);
        else if (compression == 5) ok = lzw(in, raw, expected, error);
        else ok = zlib_decompress(in, raw, error, expected + 65536);
        if (!ok) { if (error.empty() || error.rfind("tiff:", 0) != 0) error = "tiff: " + std::string(tiled ? "tile " : "strip ") + std::to_string(c) + " does not decompress" + (error.empty() ? "" : ": " + error); return false; }
        if (raw.size() < expected) { error = std::string("tiff: ") + (tiled ? "tile " : "strip ") + std::to_string(c) + " holds " + std::to_string(raw.size()) + " of " + std::to_string(expected) + " bytes"; return false; }
        chunk.resize(expected / sizeof(T));
        if constexpr (sizeof(T) == 1) std::memcpy(chunk.data(), raw.data(), chunk.size());
        else for (std::size_t i = 0; i < chunk.size(); ++i) chunk[i] = static_cast<T>(r.big ? raw[2 * i] << 8 | raw[2 * i + 1] : raw[2 * i] | raw[2 * i + 1] << 8);
        // horizontal differencing: each sample adds the same sample of the pixel to its left, within a row of the chunk
        if (predictor) for (std::uint32_t y = 0; y < rows; ++y) {
            T* row = chunk.data() + std::size_t{y} * cw * nsp;
            for (std::size_t i = nsp; i < std::size_t{cw} * nsp; ++i) row[i] = static_cast<T>(row[i] + row[i - nsp]);
        }
        for (std::uint32_t y = 0; y < rows && y0 + y < h; ++y)
            for (std::uint32_t x = 0; x < cw && x0 + x < w; ++x)
                for (std::uint32_t s = 0; s < nsp; ++s) samples[(std::size_t{y0 + y} * w + x0 + x) * spp + (planar ? plane : s)] = chunk[(std::size_t{y} * cw + x) * nsp + s];
    }
    return true;
}

std::uint8_t tiff_channels(std::uint32_t photometric, int alpha) {
    return ((photometric == 0 || photometric == 1) && alpha < 0) ? 1 : (photometric == 2 && alpha < 0) ? 3 : 4;
}

template <typename T>
void to_image(const std::vector<T>& samples, std::uint32_t w, std::uint32_t h, std::uint32_t spp, std::uint32_t photometric, int alpha, bool associated, const std::vector<std::uint32_t>& colormap, Image& out) {
    constexpr std::uint32_t max = sizeof(T) == 1 ? 255u : 65535u;
    out.width = w;
    out.height = h;
    out.format = sizeof(T) == 1 ? PixelFormat::RGBA8 : PixelFormat::RGBA16;
    out.srgb = true;
    out.channels = tiff_channels(photometric, alpha);
    out.pixels.assign(std::size_t{w} * h * 4 * sizeof(T), 0);
    T* px = reinterpret_cast<T*>(out.pixels.data());
    const std::size_t entries = colormap.size() / 3;
    const bool palette_alpha = photometric == 3 && alpha >= 0;
    std::array<std::uint32_t, 256> trns{};
    trns.fill(max);
    if (palette_alpha) for (std::size_t i = 0; i < std::size_t{w} * h; ++i) trns[samples[i * spp] & 255u] = samples[i * spp + static_cast<std::size_t>(alpha)];
    for (std::size_t i = 0; i < std::size_t{w} * h; ++i) {
        const T* s = samples.data() + i * spp;
        std::uint32_t c[4] = {0, 0, 0, palette_alpha ? trns[s[0] & 255u] : alpha >= 0 ? s[alpha] : max};
        if (photometric == 2) { c[0] = s[0]; c[1] = s[1]; c[2] = s[2]; }
        else if (photometric == 3) {
            // the colour map holds 16-bit red, green and blue tables
            const std::size_t k = s[0] < entries ? s[0] : 0;
            for (int j = 0; j < 3; ++j) c[j] = entries == 0 ? 0 : (colormap[static_cast<std::size_t>(j) * entries + k] * 255u + 32767u) / 65535u;
        } else c[0] = c[1] = c[2] = photometric == 0 ? max - s[0] : s[0];
        // associated alpha is premultiplied: straight colour back, rounded
        if (associated) for (int j = 0; j < 3; ++j) c[j] = c[3] == 0 ? 0 : static_cast<std::uint32_t>(std::min<std::uint64_t>(max, (std::uint64_t{c[j]} * max + c[3] / 2) / c[3]));
        for (int j = 0; j < 4; ++j) px[i * 4 + static_cast<std::size_t>(j)] = static_cast<T>(c[j]);
    }
}

struct Frame {
    std::uint32_t w = 0, h = 0, spp = 1, compression = 1, photometric = 0, bps = 0, predictor = 1, planar_config = 1;
    int alpha = -1;
    bool associated = false;
    std::vector<std::uint32_t> colormap;
};

// The first image directory's tags the decoder reads, checked as it checks them before it reads a strip or tile.
bool read_frame(const Reader& r, const Tags& tags, Frame& f, std::string& error) {
    const std::uint32_t w = value(r, tags, 256, 0), h = value(r, tags, 257, 0);
    f.w = w;
    f.h = h;
    if (w == 0 || h == 0) { error = "tiff: no image size"; return false; }
    if (w > kMaxSide || h > kMaxSide) { error = "tiff: larger than 16384"; return false; }
    const std::uint32_t spp = value(r, tags, 277, 1), compression = value(r, tags, 259, 1), photometric = value(r, tags, 262, 0xFFFF);
    if (spp == 0 || spp > kMaxSamples) { error = "tiff: " + std::to_string(spp) + " samples per pixel (JAGE reads 1 to 8)"; return false; }
    const std::vector<std::uint32_t> bits = values(r, tags, 258, kMaxSamples), formats = values(r, tags, 339, kMaxSamples);
    const std::uint32_t bps = bits.empty() ? 1 : bits.front();
    if (std::ranges::any_of(bits, [&](std::uint32_t b) { return b != bps; })) { error = "tiff: samples of different bit depths are not read"; return false; }
    if (std::ranges::any_of(formats, [](std::uint32_t f) { return f == 3; })) { error = "tiff: floating-point samples are not read"; return false; }
    if (std::ranges::any_of(formats, [](std::uint32_t f) { return f != 1; })) { error = "tiff: signed or undefined sample formats are not read"; return false; }
    if (compression == 6 || compression == 7) { error = "tiff: JPEG compression is not read"; return false; }
    if (compression == 2 || compression == 3 || compression == 4) { error = "tiff: CCITT bilevel compression is not read"; return false; }
    if (compression != 1 && compression != 5 && compression != 8 && compression != 32946 && compression != 32773) { error = "tiff: compression " + std::to_string(compression) + " is not read"; return false; }
    if (photometric == 5) { error = "tiff: CMYK (separated) images are not read"; return false; }
    if (photometric == 6) { error = "tiff: YCbCr images are not read"; return false; }
    if (photometric == 8 || photometric == 9 || photometric == 10) { error = "tiff: CIE L*a*b* images are not read"; return false; }
    if (photometric > 3) { error = "tiff: photometric interpretation " + std::to_string(photometric) + " is not read"; return false; }
    if (bps == 1) { error = "tiff: bilevel (1 bit) images are not read"; return false; }
    if (bps != 8 && bps != 16) { error = "tiff: " + std::to_string(bps) + " bits per sample are not read"; return false; }
    if (photometric == 3 && bps != 8) { error = "tiff: palette images of 16 bits per index are not read"; return false; }
    if (value(r, tags, 266, 1) != 1) { error = "tiff: fill order 2 is not read"; return false; }
    const std::uint32_t base = photometric == 2 ? 3 : 1;
    if (spp < base) { error = "tiff: " + std::to_string(spp) + " samples per pixel for this photometric interpretation"; return false; }
    const std::uint32_t predictor = value(r, tags, 317, 1);
    if (predictor == 3) { error = "tiff: the floating-point predictor is not read"; return false; }
    if (predictor != 1 && predictor != 2) { error = "tiff: predictor " + std::to_string(predictor) + " is not read"; return false; }
    const std::uint32_t planar_config = value(r, tags, 284, 1);
    if (planar_config != 1 && planar_config != 2) { error = "tiff: planar configuration " + std::to_string(planar_config) + " is not read"; return false; }
    if (tags.contains(322) && (value(r, tags, 322, 0) % 16 != 0 || value(r, tags, 323, 0) % 16 != 0)) { error = "tiff: tile sides must be multiples of 16"; return false; }
    if (tags.contains(322) && (value(r, tags, 322, 0) > kMaxSide || value(r, tags, 323, 0) > kMaxSide)) { error = "tiff: tile sides above 16384"; return false; }
    // the first extra sample is alpha: associated (1), unassociated (2) or unspecified (0); a palette's
    // alpha goes through a table per index, the last pixel of an index setting it
    const std::vector<std::uint32_t> extra = values(r, tags, 338, kMaxSamples);
    const int alpha = spp > base ? static_cast<int>(base) : -1;
    const bool associated = alpha >= 0 && photometric != 3 && !extra.empty() && extra.front() == 1;
    std::vector<std::uint32_t> colormap = values(r, tags, 320, 3 * 256);
    if (photometric == 3 && colormap.size() < 3 * 256) { error = "tiff: a palette image without a colour map of 256 entries"; return false; }
    f.spp = spp;
    f.compression = compression;
    f.photometric = photometric;
    f.bps = bps;
    f.predictor = predictor;
    f.planar_config = planar_config;
    f.alpha = alpha;
    f.associated = associated;
    f.colormap = std::move(colormap);
    return true;
}

}  // namespace

std::uint32_t tiff_image_count(std::span<const std::uint8_t> bytes) {
    Reader r;
    std::uint32_t offset = 0, count = 0;
    std::string error;
    if (!start(bytes, r, offset, error)) return 0;
    std::vector<std::uint32_t> seen;
    while (offset != 0 && count < 1024 && std::ranges::find(seen, offset) == seen.end()) {
        seen.push_back(offset);
        Tags tags;
        std::uint32_t next = 0;
        if (!read_ifd(r, offset, tags, next, error)) break;
        ++count;
        offset = next;
    }
    return count;
}

std::uint32_t tiff_orientation(std::span<const std::uint8_t> bytes) {
    Reader r;
    std::uint32_t offset = 0, next = 0;
    std::string error;
    Tags tags;
    if (!start(bytes, r, offset, error) || !read_ifd(r, offset, tags, next, error)) return 0;
    return value(r, tags, 274, 1);
}

bool tiff_header(std::span<const std::uint8_t> bytes, ImageHeader& out) {
    Reader r;
    std::uint32_t offset = 0, next = 0;
    std::string error;
    Tags tags;
    Frame f;
    if (!start(bytes, r, offset, error) || !read_ifd(r, offset, tags, next, error) || !read_frame(r, tags, f, error)) return false;
    out.width = f.w;
    out.height = f.h;
    out.channels = tiff_channels(f.photometric, f.alpha);
    out.format = f.bps == 8 ? PixelFormat::RGBA8 : PixelFormat::RGBA16;
    return true;
}

bool decode_tiff(std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    Reader r;
    std::uint32_t offset = 0, next = 0;
    if (!start(bytes, r, offset, error)) return false;
    Tags tags;
    if (!read_ifd(r, offset, tags, next, error)) return false;
    Frame f;
    if (!read_frame(r, tags, f, error)) return false;
    const std::uint32_t w = f.w, h = f.h, spp = f.spp, compression = f.compression, photometric = f.photometric, bps = f.bps, predictor = f.predictor, planar_config = f.planar_config;
    const int alpha = f.alpha;
    const bool associated = f.associated;
    const std::vector<std::uint32_t>& colormap = f.colormap;
    const bool planar = planar_config == 2 && spp > 1, differencing = predictor == 2;
    if (bps == 8) {
        std::vector<std::uint8_t> samples;
        if (!read_samples(r, tags, w, h, spp, compression, planar, differencing, samples, error)) return false;
        to_image(samples, w, h, spp, photometric, alpha, associated, colormap, out);
    } else {
        std::vector<std::uint16_t> samples;
        if (!read_samples(r, tags, w, h, spp, compression, planar, differencing, samples, error)) return false;
        to_image(samples, w, h, spp, photometric, alpha, associated, colormap, out);
    }
    return true;
}

}  // namespace jage::assets
