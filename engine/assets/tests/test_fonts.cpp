#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/font_subset.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
bool load_font(const char* name, a::Font& f, std::vector<std::uint8_t>* keep = nullptr) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!p::read_file(p::join(p::join(fixtures(), "font"), name), bytes)) { std::printf("    missing %s\n", name); return false; }
    if (!f.load(bytes, error)) { std::printf("    %s: %s\n", name, error.c_str()); return false; }
    if (keep != nullptr) *keep = bytes;
    return true;
}
void check_font(const a::Font& f, const char* family, bool cff) {
    JAGE_CHECK(f.family() == family && f.cff() == cff && f.glyph_count() > 3000 && f.units_per_em() > 0);
    JAGE_CHECK(f.glyph_index('A') != 0 && f.glyph_index('a') != f.glyph_index('A') && f.glyph_index(0x1F600) == 0);
    const a::GlyphMetrics m = f.metrics(f.glyph_index('A'));
    JAGE_CHECK(m.advance > 0 && m.xmax > m.xmin && m.ymax > m.ymin && m.ymax > static_cast<float>(f.units_per_em()) * 0.5f);
    a::GlyphOutline o;
    JAGE_CHECK(f.outline(f.glyph_index('O'), o) && o.contours.size() == 2 && o.cubic == cff);
    JAGE_CHECK(f.outline(f.glyph_index(0xC5), o) && o.contours.size() >= 3);  // A with ring: composite or three contours
    JAGE_CHECK(f.outline(f.glyph_index(' '), o) && o.contours.empty());
    JAGE_CHECK(f.kerning(f.glyph_index('A'), f.glyph_index('V')) < 0);
    JAGE_CHECK(f.ascender() > 0 && f.descender() < 0);
    bool has_latin = false;
    for (const auto& [lo, hi] : f.coverage()) if (lo <= 'A' && hi >= 'Z') has_latin = true;
    JAGE_CHECK(has_latin);
}
}  // namespace

JAGE_TEST(truetype, roboto_tables_outlines_and_kerning) {
    a::Font f;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", f));
    check_font(f, "Roboto", false);
}

JAGE_TEST(cff, stix_charstrings_and_kerning) {
    a::Font f;
    JAGE_CHECK(load_font("STIXGeneral.otf", f));
    check_font(f, "STIXGeneral", true);
}

JAGE_TEST(cff, the_marker_seed_reaches_the_outline_reader) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    a::Font f;
    JAGE_CHECK(p::read_file(p::normalize(p::join(fixtures(), "../../../../tools/fuzz/seeds/font/cff-marker.otf")), bytes));
    JAGE_CHECK(f.load(bytes, error) && f.cff() && f.glyph_count() == 3 && f.glyph_index('A') == 2);
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    a::GlyphOutline o;
    JAGE_CHECK(f.outline(2, o) && o.cubic && o.contours.size() == 1);
}

JAGE_TEST(sdf, glyph_distance_field_is_inside_positive_and_outside_negative) {
    a::Font f;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", f));
    a::GlyphBitmap b;
    JAGE_CHECK(a::render_sdf(f, f.glyph_index('I'), 64, 6, b) && b.width > 8 && b.height > 40);
    const std::uint8_t centre = b.pixels[static_cast<std::size_t>(b.height / 2) * b.width + b.width / 2];
    const std::uint8_t corner = b.pixels[0];
    JAGE_CHECK(centre > 160 && corner < 96);
    // the field is continuous: neighbouring pixels differ by about one radius step
    int worst = 0;
    for (std::uint32_t y = 0; y < b.height; ++y) for (std::uint32_t x = 1; x < b.width; ++x) worst = std::max(worst, std::abs(static_cast<int>(b.pixels[y * b.width + x]) - static_cast<int>(b.pixels[y * b.width + x - 1])));
    JAGE_CHECK(worst <= 255 / 12 + 2);  // one pixel is 1/12 of the 2*radius range
    a::GlyphBitmap space;
    JAGE_CHECK(a::render_sdf(f, f.glyph_index(' '), 64, 6, space) && space.width == 0);
}

// Bug: the distance counted every contour's segments, so an edge lying inside another contour's fill read as the boundary.
JAGE_TEST(sdf, overlapping_contours_leave_no_seam_inside_their_union) {
    const auto rect = [](float x0, float y0, float x1, float y1) { return std::vector<a::GlyphPoint>{{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}}; };
    a::GlyphOutline cross;
    cross.contours = {rect(0, 10, 40, 20), rect(14, 0, 24, 30)};
    constexpr float kRadius = 4;
    a::GlyphBitmap b;
    a::render_outline_sdf(cross, 1, kRadius, b);
    JAGE_CHECK(b.width == 50 && b.height == 40);
    const auto deep = [](float x, float y, float x0, float y0, float x1, float y1) { return x > x0 + 1 && x < x1 - 1 && y > y0 + 1 && y < y1 - 1; };
    const int floor_value = static_cast<int>(std::floor((0.5 + 1.0 / (2.0 * static_cast<double>(kRadius))) * 255.0));
    int lowest = 255, checked = 0;
    for (std::uint32_t py = 0; py < b.height; ++py) {
        for (std::uint32_t px = 0; px < b.width; ++px) {
            const float x = b.bearing_x + static_cast<float>(px) + 0.5f, y = b.bearing_y - static_cast<float>(py) - 0.5f;
            if (!deep(x, y, 0, 10, 40, 20) && !deep(x, y, 14, 0, 24, 30)) continue;
            ++checked;
            lowest = std::min(lowest, static_cast<int>(b.pixels[static_cast<std::size_t>(py) * b.width + px]));
        }
    }
    std::printf("    %d pixels more than one pixel inside the union, lowest value %d (at least %d)\n", checked, lowest, floor_value);
    JAGE_CHECK(checked > 400 && lowest >= floor_value);
}

// Bug: one crossing found by two formulas gave two cuts an ulp apart, and the piece between them, kept by rounding, left a speck.
JAGE_TEST(sdf, coincident_opposite_contours_leave_no_speck) {
    const std::vector<a::GlyphPoint> star = {{1.48278141f, -3.64121151f}, {16.0172176f, 16.3637352f}, {16.0172234f, -8.36373425f}, {1.48277855f, 11.6412067f}, {25.0f, 4.0f}};
    a::GlyphOutline o;
    o.contours = {star, {{28, 20}, {32, 28}, {28, 40}}, std::vector<a::GlyphPoint>(star.rbegin(), star.rend())};
    constexpr float kScale = 0.37f, kRadius = 4;
    a::GlyphBitmap b;
    a::render_outline_sdf(o, kScale, kRadius, b);
    const float tri[3][2] = {{28 * kScale, 20 * kScale}, {32 * kScale, 28 * kScale}, {28 * kScale, 40 * kScale}};
    const auto seg = [](float px, float py, const float* p, const float* q) {
        const float dx = q[0] - p[0], dy = q[1] - p[1];
        const float t = std::clamp(((px - p[0]) * dx + (py - p[1]) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
        return std::hypot(p[0] + t * dx - px, p[1] + t * dy - py);
    };
    int far = 0, lit = 0;
    for (std::uint32_t py = 0; py < b.height; ++py) {
        for (std::uint32_t px = 0; px < b.width; ++px) {
            const float x = b.bearing_x + static_cast<float>(px) + 0.5f, y = b.bearing_y - static_cast<float>(py) - 0.5f;
            if (std::min({seg(x, y, tri[0], tri[1]), seg(x, y, tri[1], tri[2]), seg(x, y, tri[2], tri[0])}) <= kRadius + 0.5f) continue;
            ++far;
            if (b.pixels[static_cast<std::size_t>(py) * b.width + px] != 0) ++lit;
        }
    }
    std::printf("    %d pixels farther than the radius from the triangle, %d of them above 0\n", far, lit);
    JAGE_CHECK(far > 100 && lit == 0);
}

// A variable font keeps its contours overlapping (the system Roboto of Android 12 and newer): no inside pixel near the field's edge
// value may lie two pixels or more from every outside pixel.
JAGE_TEST(sdf, a_variable_fonts_overlapping_glyphs_have_no_seam) {
    a::Font f;
    JAGE_CHECK(load_font("RobotoVariable-Subset.ttf", f));
    a::AtlasTarget t;
    t.pixel_size = 96; t.radius = 4;  // stems of about 9 pixels: a seam lies farther than two pixels from the outside
    t.ranges = {{'A', 'B'}, {'D', 'F'}, {'H', 'H'}, {'a', 'a'}, {'r', 'r'}, {'t', 't'}, {0xFC, 0xFC}};
    a::FontAtlas atlas;
    std::string error;
    JAGE_CHECK(a::build_atlas(f, t, atlas, error) && atlas.glyphs.size() == 10);
    const int edge_band = static_cast<int>(std::floor((0.5 + 1.0 / (2.0 * static_cast<double>(t.radius))) * 255.0));
    std::string seams;
    for (const a::AtlasGlyph& g : atlas.glyphs) {
        int count = 0;
        const auto at = [&](std::int64_t x, std::int64_t y) { return x < 0 || y < 0 || x >= g.width || y >= g.height ? 0 : static_cast<int>(atlas.pixels[(g.y + static_cast<std::size_t>(y)) * atlas.width + g.x + static_cast<std::size_t>(x)]); };
        for (std::int64_t y = 0; y < g.height; ++y) {
            for (std::int64_t x = 0; x < g.width; ++x) {
                const int v = at(x, y);
                if (v < 128 || v >= edge_band) continue;
                bool outside_near = false;
                for (std::int64_t dy = -2; dy <= 2 && !outside_near; ++dy) for (std::int64_t dx = -2; dx <= 2; ++dx) if (at(x + dx, y + dy) < 128) { outside_near = true; break; }
                if (!outside_near) ++count;
            }
        }
        if (count > 0) seams += std::string(1, static_cast<char>(g.codepoint < 0x80 ? g.codepoint : '?')) + ":" + std::to_string(count) + " ";
    }
    std::printf("    seam pixels per glyph: %s\n", seams.empty() ? "none" : seams.c_str());
    JAGE_CHECK(seams.empty());
}

JAGE_TEST(atlas, latin_coverage_packs_with_metrics_kerning_and_cache) {
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", f, &bytes));
    a::AtlasTarget t;
    t.pixel_size = 32; t.radius = 4;
    t.ranges = a::script_ranges("latin");
    a::FontAtlas atlas;
    std::string error;
    JAGE_CHECK(a::build_atlas(f, t, atlas, error));
    JAGE_CHECK(atlas.width == 2048 && atlas.height > 32 && atlas.glyphs.size() == 191 && !atlas.kerning.empty());
    const a::AtlasGlyph* big_a = nullptr;
    for (const a::AtlasGlyph& g : atlas.glyphs) if (g.codepoint == 'A') big_a = &g;
    JAGE_CHECK(big_a != nullptr && big_a->width > 10 && big_a->advance > 10 && big_a->bearing_y > 20);
    bool av = false;
    for (const auto& [k, v] : atlas.kerning) if (k == a::kerning_key('A', 'V') && v < 0) av = true;
    JAGE_CHECK(av);
    // no two glyph rectangles overlap
    bool overlap = false;
    for (std::size_t i = 0; i < atlas.glyphs.size() && !overlap; ++i) for (std::size_t j = i + 1; j < atlas.glyphs.size(); ++j) {
        const a::AtlasGlyph &x = atlas.glyphs[i], &y = atlas.glyphs[j];
        if (x.width == 0 || y.width == 0 || x.glyph == y.glyph) continue;
        if (x.x < y.x + y.width && y.x < x.x + x.width && x.y < y.y + y.height && y.y < x.y + x.height) { overlap = true; break; }
    }
    JAGE_CHECK(!overlap);
    a::FontAtlas back;
    JAGE_CHECK(a::deserialize_atlas(a::serialize_atlas(atlas), back) && back.glyphs.size() == atlas.glyphs.size() && back.pixels == atlas.pixels && back.kerning.size() == atlas.kerning.size());
    const jage::test::TempDir dir_tmp_1("font-derive", false);
    const std::string& dir = dir_tmp_1.path();
    a::DerivationCache cache(dir);
    a::FontAtlas d1, d2;
    JAGE_CHECK(a::derive_atlas(cache, f, jage::core::sha256(bytes), t, d1, error) && a::derive_atlas(cache, f, jage::core::sha256(bytes), t, d2, error) && cache.hits() == 1 && d1.pixels == d2.pixels);
    (void)p::remove_directory(dir);
    JAGE_CHECK(a::script_ranges("cyrillic").size() == 2 && a::script_ranges("all").front().second == 0x10FFFF);
}

JAGE_TEST(atlas, kerning_walks_the_fonts_pairs_and_the_pixels_stay_byte_identical) {
    a::Font f;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", f));
    a::AtlasTarget t;
    t.pixel_size = 32; t.radius = 4;
    t.ranges = a::script_ranges("latin-ext");
    a::FontAtlas atlas;
    std::string error;
    JAGE_CHECK(a::build_atlas(f, t, atlas, error));
    const std::size_t n = atlas.glyphs.size();
    JAGE_CHECK(n > 600 && atlas.kerning.size() == 601);
    // the work count: one visit per kerning pair of the font, never glyphs squared
    JAGE_CHECK(atlas.kerning_pairs_scanned == f.kerning_table().size() && atlas.kerning_pairs_scanned * 10 < n * n);
    // the list equals the former double loop over the atlas glyphs, entry for entry and in its order
    const float scale = t.pixel_size / static_cast<float>(f.units_per_em());
    std::vector<std::pair<std::uint64_t, float>> brute;
    for (const a::AtlasGlyph& l : atlas.glyphs) for (const a::AtlasGlyph& r : atlas.glyphs) { const float k = f.kerning(l.glyph, r.glyph); if (k != 0) brute.emplace_back(a::kerning_key(l.codepoint, r.codepoint), k * scale); }
    JAGE_CHECK(brute == atlas.kerning);
    // pixels identical on arm64, x86-64 and every standard library: no fused multiply-adds, ties by code point
    const std::string pixel_hash = jage::core::sha256(atlas.pixels).hex();
    if (pixel_hash != "dd3745e677c1044299cf7ec5cc4b3f1d6f0f69de97f86830035e3bba01f1bf64") std::fprintf(stderr, "atlas pixel hash on this platform: %s\n", pixel_hash.c_str());
    JAGE_CHECK(pixel_hash == "dd3745e677c1044299cf7ec5cc4b3f1d6f0f69de97f86830035e3bba01f1bf64");
}

JAGE_TEST(atlas, kerning_keys_are_64_bit_for_every_code_point) {
    // 32-bit keys wrapped for every left code point from U+0F10 (Vietnamese, Greek Extended, CJK, Hangul)
    for (const char* name : {"Roboto-Regular.ttf", "STIXGeneral.otf"}) {
        // both fixture fonts kern U+2018 (left single quotation mark) against letters: a real pair with a left code point past U+0F10
        a::Font f;
        JAGE_CHECK(load_font(name, f));
        a::AtlasTarget t;
        t.pixel_size = 32; t.radius = 4;
        t.ranges = a::script_ranges("latin-ext");
        a::FontAtlas atlas;
        std::string error;
        JAGE_CHECK(a::build_atlas(f, t, atlas, error));
        float quote_a = 0;
        std::size_t high = 0;
        bool decodes = true;
        for (const auto& [k, v] : atlas.kerning) {
            const auto left = static_cast<std::uint32_t>(k >> 32), right = static_cast<std::uint32_t>(k);
            bool l = false, r = false;
            for (const a::AtlasGlyph& g : atlas.glyphs) { l = l || g.codepoint == left; r = r || g.codepoint == right; }
            decodes = decodes && l && r;  // both halves of every key are atlas code points: nothing wrapped
            if (left >= 0xF10) ++high;
            if (k == a::kerning_key(0x2018, 'A')) quote_a = v;
        }
        const float scale = t.pixel_size / static_cast<float>(f.units_per_em());
        const std::uint16_t quote = f.glyph_index(0x2018);
        JAGE_CHECK(decodes && high > 0 && quote != 0 && quote_a < 0 && quote_a == f.kerning(quote, f.glyph_index('A')) * scale);
    }
    // no fixture font kerns a Vietnamese or CJK pair, so these keys are written through the API
    JAGE_CHECK(a::kerning_key(0x1EA0, 'V') == (0x1EA0ull << 32 | 0x56) && a::kerning_key(0x10FFFF, 0x10FFFF) == (0x10FFFFull << 32 | 0x10FFFF));
    a::FontAtlas atlas;
    atlas.width = 4; atlas.height = 2; atlas.pixel_size = 16; atlas.pixels.assign(8, 7);
    atlas.kerning = {{a::kerning_key(0x1EA0, 'V'), -1.5f}, {a::kerning_key(0x4E00, 0x4E01), -2.5f}, {a::kerning_key(0xAC00, 0xAC01), -3.5f}, {a::kerning_key(0x10FFFF, 0x10FFFF), 4.5f}};
    const std::vector<std::uint8_t> blob = a::serialize_atlas(atlas);
    a::FontAtlas back;
    JAGE_CHECK(a::deserialize_atlas(blob, back) && back.kerning == atlas.kerning && back.pixels == atlas.pixels);
    // the former format (32-bit keys, magic JAGEFNT1) is rejected, never misread
    std::vector<std::uint8_t> old = blob;
    old[7] = '1';
    a::FontAtlas none;
    JAGE_CHECK(!a::deserialize_atlas(old, none) && a::kFontEncoderVersion == 7);
}

// Bug: pixel_size and radius entered the atlas key in hundredths while render_sdf reads the floats, so 24.001 and 24.009 shared an atlas.
JAGE_TEST(atlas, sizes_that_differ_below_a_hundredth_key_apart) {
    const jage::core::Sha256 hash = jage::core::sha256("font");
    a::AtlasTarget t1, t2;
    t1.pixel_size = 24.001f;
    t2.pixel_size = 24.009f;
    JAGE_CHECK(!(a::font_derivation_key(hash, t1) == a::font_derivation_key(hash, t2)));
    t2 = t1;
    t2.radius = t1.radius + 0.004f;
    JAGE_CHECK(!(a::font_derivation_key(hash, t1) == a::font_derivation_key(hash, t2)));
}

JAGE_TEST(atlas, a_cache_entry_of_the_former_encoder_version_misses) {
    // the derivation key carries the encoder version, so an atlas cached with 32-bit kerning keys is never read back
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", f, &bytes));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    a::AtlasTarget t;
    t.pixel_size = 24; t.radius = 3;
    t.ranges = {{0x20, 0x7E}};
    a::DerivationKey former;  // the key font_derivation_key built at encoder version 1
    former.input("font", hash);
    former.input("encoder", "jage-font-sdf");
    former.input("version", static_cast<std::uint64_t>(1));
    former.input("pixel_size", static_cast<std::uint64_t>(t.pixel_size * 100));
    former.input("radius", static_cast<std::uint64_t>(t.radius * 100));
    former.input("max_width", static_cast<std::uint64_t>(t.max_width));
    for (const auto& [lo, hi] : t.ranges) former.input("range", static_cast<std::uint64_t>(lo) << 32 | hi);
    const jage::core::Sha256 former_key = former.finish();
    JAGE_CHECK(former_key != a::font_derivation_key(hash, t));
    const jage::test::TempDir dir_tmp_2("font-former", false);
    const std::string& dir = dir_tmp_2.path();
    a::DerivationCache cache(dir);
    std::vector<std::uint8_t> stale;
    JAGE_CHECK(cache.derive(former_key, [](std::vector<std::uint8_t>& produced) { produced = {'J', 'A', 'G', 'E', 'F', 'N', 'T', '1', 0, 0, 0, 0}; return true; }, stale));
    a::FontAtlas atlas;
    std::string error;
    const std::uint64_t hits = cache.hits();
    JAGE_CHECK(a::derive_atlas(cache, f, hash, t, atlas, error) && cache.hits() == hits && !atlas.kerning.empty());
    (void)p::remove_directory(dir);
}

JAGE_TEST(font_db, fonts_import_with_family_and_coverage) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_3("assets-font", false);
    const std::string& root = root_tmp_3.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    for (const char* f : {"Roboto-Regular.ttf", "STIXGeneral.otf"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "font"), f), bytes) && p::write_file(p::join(p::join(root, "assets/ui"), f), bytes));
    }
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("ui/Roboto-Regular.ttf");
    JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Font && r->metadata.find("family")->as_string() == "Roboto" && r->metadata.find("outlines")->as_string() == "truetype");
    const auto s = db.find_path("ui/STIXGeneral.otf");
    JAGE_CHECK(s != nullptr && s->imported && s->metadata.find("outlines")->as_string() == "cff" && !s->metadata.find("coverage")->as_array().empty());
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// ---- shaping and colour glyphs ---------------------------------------------------------------------------------------

namespace {
std::vector<char32_t> code_points(const char32_t* s) { std::vector<char32_t> v; while (*s != 0) v.push_back(*s++); return v; }

using Bytes = std::vector<std::uint8_t>;
void put16(Bytes& b, unsigned v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
void put32(Bytes& b, std::uint32_t v) { put16(b, v >> 16); put16(b, v & 0xFFFF); }

// A square glyph from (x0, y0) to (x1, y1) as a TrueType simple glyph.
Bytes square_glyph(int x0, int y0, int x1, int y1) {
    Bytes g;
    put16(g, 1); put16(g, static_cast<unsigned>(x0)); put16(g, static_cast<unsigned>(y0)); put16(g, static_cast<unsigned>(x1)); put16(g, static_cast<unsigned>(y1));
    put16(g, 3); put16(g, 0);  // end point of the contour, no instructions
    for (int i = 0; i < 4; ++i) g.push_back(1);  // on-curve, 16-bit deltas
    const int xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
    int px = 0, py = 0;
    for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((xs[i] - px) & 0xFFFF)); px = xs[i]; }
    for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((ys[i] - py) & 0xFFFF)); py = ys[i]; }
    return g;
}

// An sfnt with four glyphs (empty, two squares, an empty base glyph 3 mapped from U+E000) and the extra tables given.
Bytes build_font(const std::vector<std::pair<std::string, Bytes>>& extra) {
    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf;
    head[1] = 1;               // version 1.0
    head[18] = 0x03; head[19] = 0xE8;  // 1000 units per em
    head[51] = 1;              // long loca offsets
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38;  // ascender 1000, descender -200
    hhea[35] = 4;              // four horizontal metrics
    put32(maxp, 0x00005000); put16(maxp, 4);
    for (int i = 0; i < 4; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 3);
    const Bytes g1 = square_glyph(0, 0, 500, 500), g2 = square_glyph(500, 500, 1000, 1000);
    put32(loca, 0); put32(loca, 0);
    put32(loca, static_cast<std::uint32_t>(g1.size())); put32(loca, static_cast<std::uint32_t>(g1.size() + g2.size())); put32(loca, static_cast<std::uint32_t>(g1.size() + g2.size()));
    glyf.insert(glyf.end(), g1.begin(), g1.end());
    glyf.insert(glyf.end(), g2.begin(), g2.end());
    std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}};
    for (const auto& t : extra) tables.push_back(t);
    Bytes out;
    put32(out, 0x00010000); put16(out, static_cast<unsigned>(tables.size())); put16(out, 0); put16(out, 0); put16(out, 0);
    std::size_t offset = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        out.insert(out.end(), name.begin(), name.end());
        put32(out, 0); put32(out, static_cast<std::uint32_t>(offset)); put32(out, static_cast<std::uint32_t>(data.size()));
        offset += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& t : tables) { out.insert(out.end(), t.second.begin(), t.second.end()); while (out.size() % 4 != 0) out.push_back(0); }
    return out;
}

Bytes solid_png(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    a::Image img;
    img.width = img.height = 4;
    img.pixels.assign(4 * 4 * 4, 0);
    for (std::size_t i = 0; i < 16; ++i) { img.pixels[i * 4] = r; img.pixels[i * 4 + 1] = g; img.pixels[i * 4 + 2] = b; img.pixels[i * 4 + 3] = 255; }
    return a::encode_png(img);
}
const std::uint8_t* pixel(const a::ColorGlyph& c, std::uint32_t x, std::uint32_t y) { return c.rgba.data() + (static_cast<std::size_t>(y) * c.width + x) * 4; }
}  // namespace

// Vertical metrics are FreeType's: hhea, typo under USE_TYPO_METRICS, typo then win when hhea is empty.
JAGE_TEST(truetype, vertical_metrics_are_hhea_unless_the_font_asks_for_typo_and_typo_then_win_without_hhea) {
    auto os2 = [](unsigned selection) {
        Bytes t(96, 0);
        t[1] = 4;
        t[62] = static_cast<std::uint8_t>(selection >> 8); t[63] = static_cast<std::uint8_t>(selection);
        t[68] = 0x03; t[69] = 0x20; t[70] = 0xFE; t[71] = 0xD4; t[72] = 0x00; t[73] = 0x64;  // typo 800, -300, gap 100
        t[74] = 0x04; t[75] = 0x4C; t[76] = 0x01; t[77] = 0x90;                              // win 1100, 400
        return t;
    };
    auto metrics = [](const Bytes& bytes) {
        a::Font f;
        std::string error;
        JAGE_CHECK(f.load(bytes, error));
        return std::array<float, 3>{f.ascender(), f.descender(), f.line_gap()};
    };
    auto without_hhea = [](Bytes b) {
        for (std::size_t e = 12; e + 16 <= b.size(); e += 16)
            if (std::memcmp(b.data() + e, "hhea", 4) == 0) { const std::size_t o = static_cast<std::size_t>(b[e + 8]) << 24 | static_cast<std::size_t>(b[e + 9]) << 16 | static_cast<std::size_t>(b[e + 10]) << 8 | b[e + 11]; std::fill(b.begin() + static_cast<std::ptrdiff_t>(o) + 4, b.begin() + static_cast<std::ptrdiff_t>(o) + 10, std::uint8_t{0}); break; }
        return b;
    };
    JAGE_CHECK((metrics(build_font({{"OS/2", os2(0x40)}})) == std::array<float, 3>{1000, -200, 0}));
    JAGE_CHECK((metrics(build_font({{"OS/2", os2(0xC0)}})) == std::array<float, 3>{800, -300, 100}));
    JAGE_CHECK((metrics(without_hhea(build_font({{"OS/2", os2(0x40)}}))) == std::array<float, 3>{800, -300, 100}));
    Bytes no_typo = os2(0x40);
    std::fill(no_typo.begin() + 68, no_typo.begin() + 74, std::uint8_t{0});
    JAGE_CHECK((metrics(without_hhea(build_font({{"OS/2", no_typo}}))) == std::array<float, 3>{1100, -400, 0}));
}

JAGE_TEST(shaping, gsub_ligatures_join_code_points_into_one_glyph_and_gpos_kerns_pairs) {
    a::Font stix, roboto;
    JAGE_CHECK(load_font("STIXGeneral.otf", stix) && load_font("Roboto-Regular.ttf", roboto));
    std::vector<a::ShapedGlyph> out;
    // "office" is o, the ffi ligature, c, e: the ligature glyph keeps the cluster of its first letter and the next glyph starts at the c
    JAGE_CHECK(stix.shape(code_points(U"office"), a::ShapeOptions{}, out) && out.size() == 4);
    JAGE_CHECK(out[1].cluster == 1 && out[2].cluster == 4 && out[2].glyph == stix.glyph_index('c') && out[1].glyph != stix.glyph_index('f') && out[1].x_advance > stix.advance(stix.glyph_index('f')));
    a::ShapeOptions plain;
    plain.ligatures = false;
    JAGE_CHECK(stix.shape(code_points(U"office"), plain, out) && out.size() == 6 && out[1].glyph == stix.glyph_index('f'));
    // GPOS pair adjustment pulls V under the A: the advance of A shrinks by the kerning value
    JAGE_CHECK(roboto.shape(code_points(U"AV"), a::ShapeOptions{}, out) && out.size() == 2);
    JAGE_CHECK(out[0].x_advance < roboto.advance(roboto.glyph_index('A')) && out[0].x_advance == roboto.advance(roboto.glyph_index('A')) + roboto.kerning(roboto.glyph_index('A'), roboto.glyph_index('V')));
}

JAGE_TEST(color_glyphs, a_glyph_of_many_layers_is_charged_by_the_pixels_each_layer_touches) {
    // COLR version 0: glyph 3 is `layers` layers of glyph 1, a 500 x 500 unit square at the foot of the em
    const auto layered = [](unsigned layers) {
        Bytes colr, cpal;
        put16(colr, 0); put16(colr, 1); put32(colr, 14); put32(colr, 20); put16(colr, layers);
        put16(colr, 3); put16(colr, 0); put16(colr, layers);
        for (unsigned i = 0; i < layers; ++i) { put16(colr, 1); put16(colr, 0); }
        put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
        const std::uint8_t palette[4] = {0, 0, 255, 255};
        cpal.insert(cpal.end(), palette, palette + 4);
        return build_font({{"COLR", colr}, {"CPAL", cpal}});
    };
    a::Font many, few;
    std::string error;
    JAGE_CHECK(many.load(layered(2000), error) && few.load(layered(100), error));
    const std::uint16_t glyph = many.glyph_index(0xE000);
    a::ColorGlyph g;
    // each layer touches 12 x 12 pixels at 24 pixels per em and 500 x 500 at 1000: 2000 layers cost 5e8 pixels there, past the budget of 2^26, and 100 layers 2.5e7
    JAGE_CHECK(many.color_glyph(glyph, 24, g) && g.width >= 12 && g.height >= 12);
    JAGE_CHECK(!many.color_glyph(glyph, 1000, g));
    JAGE_CHECK(few.color_glyph(few.glyph_index(0xE000), 1000, g) && g.width >= 500 && g.height >= 500);
}

JAGE_TEST(color_glyphs, colr_layers_sbix_and_cbdt_bitmaps_decode_into_rgba) {
    // COLR version 0: glyph 3 is the lower left square in red and the upper right square in blue
    Bytes colr, cpal;
    put16(colr, 0); put16(colr, 1); put32(colr, 14); put32(colr, 20); put16(colr, 2);
    put16(colr, 3); put16(colr, 0); put16(colr, 2);
    put16(colr, 1); put16(colr, 0); put16(colr, 2); put16(colr, 1);
    put16(cpal, 0); put16(cpal, 2); put16(cpal, 1); put16(cpal, 2); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t palette[8] = {0, 0, 255, 255, 255, 0, 0, 255};  // BGRA red, blue
    cpal.insert(cpal.end(), palette, palette + 8);
    a::Font f;
    std::string error;
    const Bytes colr_font = build_font({{"COLR", colr}, {"CPAL", cpal}});
    JAGE_CHECK(f.load(colr_font, error) && f.has_color() && f.has_color_glyph(f.glyph_index(0xE000)) && !f.has_color_glyph(1));
    a::ColorGlyph g;
    JAGE_CHECK(f.color_glyph(f.glyph_index(0xE000), 20, g) && g.width >= 20 && g.height >= 20);
    const std::uint32_t mid_x = static_cast<std::uint32_t>(-g.bearing_x) + 5, bottom_y = static_cast<std::uint32_t>(g.bearing_y) - 5, top_y = static_cast<std::uint32_t>(g.bearing_y) - 15;
    JAGE_CHECK(pixel(g, mid_x, bottom_y)[0] == 255 && pixel(g, mid_x, bottom_y)[2] == 0 && pixel(g, mid_x, bottom_y)[3] == 255);                   // red square
    JAGE_CHECK(pixel(g, mid_x + 10, top_y)[2] == 255 && pixel(g, mid_x + 10, top_y)[0] == 0 && pixel(g, mid_x + 10, top_y)[3] == 255);            // blue square
    JAGE_CHECK(pixel(g, mid_x + 10, bottom_y)[3] == 0);                                                                                           // nothing in the other corner
    // sbix: a 4 x 4 PNG strike of 20 pixels per em, placed by its origin offset
    Bytes sbix;
    const Bytes green = solid_png(0, 255, 0);
    put16(sbix, 1); put16(sbix, 1); put32(sbix, 1); put32(sbix, 12);
    put16(sbix, 20); put16(sbix, 72);
    for (int i = 0; i < 4; ++i) put32(sbix, 24);
    put32(sbix, static_cast<std::uint32_t>(24 + 8 + green.size()));
    put16(sbix, 2); put16(sbix, static_cast<unsigned>(-3) & 0xFFFF); sbix.push_back('p'); sbix.push_back('n'); sbix.push_back('g'); sbix.push_back(' ');
    sbix.insert(sbix.end(), green.begin(), green.end());
    a::Font s;
    JAGE_CHECK(s.load(build_font({{"sbix", sbix}}), error) && s.has_color_glyph(3));
    JAGE_CHECK(s.color_glyph(3, 20, g) && g.width == 4 && g.height == 4 && g.bearing_x == 2 && g.bearing_y == 1 && pixel(g, 1, 1)[1] == 255 && pixel(g, 1, 1)[0] == 0 && pixel(g, 1, 1)[3] == 255);
    JAGE_CHECK(s.color_glyph(3, 10, g) && g.width == 2 && g.height == 2);  // half the size: the bitmap is scaled by the em size
    // CBDT and CBLC: format 17 (small metrics and PNG data) for glyph 3 in a 20 pixel strike
    Bytes cblc, cbdt;
    const Bytes blue = solid_png(0, 0, 255);
    put32(cbdt, 0x00030000);
    const std::uint32_t data_len = 5 + 4 + static_cast<std::uint32_t>(blue.size());
    put32(cblc, 0x00030000); put32(cblc, 1);
    put32(cblc, 56); put32(cblc, 20); put32(cblc, 1); put32(cblc, 0);
    for (int i = 0; i < 24; ++i) cblc.push_back(0);
    put16(cblc, 3); put16(cblc, 3); cblc.push_back(20); cblc.push_back(20); cblc.push_back(32); cblc.push_back(1);
    put16(cblc, 3); put16(cblc, 3); put32(cblc, 8);
    put16(cblc, 1); put16(cblc, 17); put32(cblc, 4); put32(cblc, 0); put32(cblc, data_len);
    cbdt.push_back(4); cbdt.push_back(4); cbdt.push_back(1); cbdt.push_back(3); cbdt.push_back(5);
    put32(cbdt, static_cast<std::uint32_t>(blue.size()));
    cbdt.insert(cbdt.end(), blue.begin(), blue.end());
    a::Font c;
    JAGE_CHECK(c.load(build_font({{"CBLC", cblc}, {"CBDT", cbdt}}), error) && c.has_color_glyph(3) && !c.has_color_glyph(1));
    JAGE_CHECK(c.color_glyph(3, 20, g) && g.width == 4 && g.height == 4 && g.bearing_x == 1 && g.bearing_y == 3 && pixel(g, 2, 2)[2] == 255 && pixel(g, 2, 2)[3] == 255);
}

namespace {
// The script faces of the font library beside the fixtures: Arabic and Thai shape with GSUB and GPOS of their own.
bool load_library_font(const char* name, a::Font& f) {
    std::string dir;
    if (!p::get_env("JAGE_FONT_LIBRARY", dir)) dir = p::normalize(p::join(p::executable_directory(), "../../../share/jage/fonts"));
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!p::read_file(p::join(dir, name), bytes)) { std::printf("    missing %s\n", name); return false; }
    if (!f.load(bytes, error)) { std::printf("    %s: %s\n", name, error.c_str()); return false; }
    return true;
}
bool same_glyphs(const std::vector<a::ShapedGlyph>& x, const std::vector<a::ShapedGlyph>& y) {
    if (x.size() != y.size()) return false;
    for (std::size_t i = 0; i < x.size(); ++i)
        if (x[i].glyph != y[i].glyph || x[i].cluster != y[i].cluster || x[i].x_advance != y[i].x_advance || x[i].x_offset != y[i].x_offset || x[i].y_offset != y[i].y_offset) return false;
    return true;
}
struct ShapeCase { const a::Font* font; std::u32string text; const char* script; const char* language; bool rtl; };
}  // namespace

// Every script, language and option combination shapes the same through a kept plan as through a fresh selection.
JAGE_TEST(shaping, a_shape_plan_gives_the_lookups_of_a_fresh_selection) {
    a::Font roboto, stix, naskh, thai;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", roboto) && load_font("STIXGeneral.otf", stix) && load_library_font("NotoNaskhArabic-Regular.ttf", naskh) && load_library_font("NotoSansThai-Regular.ttf", thai));
    const ShapeCase cases[] = {
        {&roboto, U"office AVATAR Wave fi fl", "Latn", "", false},
        {&roboto, U"e\u0301a\u0308 Tr\u00E8s", "Latn", "TRK ", false},
        {&stix, U"office affluent", "Latn", "", false},
        {&stix, U"office", "DFLT", "", false},
        {&naskh, U"\u0645\u0631\u062D\u0628\u0627 \u0644\u0627 \u0628\u0650\u0633\u0652\u0645\u0650", "Arab", "", true},
        {&naskh, U"\u0645\u0631\u062D\u0628\u0627", "Arab", "URD ", true},
        {&thai, U"\u0E2A\u0E27\u0E31\u0E2A\u0E14\u0E35\u0E04\u0E23\u0E31\u0E1A \u0E01\u0E34\u0E48", "Thai", "THA ", false},
        {&thai, U"\u0E01\u0E34\u0E48\u0E19\u0E49\u0E33", "Thai", "", false},
    };
    a::ShapeScratch scratch;
    std::vector<a::ShapedGlyph> fresh, kept, again;
    int compared = 0, differed = 0, rebuilt = 0;
    for (int round = 0; round < 2; ++round)  // 64 combinations through a table of 16: the second round finds them replaced and builds them anew
        for (const ShapeCase& c : cases)
            for (unsigned bits = 0; bits < 8; ++bits) {
                a::ShapeOptions o;
                o.script = c.script;
                o.language = c.language;
                o.right_to_left = c.rtl;
                o.ligatures = (bits & 1) != 0;
                o.kerning = (bits & 2) != 0;
                o.substitution = (bits & 4) != 0;
                const std::span<const char32_t> text(c.text.data(), c.text.size());
                JAGE_CHECK(c.font->shape(text, o, fresh) && c.font->shape(text, o, kept, scratch));
                const std::uint64_t built = scratch.plans_built();
                JAGE_CHECK(c.font->shape(text, o, again, scratch));  // through the plan the call before built or found
                rebuilt += scratch.plans_built() != built ? 1 : 0;
                ++compared;
                if (!same_glyphs(fresh, kept) || !same_glyphs(fresh, again)) { ++differed; std::printf("    differs: round %d, %s %s, options %u\n", round, c.script, c.language, bits); }
            }
    std::printf("    %d combinations shaped fresh, cold and warm; plans built: %llu\n", compared, static_cast<unsigned long long>(scratch.plans_built()));
    JAGE_CHECK(compared == 2 * 8 * 8 && differed == 0 && rebuilt == 0 && scratch.plans_built() == 128);
}

// A plan is built once per font, script, language and option set, and a font loaded where a freed one lay never takes its plans.
JAGE_TEST(shaping, plans_are_keyed_by_the_fonts_serial) {
    a::ShapeScratch scratch;
    std::vector<a::ShapedGlyph> out, plain;
    const std::vector<char32_t> text = code_points(U"office AV");
    std::optional<a::Font> font;
    font.emplace();
    JAGE_CHECK(load_font("Roboto-Regular.ttf", *font));
    const std::uint64_t first = font->serial();
    const a::Font* where = &*font;
    JAGE_CHECK(first != 0 && font->shape(text, a::ShapeOptions{}, out, scratch) && scratch.plans_built() == 1);
    JAGE_CHECK(font->shape(text, a::ShapeOptions{}, out, scratch) && scratch.plans_built() == 1);
    a::ShapeOptions no_kerning;
    no_kerning.kerning = false;
    JAGE_CHECK(font->shape(text, no_kerning, out, scratch) && scratch.plans_built() == 2);
    JAGE_CHECK(font->shape(text, a::ShapeOptions{}, out, scratch) && scratch.plans_built() == 2);
    // a font loaded again is another font for the plans
    JAGE_CHECK(load_font("Roboto-Regular.ttf", *font) && font->serial() != first);
    JAGE_CHECK(font->shape(text, a::ShapeOptions{}, out, scratch) && scratch.plans_built() == 3);
    // freed, and another font in the same place: its own plan, its own ligatures
    font.reset();
    font.emplace();
    JAGE_CHECK(&*font == where && load_font("STIXGeneral.otf", *font));
    JAGE_CHECK(font->shape(text, a::ShapeOptions{}, out, scratch) && scratch.plans_built() == 4);
    JAGE_CHECK(font->shape(text, a::ShapeOptions{}, plain) && same_glyphs(out, plain) && out.size() == 7);  // o, ffi, c, e, space, A, V
}

// HarfBuzz subsetter: deterministic CFF/TTF cuts, cache key, metrics and SDF parity, error handling.
JAGE_TEST(subset, subset_font_cuts_noto_sans_sc_deterministically_and_preserves_latin_greek_cyrillic) {
    JAGE_CHECK(a::font_subsetter_available() && a::font_subsetter_version().starts_with("harfbuzz-"));
    std::string lib_dir;
    if (!p::get_env("JAGE_FONT_LIBRARY", lib_dir) || lib_dir.empty()) lib_dir = p::normalize(p::join(p::executable_directory(), "../../../share/jage/fonts"));
    std::vector<std::uint8_t> sc_bytes;
    JAGE_CHECK(p::read_file(p::join(lib_dir, "NotoSansSC-Regular.otf"), sc_bytes));
    a::Font full;
    std::string error;
    JAGE_CHECK(full.load(sc_bytes, error) && full.cff() && full.glyph_count() > 30000 && full.glyph_index(0x4E2D) != 0);
    std::vector<std::uint32_t> keep;
    for (const auto& [lo, hi] : full.coverage()) {
        if (lo >= 0x2E80) break;
        const char32_t end = std::min<char32_t>(hi, 0x2E7F);
        for (char32_t cp = lo; cp <= end; ++cp) keep.push_back(static_cast<std::uint32_t>(cp));
    }
    std::vector<std::uint8_t> cut1, cut2;
    JAGE_CHECK(a::subset_font(sc_bytes, keep, cut1, error) && a::subset_font(sc_bytes, keep, cut2, error));
    JAGE_CHECK(cut1 == cut2 && cut1.size() < sc_bytes.size() / 10);
    a::Font cut;
    JAGE_CHECK(cut.load(cut1, error) && cut.cff() && cut.glyph_count() < 2500);
    JAGE_CHECK(cut.glyph_index(0x4E2D) == 0);
    for (char32_t cp : {U'A', U'g', U'0', static_cast<char32_t>(0x03A9), static_cast<char32_t>(0x0414), static_cast<char32_t>(0x20AC)}) {
        const std::uint16_t fg = full.glyph_index(cp), cg = cut.glyph_index(cp);
        JAGE_CHECK(fg != 0 && cg != 0);
        const a::GlyphMetrics fm = full.metrics(fg), cm = cut.metrics(cg);
        JAGE_CHECK(fm.advance == cm.advance && fm.lsb == cm.lsb && fm.xmin == cm.xmin && fm.xmax == cm.xmax);
        a::GlyphBitmap fb, cb;
        JAGE_CHECK(a::render_sdf(full, fg, 32, 4, fb) && a::render_sdf(cut, cg, 32, 4, cb));
        JAGE_CHECK(fb.width == cb.width && fb.height == cb.height && fb.pixels == cb.pixels);
    }
    // TrueType subset preserves kerning and OpenType ligatures
    a::Font roboto;
    std::vector<std::uint8_t> roboto_bytes;
    JAGE_CHECK(load_font("Roboto-Regular.ttf", roboto, &roboto_bytes));
    std::vector<std::uint32_t> latin_cps;
    for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) latin_cps.push_back(cp);
    std::vector<std::uint8_t> roboto_cut_bytes;
    JAGE_CHECK(a::subset_font(roboto_bytes, latin_cps, roboto_cut_bytes, error) && roboto_cut_bytes.size() < roboto_bytes.size());
    a::Font roboto_cut;
    JAGE_CHECK(roboto_cut.load(roboto_cut_bytes, error));
    JAGE_CHECK(roboto_cut.kerning(roboto_cut.glyph_index('A'), roboto_cut.glyph_index('V')) == roboto.kerning(roboto.glyph_index('A'), roboto.glyph_index('V')));
    // derivation cache hit, key stability and miss on a changed glyph set
    const jage::test::TempDir tmp("font-subset-cache", false);
    a::DerivationCache cache(tmp.path());
    const jage::core::Sha256 hash = jage::core::sha256(sc_bytes);
    std::vector<std::uint8_t> d1, d2, d3;
    JAGE_CHECK(a::derive_font_subset(cache, sc_bytes, hash, keep, d1, error) && cache.hits() == 0 && d1 == cut1);
    JAGE_CHECK(a::derive_font_subset(cache, sc_bytes, hash, keep, d2, error) && cache.hits() == 1 && d2 == cut1);
    std::vector<std::uint32_t> with_cjk = keep;
    with_cjk.push_back(0x4E2D);
    JAGE_CHECK(a::font_subset_key(hash, keep) != a::font_subset_key(hash, with_cjk));
    JAGE_CHECK(a::derive_font_subset(cache, sc_bytes, hash, with_cjk, d3, error) && cache.hits() == 1 && d3 != d1);
    a::Font cut_cjk;
    JAGE_CHECK(cut_cjk.load(d3, error) && cut_cjk.glyph_index(0x4E2D) != 0);
    // invalid and empty inputs fail cleanly
    std::vector<std::uint8_t> bad;
    const std::uint8_t garbage[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    JAGE_CHECK(!a::subset_font({}, keep, bad, error) && !error.empty());
    JAGE_CHECK(!a::subset_font(sc_bytes, {}, bad, error) && !error.empty());
    JAGE_CHECK(!a::subset_font(garbage, keep, bad, error) && !error.empty());
    (void)p::remove_directory(tmp.path());
}
