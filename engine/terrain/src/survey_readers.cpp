#include "survey_readers.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <set>

#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

namespace jage::terrain::detail {
namespace {

struct TiffBytes {
    std::span<const std::uint8_t> b;
    bool big = false;
    [[nodiscard]] bool has(std::uint64_t at, std::uint64_t n) const noexcept {
        return at <= b.size() && n <= b.size() - at;
    }
    [[nodiscard]] std::uint16_t u16(std::uint64_t at) const noexcept {
        const std::size_t i = static_cast<std::size_t>(at);
        return static_cast<std::uint16_t>(big ? (static_cast<std::uint32_t>(b[i]) << 8) | b[i + 1]
                                              : b[i] | (static_cast<std::uint32_t>(b[i + 1]) << 8));
    }
    [[nodiscard]] std::uint32_t u32(std::uint64_t at) const noexcept {
        const std::size_t i = static_cast<std::size_t>(at);
        const std::uint32_t v0 = b[i], v1 = b[i + 1], v2 = b[i + 2], v3 = b[i + 3];
        return big ? (v0 << 24) | (v1 << 16) | (v2 << 8) | v3 : (v3 << 24) | (v2 << 16) | (v1 << 8) | v0;
    }
    [[nodiscard]] std::uint64_t u64(std::uint64_t at) const noexcept {
        const std::uint64_t hi = u32(at), lo = u32(at + 4);
        return big ? (hi << 32) | lo : (lo << 32) | hi;
    }
    [[nodiscard]] double f64(std::uint64_t at) const noexcept {
        const std::uint64_t bits = u64(at);
        double d = 0;
        std::memcpy(&d, &bits, 8);
        return d;
    }
};

struct TagEntry {
    std::uint16_t type = 0;
    std::uint64_t count = 0;
    std::uint64_t at = 0;
};
using TagMap = std::map<std::uint16_t, TagEntry>;

std::uint64_t tiff_type_size(std::uint16_t type) noexcept {
    switch (type) {
        case 1: case 2: case 6: case 7: return 1;
        case 3: case 8: return 2;
        case 4: case 9: case 11: case 13: return 4;
        case 5: case 10: case 12: case 16: case 17: case 18: return 8;
        default: return 0;
    }
}

bool read_tiff_ifd(const TiffBytes& r, bool bigtiff, std::uint64_t offset, TagMap& tags, std::uint64_t& next, std::string_view label, std::string& error) {
    tags.clear();
    next = 0;
    const std::uint64_t count_bytes = bigtiff ? 8u : 2u;
    const std::uint64_t entry_bytes = bigtiff ? 20u : 12u;
    const std::uint64_t inline_max = bigtiff ? 8u : 4u;
    if (!r.has(offset, count_bytes)) { error = std::string(label) + ": IFD offset lies outside the file"; return false; }
    const std::uint64_t n = bigtiff ? r.u64(offset) : std::uint64_t{r.u16(offset)};
    if (n > kMaxSurveyIfdEntries) { error = std::string(label) + ": IFD has " + std::to_string(n) + " entries, limit is " + std::to_string(kMaxSurveyIfdEntries); return false; }
    if (!r.has(offset + count_bytes, n * entry_bytes + count_bytes)) { error = std::string(label) + ": truncated IFD"; return false; }
    for (std::uint64_t i = 0; i < n; ++i) {
        const std::uint64_t e = offset + count_bytes + i * entry_bytes;
        const std::uint16_t tag = r.u16(e);
        const std::uint16_t type = r.u16(e + 2);
        const std::uint64_t cnt = bigtiff ? r.u64(e + 4) : std::uint64_t{r.u32(e + 4)};
        const std::uint64_t val_pos = e + (bigtiff ? 12u : 8u);
        const std::uint64_t ts = tiff_type_size(type);
        if (ts != 0 && cnt > (std::numeric_limits<std::uint64_t>::max() / ts)) {
            error = std::string(label) + ": tag " + std::to_string(tag) + " size overflows";
            return false;
        }
        const std::uint64_t bytes = ts * cnt;
        std::uint64_t at = val_pos;
        if (bytes > inline_max) at = bigtiff ? r.u64(val_pos) : std::uint64_t{r.u32(val_pos)};
        if (ts != 0 && !r.has(at, bytes)) { error = std::string(label) + ": tag " + std::to_string(tag) + " lies outside the file"; return false; }
        tags[tag] = TagEntry{type, cnt, at};
    }
    const std::uint64_t next_pos = offset + count_bytes + n * entry_bytes;
    next = bigtiff ? r.u64(next_pos) : std::uint64_t{r.u32(next_pos)};
    return true;
}

bool read_u64_tag(const TiffBytes& r, const TagMap& tags, std::uint16_t tag, std::uint64_t cap, std::vector<std::uint64_t>& out) {
    out.clear();
    const auto it = tags.find(tag);
    if (it == tags.end()) return false;
    const TagEntry& e = it->second;
    const std::uint64_t n = std::min(e.count, cap);
    out.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) {
        if (e.type == 1) out.push_back(r.b[static_cast<std::size_t>(e.at + i)]);
        else if (e.type == 3) out.push_back(r.u16(e.at + i * 2));
        else if (e.type == 4 || e.type == 13) out.push_back(r.u32(e.at + i * 4));
        else if (e.type == 16 || e.type == 18) out.push_back(r.u64(e.at + i * 8));
        else return false;
    }
    return true;
}

std::uint64_t first_u64(const TiffBytes& r, const TagMap& tags, std::uint16_t tag, std::uint64_t fallback) {
    std::vector<std::uint64_t> v;
    return read_u64_tag(r, tags, tag, 1, v) && !v.empty() ? v.front() : fallback;
}

bool read_f64_tag(const TiffBytes& r, const TagMap& tags, std::uint16_t tag, std::uint64_t cap, std::vector<double>& out) {
    out.clear();
    const auto it = tags.find(tag);
    if (it == tags.end()) return false;
    const TagEntry& e = it->second;
    if (e.type != 12) return false;
    const std::uint64_t n = std::min(e.count, cap);
    out.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) out.push_back(r.f64(e.at + i * 8));
    return true;
}

bool read_ascii_tag(const TiffBytes& r, const TagMap& tags, std::uint16_t tag, std::string& out) {
    out.clear();
    const auto it = tags.find(tag);
    if (it == tags.end() || it->second.type != 2 || it->second.count == 0) return false;
    const std::uint64_t n = std::min<std::uint64_t>(it->second.count, 4096u);
    out.assign(reinterpret_cast<const char*>(r.b.data() + static_cast<std::size_t>(it->second.at)), static_cast<std::size_t>(n));
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return true;
}

std::uint64_t max_decoded_bytes(std::uint32_t compression, std::uint64_t compressed) noexcept {
    if (compression == 1) return compressed;
    if (compression == 5) {
        if (compressed > (std::numeric_limits<std::uint64_t>::max() / 4096u)) return std::numeric_limits<std::uint64_t>::max();
        return (compressed * 8u / 9u + 1u) * 4096u;
    }
    if (compressed > (std::numeric_limits<std::uint64_t>::max() / 1032u) - 2u) return std::numeric_limits<std::uint64_t>::max();
    return compressed * 1032u + 1032u;
}

// TIFF LZW decoder (MSB-first, 9..12 bits, Clear 256, EOI 257), bounded by `expected` bytes before taking memory.
bool decode_tiff_lzw(std::span<const std::uint8_t> in, std::vector<std::uint8_t>& out, std::size_t expected, std::string& error) {
    if (in.size() >= 2 && in[0] == 0 && (in[1] & 1) != 0) { error = "old-style LZW before TIFF 5.0 is not read"; return false; }
    struct Entry { std::uint16_t prefix; std::uint8_t byte; std::uint16_t length; };
    std::vector<Entry> table(4096);
    for (std::uint16_t i = 0; i < 256; ++i) table[i] = Entry{0xFFFF, static_cast<std::uint8_t>(i), 1};
    out.clear();
    out.reserve(expected);
    std::size_t bit = 0;
    unsigned width = 9;
    std::uint32_t next = 258;
    int prev = -1;
    std::vector<std::uint8_t> word;
    auto emit = [&](std::uint32_t code) -> bool {
        const std::size_t len = table[code].length;
        if (out.size() + len > expected) { error = "LZW output exceeds chunk byte limit"; return false; }
        word.resize(len);
        for (std::size_t k = len; k-- > 0;) {
            word[k] = table[code].byte;
            code = table[code].prefix;
        }
        out.insert(out.end(), word.begin(), word.end());
        return true;
    };
    while (out.size() < expected) {
        if ((bit + width + 7) / 8 > in.size()) break;
        std::uint32_t code = 0;
        for (unsigned k = 0; k < width; ++k, ++bit) code = (code << 1) | ((in[bit / 8] >> (7 - bit % 8)) & 1u);
        if (code == 256) { width = 9; next = 258; prev = -1; continue; }
        if (code == 257) break;
        if (prev < 0) {
            if (code > 255) { error = "LZW stream starts with code " + std::to_string(code); return false; }
            if (!emit(code)) return false;
            prev = static_cast<int>(code);
            continue;
        }
        if (next >= 4096 + 1023) { error = "LZW table overflows without a Clear code"; return false; }
        if (code > next) { error = "LZW code " + std::to_string(code) + " is not in the table"; return false; }
        std::uint32_t head = code < next ? code : static_cast<std::uint32_t>(prev);
        while (table[head].prefix != 0xFFFF) head = table[head].prefix;
        if (next < 4096) {
            const std::uint16_t len = static_cast<std::uint16_t>(table[static_cast<std::size_t>(prev)].length + 1);
            table[next] = Entry{static_cast<std::uint16_t>(prev), table[head].byte, len};
        }
        if (!emit(code)) return false;
        ++next;
        if (next >= (1u << width) - 1 && width < 12) ++width;
        prev = static_cast<int>(code);
    }
    return true;
}

double linear_unit_scale(std::uint32_t unit_code) noexcept {
    if (unit_code == 9002) return 0.3048;
    if (unit_code == 9003) return 1200.0 / 3937.0;
    return 1.0;
}

bool is_nodata_sample(float v, bool has_nodata, double nodata) noexcept {
    if (!std::isfinite(v)) return true;
    if (!has_nodata) return false;
    const float nf = static_cast<float>(nodata);
    if (v == nf) return true;
    return std::abs(static_cast<double>(v) - nodata) <= 1e-5 * std::max(1.0, std::abs(nodata));
}

bool parse_double_strict(std::string_view s, double& out) noexcept {
    if (s.empty() || s.size() > 128) return false;
    char buf[132];
    std::memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    char* end = nullptr;
    out = std::strtod(buf, &end);
    return end == buf + s.size() && std::isfinite(out);
}

bool split_xyz_tokens(std::string_view line, std::array<std::string_view, kMaxXyzColumns>& toks, std::size_t& count) noexcept {
    count = 0;
    std::size_t i = 0;
    const std::size_t n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == ',' || line[i] == ';')) ++i;
        if (i >= n) break;
        if (count >= kMaxXyzColumns) return false;
        const std::size_t start = i;
        while (i < n && line[i] != ' ' && line[i] != '\t' && line[i] != ',' && line[i] != ';') ++i;
        toks[count++] = line.substr(start, i - start);
    }
    return true;
}

bool has_alpha(std::string_view s) noexcept {
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')) return true;
    }
    return false;
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

}  // namespace

bool GeoTiffSheet::open_file(std::string_view path, std::string& error) {
    mapped_.close();
    mem_ = {};
    if (!mapped_.open(path)) { error = "cannot open GeoTIFF " + std::string(path); return false; }
    return parse(mapped_.bytes(), path, error);
}

bool GeoTiffSheet::open_memory(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error) {
    mapped_.close();
    mem_ = bytes;
    return parse(mem_, label, error);
}

void GeoTiffSheet::unload_pages() const noexcept {
    if (mapped_.is_open()) mapped_.unload();
}

bool GeoTiffSheet::parse(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error) {
    info_ = SurveySheetInfo{};
    info_.path = std::string(label);
    info_.kind = SurveySheetKind::GeoTiff;
    offsets_.clear();
    counts_.clear();
    if (bytes.size() < 8 || !((bytes[0] == 'I' && bytes[1] == 'I') || (bytes[0] == 'M' && bytes[1] == 'M'))) {
        error = std::string(label) + ": not a TIFF file (missing II/MM byte order mark)";
        return false;
    }
    big_endian_ = bytes[0] == 'M';
    const TiffBytes r{bytes, big_endian_};
    const std::uint16_t magic = r.u16(2);
    if (magic != 42 && magic != 43) { error = std::string(label) + ": bad TIFF magic " + std::to_string(magic); return false; }
    const bool bigtiff = magic == 43;
    info_.bigtiff = bigtiff;
    std::uint64_t first_ifd = 0;
    if (bigtiff) {
        if (bytes.size() < 16) { error = std::string(label) + ": truncated BigTIFF header"; return false; }
        if (r.u16(4) != 8 || r.u16(6) != 0) { error = std::string(label) + ": unsupported BigTIFF offset size"; return false; }
        first_ifd = r.u64(8);
    } else {
        first_ifd = r.u32(4);
    }
    TagMap tags;
    std::uint64_t next_ifd = 0;
    if (!read_tiff_ifd(r, bigtiff, first_ifd, tags, next_ifd, label, error)) return false;

    const std::uint64_t w64 = first_u64(r, tags, 256, 0), h64 = first_u64(r, tags, 257, 0);
    if (w64 == 0 || h64 == 0) { error = std::string(label) + ": missing ImageWidth/ImageLength"; return false; }
    if (w64 > kMaxSurveyImageSide || h64 > kMaxSurveyImageSide) {
        error = std::string(label) + ": image " + std::to_string(w64) + "x" + std::to_string(h64) + " exceeds limit " + std::to_string(kMaxSurveyImageSide);
        return false;
    }
    info_.width = static_cast<std::uint32_t>(w64);
    info_.height = static_cast<std::uint32_t>(h64);

    const std::uint64_t spp = first_u64(r, tags, 277, 1);
    if (spp != 1) { error = std::string(label) + ": elevation sheet must be single-band, got SamplesPerPixel " + std::to_string(spp); return false; }
    const std::uint64_t planar = first_u64(r, tags, 284, 1);
    if (planar != 1) { error = std::string(label) + ": unsupported PlanarConfiguration " + std::to_string(planar); return false; }
    if (first_u64(r, tags, 266, 1) != 1) { error = std::string(label) + ": unsupported FillOrder (must be 1)"; return false; }

    const std::uint64_t bps = first_u64(r, tags, 258, 0);
    const std::uint64_t sfmt = first_u64(r, tags, 339, 1);
    const bool ok_f32 = bps == 32 && sfmt == 3;
    const bool ok_i16 = bps == 16 && (sfmt == 1 || sfmt == 2);
    if (!ok_f32 && !ok_i16) {
        error = std::string(label) + ": unsupported sample format (BitsPerSample=" + std::to_string(bps) + ", SampleFormat=" + std::to_string(sfmt) + "; expected 32-bit float or 16-bit int)";
        return false;
    }
    info_.bits_per_sample = static_cast<std::uint32_t>(bps);
    info_.sample_format = static_cast<std::uint32_t>(sfmt);

    const std::uint64_t comp = first_u64(r, tags, 259, 1);
    if (comp != 1 && comp != 5 && comp != 8 && comp != 32946) {
        error = std::string(label) + ": unsupported TIFF compression " + std::to_string(comp) + " (expected 1 none, 5 LZW, or 8/32946 Deflate)";
        return false;
    }
    info_.compression = static_cast<std::uint32_t>(comp);

    const std::uint64_t pred = first_u64(r, tags, 317, 1);
    if (pred != 1 && pred != 2 && pred != 3) { error = std::string(label) + ": unsupported Predictor " + std::to_string(pred); return false; }
    if (pred == 3 && !ok_f32) { error = std::string(label) + ": floating-point predictor 3 requires 32-bit float samples"; return false; }
    predictor_ = static_cast<std::uint32_t>(pred);

    const bool tiled = tags.contains(322);
    info_.tiled = tiled;
    const std::uint64_t cw64 = tiled ? first_u64(r, tags, 322, 0) : w64;
    const std::uint64_t ch64 = tiled ? first_u64(r, tags, 323, 0) : std::min(first_u64(r, tags, 278, h64), h64);
    if (cw64 == 0 || ch64 == 0 || (tiled && (cw64 > kMaxSurveyTileSide || ch64 > kMaxSurveyTileSide))) {
        error = std::string(label) + ": invalid " + (tiled ? "tile" : "strip") + " dimensions " + std::to_string(cw64) + "x" + std::to_string(ch64);
        return false;
    }
    if (tiled && (cw64 % 16 != 0 || ch64 % 16 != 0)) { error = std::string(label) + ": tile dimensions must be multiples of 16"; return false; }
    const std::uint64_t sample_bytes = bps / 8u;
    if (cw64 > (kMaxSurveyChunkBytes / sample_bytes) || ch64 > (kMaxSurveyChunkBytes / (cw64 * sample_bytes))) {
        error = std::string(label) + ": decoded " + (tiled ? "tile" : "strip") + " exceeds 64 MiB limit";
        return false;
    }
    chunk_w_ = static_cast<std::uint32_t>(cw64);
    chunk_h_ = static_cast<std::uint32_t>(ch64);
    chunks_across_ = static_cast<std::uint32_t>((w64 + cw64 - 1) / cw64);
    chunks_down_ = static_cast<std::uint32_t>((h64 + ch64 - 1) / ch64);
    const std::uint64_t total_chunks = std::uint64_t{chunks_across_} * chunks_down_;
    if (total_chunks == 0 || total_chunks > kMaxSurveyChunks) {
        error = std::string(label) + ": " + std::to_string(total_chunks) + " chunks exceeds limit " + std::to_string(kMaxSurveyChunks);
        return false;
    }
    const std::uint16_t off_tag = tiled ? 324 : 273;
    const std::uint16_t cnt_tag = tiled ? 325 : 279;
    if (!read_u64_tag(r, tags, off_tag, total_chunks, offsets_) || offsets_.size() < total_chunks) {
        error = std::string(label) + ": missing or short " + (tiled ? "TileOffsets (324)" : "StripOffsets (273)");
        return false;
    }
    if (!read_u64_tag(r, tags, cnt_tag, total_chunks, counts_) || counts_.size() < total_chunks) {
        error = std::string(label) + ": missing or short " + (tiled ? "TileByteCounts (325)" : "StripByteCounts (279)");
        return false;
    }
    for (std::uint64_t c = 0; c < total_chunks; ++c) {
        if (!r.has(offsets_[static_cast<std::size_t>(c)], counts_[static_cast<std::size_t>(c)])) {
            error = std::string(label) + ": " + (tiled ? "tile " : "strip ") + std::to_string(c) + " lies outside the file";
            return false;
        }
        const std::uint64_t y0 = (c / chunks_across_) * chunk_h_;
        const std::uint64_t rows = tiled ? chunk_h_ : std::min<std::uint64_t>(chunk_h_, h64 - y0);
        const std::uint64_t expected = std::uint64_t{chunk_w_} * rows * sample_bytes;
        if (counts_[static_cast<std::size_t>(c)] == 0 || max_decoded_bytes(info_.compression, counts_[static_cast<std::size_t>(c)]) < expected) {
            error = std::string(label) + ": " + (tiled ? "tile " : "strip ") + std::to_string(c) + " byte count " + std::to_string(counts_[static_cast<std::size_t>(c)]) + " cannot decode " + std::to_string(expected) + " bytes";
            return false;
        }
    }

    // Parse GeoKeyDirectoryTag (34735) for CRS, raster type and linear units.
    std::vector<std::uint64_t> geokeys;
    std::uint32_t model_type = 0, proj_crs = 0, geog_crs = 0, linear_unit = 9001;
    pixel_is_point_ = false;
    if (read_u64_tag(r, tags, 34735, 1024, geokeys) && geokeys.size() >= 4) {
        const std::uint64_t nkeys = geokeys[3];
        for (std::uint64_t k = 0; k < nkeys && (4 + k * 4 + 3) < geokeys.size(); ++k) {
            const std::uint64_t key_id = geokeys[static_cast<std::size_t>(4 + k * 4)];
            const std::uint64_t tiff_loc = geokeys[static_cast<std::size_t>(4 + k * 4 + 1)];
            const std::uint64_t val = geokeys[static_cast<std::size_t>(4 + k * 4 + 3)];
            if (tiff_loc != 0) continue;
            if (key_id == 1024) model_type = static_cast<std::uint32_t>(val);
            else if (key_id == 1025) pixel_is_point_ = (val == 2);
            else if (key_id == 2048) geog_crs = static_cast<std::uint32_t>(val);
            else if (key_id == 3072) proj_crs = static_cast<std::uint32_t>(val);
            else if (key_id == 3076) linear_unit = static_cast<std::uint32_t>(val);
        }
    }
    if (proj_crs != 0 && proj_crs != 32767) {
        info_.crs = proj_crs;
        info_.is_geographic = false;
    } else if (model_type == 2 || (geog_crs != 0 && geog_crs != 32767)) {
        info_.crs = geog_crs;
        info_.is_geographic = true;
    }
    info_.linear_scale = linear_unit_scale(linear_unit);

    // Georeferencing: ModelPixelScale (33550) + ModelTiepoint (33922), or ModelTransformation (34264).
    std::vector<double> scale_v, tie_v, xform_v;
    double raw_t0 = 0, raw_t1 = 0;
    if (read_f64_tag(r, tags, 34264, 16, xform_v) && xform_v.size() == 16) {
        a00_ = xform_v[0]; a01_ = xform_v[1]; raw_t0 = xform_v[3];
        a10_ = xform_v[4]; a11_ = xform_v[5]; raw_t1 = xform_v[7];
    } else if (read_f64_tag(r, tags, 33550, 3, scale_v) && scale_v.size() >= 2 &&
               read_f64_tag(r, tags, 33922, 6, tie_v) && tie_v.size() >= 6) {
        const double sx = scale_v[0], sy = scale_v[1];
        a00_ = sx; a01_ = 0.0; raw_t0 = tie_v[3] - tie_v[0] * sx;
        a10_ = 0.0; a11_ = -sy; raw_t1 = tie_v[4] + tie_v[1] * sy;
    } else {
        error = std::string(label) + ": missing GeoTIFF georeferencing (ModelPixelScale 33550 + ModelTiepoint 33922, or ModelTransformation 34264)";
        return false;
    }
    if (!std::isfinite(a00_) || !std::isfinite(a01_) || !std::isfinite(raw_t0) ||
        !std::isfinite(a10_) || !std::isfinite(a11_) || !std::isfinite(raw_t1)) {
        error = std::string(label) + ": non-finite GeoTIFF transform";
        return false;
    }
    const double det = a00_ * a11_ - a01_ * a10_;
    if (!std::isfinite(det) || std::abs(det) < 1e-18) { error = std::string(label) + ": singular GeoTIFF transform"; return false; }
    const double off = pixel_is_point_ ? 0.0 : 0.5;
    t0_ = raw_t0 + a00_ * off + a01_ * off;
    t1_ = raw_t1 + a10_ * off + a11_ * off;
    inv00_ = a11_ / det;
    inv01_ = -a01_ / det;
    inv10_ = -a10_ / det;
    inv11_ = a00_ / det;

    info_.pixel_scale_x = core::detmath::hypot(a00_, a10_);
    info_.pixel_scale_y = core::detmath::hypot(a01_, a11_);
    if (!(info_.pixel_scale_x > 0.0) || !(info_.pixel_scale_y > 0.0)) { error = std::string(label) + ": zero pixel scale"; return false; }

    // Bounding box in CRS units over the raster extent.
    const double c_lo = pixel_is_point_ ? 0.0 : -0.5;
    const double c_hi = static_cast<double>(info_.width) - (pixel_is_point_ ? 1.0 : 0.5);
    const double r_lo = pixel_is_point_ ? 0.0 : -0.5;
    const double r_hi = static_cast<double>(info_.height) - (pixel_is_point_ ? 1.0 : 0.5);
    const double corners[4][2] = {{c_lo, r_lo}, {c_hi, r_lo}, {c_lo, r_hi}, {c_hi, r_hi}};
    info_.min_east = std::numeric_limits<double>::infinity();
    info_.max_east = -std::numeric_limits<double>::infinity();
    info_.min_north = std::numeric_limits<double>::infinity();
    info_.max_north = -std::numeric_limits<double>::infinity();
    for (const auto& c : corners) {
        double e = 0, n = 0;
        pixel_to_crs(c[0], c[1], e, n);
        info_.min_east = std::min(info_.min_east, e);
        info_.max_east = std::max(info_.max_east, e);
        info_.min_north = std::min(info_.min_north, n);
        info_.max_north = std::max(info_.max_north, n);
    }

    // Optional GDAL_NODATA tag (42113).
    std::string nd_str;
    if (read_ascii_tag(r, tags, 42113, nd_str)) {
        std::string_view sv(nd_str);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        double nd = 0;
        if (parse_double_strict(sv, nd)) {
            info_.has_nodata = true;
            info_.nodata = nd;
        }
    }
    return true;
}

bool GeoTiffSheet::covers_crs(double east, double north) const noexcept {
    return east >= info_.min_east - 1e-6 && east <= info_.max_east + 1e-6 &&
           north >= info_.min_north - 1e-6 && north <= info_.max_north + 1e-6;
}

void GeoTiffSheet::crs_to_pixel(double east, double north, double& px, double& py) const noexcept {
    const double de = east - t0_, dn = north - t1_;
    px = inv00_ * de + inv01_ * dn;
    py = inv10_ * de + inv11_ * dn;
}

void GeoTiffSheet::pixel_to_crs(double px, double py, double& east, double& north) const noexcept {
    east = a00_ * px + a01_ * py + t0_;
    north = a10_ * px + a11_ * py + t1_;
}

bool GeoTiffSheet::decode_chunk(std::uint64_t idx, GeoTiffWorkerCache& cache, const float*& samples, std::uint32_t& rows, std::string& error) const {
    for (GeoTiffWorkerCache::Slot& s : cache.slots) {
        if (s.owner == this && s.chunk_index == idx) {
            s.tick = ++cache.clock;
            samples = s.samples.data();
            rows = s.rows;
            return true;
        }
    }
    std::size_t victim = 0;
    for (std::size_t i = 1; i < GeoTiffWorkerCache::kSlots; ++i)
        if (cache.slots[i].tick < cache.slots[victim].tick) victim = i;

    const std::span<const std::uint8_t> bytes = mapped_.is_open() ? mapped_.bytes() : mem_;
    const std::uint64_t off = offsets_[static_cast<std::size_t>(idx)];
    const std::uint64_t cnt = counts_[static_cast<std::size_t>(idx)];
    const std::uint32_t y0 = static_cast<std::uint32_t>((idx / chunks_across_) * chunk_h_);
    rows = info_.tiled ? chunk_h_ : std::min(chunk_h_, info_.height - y0);
    const std::size_t sample_bytes = info_.bits_per_sample / 8u;
    const std::size_t expected = std::size_t{chunk_w_} * rows * sample_bytes;
    const std::span<const std::uint8_t> in = bytes.subspan(static_cast<std::size_t>(off), static_cast<std::size_t>(cnt));

    std::vector<std::uint8_t>& raw = cache.scratch;
    raw.clear();
    bool ok = true;
    std::string derr;
    if (info_.compression == 1) {
        if (in.size() < expected) { derr = "uncompressed chunk shorter than expected"; ok = false; }
        else raw.assign(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(expected));
    } else if (info_.compression == 5) {
        ok = decode_tiff_lzw(in, raw, expected, derr);
    } else {
        ok = assets::zlib_decompress(in, raw, derr, expected);
    }
    if (!ok || raw.size() < expected) {
        error = info_.path + ": chunk " + std::to_string(idx) + " failed to decode" + (derr.empty() ? "" : ": " + derr);
        return false;
    }

    GeoTiffWorkerCache::Slot& slot = cache.slots[victim];
    slot.owner = nullptr;
    slot.samples.resize(std::size_t{chunk_w_} * rows);
    const std::uint32_t cw = chunk_w_;
    if (info_.bits_per_sample == 32) {
        if (predictor_ == 3) {
            for (std::uint32_t y = 0; y < rows; ++y) {
                std::uint8_t* row = raw.data() + std::size_t{y} * cw * 4u;
                for (std::size_t k = 1; k < std::size_t{cw} * 4u; ++k) row[k] = static_cast<std::uint8_t>(row[k] + row[k - 1]);
                for (std::uint32_t x = 0; x < cw; ++x) {
                    const std::uint32_t bits = (std::uint32_t{row[x]} << 24) |
                                               (std::uint32_t{row[std::size_t{cw} + x]} << 16) |
                                               (std::uint32_t{row[std::size_t{cw} * 2u + x]} << 8) |
                                               std::uint32_t{row[std::size_t{cw} * 3u + x]};
                    float f = 0;
                    std::memcpy(&f, &bits, 4);
                    slot.samples[std::size_t{y} * cw + x] = f;
                }
            }
        } else {
            for (std::uint32_t y = 0; y < rows; ++y) {
                const std::uint8_t* row = raw.data() + std::size_t{y} * cw * 4u;
                std::uint32_t acc = 0;
                for (std::uint32_t x = 0; x < cw; ++x) {
                    const std::uint8_t* p = row + std::size_t{x} * 4u;
                    std::uint32_t bits = big_endian_
                        ? (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3]
                        : (std::uint32_t{p[3]} << 24) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[1]} << 8) | p[0];
                    if (predictor_ == 2) { acc += bits; bits = acc; }
                    float f = 0;
                    std::memcpy(&f, &bits, 4);
                    slot.samples[std::size_t{y} * cw + x] = f;
                }
            }
        }
    } else {
        const bool is_signed = info_.sample_format == 2;
        for (std::uint32_t y = 0; y < rows; ++y) {
            const std::uint8_t* row = raw.data() + std::size_t{y} * cw * 2u;
            std::uint16_t acc = 0;
            for (std::uint32_t x = 0; x < cw; ++x) {
                const std::uint8_t* p = row + std::size_t{x} * 2u;
                std::uint16_t u = static_cast<std::uint16_t>(big_endian_ ? (std::uint32_t{p[0]} << 8) | p[1] : p[0] | (std::uint32_t{p[1]} << 8));
                if (predictor_ == 2) { acc = static_cast<std::uint16_t>(acc + u); u = acc; }
                slot.samples[std::size_t{y} * cw + x] = is_signed ? static_cast<float>(static_cast<std::int16_t>(u)) : static_cast<float>(u);
            }
        }
    }
    slot.owner = this;
    slot.chunk_index = idx;
    slot.rows = rows;
    slot.tick = ++cache.clock;
    samples = slot.samples.data();
    return true;
}

bool GeoTiffSheet::sample_pixel(std::int64_t cx, std::int64_t cy, GeoTiffWorkerCache& cache, double& out, std::string& error) const {
    if (cx < 0 || cy < 0 || cx >= info_.width || cy >= info_.height) {
        out = std::numeric_limits<double>::quiet_NaN();
        return true;
    }
    const std::uint64_t tx = static_cast<std::uint64_t>(cx) / chunk_w_;
    const std::uint64_t ty = static_cast<std::uint64_t>(cy) / chunk_h_;
    const std::uint64_t idx = ty * chunks_across_ + tx;
    const float* samples = nullptr;
    std::uint32_t rows = 0;
    if (!decode_chunk(idx, cache, samples, rows, error)) return false;
    const std::uint32_t lx = static_cast<std::uint32_t>(cx) % chunk_w_;
    const std::uint32_t ly = static_cast<std::uint32_t>(cy) % chunk_h_;
    if (ly >= rows) { out = std::numeric_limits<double>::quiet_NaN(); return true; }
    const float v = samples[std::size_t{ly} * chunk_w_ + lx];
    out = is_nodata_sample(v, info_.has_nodata, info_.nodata) ? std::numeric_limits<double>::quiet_NaN() : static_cast<double>(v);
    return true;
}

bool GeoTiffSheet::sample_crs(double east, double north, double out_step_crs, GeoTiffWorkerCache& cache, double& out, std::string& error) const {
    out = std::numeric_limits<double>::quiet_NaN();
    double px = 0, py = 0;
    crs_to_pixel(east, north, px, py);
    const double pad = pixel_is_point_ ? 1e-6 : 0.5 + 1e-6;
    if (px < -pad || py < -pad || px > static_cast<double>(info_.width - 1) + pad || py > static_cast<double>(info_.height - 1) + pad) return true;
    const double cpx = std::clamp(px, 0.0, static_cast<double>(info_.width - 1));
    const double cpy = std::clamp(py, 0.0, static_cast<double>(info_.height - 1));

    auto bilinear = [&](double x, double y, double& val) -> bool {
        const std::int64_t x0 = core::saturate_cast<std::int64_t>(std::floor(x));
        const std::int64_t y0 = core::saturate_cast<std::int64_t>(std::floor(y));
        const std::int64_t x1 = std::min<std::int64_t>(x0 + 1, static_cast<std::int64_t>(info_.width) - 1);
        const std::int64_t y1 = std::min<std::int64_t>(y0 + 1, static_cast<std::int64_t>(info_.height) - 1);
        const double fx = x - static_cast<double>(x0), fy = y - static_cast<double>(y0);
        if (fx <= 1e-9 && fy <= 1e-9) return sample_pixel(x0, y0, cache, val, error);
        double v00 = 0, v10 = 0, v01 = 0, v11 = 0;
        if (!sample_pixel(x0, y0, cache, v00, error) || !sample_pixel(x1, y0, cache, v10, error) ||
            !sample_pixel(x0, y1, cache, v01, error) || !sample_pixel(x1, y1, cache, v11, error)) return false;
        const double w[4] = {(1.0 - fx) * (1.0 - fy), fx * (1.0 - fy), (1.0 - fx) * fy, fx * fy};
        const double v[4] = {v00, v10, v01, v11};
        double sum = 0, wsum = 0;
        for (int k = 0; k < 4; ++k) {
            if (std::isfinite(v[k])) { sum += w[k] * v[k]; wsum += w[k]; }
        }
        val = wsum >= 0.5 ? (sum / wsum) : std::numeric_limits<double>::quiet_NaN();
        return true;
    };

    const double sheet_step = std::min(info_.pixel_scale_x, info_.pixel_scale_y);
    if (out_step_crs <= sheet_step * 1.25) return bilinear(cpx, cpy, out);

    // Downsampling: ridge-preserving sampling over the output cell footprint without smoothing past one sample.
    double center = std::numeric_limits<double>::quiet_NaN();
    if (!bilinear(cpx, cpy, center)) return false;
    const double rx = std::min(16.0, 0.5 * out_step_crs / info_.pixel_scale_x);
    const double ry = std::min(16.0, 0.5 * out_step_crs / info_.pixel_scale_y);
    const std::int64_t ix0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(cpx - rx)));
    const std::int64_t ix1 = std::min<std::int64_t>(static_cast<std::int64_t>(info_.width) - 1, core::saturate_cast<std::int64_t>(std::ceil(cpx + rx)));
    const std::int64_t iy0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(cpy - ry)));
    const std::int64_t iy1 = std::min<std::int64_t>(static_cast<std::int64_t>(info_.height) - 1, core::saturate_cast<std::int64_t>(std::ceil(cpy + ry)));
    double sum = 0, hi = -std::numeric_limits<double>::infinity(), lo = std::numeric_limits<double>::infinity();
    double edge_sum = 0;
    std::uint64_t cnt = 0, edge_cnt = 0;
    for (std::int64_t iy = iy0; iy <= iy1; ++iy) {
        for (std::int64_t ix = ix0; ix <= ix1; ++ix) {
            double v = 0;
            if (!sample_pixel(ix, iy, cache, v, error)) return false;
            if (!std::isfinite(v)) continue;
            sum += v;
            hi = std::max(hi, v);
            lo = std::min(lo, v);
            ++cnt;
            if (ix == ix0 || ix == ix1 || iy == iy0 || iy == iy1) { edge_sum += v; ++edge_cnt; }
        }
    }
    if (cnt == 0) return true;
    const double mean = sum / static_cast<double>(cnt);
    const double span = hi - lo;
    const double base_val = std::isfinite(center) ? center : mean;
    if (span <= 1e-6 || edge_cnt == 0) { out = base_val; return true; }
    const double edge_mean = edge_sum / static_cast<double>(edge_cnt);
    const double up = hi - mean, down = mean - lo;
    if (hi > edge_mean && up > down * 1.35) {
        const double asym = std::clamp((up - down) / span, 0.0, 1.0);
        out = base_val + (hi - base_val) * asym;
    } else if (lo < edge_mean && down > up * 1.35) {
        const double asym = std::clamp((down - up) / span, 0.0, 1.0);
        out = base_val + (lo - base_val) * asym;
    } else {
        out = base_val;
    }
    return true;
}

bool GeoTiffSheet::scan_range(double min_e, double max_e, double min_n, double max_n, double& min_h, double& max_h, std::uint64_t& valid_count, std::string& error) const {
    if (max_e < info_.min_east || min_e > info_.max_east || max_n < info_.min_north || min_n > info_.max_north) return true;
    const double pts[4][2] = {{min_e, min_n}, {max_e, min_n}, {min_e, max_n}, {max_e, max_n}};
    double px_min = std::numeric_limits<double>::infinity(), px_max = -std::numeric_limits<double>::infinity();
    double py_min = std::numeric_limits<double>::infinity(), py_max = -std::numeric_limits<double>::infinity();
    for (const auto& p : pts) {
        double px = 0, py = 0;
        crs_to_pixel(p[0], p[1], px, py);
        px_min = std::min(px_min, px); px_max = std::max(px_max, px);
        py_min = std::min(py_min, py); py_max = std::max(py_max, py);
    }
    const std::int64_t x0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(px_min)));
    const std::int64_t x1 = std::min<std::int64_t>(static_cast<std::int64_t>(info_.width) - 1, core::saturate_cast<std::int64_t>(std::ceil(px_max)));
    const std::int64_t y0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(py_min)));
    const std::int64_t y1 = std::min<std::int64_t>(static_cast<std::int64_t>(info_.height) - 1, core::saturate_cast<std::int64_t>(std::ceil(py_max)));
    if (x0 > x1 || y0 > y1) return true;

    GeoTiffWorkerCache cache;
    const std::uint64_t tx0 = static_cast<std::uint64_t>(x0) / chunk_w_, tx1 = static_cast<std::uint64_t>(x1) / chunk_w_;
    const std::uint64_t ty0 = static_cast<std::uint64_t>(y0) / chunk_h_, ty1 = static_cast<std::uint64_t>(y1) / chunk_h_;
    for (std::uint64_t ty = ty0; ty <= ty1; ++ty) {
        for (std::uint64_t tx = tx0; tx <= tx1; ++tx) {
            const std::uint64_t idx = ty * chunks_across_ + tx;
            const float* samples = nullptr;
            std::uint32_t rows = 0;
            if (!decode_chunk(idx, cache, samples, rows, error)) return false;
            const std::int64_t cx0 = static_cast<std::int64_t>(tx * chunk_w_);
            const std::int64_t cy0 = static_cast<std::int64_t>(ty * chunk_h_);
            const std::int64_t lx0 = std::max<std::int64_t>(0, x0 - cx0);
            const std::int64_t lx1 = std::min<std::int64_t>(static_cast<std::int64_t>(chunk_w_) - 1, x1 - cx0);
            const std::int64_t ly0 = std::max<std::int64_t>(0, y0 - cy0);
            const std::int64_t ly1 = std::min<std::int64_t>(static_cast<std::int64_t>(rows) - 1, y1 - cy0);
            for (std::int64_t ly = ly0; ly <= ly1; ++ly) {
                for (std::int64_t lx = lx0; lx <= lx1; ++lx) {
                    const float v = samples[static_cast<std::size_t>(ly) * chunk_w_ + static_cast<std::size_t>(lx)];
                    if (is_nodata_sample(v, info_.has_nodata, info_.nodata)) continue;
                    const double d = static_cast<double>(v);
                    min_h = std::min(min_h, d);
                    max_h = std::max(max_h, d);
                    ++valid_count;
                }
            }
        }
        if (mapped_.is_open() && (ty & 7u) == 7u) mapped_.unload();
    }
    if (mapped_.is_open()) mapped_.unload();
    return true;
}

bool XyzSheet::open_file(std::string_view path, std::string& error) {
    mapped_.close();
    mem_ = {};
    platform::FileInfo fi;
    if (!platform::stat(path, fi) || fi.directory) { error = "cannot stat XYZ file " + std::string(path); return false; }
    if (fi.size > kMaxXyzFileBytes) { error = std::string(path) + ": XYZ file exceeds 16 GiB limit"; return false; }
    if (!mapped_.open(path)) { error = "cannot open XYZ file " + std::string(path); return false; }
    return scan_stream(mapped_.bytes(), path, error);
}

bool XyzSheet::open_memory(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error) {
    mapped_.close();
    mem_ = bytes;
    if (bytes.size() > kMaxXyzFileBytes) { error = std::string(label) + ": XYZ file exceeds 16 GiB limit"; return false; }
    return scan_stream(mem_, label, error);
}

void XyzSheet::unload_pages() const noexcept {
    if (mapped_.is_open()) mapped_.unload();
}

bool XyzSheet::scan_stream(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error) {
    info_ = SurveySheetInfo{};
    info_.path = std::string(label);
    info_.kind = SurveySheetKind::Xyz;
    info_.min_east = std::numeric_limits<double>::infinity();
    info_.max_east = -std::numeric_limits<double>::infinity();
    info_.min_north = std::numeric_limits<double>::infinity();
    info_.max_north = -std::numeric_limits<double>::infinity();
    min_h_ = std::numeric_limits<double>::infinity();
    max_h_ = -std::numeric_limits<double>::infinity();

    std::size_t pos = 0;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) pos = 3;
    std::uint64_t line_no = 0;
    bool saw_data = false, saw_header = false;
    bool has_prev = false;
    double prev_e = 0, prev_n = 0;
    double step_e = std::numeric_limits<double>::infinity(), step_n = std::numeric_limits<double>::infinity();
    std::size_t last_unload = 0;

    while (pos < bytes.size()) {
        ++line_no;
        std::size_t end = pos;
        while (end < bytes.size() && bytes[end] != '\n') {
            if (end - pos > kMaxXyzLineBytes) {
                error = std::string(label) + ":" + std::to_string(line_no) + ": line exceeds " + std::to_string(kMaxXyzLineBytes) + " bytes";
                return false;
            }
            ++end;
        }
        std::size_t trim = end;
        if (trim > pos && bytes[trim - 1] == '\r') --trim;
        const std::string_view line(reinterpret_cast<const char*>(bytes.data() + pos), trim - pos);
        pos = end < bytes.size() ? end + 1 : end;
        if (mapped_.is_open() && pos - last_unload >= 4u * 1024u * 1024u) {
            mapped_.unload(last_unload, pos - last_unload);
            last_unload = pos;
        }
        std::size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        if (first >= line.size() || line[first] == '#') continue;

        std::array<std::string_view, kMaxXyzColumns> toks{};
        std::size_t ntoks = 0;
        if (!split_xyz_tokens(line.substr(first), toks, ntoks)) {
            error = std::string(label) + ":" + std::to_string(line_no) + ": exceeds " + std::to_string(kMaxXyzColumns) + " columns";
            return false;
        }
        if (ntoks < 3) {
            error = std::string(label) + ":" + std::to_string(line_no) + ": expected east, north, elevation (got " + std::to_string(ntoks) + " columns)";
            return false;
        }
        double e = 0, n = 0, h = 0;
        if (!parse_double_strict(toks[0], e) || !parse_double_strict(toks[1], n) || !parse_double_strict(toks[2], h)) {
            if (!saw_data && !saw_header && (has_alpha(toks[0]) || has_alpha(toks[1]) || has_alpha(toks[2]))) {
                saw_header = true;
                continue;
            }
            error = std::string(label) + ":" + std::to_string(line_no) + ": malformed or non-finite XYZ coordinate";
            return false;
        }
        saw_data = true;
        ++info_.point_count;
        info_.min_east = std::min(info_.min_east, e);
        info_.max_east = std::max(info_.max_east, e);
        info_.min_north = std::min(info_.min_north, n);
        info_.max_north = std::max(info_.max_north, n);
        min_h_ = std::min(min_h_, h);
        max_h_ = std::max(max_h_, h);
        if (has_prev) {
            const double de = std::abs(e - prev_e), dn = std::abs(n - prev_n);
            if (de > 1e-6 && de < step_e) step_e = de;
            if (dn > 1e-6 && dn < step_n) step_n = dn;
        }
        prev_e = e; prev_n = n; has_prev = true;
    }
    if (mapped_.is_open()) mapped_.unload();
    if (!saw_data) { error = std::string(label) + ": XYZ file holds no points"; return false; }
    info_.pixel_scale_x = std::isfinite(step_e) ? step_e : 1.0;
    info_.pixel_scale_y = std::isfinite(step_n) ? step_n : info_.pixel_scale_x;
    return true;
}

bool XyzSheet::covers_crs(double east, double north) const noexcept {
    const double px = info_.pixel_scale_x * 0.5 + 1e-6, py = info_.pixel_scale_y * 0.5 + 1e-6;
    return east >= info_.min_east - px && east <= info_.max_east + px &&
           north >= info_.min_north - py && north <= info_.max_north + py;
}

bool XyzSheet::scan_range(double min_e, double max_e, double min_n, double max_n, double& min_h, double& max_h, std::uint64_t& valid_count, std::string& error) const {
    if (max_e < info_.min_east - info_.pixel_scale_x || min_e > info_.max_east + info_.pixel_scale_x ||
        max_n < info_.min_north - info_.pixel_scale_y || min_n > info_.max_north + info_.pixel_scale_y) return true;
    const std::span<const std::uint8_t> bytes = mapped_.is_open() ? mapped_.bytes() : mem_;
    std::size_t pos = (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) ? 3u : 0u;
    std::size_t last_unload = 0;
    while (pos < bytes.size()) {
        std::size_t end = pos;
        while (end < bytes.size() && bytes[end] != '\n') ++end;
        const std::size_t trim = (end > pos && bytes[end - 1] == '\r') ? end - 1 : end;
        const std::string_view line(reinterpret_cast<const char*>(bytes.data() + pos), trim - pos);
        pos = end < bytes.size() ? end + 1 : end;
        if (mapped_.is_open() && pos - last_unload >= 4u * 1024u * 1024u) {
            mapped_.unload(last_unload, pos - last_unload);
            last_unload = pos;
        }
        std::size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        if (first >= line.size() || line[first] == '#') continue;
        std::array<std::string_view, kMaxXyzColumns> toks{};
        std::size_t ntoks = 0;
        if (!split_xyz_tokens(line.substr(first), toks, ntoks) || ntoks < 3) continue;
        double e = 0, n = 0, h = 0;
        if (!parse_double_strict(toks[0], e) || !parse_double_strict(toks[1], n) || !parse_double_strict(toks[2], h)) continue;
        if (e < min_e - info_.pixel_scale_x || e > max_e + info_.pixel_scale_x || n < min_n - info_.pixel_scale_y || n > max_n + info_.pixel_scale_y) continue;
        min_h = std::min(min_h, h);
        max_h = std::max(max_h, h);
        ++valid_count;
    }
    if (mapped_.is_open()) mapped_.unload();
    (void)error;
    return true;
}

bool XyzSheet::rasterize_band(double min_e, double max_e, double min_n, double max_n,
                              std::uint32_t grid_w, std::uint32_t grid_h, double origin_e, double origin_n, double step_e, double step_n,
                              std::vector<float>& band_out, std::string& error) const {
    const std::size_t cells = std::size_t{grid_w} * grid_h;
    band_out.assign(cells, std::numeric_limits<float>::quiet_NaN());
    if (max_e < info_.min_east - info_.pixel_scale_x || min_e > info_.max_east + info_.pixel_scale_x ||
        max_n < info_.min_north - info_.pixel_scale_y || min_n > info_.max_north + info_.pixel_scale_y) return true;
    const double rad_e = std::max(info_.pixel_scale_x, step_e) * 1.05;
    const double rad_n = std::max(info_.pixel_scale_y, step_n) * 1.05;
    std::vector<double> wsum(cells, 0.0), vsum(cells, 0.0);
    std::vector<std::uint8_t> exact(cells, 0);

    const std::span<const std::uint8_t> bytes = mapped_.is_open() ? mapped_.bytes() : mem_;
    std::size_t pos = (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) ? 3u : 0u;
    std::size_t last_unload = 0;
    while (pos < bytes.size()) {
        std::size_t end = pos;
        while (end < bytes.size() && bytes[end] != '\n') ++end;
        const std::size_t trim = (end > pos && bytes[end - 1] == '\r') ? end - 1 : end;
        const std::string_view line(reinterpret_cast<const char*>(bytes.data() + pos), trim - pos);
        pos = end < bytes.size() ? end + 1 : end;
        if (mapped_.is_open() && pos - last_unload >= 4u * 1024u * 1024u) {
            mapped_.unload(last_unload, pos - last_unload);
            last_unload = pos;
        }
        std::size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        if (first >= line.size() || line[first] == '#') continue;
        std::array<std::string_view, kMaxXyzColumns> toks{};
        std::size_t ntoks = 0;
        if (!split_xyz_tokens(line.substr(first), toks, ntoks) || ntoks < 3) continue;
        double e = 0, n = 0, h = 0;
        if (!parse_double_strict(toks[0], e) || !parse_double_strict(toks[1], n) || !parse_double_strict(toks[2], h)) continue;
        if (e < min_e - rad_e || e > max_e + rad_e || n < min_n - rad_n || n > max_n + rad_n) continue;

        // Grid row 0 is at origin_n (north), row increases southward (-step_n per row).
        const double gx = (e - origin_e) / step_e;
        const double gz = (origin_n - n) / step_n;
        const std::int64_t ix0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(gx - rad_e / step_e)));
        const std::int64_t ix1 = std::min<std::int64_t>(static_cast<std::int64_t>(grid_w) - 1, core::saturate_cast<std::int64_t>(std::ceil(gx + rad_e / step_e)));
        const std::int64_t iz0 = std::max<std::int64_t>(0, core::saturate_cast<std::int64_t>(std::floor(gz - rad_n / step_n)));
        const std::int64_t iz1 = std::min<std::int64_t>(static_cast<std::int64_t>(grid_h) - 1, core::saturate_cast<std::int64_t>(std::ceil(gz + rad_n / step_n)));
        for (std::int64_t iz = iz0; iz <= iz1; ++iz) {
            const double cell_n = origin_n - static_cast<double>(iz) * step_n;
            const double dn = std::abs(n - cell_n);
            if (dn > rad_n) continue;
            for (std::int64_t ix = ix0; ix <= ix1; ++ix) {
                const double cell_e = origin_e + static_cast<double>(ix) * step_e;
                const double de = std::abs(e - cell_e);
                if (de > rad_e) continue;
                const std::size_t idx = static_cast<std::size_t>(iz) * grid_w + static_cast<std::size_t>(ix);
                const double d2 = de * de + dn * dn;
                if (d2 <= 1e-12 * step_e * step_e) {
                    exact[idx] = 1;
                    vsum[idx] = h;
                    wsum[idx] = 1.0;
                } else if (!exact[idx]) {
                    const double wx = std::max(0.0, 1.0 - de / rad_e);
                    const double wz = std::max(0.0, 1.0 - dn / rad_n);
                    const double w = wx * wz;
                    if (w > 0.0) { vsum[idx] += w * h; wsum[idx] += w; }
                }
            }
        }
    }
    if (mapped_.is_open()) mapped_.unload();
    for (std::size_t i = 0; i < cells; ++i)
        if (wsum[i] > 0.0) band_out[i] = static_cast<float>(vsum[i] / wsum[i]);
    (void)error;
    return true;
}

bool expand_survey_paths(std::span<const std::string> raw_paths, std::vector<std::string>& out, std::string& error) {
    out.clear();
    std::set<std::string> seen;
    auto is_sheet = [](std::string_view name) {
        const std::string low = lower_ascii(name);
        return low.ends_with(".tif") || low.ends_with(".tiff") || low.ends_with(".xyz");
    };
    for (const std::string& raw : raw_paths) {
        if (raw.empty()) continue;
        if (platform::is_directory(raw)) {
            std::vector<platform::FileInfo> entries;
            if (!platform::list_directory(raw, entries)) { error = "cannot list folder " + raw; return false; }
            std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
            for (const platform::FileInfo& e : entries) {
                if (!e.directory && is_sheet(e.name)) {
                    const std::string p = platform::normalize(platform::join(raw, e.name));
                    if (seen.insert(p).second) out.push_back(p);
                }
            }
        } else if (platform::exists(raw)) {
            const std::string p = platform::normalize(raw);
            if (!is_sheet(p)) { error = raw + ": expected .tif, .tiff or .xyz elevation sheet"; return false; }
            if (seen.insert(p).second) out.push_back(p);
        } else {
            error = "elevation sheet not found: " + raw;
            return false;
        }
    }
    std::sort(out.begin(), out.end());
    return true;
}

}  // namespace jage::terrain::detail
