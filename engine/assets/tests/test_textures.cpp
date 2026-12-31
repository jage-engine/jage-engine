#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string fixtures() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures"));
}
bool load(const std::string& name, std::vector<std::uint8_t>& out) { return p::read_file(p::join(fixtures(), name), out); }
// Compares an image with a reference RGBA8 dump; floating-point images are compared as 0..1 * 255.
std::size_t compare(const a::Image& img, const std::vector<std::uint8_t>& ref, int tolerance, bool skip_alpha = false, bool encode_srgb = false) {
    if (ref.size() != static_cast<std::size_t>(img.width) * img.height * 4) return ref.size() + 1;
    a::Image rgba8;
    if (encode_srgb) {
        a::Image lin;
        a::convert(img, a::PixelFormat::RGBA32F, lin);
        auto* f = reinterpret_cast<float*>(lin.pixels.data());
        for (std::size_t i = 0; i < lin.pixels.size() / 4; ++i) if (i % 4 != 3) f[i] = a::linear_to_srgb(f[i]);
        a::convert(lin, a::PixelFormat::RGBA8, rgba8);
    } else {
        a::convert(img, a::PixelFormat::RGBA8, rgba8);
    }
    std::size_t bad = 0;
    for (std::size_t i = 0; i < ref.size(); ++i) {
        if (skip_alpha && i % 4 == 3) continue;
        if (std::abs(static_cast<int>(rgba8.pixels[i]) - static_cast<int>(ref[i])) > tolerance) ++bad;
    }
    return bad;
}
bool check_fixture(const char* file, int tolerance, std::uint32_t w = 48, std::uint32_t h = 40, const char* reference = nullptr, bool skip_alpha = false, bool encode_srgb = false) {
    std::vector<std::uint8_t> bytes, ref;
    a::Image img;
    std::string error;
    if (!load(file, bytes)) { std::printf("    missing fixture %s\n", file); return false; }
    if (!a::decode_image(bytes, img, error)) { std::printf("    %s: %s\n", file, error.c_str()); return false; }
    if (img.width != w || img.height != h) { std::printf("    %s: %ux%u\n", file, img.width, img.height); return false; }
    if (!load(reference != nullptr ? reference : (std::string(file) + ".rgba").c_str(), ref)) { std::printf("    missing reference for %s\n", file); return false; }
    const std::size_t bad = compare(img, ref, tolerance, skip_alpha, encode_srgb);
    if (bad != 0) std::printf("    %s: %zu samples beyond tolerance %d\n", file, bad, tolerance);
    return bad == 0;
}
}  // namespace

// first in the group: eight threads reach the first fixed-Huffman block of the process together
JAGE_TEST(inflate, the_fixed_tables_are_built_once_for_threads_that_arrive_together) {
    const std::uint8_t fixed[] = {0x78, 0xda, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x27, 0x01, 0x68, 0x03, 0x08, 0xb1};
    std::atomic<bool> go{false};
    std::atomic<int> good{0};
    std::vector<jage::test::Thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&] {
            while (!go.load()) {}
            std::vector<std::uint8_t> out;
            std::string error;
            if (a::zlib_decompress(fixed, out, error) && std::string(out.begin(), out.end()) == "hello hello hello hello") good.fetch_add(1);
        });
    go.store(true);
    for (auto& t : threads) t.join();
    JAGE_CHECK(good.load() == 8);
}

JAGE_TEST(inflate, stored_fixed_and_dynamic_blocks) {
    // "hello hello hello hello" compressed by zlib at level 9: a fixed-Huffman block with a back-reference
    const std::uint8_t fixed[] = {0x78, 0xda, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x27, 0x01, 0x68, 0x03, 0x08, 0xb1};
    std::vector<std::uint8_t> out;
    std::string error;
    JAGE_CHECK(a::zlib_decompress(fixed, out, error) && std::string(out.begin(), out.end()) == "hello hello hello hello");
    // a dynamic-Huffman block: a 462-byte pattern compressed by zlib at level 9
    std::string pattern;
    for (int i = 0; i < 300; ++i) pattern += static_cast<char>('a' + (i * 7) % 26);
    for (int i = 0; i < 3; ++i) pattern += "The quick brown fox jumps over the lazy dog 0123456789";
    const std::uint8_t dynamic[] = {0x78, 0xda, 0xed, 0xcb, 0x47, 0x11, 0x80, 0x30, 0x10, 0x00, 0x40, 0x2b, 0x27, 0x81, 0x5e, 0x7c, 0x60, 0x20, 0x95, 0x9e, 0x4b, 0x27, 0xa0, 0x1e, 0xde, 0x08, 0xe0, 0xc5, 0x7b, 0x67, 0xc9, 0x84, 0x91, 0x2d, 0x26, 0x89, 0xcd, 0x5d, 0xa3, 0x0a, 0x74, 0xd6, 0x07, 0x5f, 0xed, 0x29, 0x77, 0x4f, 0x7e, 0x79, 0xc9, 0x30, 0x09, 0x30, 0x61, 0x66, 0x2b, 0x50, 0x8b, 0x87, 0x02, 0x89, 0x09, 0x96, 0xb0, 0x6b, 0x07, 0x18, 0x85, 0x05, 0xff, 0xf0, 0x46, 0xae, 0x13, 0x38, 0x8e, 0x90, 0xe5, 0x45, 0x59, 0xd5, 0x4d, 0xdb, 0xf5, 0x5f, 0xae, 0x1b, 0x4a, 0xce, 0xb6, 0x5f};
    out.clear();
    JAGE_CHECK(a::zlib_decompress(dynamic, out, error) && std::string(out.begin(), out.end()) == pattern);
    // stored blocks through our own encoder round-trip, and the checksum catches corruption
    std::vector<std::uint8_t> z = a::zlib_store(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pattern.data()), pattern.size()));
    out.clear();
    JAGE_CHECK(a::zlib_decompress(z, out, error) && std::string(out.begin(), out.end()) == pattern);
    z[10] ^= 0xFF;
    out.clear();
    JAGE_CHECK(!a::zlib_decompress(z, out, error));
    JAGE_CHECK(a::crc32(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>("123456789"), 9)) == 0xCBF43926u);
}

JAGE_TEST(png, every_colour_type_depth_and_interlacing) {
    JAGE_CHECK(check_fixture("rgba8.png", 0));
    JAGE_CHECK(check_fixture("rgba16.png", 1));
    JAGE_CHECK(check_fixture("pal.png", 0));
    JAGE_CHECK(check_fixture("gray.png", 0));
    JAGE_CHECK(check_fixture("interlaced.png", 0));
    // our encoder round-trips 8 and 16 bit
    a::Image img;
    img.width = 5; img.height = 3; img.format = a::PixelFormat::RGBA8;
    for (int i = 0; i < 60; ++i) img.pixels.push_back(static_cast<std::uint8_t>(i * 4));
    a::Image back;
    std::string error;
    JAGE_CHECK(a::decode_png(a::encode_png(img), back, error) && back.pixels == img.pixels);
    a::Image img16;
    a::convert(img, a::PixelFormat::RGBA16, img16);
    JAGE_CHECK(a::decode_png(a::encode_png(img16), back, error) && back.format == a::PixelFormat::RGBA16 && back.pixels == img16.pixels);
}

namespace {
// A PNG of one colour type and depth from its raw scanlines, with a tRNS chunk
std::vector<std::uint8_t> png_with_key(std::uint32_t w, std::uint32_t h, std::uint8_t depth, std::uint8_t ctype, const std::vector<std::uint8_t>& rows, const std::vector<std::uint8_t>& trns) {
    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        const auto n = static_cast<std::uint32_t>(data.size());
        for (int i = 3; i >= 0; --i) out.push_back(static_cast<std::uint8_t>(n >> (i * 8)));
        std::vector<std::uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        out.insert(out.end(), body.begin(), body.end());
        const std::uint32_t crc = a::crc32(body);
        for (int i = 3; i >= 0; --i) out.push_back(static_cast<std::uint8_t>(crc >> (i * 8)));
    };
    std::vector<std::uint8_t> ihdr;
    for (const std::uint32_t v : {w, h}) for (int i = 3; i >= 0; --i) ihdr.push_back(static_cast<std::uint8_t>(v >> (i * 8)));
    ihdr.insert(ihdr.end(), {depth, ctype, 0, 0, 0});
    chunk("IHDR", ihdr);
    chunk("tRNS", trns);
    chunk("IDAT", a::zlib_store(rows));
    chunk("IEND", {});
    return out;
}
}  // namespace

// A tRNS key colour makes its pixels transparent at every depth: 16-bit grey and RGB compare all 16 bits, grey below 8 bits the raw sample
JAGE_TEST(png, a_trns_key_colour_is_transparent_at_sixteen_bits_and_below_eight) {
    a::Image img;
    std::string error;
    // 16-bit grey: 0x1234 keyed, 0x1235 (the same high byte) opaque
    JAGE_CHECK(a::decode_png(png_with_key(2, 1, 16, 0, {0, 0x12, 0x34, 0x12, 0x35}, {0x12, 0x34}), img, error) && img.format == a::PixelFormat::RGBA16);
    const auto alpha16 = [&](std::size_t px) { const auto* v = reinterpret_cast<const std::uint16_t*>(img.pixels.data()); return v[px * 4 + 3]; };
    std::printf("    16-bit grey: alpha %u %u\n", static_cast<unsigned>(alpha16(0)), static_cast<unsigned>(alpha16(1)));
    JAGE_CHECK(img.pixels.size() == 16 && alpha16(0) == 0 && alpha16(1) == 65535);
    // 16-bit RGB: the key in all three channels
    JAGE_CHECK(a::decode_png(png_with_key(2, 1, 16, 2, {0, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x01}, {0x01, 0x00, 0x02, 0x00, 0x03, 0x00}), img, error));
    std::printf("    16-bit RGB: alpha %u %u\n", static_cast<unsigned>(alpha16(0)), static_cast<unsigned>(alpha16(1)));
    JAGE_CHECK(img.pixels.size() == 16 && alpha16(0) == 0 && alpha16(1) == 65535);
    // 2-bit grey: samples 0 1 2 3 with 2 keyed
    JAGE_CHECK(a::decode_png(png_with_key(4, 1, 2, 0, {0, 0x1B}, {0x00, 0x02}), img, error) && img.format == a::PixelFormat::RGBA8);
    JAGE_CHECK(img.pixels.size() == 16 && img.pixels[3] == 255 && img.pixels[7] == 255 && img.pixels[11] == 0 && img.pixels[15] == 255 && img.pixels[8] == 170);
    // the 8-bit UI image keeps the key
    JAGE_CHECK(a::decode_image_rgba8(png_with_key(2, 1, 16, 0, {0, 0x12, 0x34, 0x12, 0x35}, {0x12, 0x34}), img, error) && img.pixels.size() == 8 && img.pixels[3] == 0 && img.pixels[7] == 255);
}

namespace {
struct Warnings { std::vector<std::string> lines; };
void keep_warnings(const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Warnings*>(user)->lines.emplace_back(d.message); }
}  // namespace

// An 8-bit reader (a UI image) refuses an EXR, HDR or float TIFF file with one warning naming the file and its format
JAGE_TEST(images, an_eight_bit_reader_refuses_a_float_image_with_one_warning_naming_file_and_format) {
    a::Image hdr;
    hdr.width = hdr.height = 2;
    hdr.format = a::PixelFormat::RGBA32F;
    hdr.srgb = false;
    hdr.pixels.assign(2 * 2 * 16, 0);
    const jage::test::TempDir dir_tmp_1("eight-bit-reader", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::pair<std::string, std::string> files[] = {{p::join(dir, "glow.exr"), "OpenEXR"}, {p::join(dir, "sky.hdr"), "HDR (Radiance)"}};
    JAGE_CHECK(p::write_file(files[0].first, a::encode_exr(hdr)) && p::write_file(files[1].first, a::encode_hdr(hdr)));
    for (const auto& [file, format] : files) {
        Warnings w;
        a::Image img;
        jage::core::set_diagnostic_sink(&keep_warnings, &w);
        const bool loaded = a::load_image_rgba8(file, img, "script-ui");
        jage::test::install_sink();
        std::printf("    %s\n", w.lines.empty() ? "no warning" : w.lines[0].c_str());
        JAGE_CHECK(!loaded && w.lines.size() == 1 && w.lines[0].find(file) != std::string::npos && w.lines[0].find(format) != std::string::npos);
    }
    (void)p::remove_directory(dir);
}

// A PNG for an independent inflater (assets.textures.png_zlib, Python's zlib) with its filtered rows: one row of 16384 random pixels
// holding a 600-byte block repeated 32768 bytes on (the window's farthest match) and a run of 300 bytes (matches of 258, the longest).
JAGE_TEST(png_stream, a_png_with_the_farthest_and_the_longest_match_is_written_for_zlib) {
    std::string dir;
    if (!p::get_env("JAGE_PNG_STREAM_OUT", dir)) { std::printf("    JAGE_PNG_STREAM_OUT unset: skipped\n"); return; }
    a::Image img;
    img.width = 16384;
    img.height = 1;
    img.format = a::PixelFormat::RGBA8;
    img.pixels.resize(65536);
    std::uint32_t s = 2026;
    for (std::uint8_t& b : img.pixels) { s = s * 1664525u + 1013904223u; b = static_cast<std::uint8_t>(s >> 24); }
    std::copy_n(img.pixels.begin() + 1000, 600, img.pixels.begin() + 1000 + 32768);
    std::fill_n(img.pixels.begin() + 50000, 300, std::uint8_t{0x55});
    const std::vector<std::uint8_t> png = a::encode_png(img), rows = a::png_rows(img);
    a::Image back;
    std::string error;
    JAGE_CHECK(a::decode_png(png, back, error) && back.pixels == img.pixels);
    JAGE_CHECK(p::create_directories(dir) && p::write_file(p::join(dir, "synthetic.png"), png) && p::write_file(p::join(dir, "synthetic.rows"), rows));
}

JAGE_TEST(tga, raw_and_rle) {
    JAGE_CHECK(check_fixture("tga_raw.tga", 0));
    JAGE_CHECK(check_fixture("tga_rle.tga", 0));
    a::Image img;
    img.width = 4; img.height = 2; img.format = a::PixelFormat::RGBA8;
    for (int i = 0; i < 32; ++i) img.pixels.push_back(static_cast<std::uint8_t>(255 - i));
    a::Image back;
    std::string error;
    JAGE_CHECK(a::decode_tga(a::encode_tga(img), back, error) && back.pixels == img.pixels);
}

namespace {
// A fixture against its twin, ImageMagick's decoding of it as PNG (tiff_bmp_fixtures.py next to this file): same size, format and samples.
bool matches_twin(const std::string& file, int tolerance = 0) {
    std::vector<std::uint8_t> bytes, png;
    a::Image img, twin;
    std::string error;
    if (!load(file, bytes) || !load(file + ".png", png)) { std::printf("    missing fixture %s\n", file.c_str()); return false; }
    if (!a::decode_image(bytes, img, error)) { std::printf("    %s: %s\n", file.c_str(), error.c_str()); return false; }
    if (!a::decode_png(png, twin, error)) { std::printf("    %s.png: %s\n", file.c_str(), error.c_str()); return false; }
    if (img.width != twin.width || img.height != twin.height || img.format != twin.format) {
        std::printf("    %s: %ux%u format %d, its twin %ux%u format %d\n", file.c_str(), img.width, img.height, static_cast<int>(img.format), twin.width, twin.height, static_cast<int>(twin.format));
        return false;
    }
    std::size_t bad = 0;
    for (std::size_t i = 0; i < img.pixels.size(); ++i) if (std::abs(img.pixels[i] - twin.pixels[i]) > tolerance) ++bad;
    if (bad != 0) std::printf("    %s: %zu bytes differ from its twin by more than %d\n", file.c_str(), bad, tolerance);
    return bad == 0;
}
// A 5-6-5 BMP holding every 5-bit and 6-bit channel value, one pixel each: red and blue x % 32, green x
std::vector<std::uint8_t> bmp565_ramp() {
    std::vector<std::uint8_t> b(14 + 40 + 12 + 64 * 2, 0);
    auto u32 = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    b[0] = 'B'; b[1] = 'M';
    u32(2, static_cast<std::uint32_t>(b.size())); u32(10, 66); u32(14, 40); u32(18, 64); u32(22, 1);
    b[26] = 1; b[28] = 16;
    u32(30, 3); u32(54, 0xF800); u32(58, 0x07E0); u32(62, 0x001F);
    for (std::uint32_t x = 0; x < 64; ++x) { const std::uint32_t v = (x % 32) << 11 | x << 5 | (x % 32); b[66 + x * 2] = static_cast<std::uint8_t>(v); b[67 + x * 2] = static_cast<std::uint8_t>(v >> 8); }
    return b;
}
// A little-endian TIFF: the 8-byte header, `data` from offset 8, then the directory of `tags` (values over 4 bytes behind it)
struct TiffTag { std::uint16_t tag, type; std::vector<std::uint32_t> values; };
std::vector<std::uint8_t> tiff_bytes(std::vector<TiffTag> tags, const std::vector<std::uint8_t>& data, bool loop = false) {
    std::ranges::sort(tags, {}, &TiffTag::tag);
    std::vector<std::uint8_t> b{'I', 'I', 42, 0, 0, 0, 0, 0};
    auto put = [&](std::size_t at, std::uint32_t v, int n) { for (int i = 0; i < n; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    b.insert(b.end(), data.begin(), data.end());
    if (b.size() % 2 != 0) b.push_back(0);
    const std::size_t ifd = b.size();
    put(4, static_cast<std::uint32_t>(ifd), 4);
    b.resize(ifd + 2 + tags.size() * 12 + 4, 0);
    put(ifd, static_cast<std::uint32_t>(tags.size()), 2);
    for (std::size_t i = 0; i < tags.size(); ++i) {
        const TiffTag& t = tags[i];
        const std::size_t e = ifd + 2 + i * 12, size = t.type == 3 ? 2 : t.type == 1 ? 1 : 4;
        put(e, t.tag, 2); put(e + 2, t.type, 2); put(e + 4, static_cast<std::uint32_t>(t.values.size()), 4);
        std::size_t at = e + 8;
        if (size * t.values.size() > 4) { at = b.size(); put(e + 8, static_cast<std::uint32_t>(at), 4); b.resize(b.size() + size * t.values.size(), 0); }
        for (std::size_t k = 0; k < t.values.size(); ++k) put(at + k * size, t.values[k], static_cast<int>(size));
    }
    if (loop) put(ifd + 2 + tags.size() * 12, static_cast<std::uint32_t>(ifd), 4);
    return b;
}
// the directory entry of `tag` in a tiff_bytes file, with its value field set to `v`
void set_entry(std::vector<std::uint8_t>& b, std::uint16_t tag, std::uint32_t v) {
    const std::size_t ifd = std::size_t{b[4]} | std::size_t{b[5]} << 8 | std::size_t{b[6]} << 16 | std::size_t{b[7]} << 24;
    for (std::size_t i = 0, n = std::size_t{b[ifd]} | std::size_t{b[ifd + 1]} << 8; i < n; ++i) {
        const std::size_t e = ifd + 2 + i * 12;
        if ((b[e] | b[e + 1] << 8) == tag) for (int k = 0; k < 4; ++k) b[e + 8 + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(v >> (8 * k));
    }
}
// an uncompressed RGB image of w x h in one strip at offset 8, or `compression` with the strip as given
std::vector<TiffTag> rgb_tags(std::uint32_t w, std::uint32_t h, std::uint32_t strip_bytes, std::uint32_t spp = 3, std::uint32_t compression = 1) {
    return {{256, 4, {w}}, {257, 4, {h}}, {258, 3, std::vector<std::uint32_t>(spp, 8)}, {259, 3, {compression}}, {262, 3, {spp == 1 ? 1u : 2u}},
            {273, 4, {8}}, {277, 3, {spp}}, {278, 4, {h}}, {279, 4, {strip_bytes}}};
}
void replace_tag(std::vector<TiffTag>& tags, TiffTag t) { std::erase_if(tags, [&](const TiffTag& x) { return x.tag == t.tag; }); tags.push_back(std::move(t)); }
// TIFF LZW codes packed most significant bit first, the width growing one code early as the decoder reads them
std::vector<std::uint8_t> lzw_stream(const std::vector<std::uint32_t>& codes) {
    std::vector<std::uint8_t> out;
    std::size_t bit = 0;
    unsigned width = 9;
    std::uint32_t next = 258;
    bool first = true;
    for (const std::uint32_t c : codes) {
        for (unsigned k = 0; k < width; ++k, ++bit) {
            if (bit / 8 >= out.size()) out.push_back(0);
            if ((c >> (width - 1 - k)) & 1u) out[bit / 8] = static_cast<std::uint8_t>(out[bit / 8] | 0x80u >> (bit % 8));
        }
        if (c == 256) { width = 9; next = 258; first = true; }
        else if (first) first = false;
        else if (++next >= (1u << width) - 1 && width < 12) ++width;
    }
    return out;
}
std::string tiff_refusal(const std::vector<std::uint8_t>& bytes) {
    a::Image img;
    std::string error;
    return a::decode_tiff(bytes, img, error) ? std::string("decoded") : error;
}
// A BMP with a 40-byte header, bit-field masks behind it when given, then the palette and the pixel rows
std::vector<std::uint8_t> bmp_bytes(std::int32_t w, std::int32_t h, std::uint16_t bpp, std::uint32_t compression, const std::vector<std::uint32_t>& masks, const std::vector<std::uint8_t>& palette, const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> b(14 + 40, 0);
    auto put = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    b[0] = 'B'; b[1] = 'M';
    put(14, 40); put(18, static_cast<std::uint32_t>(w)); put(22, static_cast<std::uint32_t>(h));
    b[26] = 1; b[28] = static_cast<std::uint8_t>(bpp);
    put(30, compression); put(46, static_cast<std::uint32_t>(palette.size() / 4));
    for (const std::uint32_t m : masks) { b.resize(b.size() + 4); put(b.size() - 4, m); }
    b.insert(b.end(), palette.begin(), palette.end());
    put(10, static_cast<std::uint32_t>(b.size()));
    b.insert(b.end(), data.begin(), data.end());
    put(2, static_cast<std::uint32_t>(b.size()));
    return b;
}
std::string bmp_refusal(const std::vector<std::uint8_t>& bytes) {
    a::Image img;
    std::string error;
    return a::decode_bmp(bytes, img, error) ? std::string("decoded") : error;
}
std::string refusal(const std::string& file) {
    std::vector<std::uint8_t> bytes;
    a::Image img;
    std::string error;
    if (!load(file, bytes)) return "missing fixture";
    return a::decode_image(bytes, img, error) ? std::string("decoded") : error;
}
// Every prefix of a file at a stride: an error or a smaller image, never a read past the end (the sanitizers in CI watch the reads)
std::size_t truncations_decoded(const std::string& file, std::size_t stride) {
    std::vector<std::uint8_t> whole;
    if (!load(file, whole)) return SIZE_MAX;
    std::size_t decoded = 0;
    for (std::size_t n = 0; n < whole.size(); n += stride) {
        a::Image img;
        std::string error;
        if (a::decode_image(std::span<const std::uint8_t>(whole.data(), n), img, error)) ++decoded;
        else if (error.empty()) return SIZE_MAX;
    }
    return decoded;
}
}  // namespace

// TIFF 6.0 as Flooded Grounds' textures need it: strips and tiles, II and MM, none, PackBits, LZW and Deflate with and without the
// horizontal predictor, 8 and 16 bits, gray, gray and alpha, RGB, RGBA (associated, unassociated and unspecified alpha), palette, planes
JAGE_TEST(tiff, every_layout_decodes_to_its_twin_and_the_rest_is_refused_by_name) {
    for (const char* f : {"rgb8_none_strips_ii", "rgb8_packbits_strips_mm", "rgb8_lzw_predictor_tiles", "rgba8_deflate_unassociated", "rgba8_lzw_associated_tiles_mm", "rgba8_none_unspecified",
                          "rgba8_planar_packbits", "gray8_deflate_predictor", "gray8_none_min_is_white", "grayalpha8_lzw", "palette8_packbits", "rgb16_none_mm", "rgba16_lzw_predictor_tiles",
                          "rgba16_deflate_strips_mm", "gray16_packbits", "rgb8_lzw_noise"})
        JAGE_CHECK(matches_twin(std::string("tiff/") + f + ".tif"));
    // two images: the count says so and the first decodes
    std::vector<std::uint8_t> multi, png;
    JAGE_CHECK(load("tiff/multipage_lzw.tif", multi) && a::tiff_image_count(multi) == 2 && matches_twin("tiff/multipage_lzw.tif"));
    JAGE_CHECK(load("rgba8.png", png) && a::tiff_image_count(png) == 0);
    JAGE_CHECK(refusal("tiff/refused_jpeg.tif") == "tiff: JPEG compression is not read");
    JAGE_CHECK(refusal("tiff/refused_cmyk.tif") == "tiff: CMYK (separated) images are not read");
    JAGE_CHECK(refusal("tiff/refused_float.tif") == "tiff: floating-point samples are not read");
    JAGE_CHECK(refusal("tiff/refused_bilevel.tif") == "tiff: bilevel (1 bit) images are not read");
    JAGE_CHECK(truncations_decoded("tiff/rgba16_lzw_predictor_tiles.tif", 37) == 0 && truncations_decoded("tiff/rgb8_packbits_strips_mm.tif", 23) == 0);
}

// Hand-built TIFFs, one per class of broken file: each is refused by name or decodes as libtiff reads it, and none allocates from its header
JAGE_TEST(tiff_malformed, loops_offsets_sizes_samples_tiles_lzw_orientation_and_palette_alpha) {
    const std::vector<std::uint8_t> px{10, 20, 30, 40, 50, 60};
    a::Image img;
    std::string error;
    // a directory whose next pointer is itself: one image
    const std::vector<std::uint8_t> loop = tiff_bytes(rgb_tags(2, 1, 6), px, true);
    JAGE_CHECK(a::tiff_image_count(loop) == 1 && a::decode_tiff(loop, img, error) && img.width == 2 && img.pixels[4] == 40 && img.pixels[7] == 255);
    // sides
    JAGE_CHECK(tiff_refusal(tiff_bytes(rgb_tags(16385, 1, 6), px)) == "tiff: larger than 16384");
    // offsets past the end of an otherwise complete file: a strip, a tile, the directory and a tag's values
    std::vector<TiffTag> far = rgb_tags(2, 1, 6);
    replace_tag(far, {273, 4, {1000000}});
    JAGE_CHECK(tiff_refusal(tiff_bytes(far, px)) == "tiff: strip 0 lies outside the file");
    std::vector<TiffTag> tile = rgb_tags(16, 16, 768);
    std::erase_if(tile, [](const TiffTag& t) { return t.tag == 273 || t.tag == 278 || t.tag == 279; });
    tile.push_back({322, 4, {16}}); tile.push_back({323, 4, {16}}); tile.push_back({324, 4, {1000000}}); tile.push_back({325, 4, {768}});
    JAGE_CHECK(tiff_refusal(tiff_bytes(tile, std::vector<std::uint8_t>(768, 7))) == "tiff: tile 0 lies outside the file");
    std::vector<std::uint8_t> lost = tiff_bytes(rgb_tags(2, 1, 6), px);
    lost[4] = 0x40; lost[5] = 0x42; lost[6] = 0x0F;
    JAGE_CHECK(tiff_refusal(lost) == "tiff: the image directory lies outside the file");
    std::vector<std::uint8_t> bits = tiff_bytes(rgb_tags(2, 1, 6), px);
    set_entry(bits, 258, 1000000);
    JAGE_CHECK(tiff_refusal(bits) == "tiff: tag 258 lies outside the file");
    // RGBA tiles of 2^31 a side with the predictor (their byte count wrapped to 0) and 65535 samples a pixel
    std::vector<TiffTag> huge = tile;
    replace_tag(huge, {258, 3, {8, 8, 8, 8}}); replace_tag(huge, {277, 3, {4}});
    replace_tag(huge, {322, 4, {0x80000000u}}); replace_tag(huge, {323, 4, {0x80000000u}}); replace_tag(huge, {324, 4, {8}}); replace_tag(huge, {325, 4, {1}}); huge.push_back({317, 3, {2}});
    JAGE_CHECK(tiff_refusal(tiff_bytes(huge, {1})) == "tiff: tile sides above 16384");
    std::vector<TiffTag> wide = rgb_tags(16384, 16384, 1);
    replace_tag(wide, {277, 3, {65535}});
    JAGE_CHECK(tiff_refusal(tiff_bytes(wide, {1})) == "tiff: 65535 samples per pixel (JAGE reads 1 to 8)");
    // a 16384 x 16384 header over 6 bytes of data is refused before its 768 MiB of samples are allocated
    JAGE_CHECK(tiff_refusal(tiff_bytes(rgb_tags(16384, 16384, 6), px)) == "tiff: strip 0 holds 6 bytes, too few for its 805306368");
    // the strip tables: missing byte counts and fewer counts than strips
    std::vector<TiffTag> uncounted = rgb_tags(2, 1, 6);
    std::erase_if(uncounted, [](const TiffTag& t) { return t.tag == 279; });
    JAGE_CHECK(tiff_refusal(tiff_bytes(uncounted, px)) == "tiff: no strip byte counts (tag 279)");
    std::vector<TiffTag> short_counts = rgb_tags(1, 2, 3);
    replace_tag(short_counts, {278, 4, {1}}); replace_tag(short_counts, {273, 4, {8, 11}});
    JAGE_CHECK(tiff_refusal(tiff_bytes(short_counts, px)) == "tiff: 1 strip byte counts for 2 strips");
    // LZW: a code past the table, the pre-5.0 bit order, and a table run full without Clear: libtiff reads on for 1023 codes, then fails
    auto lzw_gray = [](std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& strip) {
        std::vector<TiffTag> t = rgb_tags(w, h, static_cast<std::uint32_t>(strip.size()), 1, 5);
        return tiff_bytes(t, strip);
    };
    JAGE_CHECK(tiff_refusal(lzw_gray(2, 1, lzw_stream({256, 65, 300}))) == "tiff: LZW code 300 is not in the table");
    JAGE_CHECK(tiff_refusal(lzw_gray(2, 1, {0, 1, 2, 3})) == "tiff: old-style LZW (before TIFF 5.0) is not read");
    std::vector<std::uint32_t> full{256};
    full.insert(full.end(), 4096 - 258 + 1 + 1000, 7);
    JAGE_CHECK(a::decode_tiff(lzw_gray(static_cast<std::uint32_t>(full.size() - 1), 1, lzw_stream(full)), img, error) && img.width == full.size() - 1 && img.pixels[4 * 4000] == 7);
    full.insert(full.end(), 30, 7);
    JAGE_CHECK(tiff_refusal(lzw_gray(static_cast<std::uint32_t>(full.size() - 1), 1, lzw_stream(full))) == "tiff: the LZW table overflows without a Clear code");
    // a turned image decodes as stored and says its orientation
    std::vector<TiffTag> turned = rgb_tags(2, 1, 6);
    turned.push_back({274, 3, {6}});
    JAGE_CHECK(a::tiff_orientation(tiff_bytes(turned, px)) == 6 && a::tiff_orientation(loop) == 1 && a::decode_tiff(tiff_bytes(turned, px), img, error) && img.pixels[0] == 10);
    // a palette with an extra sample: alpha per index, the last pixel of an index setting it
    std::vector<TiffTag> pal{{256, 4, {4}}, {257, 4, {1}}, {258, 3, {8, 8}}, {259, 3, {1}}, {262, 3, {3}}, {273, 4, {8}}, {277, 3, {2}}, {278, 4, {1}}, {279, 4, {8}}, {338, 3, {2}}};
    std::vector<std::uint32_t> map(768, 0);
    for (std::uint32_t i = 0; i < 256; ++i) { map[i] = i * 257; map[256 + i] = 65535; map[512 + i] = 0; }
    pal.push_back({320, 3, map});
    JAGE_CHECK(a::decode_tiff(tiff_bytes(pal, {1, 10, 1, 20, 2, 30, 3, 40}), img, error) && img.width == 4);
    JAGE_CHECK(img.pixels.size() == 16 && img.pixels[0] == 1 && img.pixels[1] == 255 && img.pixels[3] == 20 && img.pixels[7] == 20 && img.pixels[11] == 30 && img.pixels[15] == 40);
}

// BMP as Future Slums' T_Sand_R.BMP needs it and the other layouts writers produce: core, info, V4 and V5 headers, 1, 4 and 8 bits through
// a palette, RLE4, RLE8, 5-6-5 bit fields, 24 bits, 32 bits with an alpha mask and top-down 32 bits whose unused byte is zero
JAGE_TEST(bmp, every_layout_decodes_to_its_twin_and_jpeg_inside_is_refused) {
    for (const char* f : {"bilevel1_v3", "palette4_v3", "palette4_rle4", "palette8_v3", "palette8_rle8", "rgb24_v3", "rgb24_core", "rgba32_v4", "rgba32_v5", "rgbx32_topdown"})
        JAGE_CHECK(matches_twin(std::string("bmp/") + f + ".bmp"));
    // bit fields scale x * 255 / max truncated; ImageMagick 7.1.2's 5-6-5 values
    // follow no formula and are within 1 of it
    JAGE_CHECK(matches_twin("bmp/rgb565_bitfields.bmp", 1));
    a::Image ramp;
    std::string error;
    JAGE_CHECK(a::decode_image(bmp565_ramp(), ramp, error) && ramp.width == 64 && ramp.height == 1);
    for (std::uint32_t x = 0; x < 64 && ramp.width == 64; ++x) {
        const std::uint8_t* px = ramp.pixels.data() + x * 4;
        JAGE_CHECK(px[0] == (x % 32) * 255 / 31 && px[1] == x * 255 / 63 && px[2] == px[0] && px[3] == 255);
    }
    // the 52-byte V2 header holds the three masks and no alpha mask: the same pixels as the 40-byte header with masks behind it
    std::vector<std::uint8_t> v2, v3;
    a::Image from_v2, from_v3;
    JAGE_CHECK(load("bmp/rgb565_v2.bmp", v2) && load("bmp/rgb565_bitfields.bmp", v3) && a::decode_image(v2, from_v2, error) && a::decode_image(v3, from_v3, error) && from_v2.pixels == from_v3.pixels);
    JAGE_CHECK(refusal("bmp/refused_jpeg.bmp") == "bmp: JPEG inside a BMP is not read");
    // uncompressed data cut short is refused; RLE data cut short ends the image early, the rest transparent black
    JAGE_CHECK(truncations_decoded("bmp/rgb24_v3.bmp", 29) == 0);
    JAGE_CHECK(truncations_decoded("bmp/palette8_rle8.bmp", 31) != SIZE_MAX);
}

// Hand-built BMPs, one per class of broken file: refused by name, or RLE that ends or skips early decodes with the rest transparent black
JAGE_TEST(bmp_malformed, sizes_offsets_masks_and_rle_past_the_image) {
    const std::vector<std::uint8_t> grey{0, 0, 0, 0, 90, 90, 90, 0, 200, 200, 200, 0};
    a::Image img;
    std::string error;
    JAGE_CHECK(bmp_refusal(bmp_bytes(16385, 1, 24, 0, {}, {}, std::vector<std::uint8_t>(16385 * 3 + 1, 0))) == "bmp: larger than 16384");
    JAGE_CHECK(bmp_refusal(bmp_bytes(1, INT32_MIN, 24, 0, {}, {}, {1, 2, 3, 0})) == "bmp: larger than 16384");
    // a 16384 x 16384 header over 12 bytes is refused before its 1 GiB of pixels is allocated
    JAGE_CHECK(bmp_refusal(bmp_bytes(16384, 16384, 24, 0, {}, {}, std::vector<std::uint8_t>(12, 0))) == "bmp: truncated pixel data");
    // the pixel data offset inside the header
    std::vector<std::uint8_t> inside = bmp_bytes(1, 1, 24, 0, {}, {}, {1, 2, 3, 0});
    inside[10] = 20;
    JAGE_CHECK(bmp_refusal(inside) == "bmp: the pixel data offset 20 lies inside the header or the palette");
    // bit fields: a zero mask reads 0, a mask with a gap and overlapping masks are refused
    JAGE_CHECK(a::decode_bmp(bmp_bytes(1, 1, 16, 3, {0, 0x07E0, 0x001F}, {}, {0xFF, 0xFF, 0, 0}), img, error) && img.pixels[0] == 0 && img.pixels[1] == 255 && img.pixels[2] == 255);
    JAGE_CHECK(bmp_refusal(bmp_bytes(1, 1, 16, 3, {0xF0F0, 0x0F00, 0x000F}, {}, {0, 0, 0, 0})) == "bmp: bit-field mask 61680 is not one run of bits");
    JAGE_CHECK(bmp_refusal(bmp_bytes(1, 1, 16, 3, {0xF800, 0x0FE0, 0x001F}, {}, {0, 0, 0, 0})) == "bmp: bit-field masks 63488 and 4064 overlap");
    // RLE8 on 4 x 2: a delta past the image, an absolute run past the row end, data that stops without its end-of-bitmap marker
    JAGE_CHECK(a::decode_bmp(bmp_bytes(4, 2, 8, 1, {}, grey, {2, 1, 0, 2, 9, 9, 3, 2, 0, 1}), img, error) && img.pixels[0] == 0 && img.pixels[16] == 90 && img.pixels[19] == 255 && img.pixels[24] == 0 && img.pixels[27] == 0);
    JAGE_CHECK(a::decode_bmp(bmp_bytes(4, 2, 8, 1, {}, grey, {0, 6, 1, 2, 1, 2, 1, 2, 0, 1}), img, error) && img.pixels[16] == 90 && img.pixels[20] == 200 && img.pixels[28] == 200 && img.pixels[0] == 0 && img.pixels[3] == 0);
    JAGE_CHECK(a::decode_bmp(bmp_bytes(4, 2, 8, 1, {}, grey, {4, 2}), img, error) && img.pixels[16] == 200 && img.pixels[28] == 200 && img.pixels[3] == 0);
}

// first in the group: eight threads reach the first JPEG block of the process together
JAGE_TEST(jpeg, the_idct_table_is_built_once_for_threads_that_arrive_together) {
    std::vector<std::uint8_t> bytes, ref;
    const bool loaded = load("baseline.jpg", bytes) && load("baseline.jpg.rgba", ref);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    std::atomic<bool> go{false};
    std::atomic<int> good{0};
    std::vector<jage::test::Thread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&] {
            while (!go.load()) {}
            a::Image img;
            std::string error;
            if (a::decode_image(bytes, img, error) && compare(img, ref, 10) == 0) good.fetch_add(1);
        });
    go.store(true);
    for (auto& t : threads) t.join();
    JAGE_CHECK(good.load() == 8);
}

JAGE_TEST(jpeg, baseline_progressive_and_gray) {
    JAGE_CHECK(check_fixture("baseline.jpg", 10));
    JAGE_CHECK(check_fixture("baseline444.jpg", 4));
    JAGE_CHECK(check_fixture("progressive.jpg", 10));
    JAGE_CHECK(check_fixture("gray.jpg", 4));
}

namespace {
// the header's size and format against a decode of the same bytes; reading the header counts no decode
bool header_matches_decode(std::span<const std::uint8_t> bytes, const char* what) {
    a::ImageHeader header;
    const std::uint64_t before = a::images_decoded();
    const bool read = a::read_image_header(bytes, header);
    const bool counted = a::images_decoded() != before;
    a::Image img;
    std::string error;
    const bool decoded = a::decode_image(bytes, img, error);
    const bool same = read && decoded && !counted && header.width == img.width && header.height == img.height && header.format == img.format && header.channels == img.channels;
    if (!same) std::printf("    %s: header %d %ux%u, decode %d %ux%u %s\n", what, read ? 1 : 0, header.width, header.height, decoded ? 1 : 0, img.width, img.height, error.c_str());
    return same;
}
// a segment of marker `m` with `body`
void put_segment(std::vector<std::uint8_t>& out, std::uint8_t m, const std::vector<std::uint8_t>& body) {
    out.push_back(0xFF);
    out.push_back(m);
    out.push_back(static_cast<std::uint8_t>((body.size() + 2) >> 8));
    out.push_back(static_cast<std::uint8_t>(body.size() + 2));
    out.insert(out.end(), body.begin(), body.end());
}
}  // namespace

JAGE_TEST(jpeg, a_baseline_header_gives_the_decoded_size_without_a_decode) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load("baseline.jpg", bytes) && header_matches_decode(bytes, "baseline.jpg"));
    JAGE_CHECK(load("gray.jpg", bytes) && header_matches_decode(bytes, "gray.jpg"));
    a::Image wide;
    wide.width = 300;
    wide.height = 17;
    wide.pixels.assign(300u * 17u * 4u, 128);
    JAGE_CHECK(header_matches_decode(a::encode_jpeg(wide), "300x17 baseline"));
}

JAGE_TEST(jpeg, a_progressive_header_gives_the_decoded_size) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load("progressive.jpg", bytes) && header_matches_decode(bytes, "progressive.jpg"));
    // the frame is SOF2
    bool sof2 = false;
    for (std::size_t i = 0; i + 1 < bytes.size() && !sof2; ++i) sof2 = bytes[i] == 0xFF && bytes[i + 1] == 0xC2;
    JAGE_CHECK(sof2);
}

// EXIF (with an orientation that turns the picture), another APPn holding SOF-like bytes, a comment, a restart interval, fill bytes and a
// stray RST marker before the frame: the header is the frame's, which is what the decoder returns, unturned
JAGE_TEST(jpeg, segments_before_the_frame_are_skipped_by_their_length) {
    std::vector<std::uint8_t> base;
    JAGE_CHECK(load("baseline.jpg", base) && base.size() > 2);
    if (base.size() <= 2) return;
    std::vector<std::uint8_t> bytes{0xFF, 0xD8};
    const std::vector<std::uint8_t> exif{'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0};
    put_segment(bytes, 0xE1, exif);
    put_segment(bytes, 0xE2, {0xFF, 0xC0, 0, 17, 8, 0x7F, 0xFF, 0x7F, 0xFF, 3});
    put_segment(bytes, 0xFE, {'n', 'o', 't', ' ', 'a', ' ', 'f', 'r', 'a', 'm', 'e'});
    put_segment(bytes, 0xDD, {0, 0});
    bytes.insert(bytes.end(), {0xFF, 0xFF, 0xFF, 0xD3});
    bytes.insert(bytes.end(), base.begin() + 2, base.end());
    a::ImageHeader header;
    JAGE_CHECK(header_matches_decode(bytes, "baseline.jpg after APP1, APP2, COM, DRI, fill and RST3"));
    JAGE_CHECK(a::read_image_header(bytes, header) && header.width == 48 && header.height == 40);
}

// A JPEG cut before or inside its frame has no header; the size then comes from the full decode, which refuses it as well
JAGE_TEST(jpeg, a_truncated_header_falls_back_to_the_decode) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load("baseline.jpg", bytes));
    std::size_t sof = 0;
    for (std::size_t i = 2; i + 1 < bytes.size() && sof == 0; ++i) if (bytes[i] == 0xFF && bytes[i + 1] == 0xC0) sof = i;
    JAGE_CHECK(sof > 2);
    if (sof <= 2) return;
    a::ImageHeader header;
    for (const std::size_t cut : {std::size_t{3}, sof - 1, sof + 3, sof + 8}) {
        const std::span<const std::uint8_t> part(bytes.data(), cut);
        JAGE_CHECK(!a::read_image_header(part, header));
    }
    // a length past the end, a scan before the frame and a frame of 12-bit samples are refused by the header as by the decoder
    std::vector<std::uint8_t> long_app{0xFF, 0xD8};
    put_segment(long_app, 0xE0, {'J', 'F', 'I', 'F', 0});
    long_app[4] = 0xFF;
    long_app.insert(long_app.end(), bytes.begin() + 2, bytes.end());
    JAGE_CHECK(long_app.size() < 0xFF07);
    JAGE_CHECK(!a::read_image_header(long_app, header));
    std::vector<std::uint8_t> scan_first{0xFF, 0xD8};
    put_segment(scan_first, 0xDA, {1, 1, 0, 0, 63, 0});
    scan_first.insert(scan_first.end(), bytes.begin() + 2, bytes.end());
    JAGE_CHECK(!a::read_image_header(scan_first, header));
    std::vector<std::uint8_t> twelve = bytes;
    twelve[sof + 4] = 12;
    JAGE_CHECK(!a::read_image_header(twelve, header));
    // the model texture planner decodes what has no header: one decode, which reports the cut file
    a::Model model;
    model.images = {"embedded:0"};
    model.embedded_images = {std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(sof + 8))};
    a::ModelTextureSource info;
    std::string error;
    const std::uint64_t before = a::images_decoded();
    JAGE_CHECK(!a::model_texture_source_info("", "models/cut.glb", model, a::ModelTextureRole::Color, "embedded:0", info, error) && !error.empty());
    JAGE_CHECK(a::images_decoded() == before + 1);
    model.embedded_images = {bytes};
    JAGE_CHECK(a::model_texture_source_info("", "models/whole.glb", model, a::ModelTextureRole::Color, "embedded:0", info, error) && info.width == 48 && info.height == 40);
    JAGE_CHECK(a::images_decoded() == before + 1);
}

// The second bind of a document reads none of its models' image files; a write with the old size and time is still seen.
JAGE_TEST(images, a_models_image_file_is_hashed_once_until_a_write_changes_it) {
    const jage::test::TempDir dir("model-image-kept", false);
    std::vector<std::uint8_t> png;
    JAGE_CHECK(load("rgba8.png", png) && p::create_directories(dir.child("models")));
    const std::string file = dir.child("models/skin.png");
    JAGE_CHECK(p::write_file(file, png));
    p::sleep_ns(30'000'000);
    a::Model model;
    model.images = {"skin.png"};
    a::ModelTextureSource first, second, changed;
    std::string error;
    const auto ask = [&](a::ModelTextureSource& out) { return a::model_texture_source_info(dir.path(), "models/skin.glb", model, a::ModelTextureRole::Color, "skin.png", out, error); };
    const std::uint64_t before = a::model_images_read();
    JAGE_CHECK(ask(first) && first.width > 0 && a::model_images_read() == before + 1);
    p::FileIdentity id;
    const bool shows = p::file_identity(file, id) && p::read_holds(id, p::wall_ns()) && p::on_local_volume(file);  // else it is read each time
    JAGE_CHECK(ask(second) && second.input_hash == first.input_hash && second.width == first.width && second.height == first.height);
    JAGE_CHECK(a::model_images_read() == before + (shows ? 1 : 2));
    p::FileInfo info;
    JAGE_CHECK(p::stat(file, info));
    png.back() ^= 1;  // in the last chunk's checksum: the size and the header stay
    JAGE_CHECK(p::write_file(file, png) && p::set_modified_time(file, info.modified_ns));
    JAGE_CHECK(ask(changed) && !(changed.input_hash == first.input_hash) && changed.width == first.width);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}

// Every format decode_image reads gives its size and pixel format from its header
JAGE_TEST(images, every_formats_header_gives_the_decoded_size_and_format) {
    for (const char* f : {"rgba8.png", "rgba16.png", "gray.png", "pal.png", "interlaced.png", "baseline444.jpg", "tga_raw.tga", "tga_rle.tga", "src.hdr", "exr_none.exr",
                          "exr_zip16.exr", "tiff/gray16_packbits.tif", "tiff/grayalpha8_lzw.tif", "tiff/multipage_lzw.tif"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(load(f, bytes) && header_matches_decode(bytes, f));
    }
    std::size_t bmps = 0;
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(p::join(fixtures(), "bmp"), entries));
    for (const p::FileInfo& entry : entries) {
        const std::string& name = entry.name;
        std::vector<std::uint8_t> bytes;
        a::Image img;
        std::string error;
        if (!name.ends_with(".bmp") || !load("bmp/" + name, bytes) || !a::decode_image(bytes, img, error)) continue;
        ++bmps;
        JAGE_CHECK(header_matches_decode(bytes, name.c_str()));
    }
    JAGE_CHECK(bmps > 0);
    a::ImageHeader header;
    const std::vector<std::uint8_t> nothing{1, 2, 3};
    JAGE_CHECK(!a::read_image_header(nothing, header) && a::image_format(nothing) == a::ImageFormat::Unknown);
}

// PIZ against the same pixels stored uncompressed: half channels on the 16-bit and the 14-bit wavelet, then half, float and uint side by side
JAGE_TEST(hdr_exr, piz_decodes_to_the_pixels_of_its_uncompressed_twin) {
    for (const char* name : {"exr_piz", "exr_piz_mixed"}) {
        std::vector<std::uint8_t> packed, plain;
        a::Image piz, none;
        std::string error;
        JAGE_CHECK(load(std::string(name) + ".exr", packed) && load(std::string(name) + "_none.exr", plain));
        const bool read = a::decode_exr(packed, piz, error) && a::decode_exr(plain, none, error);
        if (!read) std::printf("    %s: %s\n", name, error.c_str());
        JAGE_CHECK(read && packed.size() < plain.size());
        JAGE_CHECK(piz.width == none.width && piz.height == none.height && piz.width > 0 && piz.format == a::PixelFormat::RGBA32F && piz.pixels == none.pixels);
    }
    // a pixel of each block of the half file, by its formula in exr_piz_fixtures.py
    std::vector<std::uint8_t> bytes;
    a::Image img;
    std::string error;
    JAGE_CHECK(load("exr_piz.exr", bytes) && a::decode_exr(bytes, img, error) && img.width == 171 && img.height == 37);
    if (img.width != 171 || img.height != 37) return;
    const auto* f = reinterpret_cast<const float*>(img.pixels.data());
    auto at = [&](std::uint32_t x, std::uint32_t y, int c) { return f[(static_cast<std::size_t>(y) * 171 + x) * 4 + static_cast<std::size_t>(c)]; };
    JAGE_CHECK(at(170, 31, 0) == 4.02734375f && at(5, 36, 1) == 1.0f && at(5, 36, 2) == 0.5f + 5.0f / 2048.0f && at(5, 36, 3) == 1.0f);
}

namespace {
// the pixels exr_piz_openexr_fixture.py gives OpenEXR's encoder: float R and A, half G and B
float piz_reference(std::uint32_t x, std::uint32_t y, int c) {
    const std::uint32_t i = y * 260 + x, n = 260 * 34;
    auto perm = [](std::uint32_t k) { return (k * 40503u) & 0xFFFFu; };
    std::uint32_t bits = 0;
    if (c == 0) bits = 0x3F800000u | (((i * 7u) & 0x7Fu) << 16) | perm(i);
    else if (c == 3) bits = 0x40000000u | (((i * 5u) & 0x7Fu) << 16) | perm(i + n);
    else return c == 1 ? static_cast<float>(x) / 16.0f : static_cast<float>(y) * 0.25f - 3.0f;
    float v = 0.0f;
    std::memcpy(&v, &bits, 4);
    return v;
}
}  // namespace

// a file of OpenEXR 3.5.5's PIZ encoder: a 32-line block on the 16-bit wavelet and a 2-line block on the 14-bit one
JAGE_TEST(hdr_exr, piz_reads_every_pixel_openexr_wrote) {
    std::vector<std::uint8_t> bytes;
    a::Image img;
    std::string error;
    const bool read = load("exr_piz_openexr.exr", bytes) && a::decode_exr(bytes, img, error);
    if (!read) std::printf("    exr_piz_openexr.exr: %s\n", error.c_str());
    JAGE_CHECK(read && img.width == 260 && img.height == 34 && img.format == a::PixelFormat::RGBA32F);
    if (!read || img.width != 260 || img.height != 34) return;
    const auto* f = reinterpret_cast<const float*>(img.pixels.data());
    std::size_t differ = 0;
    for (std::uint32_t y = 0; y < 34; ++y)
        for (std::uint32_t x = 0; x < 260; ++x)
            for (int c = 0; c < 4; ++c) differ += f[(static_cast<std::size_t>(y) * 260 + x) * 4 + static_cast<std::size_t>(c)] != piz_reference(x, y, c) ? 1u : 0u;
    if (differ != 0) std::printf("    %zu of %u samples differ from the formula\n", differ, 260u * 34u * 4u);
    JAGE_CHECK(differ == 0);
}

JAGE_TEST(hdr_exr, radiance_and_openexr_compressions) {
    // RGBE keeps an 8-bit mantissa: relative comparison (1 percent) plus one 8-bit step, in linear space
    {
        std::vector<std::uint8_t> bytes, ref;
        a::Image img;
        std::string error;
        JAGE_CHECK(load("src.hdr", bytes) && load("reference.rgba", ref) && a::decode_image(bytes, img, error) && img.format == a::PixelFormat::RGBA32F && !img.srgb);
        const auto* f = reinterpret_cast<const float*>(img.pixels.data());
        std::size_t bad = 0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            if (i % 4 == 3) continue;
            const float want = a::srgb_to_linear(static_cast<float>(ref[i]) / 255.0f);
            const float tol = 0.01f * std::max(want, f[i]) + 1.0f / 255.0f;
            if (std::fabs(want - f[i]) > tol) ++bad;
        }
        if (bad != 0) std::printf("    src.hdr: %zu samples beyond the RGBE tolerance\n", bad);
        JAGE_CHECK(bad == 0);
    }
    // ffmpeg's float conversion of the 8-bit source is within two units
    JAGE_CHECK(check_fixture("exr_none.exr", 2, 48, 40, "reference.rgba"));
    JAGE_CHECK(check_fixture("exr_rle.exr", 2, 48, 40, "reference.rgba"));
    JAGE_CHECK(check_fixture("exr_zip1.exr", 2, 48, 40, "reference.rgba"));
    JAGE_CHECK(check_fixture("exr_zip16.exr", 2, 48, 40, "reference.rgba"));
    a::Image img;
    img.width = 3; img.height = 2; img.format = a::PixelFormat::RGBA32F;
    img.srgb = false;
    for (int i = 0; i < 24; ++i) { const float v = i % 4 == 3 ? 1.0f : static_cast<float>(i) * 0.75f; img.pixels.insert(img.pixels.end(), reinterpret_cast<const std::uint8_t*>(&v), reinterpret_cast<const std::uint8_t*>(&v) + 4); }
    a::Image back;
    std::string error;
    JAGE_CHECK(a::decode_hdr(a::encode_hdr(img), back, error) && back.width == 3);
    const auto* f = reinterpret_cast<const float*>(back.pixels.data());
    JAGE_CHECK(std::fabs(f[4] - 3.0f) < 0.05f && std::fabs(f[9] - 6.75f) < 0.1f);
}

JAGE_TEST(roles, filename_tokens_and_intermediate_round_trip) {
    JAGE_CHECK(a::detect_role("rock_n.png") == a::TextureRole::Normal && a::detect_role("Rock_Normal.PNG") == a::TextureRole::Normal);
    JAGE_CHECK(a::detect_role("rock_rough.png") == a::TextureRole::Roughness && a::detect_role("rock_orm.png") == a::TextureRole::Mask);
    JAGE_CHECK(a::detect_role("rock.png") == a::TextureRole::Color && a::detect_role("sky_e.png") == a::TextureRole::Emissive);
    a::Image img;
    img.width = 2; img.height = 2; img.format = a::PixelFormat::RGBA8; img.srgb = false;
    img.pixels.assign(16, 7);
    a::Image back;
    a::TextureRole role;
    JAGE_CHECK(a::deserialize_image(a::serialize_image(img, a::TextureRole::Height), back, role) && role == a::TextureRole::Height && !back.srgb && back.pixels == img.pixels);
}

JAGE_TEST(importer, textures_land_in_the_database_with_role_and_colour_space) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_2("assets-tex", false);
    const std::string& root = root_tmp_2.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    std::vector<std::uint8_t> png, jpg, hdr;
    JAGE_CHECK(load("rgba8.png", png) && load("baseline.jpg", jpg) && load("src.hdr", hdr));
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/rock.png"), png));
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/rock_n.jpg"), jpg));
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/sky.hdr"), hdr));
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/broken.png"), std::span<const std::uint8_t>(png.data(), 20)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    auto rock = db.find_path("tex/rock.png");
    JAGE_CHECK(rock != nullptr && rock->imported && rock->kind == a::Kind::Texture);
    JAGE_CHECK(rock->metadata.find("role") != nullptr && rock->metadata.find("role")->as_string() == "color" && rock->metadata.find("srgb")->as_bool());
    const auto normal = db.find_path("tex/rock_n.jpg");
    JAGE_CHECK(normal != nullptr && normal->imported && normal->metadata.find("role")->as_string() == "normal" && !normal->metadata.find("srgb")->as_bool());
    const auto sky = db.find_path("tex/sky.hdr");
    JAGE_CHECK(sky != nullptr && sky->imported && sky->metadata.find("format")->as_string() == "rgba32f" && !sky->metadata.find("srgb")->as_bool());
    const auto broken = db.find_path("tex/broken.png");
    JAGE_CHECK(broken != nullptr && !broken->imported && !broken->error.empty());
    std::vector<std::uint8_t> inter;
    JAGE_CHECK(p::read_file(p::join(rock->intermediate_dir, "image.bin"), inter));
    a::Image img;
    a::TextureRole role;
    JAGE_CHECK(a::deserialize_image(inter, img, role) && img.width == 48 && img.height == 40 && role == a::TextureRole::Color);
    // sampler state settings: non-default keys are recorded in the metadata, a wrong value fails naming its key
    auto set = [&](const char* path, jage::core::json::Object settings) {
        const a::ManifestEntry* me = db.manifest().find_path(path);
        JAGE_CHECK(me != nullptr);
        if (me == nullptr) return;
        a::ManifestEntry* e = db.manifest().find(me->id);
        e->settings = jage::core::json::Value(std::move(settings));
        db.manifest().touch(e->id);
        db.retry(e->id);  // changed import settings re-import through retry
    };
    jage::core::json::Object clamp;
    clamp.emplace_back("filter_mode", jage::core::json::Value(std::string("trilinear")));
    clamp.emplace_back("aniso_level", jage::core::json::Value(std::int64_t{8}));
    clamp.emplace_back("wrap_u", jage::core::json::Value(std::string("clamp")));
    clamp.emplace_back("wrap_v", jage::core::json::Value(std::string("mirror_once")));
    set("tex/rock.png", clamp);
    db.scan();
    rock = db.find_path("tex/rock.png");
    a::SamplerSettings recorded;
    std::string error;
    JAGE_CHECK(rock != nullptr && rock->imported && a::parse_sampler_settings(rock->metadata, recorded, error));
    JAGE_CHECK(recorded.filter == a::TextureFilter::Trilinear && recorded.aniso == 8 && recorded.wrap_u == a::TextureWrap::Clamp && recorded.wrap_v == a::TextureWrap::MirrorOnce && recorded.wrap_w == a::TextureWrap::Repeat && recorded.mip_bias == 0.0f);
    JAGE_CHECK(rock->metadata.find("mip_bias") == nullptr && rock->metadata.find("wrap_w") == nullptr);  // the defaults are not written
    jage::core::json::Object bad;
    bad.emplace_back("wrap_u", jage::core::json::Value(std::string("border")));
    set("tex/rock.png", bad);
    db.scan();
    rock = db.find_path("tex/rock.png");
    JAGE_CHECK(rock != nullptr && !rock->imported && rock->error.find("wrap_u") != std::string::npos);
    // 48 x 40 holds no six faces: the import says so and names the layouts
    jage::core::json::Object full;
    full.emplace_back("cube_mapping", jage::core::json::Value(std::string("full")));
    set("tex/rock.png", full);
    db.scan();
    rock = db.find_path("tex/rock.png");
    JAGE_CHECK(rock != nullptr && !rock->imported && rock->error.find("6:1") != std::string::npos && rock->error.find("48 x 40") != std::string::npos);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// Bug: a full cube map of two squares that an earlier importer took stayed imported after the update, so its sky was missing without a word.
JAGE_TEST(importer, a_full_cube_an_earlier_importer_took_is_imported_again_and_refused_without_six_faces) {
    jage::jobs::start();
    const jage::test::TempDir tmp("assets-earlier-cube", false);
    const std::string& root = tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    const auto put = [&](const char* path, std::uint32_t width, std::uint32_t height) {
        a::Image img;
        img.width = width;
        img.height = height;
        img.format = a::PixelFormat::RGBA8;
        img.pixels.assign(std::size_t{width} * height * 4, 90);
        JAGE_CHECK(p::write_file(p::join(root, path), a::encode_png(img)));
    };
    put("assets/tex/sky.png", 64, 32);
    put("assets/tex/strip.png", 48, 8);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        for (const char* path : {"tex/sky.png", "tex/strip.png"}) {
            const auto r = db.find_path(path);
            JAGE_CHECK(r != nullptr && db.set_entry_settings(r->id, jage::core::json::Value(jage::core::json::Object{{"cube_mapping", jage::core::json::Value("cylindrical")}})));
        }
        db.scan();
        const auto sky = db.find_path("tex/sky.png");
        JAGE_CHECK(sky != nullptr && sky->imported && sky->key_version == 0 && db.save());
    }
    // the same records under `full`: what the earlier importer left behind
    for (const char* file : {"cache/index.json", "assets.manifest.json"}) {
        std::string text;
        int changed = 0;
        JAGE_CHECK(p::read_text(p::join(root, file), text));
        for (std::size_t at = text.find("cylindrical"); at != std::string::npos; at = text.find("cylindrical", at)) { text.replace(at, 11, "full"); ++changed; }
        JAGE_CHECK(changed >= 2 && text.find("key_version") == std::string::npos && p::write_text(p::join(root, file), text));
    }
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const auto earlier = db.find_path("tex/sky.png");
        JAGE_CHECK(earlier != nullptr && earlier->imported);
        db.scan();
        const auto sky = db.find_path("tex/sky.png"), strip = db.find_path("tex/strip.png");
        JAGE_CHECK(db.imports_run() == 2 && strip != nullptr && strip->imported && strip->key_version != 0);
        JAGE_CHECK(sky != nullptr && !sky->imported && sky->error.find("6:1") != std::string::npos && sky->error.find("64 x 32") != std::string::npos);
        JAGE_CHECK(db.save());
    }
    // once: the next start imports neither
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto strip = db.find_path("tex/strip.png");
    JAGE_CHECK(db.imports_run() == 0 && strip != nullptr && strip->imported);
    jage::jobs::stop();
}

JAGE_TEST(importer, sampler_settings_round_trip_and_the_project_wide_anisotropy_rule) {
    a::SamplerSettings s;
    s.filter = a::TextureFilter::Point; s.aniso = 0; s.mip_bias = 1.5f; s.wrap_u = a::TextureWrap::Mirror; s.wrap_v = a::TextureWrap::Clamp; s.wrap_w = a::TextureWrap::MirrorOnce;
    jage::core::json::Object o;
    a::write_sampler_settings(s, o);
    a::SamplerSettings back;
    std::string error;
    JAGE_CHECK(a::parse_sampler_settings(jage::core::json::Value(std::move(o)), back, error) && back == s);
    for (const char* key : {"filter_mode", "aniso_level", "mip_bias"}) {
        jage::core::json::Object bad;
        bad.emplace_back(key, jage::core::json::Value(std::string("x")));
        JAGE_CHECK(!a::parse_sampler_settings(jage::core::json::Value(std::move(bad)), back, error) && error.find(key) != std::string::npos);
    }
    a::AnisotropicFiltering mode = a::AnisotropicFiltering::Enable;
    JAGE_CHECK(a::parse_anisotropic_filtering("force", mode) && mode == a::AnisotropicFiltering::ForceEnable && a::anisotropic_filtering_name(mode) == "force" && !a::parse_anisotropic_filtering("forced", mode));
    // Texture.anisoLevel under Forced On: 0 none, 1 to 9 nine, above nine the level up to 16
    a::SamplerSettings level;
    level.aniso = 3;
    JAGE_CHECK(a::effective_anisotropy(level, a::AnisotropicFiltering::ForceEnable) == 9 && a::effective_anisotropy(level, a::AnisotropicFiltering::Enable) == 3 && a::effective_anisotropy(level, a::AnisotropicFiltering::Disable) == 1);
}
