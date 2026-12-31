#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <new>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
std::atomic<bool> g_watch_alloc{false};
std::atomic<std::size_t> g_largest_alloc{0};
}  // namespace
// The allocation hook is left out of the Linux thread sanitizer build: its runtime defines these operators too, a link error there.
#if defined(__linux__)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_IMAGES_TEST_NO_ALLOC_HOOK 1
#endif
#endif
#endif
#if !defined(JAGE_IMAGES_TEST_NO_ALLOC_HOOK)
void* operator new(std::size_t n) {
    if (g_watch_alloc.load(std::memory_order_relaxed)) {
        std::size_t seen = g_largest_alloc.load(std::memory_order_relaxed);
        while (n > seen && !g_largest_alloc.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {}
    }
    void* p = std::malloc(n == 0 ? 1 : n);
    if (p == nullptr) std::abort();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return std::malloc(n == 0 ? 1 : n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

namespace jage_assets_tests {
// The largest single allocation `fn` makes (0 where the hook is left out); test_texture_file.cpp asks it too.
std::size_t largest_allocation(const std::function<void()>& fn);
std::size_t largest_allocation(const std::function<void()>& fn) {
    g_largest_alloc.store(0);
    g_watch_alloc.store(true);
    fn();
    g_watch_alloc.store(false);
    return g_largest_alloc.load();
}
}  // namespace jage_assets_tests

namespace {

using Bytes = std::vector<std::uint8_t>;
using jage_assets_tests::largest_allocation;

std::string refusal(const Bytes& bytes, bool (*decode)(std::span<const std::uint8_t>, a::Image&, std::string&) = &a::decode_image) {
    const Bytes exact(bytes.begin(), bytes.end());
    a::Image img;
    std::string error;
    return decode(exact, img, error) ? std::string("decoded") : error;
}

void put_le(Bytes& b, std::uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
void put_be(Bytes& b, std::uint64_t v, int n) { for (int i = n - 1; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
Bytes cat(std::initializer_list<Bytes> parts) { Bytes out; for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end()); return out; }

// ---- JPEG pieces: a marker segment, a frame of components 1..n sampled 1x1, tables whose only code '0' is `dc` and `ac`
Bytes jseg(std::uint8_t marker, const Bytes& body) { Bytes b{0xFF, marker}; put_be(b, body.size() + 2, 2); b.insert(b.end(), body.begin(), body.end()); return b; }
const Bytes kSoi{0xFF, 0xD8}, kEoi{0xFF, 0xD9};
Bytes jframe(std::uint8_t marker, std::uint32_t w, std::uint32_t h, int components) {
    Bytes body{8};
    put_be(body, h, 2); put_be(body, w, 2);
    body.push_back(static_cast<std::uint8_t>(components));
    for (int i = 0; i < components; ++i) { body.push_back(static_cast<std::uint8_t>(i + 1)); body.push_back(0x11); body.push_back(0); }
    return jseg(marker, body);
}
Bytes jtable(std::uint8_t class_and_id, std::uint8_t value) { Bytes body{class_and_id, 1}; body.resize(17, 0); body.push_back(value); return jseg(0xC4, body); }
Bytes jtables() { return cat({jtable(0x00, 0x00), jtable(0x10, 0x00)}); }
// a scan header naming `ids` with the table selector `tables`, then entropy-coded bytes
Bytes jscan(const std::vector<std::uint8_t>& ids, std::uint8_t tables, std::uint8_t ss, std::uint8_t se, std::uint8_t ahal, const Bytes& data) {
    Bytes body{static_cast<std::uint8_t>(ids.size())};
    for (const std::uint8_t id : ids) { body.push_back(id); body.push_back(tables); }
    body.push_back(ss); body.push_back(se); body.push_back(ahal);
    return cat({jseg(0xDA, body), data});
}

// ---- headers of each format claiming w x h, and no image data
Bytes png_header(std::uint32_t w, std::uint32_t h) {
    Bytes b{137, 80, 78, 71, 13, 10, 26, 10};
    put_be(b, 13, 4); b.insert(b.end(), {'I', 'H', 'D', 'R'}); put_be(b, w, 4); put_be(b, h, 4); b.insert(b.end(), {8, 6, 0, 0, 0}); put_be(b, 0, 4);
    put_be(b, 0, 4); b.insert(b.end(), {'I', 'E', 'N', 'D'}); put_be(b, 0, 4);
    return b;
}
Bytes jpeg_header(std::uint32_t w, std::uint32_t h) { return cat({kSoi, jframe(0xC0, w, h, 1), kEoi}); }
Bytes exr_header(std::uint32_t w, std::uint32_t h) {
    Bytes b{0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0};
    auto attr = [&](const char* name, const char* type, const Bytes& v) {
        for (const char* c = name; *c != 0; ++c) b.push_back(static_cast<std::uint8_t>(*c));
        b.push_back(0);
        for (const char* c = type; *c != 0; ++c) b.push_back(static_cast<std::uint8_t>(*c));
        b.push_back(0);
        put_le(b, v.size(), 4);
        b.insert(b.end(), v.begin(), v.end());
    };
    Bytes channels{'R', 0};
    put_le(channels, 1, 4); put_le(channels, 0, 4); put_le(channels, 1, 4); put_le(channels, 1, 4); channels.push_back(0);
    Bytes window;
    put_le(window, 0, 4); put_le(window, 0, 4); put_le(window, w - 1, 4); put_le(window, h - 1, 4);
    attr("channels", "chlist", channels);
    attr("compression", "compression", {0});
    attr("dataWindow", "box2i", window);
    attr("lineOrder", "lineOrder", {0});
    b.push_back(0);
    return b;
}
Bytes tiff_header(std::uint32_t w, std::uint32_t h) {
    Bytes b{'I', 'I', 42, 0, 8, 0, 0, 0};
    const std::uint32_t tags[][3] = {{256, 4, w}, {257, 4, h}, {258, 3, 8}, {259, 3, 1}, {262, 3, 1}, {273, 4, 8}, {277, 3, 1}, {278, 4, h}, {279, 4, 0}};
    put_le(b, std::size(tags), 2);
    for (const auto& t : tags) { put_le(b, t[0], 2); put_le(b, t[1], 2); put_le(b, 1, 4); put_le(b, t[2], 4); }
    put_le(b, 0, 4);
    return b;
}
Bytes bmp_header(std::uint32_t w, std::uint32_t h) {
    Bytes b{'B', 'M'};
    put_le(b, 54, 4); put_le(b, 0, 4); put_le(b, 54, 4); put_le(b, 40, 4); put_le(b, w, 4); put_le(b, h, 4); put_le(b, 1, 2); put_le(b, 24, 2);
    b.resize(54, 0);
    return b;
}

// An uncompressed EXR of one FLOAT channel R; chunk k, stored k-th, holds row rows[k], each pixel 1 + its row.
struct Exr {
    std::uint32_t w = 1, h = 1;
    std::vector<std::int32_t> rows{0};
    std::uint8_t line_order = 0;
    const char* short_attribute = nullptr;  // written one byte shorter than its type
    std::uint64_t first_offset = 0;         // replaces chunk 0's offset when set
    std::uint8_t compression = 0;
    Bytes payload;                          // the data of a single chunk when set
};
Bytes exr_bytes(const Exr& e) {
    Bytes b{0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0};
    auto attr = [&](std::string_view name, std::string_view type, Bytes v) {
        if (e.short_attribute != nullptr && name == e.short_attribute) v.pop_back();
        b.insert(b.end(), name.begin(), name.end());
        b.push_back(0);
        b.insert(b.end(), type.begin(), type.end());
        b.push_back(0);
        put_le(b, v.size(), 4);
        b.insert(b.end(), v.begin(), v.end());
    };
    Bytes channels{'R', 0};
    put_le(channels, 2, 4); put_le(channels, 0, 4); put_le(channels, 1, 4); put_le(channels, 1, 4); channels.push_back(0);
    Bytes window;
    put_le(window, 0, 4); put_le(window, 0, 4); put_le(window, e.w - 1, 4); put_le(window, e.h - 1, 4);
    attr("channels", "chlist", channels);
    attr("compression", "compression", {e.compression});
    attr("dataWindow", "box2i", window);
    attr("lineOrder", "lineOrder", {e.line_order});
    b.push_back(0);
    const std::size_t table = b.size(), chunk = 8 + 4 * std::size_t{e.w};
    for (std::size_t k = 0; k < e.rows.size(); ++k) put_le(b, k == 0 && e.first_offset != 0 ? e.first_offset : table + 8 * e.rows.size() + k * chunk, 8);
    for (const std::int32_t y : e.rows) {
        put_le(b, static_cast<std::uint32_t>(y), 4);
        if (!e.payload.empty()) { put_le(b, e.payload.size(), 4); b.insert(b.end(), e.payload.begin(), e.payload.end()); continue; }
        put_le(b, 4 * e.w, 4);
        const float v = 1.0f + static_cast<float>(y);
        std::uint32_t bits;
        std::memcpy(&bits, &v, 4);
        for (std::uint32_t x = 0; x < e.w; ++x) put_le(b, bits, 4);
    }
    return b;
}
float red(const a::Image& img, std::uint32_t x, std::uint32_t y) {
    float v;
    std::memcpy(&v, img.pixels.data() + (std::size_t{y} * img.width + x) * 16, 4);
    return v;
}
Bytes hdr_header(std::uint32_t w, std::uint32_t h) {
    const std::string t = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(h) + " +X " + std::to_string(w) + "\n";
    return Bytes(t.begin(), t.end());
}
// type 2 (true colour) of 32 bits, or `type` and `bpp` as given, with a colour map of `map_entries` entries of `map_bits`
Bytes tga_bytes(std::uint32_t w, std::uint32_t h, std::uint8_t type = 2, std::uint8_t bpp = 32, std::uint16_t map_entries = 0, std::uint8_t map_bits = 0) {
    Bytes b{0, static_cast<std::uint8_t>(map_entries != 0 ? 1 : 0), type, 0, 0};
    put_le(b, map_entries, 2);
    b.push_back(map_bits);
    put_le(b, 0, 4);
    put_le(b, w, 2); put_le(b, h, 2);
    b.push_back(bpp);
    b.push_back(0x20);
    return b;
}
Bytes tga_header(std::uint32_t w, std::uint32_t h) { return tga_bytes(w, h); }

struct Format {
    const char* name;
    Bytes (*header)(std::uint32_t, std::uint32_t);
};
// Every image format decode_image reads: a new decoder adds its row here.
const Format kFormats[] = {{"png", &png_header}, {"jpeg", &jpeg_header}, {"exr", &exr_header}, {"hdr", &hdr_header}, {"tiff", &tiff_header}, {"bmp", &bmp_header}, {"tga", &tga_header}};

}  // namespace

JAGE_TEST(images, every_decoder_refuses_sides_above_16384) {
    bool jpeg_capped = false;
    for (const Format& f : kFormats) {
        const std::string limit = std::string(f.name) + ": larger than 16384";
        const std::string wide = refusal(f.header(16385, 1)), tall = refusal(f.header(1, 16385)), at_limit = refusal(f.header(16384, 1));
        const bool refused = wide == limit && tall == limit && at_limit != limit && !at_limit.empty();
        if (!refused) std::printf("    %s: 16385 x 1 \"%s\", 1 x 16385 \"%s\", 16384 x 1 \"%s\"\n", f.name, wide.c_str(), tall.c_str(), at_limit.c_str());
        JAGE_CHECK(refused);
        if (!refused) continue;
        if (std::string(f.name) == "jpeg") jpeg_capped = true;
        std::string both;
        const std::size_t largest = largest_allocation([&] { both = refusal(f.header(16385, 16385)); });
        if (largest >= (1u << 20)) std::printf("    %s: 16385 x 16385 allocated %zu bytes\n", f.name, largest);
        JAGE_CHECK(both == limit && largest < (1u << 20));
    }
    // a frame without a scan: refused before its coefficients are sized
    if (!jpeg_capped) return;
    std::string no_scan;
    const std::size_t largest = largest_allocation([&] { no_scan = refusal(jpeg_header(16384, 16384)); });
    JAGE_CHECK(no_scan == "jpeg: no scan" && largest < (1u << 20));
}

JAGE_TEST(images, jpeg_scan_with_more_components_than_the_frame_is_refused) {
    for (const int ns : {0, 5, 255}) {
        const Bytes bytes = cat({kSoi, jframe(0xC0, 8, 8, 1), jtables(), jscan(std::vector<std::uint8_t>(static_cast<std::size_t>(ns), 1), 0x00, 0, 63, 0, Bytes(64, 0)), kEoi});
        JAGE_CHECK(refusal(bytes) == "jpeg: scan names " + std::to_string(ns) + " components of a frame of 1");
    }
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 1), jtables(), jscan({1, 1}, 0x00, 0, 63, 0, Bytes(64, 0)), kEoi})) == "jpeg: scan names 2 components of a frame of 1");
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 3), jtables(), jscan({1, 1}, 0x00, 0, 63, 0, Bytes(64, 0)), kEoi})) == "jpeg: scan names a component twice");
    // 1 to 4 components in the first scan of a four-component frame, the rest in a second scan
    for (std::uint8_t first = 1; first <= 4; ++first) {
        std::vector<std::uint8_t> a_ids, b_ids;
        for (std::uint8_t id = 1; id <= 4; ++id) (id <= first ? a_ids : b_ids).push_back(id);
        Bytes bytes = cat({kSoi, jframe(0xC0, 8, 8, 4), jtables(), jscan(a_ids, 0x00, 0, 63, 0, Bytes(2, 0))});
        if (!b_ids.empty()) bytes = cat({bytes, jscan(b_ids, 0x00, 0, 63, 0, Bytes(2, 0))});
        bytes = cat({bytes, kEoi});
        const std::string r = refusal(bytes);
        if (r != "decoded") std::printf("    %d components in the first scan: %s\n", first, r.c_str());
        JAGE_CHECK(r == "decoded");
    }
}

JAGE_TEST(images, jpeg_progressive_scan_with_spectral_end_over_63_is_refused) {
    // a refinement scan over one AC table whose only code '0' is run 15, size 1
    auto refine = [](std::uint8_t ss, std::uint8_t se) { return refusal(cat({kSoi, jframe(0xC2, 8, 8, 1), jtable(0x10, 0xF1), jscan({1}, 0x00, ss, se, 0x10, Bytes(64, 0x55)), kEoi})); };
    const char* bad = "jpeg: bad spectral selection or approximation";
    JAGE_CHECK(refine(1, 64) == bad);
    JAGE_CHECK(refine(1, 255) == bad);
    JAGE_CHECK(refine(64, 64) == bad);
    JAGE_CHECK(refine(10, 5) == bad);
    JAGE_CHECK(refine(0, 63) == bad);
    JAGE_CHECK(refine(1, 63) == "decoded");
}

// The night's fuzz input: a progressive frame of 2101 x 4392 whose scans hold a few bytes; their padding decoded block after block
// over coefficients allocated for the whole frame
const std::uint8_t kScanPastItsData[] = {
    0xFF, 0xD8, 0xFF, 0xC2, 0x00, 0x11, 0x08, 0x11, 0x28, 0x08, 0x35, 0x03, 0x01, 0x41, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xC4, 0x00,
    0x16, 0x00, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13, 0x00, 0x07, 0x4A, 0x4A, 0x4A,
    0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x4A, 0x00, 0xC4, 0x00, 0x00, 0xF7, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x07, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x01, 0x02, 0x14, 0x03, 0x10, 0x00, 0x00, 0x25,
};

JAGE_TEST(images, jpeg_scan_that_reads_past_its_data_is_refused) {
    a::Image picture;
    picture.width = picture.height = 64;
    picture.pixels.resize(64 * 64 * 4);
    for (std::size_t i = 0; i < picture.pixels.size(); ++i) picture.pixels[i] = static_cast<std::uint8_t>(i * 7 + i / 256);
    const Bytes whole = a::encode_jpeg(picture);
    JAGE_CHECK(refusal(whole, &a::decode_jpeg) == "decoded");
    // the same file with its scan's data cut in half and its end marker after the cut
    std::size_t sos = 0;
    while (sos + 3 < whole.size() && !(whole[sos] == 0xFF && whole[sos + 1] == 0xDA)) ++sos;
    JAGE_CHECK(sos + 3 < whole.size());
    if (sos + 3 >= whole.size()) return;
    const std::size_t data = sos + 2 + (static_cast<std::size_t>(whole[sos + 2]) << 8 | whole[sos + 3]);
    Bytes cut(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(data + (whole.size() - data) / 2));
    cut.push_back(0xFF);
    cut.push_back(0xD9);
    const std::string halved = refusal(cut, &a::decode_jpeg);
    if (halved != "jpeg: scan data ends before its last block") std::printf("    the halved scan: \"%s\"\n", halved.c_str());
    JAGE_CHECK(halved == "jpeg: scan data ends before its last block");
}

// a frame of four components sampled 4x4 at 16384 x 16384: 512 MiB of coefficients each, claimed by a header of about 100 bytes
Bytes jpeg_frame_larger_than_its_data() {
    Bytes body{8};
    put_be(body, 16384, 2); put_be(body, 16384, 2);
    body.push_back(4);
    for (std::uint8_t id = 1; id <= 4; ++id) { body.push_back(id); body.push_back(0x44); body.push_back(0); }
    return cat({kSoi, jseg(0xC0, body), jtables(), jscan({1, 2, 3, 4}, 0x00, 0, 63, 0, Bytes(12, 0)), kEoi});
}

JAGE_TEST(images, jpeg_frame_larger_than_its_scan_data_is_refused_before_its_coefficients) {
    std::string r;
    const std::size_t largest = largest_allocation([&] { r = refusal(jpeg_frame_larger_than_its_data(), &a::decode_jpeg); });
    if (r != "jpeg: scan data shorter than its blocks" || largest > (1u << 20)) std::printf("    \"%s\", largest allocation %zu bytes\n", r.c_str(), largest);
    JAGE_CHECK(r == "jpeg: scan data shorter than its blocks");
    JAGE_CHECK(largest <= (1u << 20));
    // the night's 95 bytes claim 433,161 blocks in their first scan: refused the same way, before an allocation
    const Bytes night(std::begin(kScanPastItsData), std::end(kScanPastItsData));
    std::string n;
    const std::size_t night_largest = largest_allocation([&] { n = refusal(night, &a::decode_jpeg); });
    JAGE_CHECK(n == "jpeg: scan data shorter than its blocks" && night_largest <= (1u << 20));
    // a component no scan names has no coefficients to transform
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 3), jtables(), jscan({1, 3}, 0x00, 0, 63, 0, Bytes(2, 0)), kEoi}), &a::decode_jpeg)
               == "jpeg: component 2 is in no scan");
}

// The streams the padding and data rules keep: each block of these tables is the two bits 00 (DC category 0, then EOB)
JAGE_TEST(images, jpeg_legal_streams_that_end_on_their_data_decode) {
    // restart intervals of one MCU: each interval's block ends in the byte before its RSTn (00 padded with 1 bits)
    Bytes dri{0, 1};
    const Bytes restarts = cat({kSoi, jframe(0xC0, 32, 8, 1), jtables(), jseg(0xDD, dri),
                               jscan({1}, 0x00, 0, 63, 0, {0x3F, 0xFF, 0xD0, 0x3F, 0xFF, 0xD1, 0x3F, 0xFF, 0xD2, 0x3F}), kEoi});
    JAGE_CHECK(refusal(restarts, &a::decode_jpeg) == "decoded");
    // four blocks of two bits: the last code ends on the last bit of the only data byte
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 32, 8, 1), jtables(), jscan({1}, 0x00, 0, 63, 0, {0x00}), kEoi}), &a::decode_jpeg) == "decoded");
    // a whole file without its end marker decodes to the same pixels
    a::Image picture;
    picture.width = picture.height = 32;
    picture.pixels.resize(32 * 32 * 4);
    for (std::size_t i = 0; i < picture.pixels.size(); ++i) picture.pixels[i] = static_cast<std::uint8_t>(i * 5 + i / 128);
    const Bytes whole = a::encode_jpeg(picture);
    JAGE_CHECK(whole.size() > 2 && whole[whole.size() - 2] == 0xFF && whole[whole.size() - 1] == 0xD9);
    const Bytes open(whole.begin(), whole.end() - 2);
    a::Image with_end, without_end;
    std::string e1, e2;
    JAGE_CHECK(a::decode_jpeg(whole, with_end, e1) && a::decode_jpeg(open, without_end, e2) && with_end.pixels == without_end.pixels);
    // a flat progressive file of ten scans whose AC scans are long EOB runs: written by macOS ImageIO (CGImageDestination with
    // kCGImagePropertyJFIFIsProgressive) from a grey 1024 x 1024 image, 12,293 bytes
    std::string fixtures;
    Bytes flat;
    JAGE_CHECK(jage::platform::get_env("JAGE_ASSETS_FIXTURES", fixtures) && jage::platform::read_file(fixtures + "/flat-progressive-1024.jpg", flat));
    a::Image grey;
    std::string e3;
    const bool decoded = a::decode_jpeg(flat, grey, e3);
    if (!decoded) std::printf("    the progressive fixture: \"%s\"\n", e3.c_str());
    JAGE_CHECK(decoded && grey.width == 1024 && grey.height == 1024);
    bool level = decoded;
    for (std::size_t i = 0; decoded && i < grey.pixels.size(); i += 4) level = level && grey.pixels[i] >= 126 && grey.pixels[i] <= 130 && grey.pixels[i + 3] == 255;
    JAGE_CHECK(level);
}

JAGE_TEST(images, jpeg_scan_naming_a_table_above_3_or_an_undefined_table_is_refused) {
    auto baseline = [](std::uint8_t tables) { return refusal(cat({kSoi, jframe(0xC0, 8, 8, 1), jtables(), jscan({1}, tables, 0, 63, 0, Bytes(2, 0)), kEoi})); };
    const char* undefined = "jpeg: scan names an undefined Huffman table";
    JAGE_CHECK(baseline(0xFF) == undefined);
    JAGE_CHECK(baseline(0x40) == undefined);
    JAGE_CHECK(baseline(0x11) == undefined);
    JAGE_CHECK(baseline(0x01) == undefined);
    JAGE_CHECK(baseline(0x00) == "decoded");
}

JAGE_TEST(images, exr_with_its_chunks_outside_the_file_fails_before_its_pixels_are_allocated) {
    // 4096 x 4096 with a whole offset table pointing past the end: 256 MiB of pixels were sized before the first chunk was looked at
    Exr e;
    e.w = 4096;
    e.h = 4096;
    e.rows.clear();
    Bytes bytes = exr_bytes(e);
    bytes.resize(bytes.size() + 8 * 4096, 0x7F);
    std::string r;
    const std::size_t largest = largest_allocation([&] { r = refusal(bytes); });
    JAGE_CHECK(r == "exr: bad chunk offset" && largest < (1u << 20));
}

JAGE_TEST(images, exr_chunk_outside_the_data_window_is_refused) {
    for (const std::int32_t y : {-1000000, -1, 1, 2147483647}) {
        Exr e;
        e.rows = {y};
        JAGE_CHECK(refusal(exr_bytes(e)) == "exr: chunk outside the data window");
    }
    Exr twice;
    twice.h = 2;
    twice.rows = {0, 0};
    JAGE_CHECK(refusal(exr_bytes(twice)) == "exr: chunk 1 starts at row 0, not its place in the window");
    // the chunk at ymax decodes, and rows land at their y whatever the line order says
    for (const std::uint8_t order : {std::uint8_t{0}, std::uint8_t{1}}) {
        Exr e;
        e.w = 2;
        e.h = 3;
        e.rows = {0, 1, 2};
        e.line_order = order;
        a::Image img;
        std::string error;
        JAGE_CHECK(a::decode_exr(exr_bytes(e), img, error) && img.height == 3 && red(img, 0, 0) == 1.0f && red(img, 1, 2) == 3.0f);
    }
}

namespace {
// a dynamic block whose one-bit code '0' is literal 0, and nothing after its tables
const Bytes kTruncatedLiteralLoop{0x05, 0xC0, 0x81, 0x08, 0x00, 0x00, 0x00, 0x00, 0xA0, 0xFD, 0xA9, 0x0F};
Bytes png_file(std::uint32_t w, std::uint32_t h, std::uint8_t depth, std::uint8_t ctype, const Bytes& idat) {
    Bytes b = png_header(w, h);
    b[24] = depth;
    b[25] = ctype;
    b.resize(b.size() - 12);
    put_be(b, idat.size(), 4); b.insert(b.end(), {'I', 'D', 'A', 'T'}); b.insert(b.end(), idat.begin(), idat.end()); put_be(b, 0, 4);
    put_be(b, 0, 4); b.insert(b.end(), {'I', 'E', 'N', 'D'}); put_be(b, 0, 4);
    return b;
}
}  // namespace

JAGE_TEST(images, inflate_stops_at_the_end_of_its_input) {
    std::vector<std::uint8_t> out;
    std::string error;
    // only the padding bits of its last byte decode, as literals
    const bool stops = !a::inflate(kTruncatedLiteralLoop, out, error, 1u << 20) && error == "deflate: truncated" && out.size() < 8;
    if (!stops) std::printf("    12-byte stream: \"%s\", %zu bytes out\n", error.c_str(), out.size());
    JAGE_CHECK(stops);
    if (!stops) return;
    JAGE_CHECK(refusal(png_file(1, 1, 8, 0, cat({{0x78, 0x01}, kTruncatedLiteralLoop, {0, 0, 0, 0}}))) == "deflate: truncated");
    // a whole stream that inflates to more than the header implies is refused at the limit
    const Bytes zeros(1u << 20, 0);
    JAGE_CHECK(refusal(png_file(1, 1, 8, 0, a::zlib_deflate(zeros))) == "deflate: output over its limit");
    Exr zip;
    zip.compression = 2;
    zip.payload = a::zlib_deflate(Bytes(4096, 0));
    JAGE_CHECK(refusal(exr_bytes(zip)) == "exr: deflate: output over its limit");
    zip.payload = a::zlib_deflate(Bytes(4, 0x40));
    JAGE_CHECK(refusal(exr_bytes(zip)) == "decoded");
}

JAGE_TEST(images, png_with_too_little_data_fails_before_its_pixels_are_allocated) {
    // a 16-bit RGBA header over an empty stream: 128 MiB at 4096 and 2 GiB at 16384 were cleared before the data was looked at
    for (const std::uint32_t side : {4096u, 16384u}) {
        const Bytes bytes = png_file(side, side, 16, 6, a::zlib_store({}));
        std::string r;
        const std::size_t largest = largest_allocation([&] { r = refusal(bytes); });
        if (r != "png: image data too short" || largest >= (1u << 20)) std::printf("    %u: \"%s\", largest allocation %zu bytes\n", side, r.c_str(), largest);
        JAGE_CHECK(r == "png: image data too short" && largest < (1u << 20));
        if (largest >= (1u << 20)) return;
    }
}

JAGE_TEST(images, hdr_and_tga_with_too_little_data_fail_before_their_pixels_are_allocated) {
    // 4096 x 4096 headers over no pixels: 256 MiB (HDR) and 64 MiB (TGA) were sized before the first pixel was read
    const Bytes files[] = {hdr_header(4096, 4096), tga_bytes(4096, 4096), tga_bytes(4096, 4096, 10)};
    const char* expect[] = {"hdr: truncated", "tga: truncated", "tga: truncated"};
    for (std::size_t i = 0; i < std::size(files); ++i) {
        std::string r;
        const std::size_t largest = largest_allocation([&] { r = refusal(files[i]); });
        if (r != expect[i] || largest >= (1u << 20)) std::printf("    file %zu: \"%s\", largest allocation %zu bytes\n", i, r.c_str(), largest);
        JAGE_CHECK(r == expect[i] && largest < (1u << 20));
    }
    // sides beyond int and the header's own int maximum
    const std::string huge = "#?RADIANCE\n\n-Y 2147483647 +X 99999999999999999999\n";
    JAGE_CHECK(refusal(Bytes(huge.begin(), huge.end())) == "hdr: larger than 16384");
    // a flat 2 x 1 HDR and an RLE one of 8 x 1 still decode
    Bytes flat = hdr_header(2, 1);
    flat.insert(flat.end(), {128, 64, 32, 129, 1, 2, 3, 128});
    JAGE_CHECK(refusal(flat) == "decoded");
    Bytes rle = hdr_header(8, 1);
    rle.insert(rle.end(), {2, 2, 0, 8});
    for (int c = 0; c < 4; ++c) rle.insert(rle.end(), {136, static_cast<std::uint8_t>(100 + c)});
    JAGE_CHECK(refusal(rle) == "decoded");
}

JAGE_TEST(images, segments_shorter_than_their_fields_are_refused) {
    // each body ends the buffer, so a read past it is a read past the allocation
    JAGE_CHECK(refusal(cat({kSoi, jseg(0xDB, {0x00})})) == "jpeg: DQT segment shorter than its tables");
    JAGE_CHECK(refusal(cat({kSoi, jseg(0xDB, Bytes(65, 0x10))})) == "jpeg: DQT segment shorter than its tables");
    JAGE_CHECK(refusal(cat({kSoi, jseg(0xC0, {8, 0, 8, 0, 8, 1})})) == "jpeg: SOF segment shorter than its components");
    JAGE_CHECK(refusal(cat({kSoi, jseg(0xC0, {8, 0, 8})})) == "jpeg: SOF segment shorter than its components");
    JAGE_CHECK(refusal(cat({kSoi, jseg(0xDD, {})})) == "jpeg: DRI segment too short");
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 1), jtables(), jseg(0xDA, {1})})) == "jpeg: scan header shorter than its components");
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 1), jtables(), jseg(0xDA, {1, 1, 0})})) == "jpeg: scan header shorter than its components");
    for (const char* name : {"compression", "lineOrder", "dataWindow"}) {
        Exr e;
        e.short_attribute = name;
        JAGE_CHECK(refusal(exr_bytes(e)) == "exr: attribute " + std::string(name) + " shorter than its type");
    }
    // TGA: an 8-bit true-colour pixel read as 3 bytes, colour map entries of 0 and 8 bits read as 2
    JAGE_CHECK(refusal(cat({tga_bytes(1, 1, 2, 8), {7}})) == "tga: 8 bits per pixel in image type 2");
    JAGE_CHECK(refusal(cat({tga_bytes(1, 1, 1, 8, 1, 0), {0}})) == "tga: colour map entries of 0 bits");
    JAGE_CHECK(refusal(cat({tga_bytes(1, 1, 1, 8, 1, 8), {9, 0}})) == "tga: colour map entries of 8 bits");
    JAGE_CHECK(refusal(cat({tga_bytes(1, 1, 3, 24), {1, 2, 3}})) == "tga: 24 bits per pixel in image type 3");
    JAGE_CHECK(refusal(cat({tga_bytes(1, 1, 1, 8, 1, 24), {1, 2, 3, 0}})) == "decoded");
    // chunk offsets within 8 of 2^64 and far past the end
    for (const std::uint64_t offset : {std::uint64_t{0xFFFFFFFFFFFFFFF9u}, std::uint64_t{0xFFFFFFFFFFFFFFFFu}, std::uint64_t{1} << 40}) {
        Exr e;
        e.first_offset = offset;
        JAGE_CHECK(refusal(exr_bytes(e)) == "exr: bad chunk offset");
    }
}

JAGE_TEST(images, jpeg_dc_categories_above_15_are_refused_and_the_dc_prediction_stays_in_16_bits) {
    // a DC table whose only code '0' names category 16, 33 or 255: the extra bits read are 16 to 255, a shift by more than 32
    for (const int category : {16, 33, 255}) {
        JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 8, 8, 1), jtable(0x00, static_cast<std::uint8_t>(category)), jtable(0x10, 0x00), jscan({1}, 0x00, 0, 63, 0, Bytes(8, 0)), kEoi})) == "jpeg: bad DC code");
        JAGE_CHECK(refusal(cat({kSoi, jframe(0xC2, 8, 8, 1), jtable(0x00, static_cast<std::uint8_t>(category)), jscan({1}, 0x00, 0, 0, 0x00, Bytes(8, 0)), kEoi})) == "jpeg: bad DC code");
    }
    // category 15 with all extra bits clear is -32767 for every block: 300 progressive blocks at point transform 9 left int at the 145th (-4718583 * 512)
    const Bytes progressive = cat({kSoi, jframe(0xC2, 2400, 8, 1), jtable(0x00, 15), jscan({1}, 0x00, 0, 0, 0x09, Bytes(700, 0)), kEoi});
    JAGE_CHECK(refusal(progressive) == "decoded");
    // baseline blocks of the same category: the prediction is held at -32768 as well
    JAGE_CHECK(refusal(cat({kSoi, jframe(0xC0, 2400, 8, 1), jtable(0x00, 15), jtable(0x10, 0x00), jscan({1}, 0x00, 0, 63, 0, Bytes(700, 0)), kEoi})) == "decoded");
}

namespace {
// A PIZ block by hand: one FLOAT pixel 1.0 (the words 0 and 0x3F80), the values 0 and 1 coded 1 and 00, the run symbol 2 coded 01.
struct Piz {
    std::uint32_t low = 2032, high = 2032;  // the bytes of the value bitmap that are stored: bit 0x3F80
    Bytes bitmap{0x01};
    std::int64_t coded = -1;                // the stated length of the code data; its own when negative
    std::uint32_t first = 0, last = 2, bits = 3;
    Bytes table{0x04, 0x20, 0x80}, data{0x80};
};
Bytes piz_exr(const Piz& z, std::uint32_t w = 1, std::uint32_t h = 1) {
    Exr e;
    e.w = w;
    e.h = h;
    e.compression = 4;
    put_le(e.payload, z.low, 2); put_le(e.payload, z.high, 2);
    e.payload.insert(e.payload.end(), z.bitmap.begin(), z.bitmap.end());
    put_le(e.payload, z.coded >= 0 ? static_cast<std::uint64_t>(z.coded) : 20 + z.table.size() + z.data.size(), 4);
    put_le(e.payload, z.first, 4); put_le(e.payload, z.last, 4); put_le(e.payload, z.table.size(), 4); put_le(e.payload, z.bits, 4); put_le(e.payload, 0, 4);
    e.payload.insert(e.payload.end(), z.table.begin(), z.table.end());
    e.payload.insert(e.payload.end(), z.data.begin(), z.data.end());
    return exr_bytes(e);
}
}  // namespace

JAGE_TEST(images, exr_piz_blocks_with_bad_tables_codes_and_runs_are_refused) {
    auto with = [](const std::function<void(Piz&)>& change, std::uint32_t w = 1, std::uint32_t h = 1) { Piz z; change(z); return refusal(piz_exr(z, w, h)); };
    a::Image img;
    std::string error;
    JAGE_CHECK(a::decode_exr(piz_exr(Piz{}), img, error) && img.width == 1 && red(img, 0, 0) == 1.0f);
    // a value and a run of one more: both words 0
    Piz run;
    run.data = {0xA0, 0x20};
    run.bits = 11;
    JAGE_CHECK(a::decode_exr(piz_exr(run), img, error) && red(img, 0, 0) == 0.0f);
    Exr three;
    three.compression = 4;
    three.payload = {1, 2, 3};
    JAGE_CHECK(refusal(exr_bytes(three)) == "exr: piz: truncated block");
    // the value bitmap: its range and its bytes
    JAGE_CHECK(with([](Piz& z) { z.high = 8192; }) == "exr: piz: value table past its 8192 bytes");
    JAGE_CHECK(with([](Piz& z) { z.low = 0; z.high = 8191; }) == "exr: piz: truncated value table");
    // the code data: its length, its symbol range, its table, its bit count
    JAGE_CHECK(with([](Piz& z) { z.coded = 1000; }) == "exr: piz: code data past its block");
    JAGE_CHECK(with([](Piz& z) { z.coded = 19; }) == "exr: piz: truncated code data");
    JAGE_CHECK(with([](Piz& z) { z.first = 3; }) == "exr: piz: bad code table range");
    JAGE_CHECK(with([](Piz& z) { z.last = 65537; }) == "exr: piz: bad code table range");
    JAGE_CHECK(with([](Piz& z) { z.table.clear(); z.data.clear(); }) == "exr: piz: truncated code table");
    JAGE_CHECK(with([](Piz& z) { z.table = {0xFF, 0xFC}; }) == "exr: piz: code table run past its last symbol");
    // lengths 1 1 1 are three codes of one bit, lengths 3 2 2 leave the two-bit codes on a prefix of the three-bit one
    JAGE_CHECK(with([](Piz& z) { z.table = {0x04, 0x10, 0x40}; }) == "exr: piz: code lengths that are no prefix code");
    JAGE_CHECK(with([](Piz& z) { z.table = {0x0C, 0x20, 0x80}; }) == "exr: piz: code lengths that are no prefix code");
    JAGE_CHECK(with([](Piz& z) { z.bits = 64; }) == "exr: piz: more bits than its code data holds");
    // a block of a million values over three bits is refused before its values are sized
    JAGE_CHECK(with([](Piz&) {}, 16384, 32) == "exr: piz: fewer bits than its block needs");
    // the bits: a run first, a run and values past the block, too few values, bits of no code (lengths 2 0 2), a code cut off
    JAGE_CHECK(with([](Piz& z) { z.data = {0x40, 0x40}; z.bits = 10; }) == "exr: piz: a run before the first value");
    JAGE_CHECK(with([](Piz& z) { z.data = {0xBF, 0xE0}; z.bits = 11; }) == "exr: piz: more values than its block holds");
    JAGE_CHECK(with([](Piz& z) { z.data = {0xE0}; }) == "exr: piz: more values than its block holds");
    JAGE_CHECK(with([](Piz& z) { z.bits = 1; }) == "exr: piz: fewer values than its block holds");
    JAGE_CHECK(with([](Piz& z) { z.table = {0x08, 0x00, 0x80}; z.data = {0xC0}; z.bits = 2; }) == "exr: piz: bits that are no code");
    JAGE_CHECK(with([](Piz& z) { z.data = {0x00}; z.bits = 1; }) == "exr: piz: a code past the end of its bits");
}
