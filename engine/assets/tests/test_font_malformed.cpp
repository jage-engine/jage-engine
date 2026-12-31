#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/fonts/font_internal.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;

namespace {
using Bytes = std::vector<std::uint8_t>;

void be16(Bytes& b, std::uint32_t v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
void be32(Bytes& b, std::uint32_t v) { be16(b, v >> 16); be16(b, v & 0xFFFF); }
void set16(Bytes& b, std::size_t at, std::uint32_t v) { b[at] = static_cast<std::uint8_t>(v >> 8); b[at + 1] = static_cast<std::uint8_t>(v); }
Bytes cat(std::initializer_list<Bytes> parts) { Bytes out; for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end()); return out; }

// an sfnt with `tables` in this order, each 4-byte aligned; the last table ends the file when its length is a multiple of 4
Bytes sfnt(std::uint32_t tag, const std::vector<std::pair<std::string, Bytes>>& tables) {
    Bytes out;
    be32(out, tag);
    be16(out, static_cast<std::uint32_t>(tables.size()));
    be16(out, 0); be16(out, 0); be16(out, 0);
    std::size_t at = 12 + tables.size() * 16;
    for (const auto& [name, body] : tables) {
        out.insert(out.end(), name.begin(), name.end());
        be32(out, 0);
        be32(out, static_cast<std::uint32_t>(at));
        be32(out, static_cast<std::uint32_t>(body.size()));
        at += (body.size() + 3) / 4 * 4;
    }
    for (std::size_t i = 0; i < tables.size(); ++i) {
        out.insert(out.end(), tables[i].second.begin(), tables[i].second.end());
        if (i + 1 < tables.size()) while (out.size() % 4 != 0) out.push_back(0);
    }
    return out;
}
Bytes head() { Bytes b(54, 0); set16(b, 18, 1000); return b; }
Bytes hhea() { Bytes b(36, 0); set16(b, 34, 1); return b; }
Bytes maxp(std::uint32_t glyphs) { Bytes b; be32(b, 0x00005000); be16(b, glyphs); return b; }
Bytes hmtx() { Bytes b; be16(b, 500); be16(b, 0); return b; }
// cmap with one subtable at offset 12
Bytes cmap_of(std::uint32_t platform, std::uint32_t encoding, const Bytes& subtable) { Bytes b; be16(b, 0); be16(b, 1); be16(b, platform); be16(b, encoding); be32(b, 12); b.insert(b.end(), subtable.begin(), subtable.end()); return b; }
// format 4: code point `c` to glyph `g`
Bytes cmap4(std::uint32_t c, std::uint32_t g) {
    Bytes s;
    be16(s, 4); be16(s, 32); be16(s, 0); be16(s, 4); be16(s, 4); be16(s, 1); be16(s, 0);
    be16(s, c); be16(s, 0xFFFF); be16(s, 0); be16(s, c); be16(s, 0xFFFF); be16(s, (g - c) & 0xFFFF); be16(s, 1); be16(s, 0); be16(s, 0);
    return cmap_of(3, 1, s);
}
Bytes cmap12(const std::vector<std::array<std::uint32_t, 3>>& groups) {
    Bytes s;
    be16(s, 12); be16(s, 0); be32(s, static_cast<std::uint32_t>(16 + groups.size() * 12)); be32(s, 0); be32(s, static_cast<std::uint32_t>(groups.size()));
    for (const auto& g : groups) { be32(s, g[0]); be32(s, g[1]); be32(s, g[2]); }
    return cmap_of(3, 10, s);
}

// glyf: 0 empty, 1 a composite of 64 copies of itself, 2 a composite of glyph 3 twice, 3 a triangle
std::pair<Bytes, Bytes> composite_glyphs() {
    Bytes triangle;
    be16(triangle, 1); for (int i = 0; i < 4; ++i) be16(triangle, 0);
    be16(triangle, 2); be16(triangle, 0);
    triangle.insert(triangle.end(), {1, 1, 1});
    be16(triangle, 0); be16(triangle, 100); be16(triangle, static_cast<std::uint32_t>(-100) & 0xFFFF);
    be16(triangle, 0); be16(triangle, 0); be16(triangle, 100);
    triangle.push_back(0);
    auto composite = [](std::uint32_t glyph, int copies) {
        Bytes c;
        be16(c, 0xFFFF); for (int i = 0; i < 4; ++i) be16(c, 0);
        for (int i = 0; i < copies; ++i) { be16(c, 0x0003 | (i + 1 < copies ? 0x20 : 0)); be16(c, glyph); be16(c, static_cast<std::uint32_t>(i) * 100); be16(c, 0); }
        return c;
    };
    const Bytes self = composite(1, 64), pair = composite(3, 2);
    const Bytes glyf = cat({self, pair, triangle});
    Bytes loca;
    for (const std::size_t at : {std::size_t{0}, std::size_t{0}, self.size(), self.size() + pair.size(), glyf.size()}) be16(loca, static_cast<std::uint32_t>(at / 2));
    return {glyf, loca};
}

Bytes index_of(const std::vector<Bytes>& items) {
    Bytes b;
    be16(b, static_cast<std::uint32_t>(items.size()));
    if (items.empty()) return b;
    b.push_back(2);
    std::uint32_t off = 1;
    be16(b, off);
    for (const Bytes& i : items) { off += static_cast<std::uint32_t>(i.size()); be16(b, off); }
    for (const Bytes& i : items) b.insert(b.end(), i.begin(), i.end());
    return b;
}
Bytes dict_int(std::uint32_t v) { Bytes b{29}; be32(b, v); return b; }
// a CFF table: `charstrings` and `subrs` as INDEX bodies, or the raw `top_index` in place of the generated Top DICT INDEX
Bytes cff_table(const Bytes& charstrings, const Bytes& subrs, const Bytes& top_index = {}) {
    const Bytes header{1, 0, 4, 1}, names = index_of({{'A'}}), empty{0, 0};
    const std::size_t top_size = 2 + 1 + 4 + 17;
    const std::size_t chars_at = header.size() + names.size() + (top_index.empty() ? top_size : top_index.size()) + 4;
    const std::size_t private_at = chars_at + charstrings.size();
    const Bytes priv = cat({dict_int(6), {19}});
    const Bytes top = top_index.empty() ? index_of({cat({dict_int(static_cast<std::uint32_t>(chars_at)), {17}, dict_int(static_cast<std::uint32_t>(priv.size())), dict_int(static_cast<std::uint32_t>(private_at)), {18}})}) : top_index;
    return cat({header, names, top, empty, empty, charstrings, priv, subrs});
}
// glyphs: 0 endchar, 1 calls subr 0 (eight levels of subroutines, 100 calls each), 2 a square, 3 the square after a call of the empty subr 8
Bytes fan_out_cff(const Bytes& charstrings_override = {}) {
    std::vector<Bytes> subrs;
    for (int k = 0; k < 8; ++k) { Bytes s; for (int i = 0; i < 100; ++i) { s.push_back(static_cast<std::uint8_t>(k + 33)); s.push_back(10); } s.push_back(11); subrs.push_back(s); }
    subrs.push_back({11});
    const Bytes square{149, 149, 21, 239, 139, 5, 139, 239, 5, 39, 139, 5, 14};
    const Bytes chars = charstrings_override.empty() ? index_of({{14}, {32, 10, 14}, square, cat({{40, 10}, square})}) : charstrings_override;
    return cff_table(chars, index_of(subrs));
}
Bytes otf(const Bytes& cff, std::uint32_t glyphs = 4) { return sfnt(0x4F54544F, {{"head", head()}, {"hhea", hhea()}, {"maxp", maxp(glyphs)}, {"hmtx", hmtx()}, {"cmap", cmap4(0x41, 2)}, {"CFF ", cff}}); }
Bytes ttf(const Bytes& cmap, std::uint32_t glyphs = 4, std::vector<std::pair<std::string, Bytes>> extra = {}) {
    const auto [glyf, loca] = composite_glyphs();
    std::vector<std::pair<std::string, Bytes>> tables{{"head", head()}, {"hhea", hhea()}, {"maxp", maxp(glyphs)}, {"hmtx", hmtx()}, {"loca", loca}, {"glyf", glyf}, {"cmap", cmap}};
    for (auto& e : extra) tables.push_back(std::move(e));
    return sfnt(0x00010000, tables);
}
bool load(a::Font& f, const Bytes& b, std::string& error) { error.clear(); return f.load(b, error); }
Bytes bytes_of_hex(std::string_view hex) {
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    Bytes out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(static_cast<std::uint8_t>(digit(hex[i]) * 16 + digit(hex[i + 1])));
    return out;
}
}  // namespace

JAGE_TEST(font_malformed, collection_offset_past_the_file_is_refused) {
    a::Font f;
    std::string error;
    auto ttc = [](std::uint32_t offset, std::size_t pad) { Bytes b{'t', 't', 'c', 'f'}; be32(b, 0x00010000); be32(b, 1); be32(b, offset); b.resize(b.size() + pad, 0); return b; };
    JAGE_CHECK(!load(f, ttc(0xFFFFFFF8u, 0), error) && error == "font: bad collection offset");
    JAGE_CHECK(!load(f, ttc(0xFFFFFFF4u, 0), error) && error == "font: bad collection offset");
    const Bytes short_face = ttc(17, 12);
    JAGE_CHECK(!load(f, short_face, error) && error == "font: bad collection offset");
    // a collection whose first face sits right behind the header loads
    const Bytes face = ttf(cmap4(0x41, 3));
    Bytes good = ttc(16, 0);
    for (std::size_t i = 0; i < face.size(); ++i) good.push_back(face[i]);
    for (std::size_t t = 0; t < 7; ++t) { const std::size_t at = 16 + 12 + t * 16 + 8; const std::uint32_t o = (static_cast<std::uint32_t>(good[at]) << 24 | static_cast<std::uint32_t>(good[at + 1]) << 16 | static_cast<std::uint32_t>(good[at + 2]) << 8 | good[at + 3]) + 16; good[at] = static_cast<std::uint8_t>(o >> 24); good[at + 1] = static_cast<std::uint8_t>(o >> 16); good[at + 2] = static_cast<std::uint8_t>(o >> 8); good[at + 3] = static_cast<std::uint8_t>(o); }
    JAGE_CHECK(load(f, good, error) && f.glyph_index(0x41) == 3);
}

JAGE_TEST(font_malformed, cff_index_offsets_must_rise_and_stay_inside_the_table) {
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, otf(fan_out_cff()), error));
    // CharStrings INDEX bodies: 4 glyphs, offset size 1
    auto chars = [](std::initializer_list<std::uint32_t> offsets, std::uint8_t osz, std::size_t data) {
        Bytes b;
        be16(b, static_cast<std::uint32_t>(offsets.size() - 1));
        b.push_back(osz);
        for (const std::uint32_t o : offsets) for (int k = osz - 1; k >= 0; --k) b.push_back(static_cast<std::uint8_t>(o >> (8 * k)));
        b.resize(b.size() + data, 14);
        return b;
    };
    // a falling offset: glyph 1 would run from 3 to 2
    JAGE_CHECK(!load(f, otf(fan_out_cff(chars({1, 3, 2, 4, 5}, 1, 4))), error) && error == "cff: bad charstrings index");
    // an offset past the data, with the last one inside it
    JAGE_CHECK(!load(f, otf(fan_out_cff(chars({1, 200, 3, 4, 5}, 1, 4))), error) && error == "cff: bad charstrings index");
    // a last offset that wraps the 32-bit end back inside the table
    JAGE_CHECK(!load(f, otf(fan_out_cff(chars({1, 2, 3, 4, 0xFFFFFFFFu}, 4, 4))), error) && error == "cff: bad charstrings index");
    // the audit's Top DICT INDEX: offsets 0xF0000000 and 1
    Bytes top{0, 1, 4};
    be32(top, 0xF0000000u);
    be32(top, 1);
    JAGE_CHECK(!load(f, otf(cff_table(index_of({{14}}), index_of({}), top)), error) && error == "cff: bad indexes");
}

JAGE_TEST(font_malformed, composite_glyph_work_is_bounded) {
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1)), error) && f.glyph_index(0x41) == 1);
    a::GlyphOutline o;
    // 64 components that are the glyph itself: refused at the depth limit, within the component budget
    JAGE_CHECK(!f.outline(1, o) && o.contours.empty());
    // two components of a triangle and the triangle itself
    JAGE_CHECK(f.outline(2, o) && o.contours.size() == 2 && o.contours[0].size() == 3 && o.contours[1][0].x == 100.0f);
    JAGE_CHECK(f.outline(3, o) && o.contours.size() == 1);
    // CFF: eight levels of subroutines with 100 calls each stop at the charstring budget; a subroutine call that returns still draws
    a::Font c;
    JAGE_CHECK(load(c, otf(fan_out_cff()), error));
    JAGE_CHECK(!c.outline(1, o));
    JAGE_CHECK(c.outline(2, o) && o.contours.size() == 1 && o.contours[0].size() == 4);
    JAGE_CHECK(c.outline(3, o) && o.contours.size() == 1 && o.contours[0].size() == 4);
}

JAGE_TEST(font_malformed, cmap_and_kerning_tables_are_bounded_by_the_glyph_count) {
    a::Font f;
    std::string error;
    // format 12: 'A' to 'C' onto glyphs 1 to 3 of a 2-glyph font: only 'A' is mapped
    JAGE_CHECK(load(f, ttf(cmap12({{0x41, 0x43, 1}}), 2), error));
    JAGE_CHECK(f.glyph_index(0x41) == 1 && f.glyph_index(0x42) == 0 && f.glyph_index(0x43) == 0);
    // the audit's 2000 groups of 65535 code points: groups past U+10FFFF are skipped, and of the rest only glyphs 1 to 3 are mapped
    std::vector<std::array<std::uint32_t, 3>> groups;
    for (std::uint32_t g = 0; g < 2000; ++g) groups.push_back({g * 65536, g * 65536 + 65534, 1});
    JAGE_CHECK(load(f, ttf(cmap12(groups)), error));
    std::size_t mapped = 0;
    for (const auto& [first, last] : f.coverage()) mapped += last - first + 1;
    JAGE_CHECK(mapped == 17 * 3);
    // the same group repeated covers the same code points again and is refused alike
    std::vector<std::array<std::uint32_t, 3>> repeated(2000, std::array<std::uint32_t, 3>{0, 65534, 1});
    JAGE_CHECK(!load(f, ttf(cmap12(repeated)), error) && error == "font: cmap format 12 groups cover more than 1114112 code points");
    // GPOS class kerning of one coverage range over 65535 glyphs, both sides in class 0: 4.29e9 pairs by the table, 1048576 kept
    Bytes gpos;
    be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
    be16(gpos, 1); be16(gpos, 4);                                                // lookup list at 10, lookup at 14
    be16(gpos, 2); be16(gpos, 0); be16(gpos, 1); be16(gpos, 8);                  // lookup: type 2, one subtable at 22
    be16(gpos, 2); be16(gpos, 18); be16(gpos, 4); be16(gpos, 0); be16(gpos, 28); be16(gpos, 28); be16(gpos, 1); be16(gpos, 1);
    be16(gpos, static_cast<std::uint32_t>(-50) & 0xFFFF);                        // the one class pair record
    be16(gpos, 2); be16(gpos, 1); be16(gpos, 0); be16(gpos, 65534); be16(gpos, 0);  // coverage at 22 + 18
    be16(gpos, 2); be16(gpos, 0);                                                // class definitions at 22 + 28: no ranges
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 65535, {{"GPOS", gpos}}), error));
    JAGE_CHECK(f.kerning_table().size() <= 1048576 && !f.kerning_table().empty() && f.kerning(0, 1) == -50.0f);
}

JAGE_TEST(font_malformed, horizontal_format_zero_kern_adjusts_a_pair_without_gpos) {
    const auto face = [](std::uint16_t coverage, std::uint16_t length) {
        Bytes kern;
        be16(kern, 0); be16(kern, 1);
        be16(kern, 0); be16(kern, length); be16(kern, coverage);
        be16(kern, 1); be16(kern, 6); be16(kern, 0); be16(kern, 0);
        be16(kern, 1); be16(kern, 2); be16(kern, 0xffce);
        return ttf(cmap12({{0x41, 0x41, 1}, {0x56, 0x56, 2}}), 4, {{"kern", kern}});
    };
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, face(0x0001, 20), error) && f.kerning(1, 2) == -50.0f);
    const char32_t av[] = {U'A', U'V'};
    std::vector<a::ShapedGlyph> out;
    JAGE_CHECK(f.shape(av, {}, out) && out.size() == 2 && out[0].x_advance == 450.0f && out[1].x_advance == 500.0f);
    for (const auto cov : {0x0000, 0x0003, 0x0005, 0x0101})
        JAGE_CHECK(load(f, face(static_cast<std::uint16_t>(cov), 20), error) && f.kerning_table().empty());
    for (const std::uint32_t count : {10921u, 18694u}) {
        Bytes kern;
        be16(kern, 0); be16(kern, 1);
        be16(kern, 0); be16(kern, (14 + count * 6) & 0xffffu); be16(kern, 1);
        be16(kern, count); be16(kern, 0); be16(kern, 0); be16(kern, 0);
        kern.resize(kern.size() + (count - 1) * 6, 0);
        be16(kern, 1); be16(kern, 2); be16(kern, 0xffce);
        const Bytes font = ttf(cmap12({{0x41, 0x41, 1}, {0x56, 0x56, 2}}), 4, {{"kern", kern}});
        JAGE_CHECK(load(f, font, error) && f.kerning(1, 2) == -50.0f);
    }
    const char32_t va[] = {U'V', U'A'};
    a::ShapeOptions rtl;
    rtl.right_to_left = true;
    JAGE_CHECK(f.shape(va, rtl, out) && out.size() == 2 && out[0].x_advance == 500.0f && out[1].x_advance == 450.0f);
    JAGE_CHECK(f.shape(av, rtl, out) && out.size() == 2 && out[0].x_advance == 500.0f && out[1].x_advance == 500.0f);
}

JAGE_TEST(font_malformed, short_table_headers_are_refused) {
    a::Font f;
    std::string error;
    // a 2-byte name table that ends the file: its count and storage offset are not read
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"name", {0, 0}}}), error) && f.family().empty());
    // a 2-byte cmap
    JAGE_CHECK(!load(f, ttf({0, 0}), error) && error == "font: truncated cmap");
    // a kern table whose format 0 subtable header ends before its pair count
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"kern", {0, 0, 0, 1, 0, 0, 0, 14, 0, 0}}}), error) && f.kerning_table().empty());
}

JAGE_TEST(font_malformed, layout_tables_name_no_more_lookups_than_they_hold) {
    a::Font f;
    std::string error;
    // an honest GSUB: one lookup of one subtable
    Bytes honest;
    be32(honest, 0x00010000); be16(honest, 0); be16(honest, 0); be16(honest, 10);
    be16(honest, 1); be16(honest, 4);                                // lookup list at 10, lookup at 14
    be16(honest, 1); be16(honest, 0); be16(honest, 1); be16(honest, 8);
    be16(honest, 1); be16(honest, 0); be16(honest, 0);               // a coverage-less single substitution subtable at 22
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"GSUB", honest}}), error) && f.has_layout());
    // a table of 20 bytes: 65535 lookups, the first with 65535 subtables, none of them inside the table
    Bytes names;
    be32(names, 0x00010000); be16(names, 0); be16(names, 0); be16(names, 10);
    be16(names, 0xFFFF); be16(names, 4);
    be16(names, 1); be16(names, 0); be16(names, 0xFFFF);
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"GSUB", names}}), error) && !f.has_layout());
    // 1500 lookups that all name one lookup with 40000 subtables, every offset inside the table: 6e7 entries from 83 KB
    Bytes shared;
    be32(shared, 0x00010000); be16(shared, 0); be16(shared, 0); be16(shared, 10);
    be16(shared, 1500);
    for (int i = 0; i < 1500; ++i) be16(shared, 3002);  // every lookup is the one after the offsets
    be16(shared, 1); be16(shared, 0); be16(shared, 40000);
    for (int i = 0; i < 40000; ++i) be16(shared, 0);
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"GSUB", shared}}), error) && !f.has_layout());
}

JAGE_TEST(font_malformed, a_language_system_naming_one_feature_thousands_of_times_reads_each_lookup_index_once) {
    // DFLT, default language system: 3000 entries that all name the feature `liga`, which names 65535 lookups (the table holds 100 of them)
    const std::uint32_t entries = 3000, nl = 100;
    Bytes gsub;
    const std::size_t features_at = 10 + 2 + 6 + 4 + 6 + 2 * entries, lookups_at = features_at + 2 + 6 + 4 + 2 * nl;
    be32(gsub, 0x00010000); be16(gsub, 10); be16(gsub, static_cast<std::uint32_t>(features_at)); be16(gsub, static_cast<std::uint32_t>(lookups_at));
    be16(gsub, 1); gsub.insert(gsub.end(), {'D', 'F', 'L', 'T'}); be16(gsub, 8);
    be16(gsub, 4); be16(gsub, 0);                                      // the script: a default language system and no others
    be16(gsub, 0); be16(gsub, 0xFFFF); be16(gsub, entries);
    for (std::uint32_t i = 0; i < entries; ++i) be16(gsub, 0);
    be16(gsub, 1); gsub.insert(gsub.end(), {'l', 'i', 'g', 'a'}); be16(gsub, 8);
    be16(gsub, 0); be16(gsub, 0xFFFF);                                 // the feature: no parameters, 65535 lookups
    for (std::uint32_t i = 0; i < nl; ++i) be16(gsub, 0);
    be16(gsub, 1); be16(gsub, 4);
    be16(gsub, 1); be16(gsub, 0); be16(gsub, 1); be16(gsub, 8);
    be16(gsub, 1); be16(gsub, 0); be16(gsub, 0);
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"GSUB", gsub}}), error) && f.has_layout());
    const std::array<char32_t, 1> text{U'A'};
    std::vector<a::ShapedGlyph> glyphs;
    // 3000 x 65535 = 2e8 indices before, 65536 now
    jage::test::timing_bound("assets.font_malformed shaping with a feature named 3000 times", jage::test::Bound::Below, 100, "ms", [&] {
        const auto start = std::chrono::steady_clock::now();
        JAGE_CHECK(f.shape(text, {}, glyphs));
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    });
}

JAGE_TEST(font_malformed, class_pair_subtables_sharing_one_header_are_charged_for_their_class_arrays) {
    // thousands of class pair subtables at one offset, each of 65535 x 65535 classes, each sizing 3 MB of class lists
    constexpr std::size_t kJunk = 20000;
    const std::size_t junk_at = 6 + 2 * (kJunk + 1);
    Bytes gpos;
    be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
    be16(gpos, 1); be16(gpos, 4);                                                // lookup list at 10, lookup at 14
    be16(gpos, 2); be16(gpos, 0); be16(gpos, static_cast<std::uint32_t>(kJunk + 1));
    for (std::size_t i = 0; i < kJunk; ++i) be16(gpos, static_cast<std::uint32_t>(junk_at));
    be16(gpos, static_cast<std::uint32_t>(junk_at + 28));                        // the last subtable is the honest one below
    be16(gpos, 2); be16(gpos, 22); be16(gpos, 4); be16(gpos, 0); be16(gpos, 18); be16(gpos, 18); be16(gpos, 0xFFFF); be16(gpos, 0xFFFF);
    be16(gpos, 0);                                                               // the first class pair record: no advance
    be16(gpos, 2); be16(gpos, 0);                                                // class definitions at 18: no ranges
    be16(gpos, 1); be16(gpos, 1); be16(gpos, 0);                                 // coverage at 22: glyph 0 alone, which charges nothing
    be16(gpos, 2); be16(gpos, 18); be16(gpos, 4); be16(gpos, 0); be16(gpos, 28); be16(gpos, 28); be16(gpos, 1); be16(gpos, 1);
    be16(gpos, static_cast<std::uint32_t>(-50) & 0xFFFF);                        // the one class pair record
    be16(gpos, 2); be16(gpos, 1); be16(gpos, 0); be16(gpos, 65534); be16(gpos, 0);  // coverage at 18
    be16(gpos, 2); be16(gpos, 0);                                                // class definitions at 28
    a::Font f;
    std::string error;
    // the class arrays use up the kerning work budget after 85 subtables, so the honest subtable at the end adds no pair
    JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 65535, {{"GPOS", gpos}}), error));
    JAGE_CHECK(f.kerning(0, 1) == 0.0f && f.kerning_table().empty());
}

JAGE_TEST(font_malformed, gpos_class_pair_subtables_charge_real_work_and_load_fast) {
    // 1. 507 format-2 subtables over 37888 glyphs with out-of-bounds coverage and oversized class-def range counts.
    {
        constexpr std::size_t kSubs = 507;
        const std::size_t sub_at = 6 + 2 * kSubs;
        Bytes gpos;
        be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
        be16(gpos, 1); be16(gpos, 4);
        be16(gpos, 2); be16(gpos, 0); be16(gpos, static_cast<std::uint32_t>(kSubs));
        for (std::size_t i = 0; i < kSubs; ++i) be16(gpos, static_cast<std::uint32_t>(sub_at));
        // subtable: fmt=2, cov=0xFF00 (oob), vf1=4 (x-advance), vf2=0, cd1=+18, cd2=+18, c1n=0, c2n=16, 1 record
        be16(gpos, 2); be16(gpos, 0xFF00); be16(gpos, 4); be16(gpos, 0); be16(gpos, 18); be16(gpos, 18); be16(gpos, 0); be16(gpos, 16);
        be16(gpos, 0);
        // class def at +18: format 2 claiming 30567 ranges in a tiny table
        be16(gpos, 2); be16(gpos, 30567);
        const Bytes font = ttf(cmap4(0x41, 1), 37888, {{"GPOS", gpos}});
        jage::test::timing_bound("assets.font_malformed 507 empty-coverage class-pair subtables over 37888 glyphs", jage::test::Bound::Below, 2, "ms", [&] {
            a::Font f;
            std::string error;
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(load(f, font, error));
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        });
    }

    // 2. 500 distinct format-2 subtables with covered glyph 0, format-1 class defs and zero-advance records over 25600 glyphs.
    {
        constexpr std::size_t kSubs = 500;
        const std::size_t subs_at = 6 + 2 * kSubs;
        constexpr std::size_t kSubSize = 24;
        const std::size_t cov_off_from_lookup = subs_at + kSubs * kSubSize;
        const std::size_t cd_off_from_lookup = cov_off_from_lookup + 6;
        Bytes gpos;
        be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
        be16(gpos, 1); be16(gpos, 4);
        be16(gpos, 2); be16(gpos, 0); be16(gpos, static_cast<std::uint32_t>(kSubs));
        for (std::size_t i = 0; i < kSubs; ++i) be16(gpos, static_cast<std::uint32_t>(subs_at + i * kSubSize));
        for (std::size_t i = 0; i < kSubs; ++i) {
            const std::size_t sub_from_lookup = subs_at + i * kSubSize;
            be16(gpos, 2);
            be16(gpos, static_cast<std::uint32_t>(cov_off_from_lookup - sub_from_lookup));
            be16(gpos, 4); be16(gpos, 0);
            be16(gpos, static_cast<std::uint32_t>(cd_off_from_lookup - sub_from_lookup));
            be16(gpos, static_cast<std::uint32_t>(cd_off_from_lookup - sub_from_lookup));
            be16(gpos, 2); be16(gpos, 2);
            be16(gpos, 0); be16(gpos, 0); be16(gpos, 0); be16(gpos, 0);
        }
        be16(gpos, 1); be16(gpos, 1); be16(gpos, 0);                // coverage format 1: glyph 0
        be16(gpos, 1); be16(gpos, 0); be16(gpos, 2); be16(gpos, 1); be16(gpos, 1);  // class def format 1: glyphs 0..1 -> class 1
        const Bytes font = ttf(cmap4(0x41, 1), 25600, {{"GPOS", gpos}});
        jage::test::timing_bound("assets.font_malformed 500 distinct zero-advance class-pair subtables over 25600 glyphs", jage::test::Bound::Below, 2, "ms", [&] {
            a::Font f;
            std::string error;
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(load(f, font, error));
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        });
    }

    // 2b. 4998 non-zero records of right classes without glyphs against a left class of 16383 glyphs pair nothing and cost nothing per glyph.
    {
        constexpr std::uint32_t kC2 = 5000;
        constexpr std::uint32_t kRecords = 16 + 2 * kC2 * 2;
        Bytes gpos;
        be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
        be16(gpos, 1); be16(gpos, 4);
        be16(gpos, 2); be16(gpos, 0); be16(gpos, 1); be16(gpos, 8);
        be16(gpos, 2); be16(gpos, kRecords); be16(gpos, 4); be16(gpos, 0); be16(gpos, kRecords + 10); be16(gpos, kRecords + 18); be16(gpos, 2); be16(gpos, kC2);
        for (std::uint32_t c2 = 0; c2 < kC2; ++c2) be16(gpos, c2 >= 2 ? static_cast<std::uint32_t>(-20) & 0xFFFF : 0);  // class 0 row: only empty right classes
        for (std::uint32_t c2 = 0; c2 < kC2; ++c2) be16(gpos, c2 == 1 ? static_cast<std::uint32_t>(-40) & 0xFFFF : 0);  // class 1 row: right class 1
        be16(gpos, 2); be16(gpos, 1); be16(gpos, 0); be16(gpos, 16383); be16(gpos, 0);  // coverage: glyphs 0 to 16383
        be16(gpos, 1); be16(gpos, 0); be16(gpos, 1); be16(gpos, 1);                      // left classes: glyph 0 is class 1
        be16(gpos, 1); be16(gpos, 0); be16(gpos, 1); be16(gpos, 1);                      // right classes: glyph 0 is class 1
        const Bytes font = ttf(cmap4(0x41, 1), 16384, {{"GPOS", gpos}});
        a::Font probe;
        std::string probe_error;
        JAGE_CHECK(load(probe, font, probe_error));
        JAGE_CHECK(probe.kerning_table().size() == 1 && probe.kerning(0, 0) == -40.0f && probe.kerning(1, 0) == 0.0f);
        jage::test::timing_bound("assets.font_malformed 4998 records of empty right classes over a left class of 16383 glyphs", jage::test::Bound::Below, 2, "ms", [&] {
            a::Font f;
            std::string error;
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(load(f, font, error));
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        });
    }

    // 3. Exact class-pair semantics: overlapping format-2 ranges (first wins, including class 0 override), format-1 class defs, right class 0 and non-zero classes.
    {
        Bytes gpos;
        be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
        be16(gpos, 1); be16(gpos, 4);                                // lookup list at 10, lookup at 14
        be16(gpos, 2); be16(gpos, 0); be16(gpos, 1); be16(gpos, 8);  // 1 subtable at 22
        // subtable at 22: fmt=2, cov=+24 (46), vf1=4, vf2=0, cd1=+32 (54), cd2=+42 (64), c1n=2, c2n=2
        be16(gpos, 2); be16(gpos, 24); be16(gpos, 4); be16(gpos, 0); be16(gpos, 32); be16(gpos, 42); be16(gpos, 2); be16(gpos, 2);
        // records (c1, c2): (0,0)=0, (0,1)=-30, (1,0)=-15, (1,1)=-75
        be16(gpos, 0);
        be16(gpos, static_cast<std::uint32_t>(-30) & 0xFFFF);
        be16(gpos, static_cast<std::uint32_t>(-15) & 0xFFFF);
        be16(gpos, static_cast<std::uint32_t>(-75) & 0xFFFF);
        // coverage at +24: format 1, glyphs 1 and 2
        be16(gpos, 1); be16(gpos, 2); be16(gpos, 1); be16(gpos, 2);
        // cd1 at +32 (10 bytes): format 1, start=1, count=2 -> glyph 1 = class 0, glyph 2 = class 1
        be16(gpos, 1); be16(gpos, 1); be16(gpos, 2); be16(gpos, 0); be16(gpos, 1);
        // cd2 at +42 (16 bytes): format 2, 2 overlapping ranges: [3..3]=class 0 FIRST, then [2..4]=class 1 SECOND
        // Expected right classes for glyphs 0..5: g0=0, g1=0, g2=1, g3=0 (first range wins!), g4=1, g5=0
        be16(gpos, 2); be16(gpos, 2);
        be16(gpos, 3); be16(gpos, 3); be16(gpos, 0);
        be16(gpos, 2); be16(gpos, 4); be16(gpos, 1);
        a::Font f;
        std::string error;
        JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 6, {{"GPOS", gpos}}), error));
        JAGE_CHECK(f.kerning(1, 0) == 0.0f && f.kerning(1, 2) == -30.0f && f.kerning(1, 3) == 0.0f && f.kerning(1, 4) == -30.0f && f.kerning(1, 5) == 0.0f);
        JAGE_CHECK(f.kerning(2, 0) == -15.0f && f.kerning(2, 1) == -15.0f && f.kerning(2, 2) == -75.0f && f.kerning(2, 3) == -15.0f && f.kerning(2, 4) == -75.0f && f.kerning(2, 5) == -15.0f);
        JAGE_CHECK(f.kerning(0, 2) == 0.0f);  // glyph 0 not in left coverage
    }

    // 4. Truncated format-1 class definition at len-4 (missing glyphCount) never reads past the table.
    {
        Bytes gpos;
        be32(gpos, 0x00010000); be16(gpos, 0); be16(gpos, 0); be16(gpos, 10);
        be16(gpos, 1); be16(gpos, 4);
        be16(gpos, 2); be16(gpos, 0); be16(gpos, 1); be16(gpos, 8);
        be16(gpos, 2); be16(gpos, 18); be16(gpos, 4); be16(gpos, 0); be16(gpos, 24); be16(gpos, 24); be16(gpos, 1); be16(gpos, 1);
        be16(gpos, static_cast<std::uint32_t>(-10) & 0xFFFF);
        be16(gpos, 1); be16(gpos, 1); be16(gpos, 0);  // coverage at +18 (6 bytes)
        be16(gpos, 1); be16(gpos, 0);                 // truncated format-1 class def at +24 (only 4 bytes!)
        a::Font f;
        std::string error;
        JAGE_CHECK(load(f, ttf(cmap4(0x41, 1), 4, {{"GPOS", gpos}}), error));
        JAGE_CHECK(f.kerning(0, 1) == -10.0f);
    }

    // 5. The real 2764-byte fuzz seed from tools/fuzz/seeds/font/gpos-class-pair-subtables.ttf loads within 2 ms.
    std::string fixtures;
    JAGE_CHECK(jage::platform::get_env("JAGE_ASSETS_FIXTURES", fixtures) && !fixtures.empty());
    {
        const std::string seed_path = jage::platform::normalize(jage::platform::join(fixtures, "../../../../tools/fuzz/seeds/font/gpos-class-pair-subtables.ttf"));
        Bytes seed_bytes;
        JAGE_CHECK(jage::platform::read_file(seed_path, seed_bytes) && seed_bytes.size() == 2764);
        jage::test::timing_bound("assets.font_malformed fuzz seed gpos-class-pair-subtables.ttf", jage::test::Bound::Below, 2, "ms", [&] {
            a::Font f;
            std::string error;
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(load(f, seed_bytes, error));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (f.has_layout()) {
                const std::array<char32_t, 2> run{U'A', U'V'};
                std::vector<a::ShapedGlyph> shaped;
                (void)f.shape(run, {}, shaped);
            }
            if (f.has_color()) {
                a::ColorGlyph cg;
                (void)f.color_glyph(0, 24, cg);
            }
            return ms;
        });
    }
}

JAGE_TEST(font_malformed, a_colour_glyph_of_thousands_of_layers_costs_the_pixels_each_layer_touches) {
    // a COLR glyph of thousands of layers over a 1024 x 1024 canvas, each layer a small square inside it
    const Bytes font = bytes_of_hex(
        "000100000009000000000000636d6170000000000000009c00000028676c796600000000000000c4000000446865616400000000000001"
        "080000003668686561000000000000014000000024686d74780000000000000164000000106c6f63610000000000000174000000146d61"
        "7870000000000000018800000006434f4c5200000000000001900000001c4350414c00000000000001ac00000016000000010003000a00"
        "00000c000c00000000001c00000000000000010000e0000000e0000000000300010000000001f401f40003000001010101000a01d40000"
        "fe0c003139160f6da176a30101f401f403e803e80003f2fffffff400010101f40000fc0c01f4000001f400000001000000000000000000"
        "0009000000000003e80000000000000000000000000000000000000000000000000000004342445401000000000000000003e8ff350000"
        "004000000000000000000000000000000000000000000000000403e8000003e8000003e8000003e8000000000000000000000000002200"
        "000044000000440000500000040000000000010000000e000000140002000300008002000100000002000100000002000100020000000e"
        "000000ffffff00ff0000");
    JAGE_CHECK(font.size() == 450);
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    std::size_t drawn = 0;
    for (std::uint16_t g = 0; g < f.glyph_count(); ++g) {
        a::ColorGlyph glyph;
        if (!f.has_color_glyph(g) || !f.color_glyph(g, 24, glyph)) continue;
        JAGE_CHECK(glyph.width <= 1024 && glyph.height <= 1024 && glyph.rgba.size() == std::size_t{glyph.width} * glyph.height * 4);
        ++drawn;
    }
    JAGE_CHECK(drawn > 0);
}

JAGE_TEST(font_malformed, a_colr_v0_glyph_with_out_of_bounds_layer_range_draws_nothing_and_does_not_spin) {
    // 428-byte fuzz finding: COLR v0 base glyph 3 declares first=255, count=65535 on a 28-byte COLR table (2 layer records)
    const Bytes font = bytes_of_hex(
        "00010000000900fdffffff08636d6170000000000000009c00000028676c796600000000000000c4000000446865616400000000000001"
        "080000003668686561000000000000014000000024686d74780000000000000164000000106c6f63610000000000000174000000146d61"
        "7870000000000000018800000006434f4c5200000000000001900000001c4350414c007301000000000000000016000000010003000a00"
        "00000c000c00000000001c00000000000000010000e0000000e0000000000300010000000001f401f40003000001010101000a01d40000"
        "fe0c003039160f6da176a30101f401f403e803e80003f2fffffff400010101f40000fc0c01f40000010000000001f40000000000000000"
        "0009000000000003e800000000000000000000000000000000000000000000001400020003000080020001000000020001000000020001"
        "00020000000e0000ffffffffffffff0200ffffff00ff0000000403e8000003e8000003e8000003e8000000000000000000300000002200"
        "000044000000440000500000040000000000010000000e000000140002000300ffffff00ffffff00ff0000");
    JAGE_CHECK(font.size() == 428);
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    for (std::uint16_t g = 0; g < f.glyph_count(); ++g) {
        a::ColorGlyph glyph;
        JAGE_CHECK(!f.color_glyph(g, 24, glyph));
    }
}

JAGE_TEST(font_malformed, a_colr_glyph_with_many_segments_on_a_narrow_box_is_charged_for_rasterize_work) {
    // 1000 in-bounds COLR v0 layers of a tall narrow 64-point curved glyph: small pixel area, large scanline-segment cost
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };
    Bytes g1;
    const int npts = 64;
    put16(g1, 1); put16(g1, 0); put16(g1, 0); put16(g1, 2); put16(g1, 1000);
    put16(g1, static_cast<unsigned>(npts - 1)); put16(g1, 0);
    // All off-curve points -> each point expands to 8 segments (512 segments total) in a 2 x 1000 unit box.
    for (int i = 0; i < npts; ++i) g1.push_back(0);
    int px = 0, py = 0;
    for (int i = 0; i < npts; ++i) {
        const int x = (i & 1) ? 2 : 0;
        put16(g1, static_cast<unsigned>((x - px) & 0xFFFF));
        px = x;
    }
    for (int i = 0; i < npts; ++i) {
        const int y = (i & 2) ? 1000 : 0;
        put16(g1, static_cast<unsigned>((y - py) & 0xFFFF));
        py = y;
    }
    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf, colr, cpal;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = 4;
    put32(maxp, 0x00005000); put16(maxp, 4);
    for (int i = 0; i < 4; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 3);
    put32(loca, 0); put32(loca, 0);
    put32(loca, static_cast<std::uint32_t>(g1.size())); put32(loca, static_cast<std::uint32_t>(g1.size())); put32(loca, static_cast<std::uint32_t>(g1.size()));
    glyf = g1;
    constexpr unsigned kLayers = 1000;
    put16(colr, 0); put16(colr, 1); put32(colr, 14); put32(colr, 20); put16(colr, kLayers);
    put16(colr, 3); put16(colr, 0); put16(colr, kLayers);
    for (unsigned i = 0; i < kLayers; ++i) { put16(colr, 1); put16(colr, 0); }
    put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t pal[4] = {0, 0, 255, 255};
    cpal.insert(cpal.end(), pal, pal + 4);
    const std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}, {"COLR", colr}, {"CPAL", cpal}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    a::ColorGlyph glyph;
    // At 1000 ppem: box is 2 x 1000 (area 2000), 1000 layers * 2 * 2000 = 4e6 pixels, but 1000 * 1000 * 8 * 512 = 4.1e9 segment-scanline tests.
    JAGE_CHECK(!f.color_glyph(3, 1000, glyph));
}

JAGE_TEST(font_malformed, a_colr_glyph_whose_layers_name_a_failing_composite_outline_is_charged_and_refused) {
    // Glyph 2 names a 65535-point simple glyph 17 times (exceeding kMaxGlyphPoints); glyph 3 is a 16384-leaf COLR v1 DAG on glyph 2.
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put24 = [](Bytes& out, std::uint32_t v) { out.push_back(static_cast<std::uint8_t>(v >> 16)); out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };

    Bytes g1;
    put16(g1, 1); put16(g1, 0); put16(g1, 0); put16(g1, 500); put16(g1, 500);
    put16(g1, 65534); put16(g1, 0);  // 65535 points, 0 instructions
    // flag 0x39 = on-curve (1) | repeat (8) | x-same (16) | y-same (32) -> 0 bytes for x/y deltas!
    int rem = 65535;
    while (rem > 0) {
        const int run = std::min(rem, 256);
        g1.push_back(0x39);
        g1.push_back(static_cast<std::uint8_t>(run - 1));
        rem -= run;
    }
    while (g1.size() % 4 != 0) g1.push_back(0);

    Bytes g2;
    put16(g2, 0xFFFFu); put16(g2, 0); put16(g2, 0); put16(g2, 500); put16(g2, 500);
    for (int i = 0; i < 17; ++i) {
        put16(g2, i + 1 < 17 ? 0x0022u : 0x0002u);  // ARGS_ARE_XY_VALUES | MORE_COMPONENTS
        put16(g2, 1);                               // glyph 1
        g2.push_back(0); g2.push_back(0);
    }
    while (g2.size() % 4 != 0) g2.push_back(0);

    // COLR v1 table with a depth-14 binary PaintColrLayers DAG ending in PaintGlyph(glyph 2) and a clip box.
    constexpr std::uint32_t kDepth = 14;
    constexpr std::uint32_t kBaseList = 34;
    constexpr std::uint32_t kLayerList = 44;
    constexpr std::uint32_t kNodesAt = kLayerList + 4 + kDepth * 2 * 4;
    constexpr std::uint32_t kLeafGlyph = kNodesAt + kDepth * 6;
    constexpr std::uint32_t kSolid = kLeafGlyph + 6;
    constexpr std::uint32_t kClipList = (kSolid + 5 + 3) & ~3u;

    Bytes colr;
    put16(colr, 1); put16(colr, 0); put32(colr, 0); put32(colr, 0); put16(colr, 0);
    put32(colr, kBaseList); put32(colr, kLayerList); put32(colr, kClipList); put32(colr, 0); put32(colr, 0);
    // BaseGlyphList (10B)
    put32(colr, 1); put16(colr, 3); put32(colr, kNodesAt - kBaseList);
    // LayerList: each level d points twice to level d+1 (or kLeafGlyph at d == kDepth - 1)
    put32(colr, kDepth * 2);
    for (std::uint32_t d = 0; d < kDepth; ++d) {
        const std::uint32_t target = (d + 1 < kDepth) ? (kNodesAt + (d + 1) * 6) : kLeafGlyph;
        put32(colr, target - kLayerList);
        put32(colr, target - kLayerList);
    }
    for (std::uint32_t d = 0; d < kDepth; ++d) {
        colr.push_back(1);  // PaintColrLayers
        colr.push_back(2);
        put32(colr, d * 2);
    }
    // PaintGlyph (format 10): child=PaintSolid, glyph=2 (failing composite)
    colr.push_back(10); put24(colr, kSolid - kLeafGlyph); put16(colr, 2);
    // PaintSolid (format 2): palette 0, alpha 1.0
    colr.push_back(2); put16(colr, 0); put16(colr, 16384);
    while (colr.size() < kClipList) colr.push_back(0);
    // ClipList: format 1, 1 ClipRecord for glyph 3 -> ClipBox at offset 12 from ClipList
    colr.push_back(1); put32(colr, 1);
    put16(colr, 3); put16(colr, 3); put24(colr, 12);
    colr.push_back(1); put16(colr, 0); put16(colr, 0); put16(colr, 500); put16(colr, 500);

    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf, cpal;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = 4;
    put32(maxp, 0x00005000); put16(maxp, 4);
    for (int i = 0; i < 4; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 3);
    glyf = g1;
    const std::uint32_t g2_off = static_cast<std::uint32_t>(glyf.size());
    glyf.insert(glyf.end(), g2.begin(), g2.end());
    const std::uint32_t g_end = static_cast<std::uint32_t>(glyf.size());
    put32(loca, 0); put32(loca, 0); put32(loca, g2_off); put32(loca, g_end); put32(loca, g_end);
    put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t pal[4] = {0, 0, 255, 255};
    cpal.insert(cpal.end(), pal, pal + 4);
    const std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}, {"COLR", colr}, {"CPAL", cpal}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    a::ColorGlyph glyph;
    JAGE_CHECK(!f.color_glyph(3, 24, glyph));
}

JAGE_TEST(font_malformed, a_colr_v1_dag_reusing_small_or_off_canvas_layers_is_charged_and_refused) {
    // COLR v1 DAG of depth 15 (32768 leaves) reusing a tiny valid square inside the canvas (glyph 2) and outside the clip box (glyph 3).
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put24 = [](Bytes& out, std::uint32_t v) { out.push_back(static_cast<std::uint8_t>(v >> 16)); out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };

    auto make_sq = [&](int x0, int y0, int x1, int y1) {
        Bytes g;
        put16(g, 1); put16(g, static_cast<unsigned>(x0)); put16(g, static_cast<unsigned>(y0)); put16(g, static_cast<unsigned>(x1)); put16(g, static_cast<unsigned>(y1));
        put16(g, 3); put16(g, 0);
        for (int i = 0; i < 4; ++i) g.push_back(1);
        const int xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
        int px = 0, py = 0;
        for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((xs[i] - px) & 0xFFFF)); px = xs[i]; }
        for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((ys[i] - py) & 0xFFFF)); py = ys[i]; }
        while (g.size() % 4 != 0) g.push_back(0);
        return g;
    };
    const Bytes g1 = make_sq(0, 0, 200, 200);
    const Bytes g2 = make_sq(2000, 2000, 2200, 2200);  // outside clip box [0..200]^2

    constexpr std::uint32_t kDepth = 15;
    constexpr std::uint32_t kBaseList = 34;
    constexpr std::uint32_t kLayerList = 50;  // 4 + 2*6 = 16B base list
    constexpr std::uint32_t kNodesA = kLayerList + 4 + (kDepth * 4 + 2) * 4;
    constexpr std::uint32_t kLeafA = kNodesA + kDepth * 6;
    constexpr std::uint32_t kNodesB = kLeafA + 6;
    constexpr std::uint32_t kLeafB = kNodesB + kDepth * 6;
    constexpr std::uint32_t kRootB = kLeafB + 6;
    constexpr std::uint32_t kSolid = kRootB + 6;
    constexpr std::uint32_t kClipList = (kSolid + 5 + 3) & ~3u;

    Bytes colr;
    put16(colr, 1); put16(colr, 0); put32(colr, 0); put32(colr, 0); put16(colr, 0);
    put32(colr, kBaseList); put32(colr, kLayerList); put32(colr, kClipList); put32(colr, 0); put32(colr, 0);
    // Glyph 2 paints DAG A (on-canvas g1); glyph 3 paints one on-canvas leaf plus DAG B (off-canvas g2).
    put32(colr, 2);
    put16(colr, 2); put32(colr, kNodesA - kBaseList);
    put16(colr, 3); put32(colr, kRootB - kBaseList);
    put32(colr, kDepth * 4 + 2);
    for (std::uint32_t d = 0; d < kDepth; ++d) {
        const std::uint32_t target = (d + 1 < kDepth) ? (kNodesA + (d + 1) * 6) : kLeafA;
        put32(colr, target - kLayerList); put32(colr, target - kLayerList);
    }
    for (std::uint32_t d = 0; d < kDepth; ++d) {
        const std::uint32_t target = (d + 1 < kDepth) ? (kNodesB + (d + 1) * 6) : kLeafB;
        put32(colr, target - kLayerList); put32(colr, target - kLayerList);
    }
    put32(colr, kLeafA - kLayerList);
    put32(colr, kNodesB - kLayerList);
    for (std::uint32_t d = 0; d < kDepth; ++d) { colr.push_back(1); colr.push_back(2); put32(colr, d * 2); }
    colr.push_back(10); put24(colr, kSolid - kLeafA); put16(colr, 1);
    for (std::uint32_t d = 0; d < kDepth; ++d) { colr.push_back(1); colr.push_back(2); put32(colr, kDepth * 2 + d * 2); }
    colr.push_back(10); put24(colr, kSolid - kLeafB); put16(colr, 2);
    colr.push_back(1); colr.push_back(2); put32(colr, kDepth * 4);
    colr.push_back(2); put16(colr, 0); put16(colr, 16384);
    while (colr.size() < kClipList) colr.push_back(0);
    // ClipList: clip glyph 3 to [0, 0, 200, 200] so g2 lies outside the canvas (empty box)
    colr.push_back(1); put32(colr, 1);
    put16(colr, 3); put16(colr, 3); put24(colr, 12);
    colr.push_back(1); put16(colr, 0); put16(colr, 0); put16(colr, 200); put16(colr, 200);

    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf, cpal;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = 4;
    put32(maxp, 0x00005000); put16(maxp, 4);
    for (int i = 0; i < 4; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 3);
    glyf = g1;
    const std::uint32_t g2_off = static_cast<std::uint32_t>(glyf.size());
    glyf.insert(glyf.end(), g2.begin(), g2.end());
    const std::uint32_t g_end = static_cast<std::uint32_t>(glyf.size());
    put32(loca, 0); put32(loca, 0); put32(loca, g2_off); put32(loca, g_end); put32(loca, g_end);
    put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t pal[4] = {0, 0, 255, 255};
    cpal.insert(cpal.end(), pal, pal + 4);
    const std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}, {"COLR", colr}, {"CPAL", cpal}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    a::ColorGlyph glyph;
    // Both small on-canvas layers (glyph 2) and off-canvas empty-box layers with clip_box (glyph 3) must exhaust the budget and return false.
    JAGE_CHECK(!f.color_glyph(2, 24, glyph));
    JAGE_CHECK(!f.color_glyph(3, 24, glyph));
}

JAGE_TEST(font_malformed, a_colr_glyph_with_full_height_zigzag_layers_is_refused_at_24px) {
    // 500-segment full-height on-curve zigzag shared across 600 COLR v0 layers and 14 base glyphs (< 5 KB).
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };

    constexpr int kPts = 500, kLayers = 600, kGlyphs = 16, kBases = 14;
    Bytes g1;
    put16(g1, 1); put16(g1, 0); put16(g1, 0); put16(g1, 1000); put16(g1, 1000);
    put16(g1, kPts - 1); put16(g1, 0);
    for (int rem = kPts; rem > 0;) {
        const int run = std::min(rem, 256);
        g1.push_back(0x09);
        g1.push_back(static_cast<std::uint8_t>(run - 1));
        rem -= run;
    }
    int cx = 0;
    for (int i = 0; i < kPts; ++i) {
        const int nx = (i * 1000) / (kPts - 1);
        put16(g1, static_cast<unsigned>(static_cast<std::int16_t>(nx - cx)) & 0xFFFFu);
        cx = nx;
    }
    int cy = 0;
    for (int i = 0; i < kPts; ++i) {
        const int ny = (i & 1) ? 1000 : 0;
        put16(g1, static_cast<unsigned>(static_cast<std::int16_t>(ny - cy)) & 0xFFFFu);
        cy = ny;
    }
    while (g1.size() % 4 != 0) g1.push_back(0);

    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf, colr, cpal;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = kGlyphs;
    put32(maxp, 0x00005000); put16(maxp, kGlyphs);
    for (int i = 0; i < kGlyphs; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 2);
    glyf = g1;
    const std::uint32_t g1_end = static_cast<std::uint32_t>(glyf.size());
    put32(loca, 0); put32(loca, 0);
    for (int i = 1; i < kGlyphs; ++i) put32(loca, g1_end);
    put16(colr, 0); put16(colr, kBases); put32(colr, 14); put32(colr, 14 + kBases * 6); put16(colr, kLayers);
    for (int b = 0; b < kBases; ++b) { put16(colr, static_cast<unsigned>(2 + b)); put16(colr, 0); put16(colr, kLayers); }
    for (int l = 0; l < kLayers; ++l) { put16(colr, 1); put16(colr, 0); }
    put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t pal[4] = {0, 0, 255, 255};
    cpal.insert(cpal.end(), pal, pal + 4);

    const std::vector<std::pair<std::string, Bytes>> tables = {{"COLR", colr}, {"CPAL", cpal}, {"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    JAGE_CHECK(font.size() < 16384);
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    for (std::uint16_t g = 2; g < kGlyphs; ++g) {
        a::ColorGlyph glyph;
        JAGE_CHECK(!f.color_glyph(g, 24, glyph));
    }
}

JAGE_TEST(font_malformed, a_composite_glyph_with_many_contours_charges_contour_work_and_is_refused) {
    // Glyph 1 has 1024 one-point contours; glyph 2 names it 50 times (valid outline) and glyph 3 names it 1000 times.
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };

    constexpr int kContours = 1024;
    Bytes g1;
    put16(g1, kContours); put16(g1, 0); put16(g1, 0); put16(g1, 500); put16(g1, 500);
    for (int i = 0; i < kContours; ++i) put16(g1, static_cast<unsigned>(i));
    put16(g1, 0);
    for (int rem = kContours; rem > 0;) {
        const int run = std::min(rem, 256);
        g1.push_back(0x39);
        g1.push_back(static_cast<std::uint8_t>(run - 1));
        rem -= run;
    }
    while (g1.size() % 4 != 0) g1.push_back(0);

    auto make_comp = [&](int count) {
        Bytes g;
        put16(g, 0xFFFFu); put16(g, 0); put16(g, 0); put16(g, 500); put16(g, 500);
        for (int i = 0; i < count; ++i) {
            put16(g, i + 1 < count ? 0x0022u : 0x0002u);
            put16(g, 1);
            g.push_back(0); g.push_back(0);
        }
        while (g.size() % 4 != 0) g.push_back(0);
        return g;
    };
    const Bytes g2 = make_comp(50);
    const Bytes g3 = make_comp(1000);
    Bytes g4;
    put16(g4, 1); put16(g4, 0); put16(g4, 0); put16(g4, 500); put16(g4, 500);
    put16(g4, 3); put16(g4, 0);
    for (int i = 0; i < 4; ++i) g4.push_back(0x01);
    put16(g4, 0); put16(g4, 500); put16(g4, 0); put16(g4, static_cast<unsigned>(-500) & 0xFFFFu);
    put16(g4, 0); put16(g4, 0); put16(g4, 500); put16(g4, 0);
    while (g4.size() % 4 != 0) g4.push_back(0);

    constexpr int kGlyphs = 7;
    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf, colr, cpal;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = kGlyphs;
    put32(maxp, 0x00005000); put16(maxp, kGlyphs);
    for (int i = 0; i < kGlyphs; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 5);

    glyf = g1;
    const std::uint32_t o2 = static_cast<std::uint32_t>(glyf.size()); glyf.insert(glyf.end(), g2.begin(), g2.end());
    const std::uint32_t o3 = static_cast<std::uint32_t>(glyf.size()); glyf.insert(glyf.end(), g3.begin(), g3.end());
    const std::uint32_t o4 = static_cast<std::uint32_t>(glyf.size()); glyf.insert(glyf.end(), g4.begin(), g4.end());
    const std::uint32_t oe = static_cast<std::uint32_t>(glyf.size());
    put32(loca, 0); put32(loca, 0); put32(loca, o2); put32(loca, o3); put32(loca, o4); put32(loca, oe); put32(loca, oe); put32(loca, oe);

    // Base glyph 5 draws square g4 + 50-component g2; base glyph 6 draws square g4 + 1000-component g3.
    put16(colr, 0); put16(colr, 2); put32(colr, 14); put32(colr, 26); put16(colr, 4);
    put16(colr, 5); put16(colr, 0); put16(colr, 2);
    put16(colr, 6); put16(colr, 2); put16(colr, 2);
    put16(colr, 4); put16(colr, 0); put16(colr, 2); put16(colr, 0);
    put16(colr, 4); put16(colr, 0); put16(colr, 3); put16(colr, 0);
    put16(cpal, 0); put16(cpal, 1); put16(cpal, 1); put16(cpal, 1); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t pal[4] = {0, 0, 255, 255};
    cpal.insert(cpal.end(), pal, pal + 4);

    const std::vector<std::pair<std::string, Bytes>> tables = {{"COLR", colr}, {"CPAL", cpal}, {"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    a::ColorGlyph glyph;
    JAGE_CHECK(!f.color_glyph(5, 24, glyph));
    JAGE_CHECK(!f.color_glyph(6, 24, glyph));
}

JAGE_TEST(font_malformed, a_simple_glyph_with_falling_contour_end_points_is_refused) {
    // Glyph 1 declares contour end points 200, 2, 200, 2, 200, 200 so start falls back and re-emits points.
    auto put16 = [](Bytes& out, unsigned v) { out.push_back(static_cast<std::uint8_t>(v >> 8)); out.push_back(static_cast<std::uint8_t>(v)); };
    auto put32 = [&](Bytes& out, std::uint32_t v) { put16(out, v >> 16); put16(out, v & 0xFFFFu); };

    const unsigned ends[] = {200, 2, 200, 2, 200, 200};
    Bytes g1;
    put16(g1, 6); put16(g1, 0); put16(g1, 0); put16(g1, 500); put16(g1, 500);
    for (unsigned e : ends) put16(g1, e);
    put16(g1, 0);
    g1.push_back(0x39); g1.push_back(200);  // 201 on-curve points via repeat with 0-byte deltas
    while (g1.size() % 4 != 0) g1.push_back(0);

    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf;
    head[1] = 1; head[18] = 0x03; head[19] = 0xE8; head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38; hhea[35] = 2;
    put32(maxp, 0x00005000); put16(maxp, 2);
    for (int i = 0; i < 2; ++i) { put16(hmtx, 1000); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 28); put32(cmap, 0); put32(cmap, 1); put32(cmap, 0xE000); put32(cmap, 0xE000); put32(cmap, 1);
    glyf = g1;
    put32(loca, 0); put32(loca, 0); put32(loca, static_cast<std::uint32_t>(glyf.size()));

    const std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}};
    Bytes font;
    put32(font, 0x00010000); put16(font, static_cast<unsigned>(tables.size())); put16(font, 0); put16(font, 0); put16(font, 0);
    std::size_t off = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        font.insert(font.end(), name.begin(), name.end());
        put32(font, 0); put32(font, static_cast<std::uint32_t>(off)); put32(font, static_cast<std::uint32_t>(data.size()));
        off += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& [name, data] : tables) {
        (void)name;
        font.insert(font.end(), data.begin(), data.end());
        while (font.size() % 4 != 0) font.push_back(0);
    }
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error));
    a::GlyphOutline outline;
    JAGE_CHECK(!f.outline(1, outline));
}

JAGE_TEST(font_malformed, colour_glyph_bounds_outside_the_range_of_int_draw_nothing) {
    // a COLR glyph whose bounds, scaled to 24 pixels, are infinite
    const Bytes font = bytes_of_hex(
        "000100000009000000000000636d6170000000000000009c00000028676c796600000000000000c4000000446865616400000000000001080000003668686561000000000000014000000024686d74780000000000000164000000106c6f63610000000000000174000000146d617870000000000000018800000006434f4c5200000000000001900000001c4350414c00000000000001ac00000016000000010003000a0000000c000c00000000001c00000000000000010000e0000000e0000000000300010000000001f401f40003000001010101000001f40000fe0c0000000001f40000000101f401f403e803e80301000000000001010101f401f40000fe0c01f4000001f4000000010000000000000000000000000000000003e8000000000001000001f40000fe0c0000000001f40000000101f401f403e803e8030100000001010101f401f40000fe0c01f4000001f400000001000000000000000000000000001c00000000000003e80000000000003f000000000000000000000000000000002200000044000000440000500000040000000000010000000e0000001400020003000000020000000101f401f403e803e8000100000002000100000002000100020000000e00000000ffffff0000ff0000");
    JAGE_CHECK(font.size() == 470);
    a::Font f;
    std::string error;
    JAGE_CHECK(load(f, font, error) && f.has_color());
    std::size_t refused = 0;
    for (std::uint16_t g = 0; g < f.glyph_count(); ++g) {
        a::ColorGlyph glyph;
        const bool drawn = f.color_glyph(g, 24, glyph);
        JAGE_CHECK(!drawn || (glyph.width <= 1024 && glyph.height <= 1024 && glyph.rgba.size() == std::size_t{glyph.width} * glyph.height * 4));
        if (!drawn) ++refused;
    }
    JAGE_CHECK(refused > 0);
}

namespace {
void set32(Bytes& b, std::size_t at, std::uint32_t v) { set16(b, at, v >> 16); set16(b, at + 2, v & 0xFFFF); }

// COLR version 1: glyph 3, a triangle of 100 units under a linear gradient of (position, palette entry) stops; `fan_out` paints it 500 times
Bytes gradient_font(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& stops, bool fan_out = false) {
    Bytes colr, cpal;
    be16(colr, 1); be16(colr, 0); be32(colr, 0); be32(colr, 0); be16(colr, 0);
    be32(colr, 34); be32(colr, fan_out ? 44 : 0); for (int i = 0; i < 3; ++i) be32(colr, 0);
    be32(colr, 1); be16(colr, 3); be32(colr, fan_out ? 10 + 4 + 252 * 4 : 10);
    if (fan_out) {
        be32(colr, 252);
        for (int i = 0; i < 252; ++i) be32(colr, 4 + 252 * 4 + (i < 2 ? 6 : 12));
        colr.insert(colr.end(), {1, 2}); be32(colr, 0);
        colr.insert(colr.end(), {1, 250}); be32(colr, 2);
    }
    be32(colr, 10u << 24 | 6); be16(colr, 3);
    be32(colr, 4u << 24 | 16); for (const std::uint32_t v : {0u, 0u, 100u, 0u, 0u, 100u}) be16(colr, v);
    colr.push_back(0); be16(colr, static_cast<std::uint32_t>(stops.size()));
    for (const auto& [at, entry] : stops) { be16(colr, at); be16(colr, entry); be16(colr, 0x4000); }
    be16(cpal, 0); be16(cpal, 2); be16(cpal, 1); be16(cpal, 2); be32(cpal, 14); be16(cpal, 0);
    be32(cpal, 0x0000FFFF); be32(cpal, 0xFF0000FF);
    return ttf(cmap4(0x41, 3), 4, {{"COLR", colr}, {"CPAL", cpal}});
}

// glyph 3 is the PNG, in one strike of `ppem` pixels per em
Bytes sbix_font(const Bytes& png, std::uint32_t ppem = 1) {
    Bytes b;
    be16(b, 1); be16(b, 1); be32(b, 1); be32(b, 12);
    be16(b, ppem); be16(b, 72);
    for (int i = 0; i < 4; ++i) be32(b, 24);
    be32(b, static_cast<std::uint32_t>(24 + 8 + png.size()));
    be32(b, 0); be32(b, 0x706E6720);
    b.insert(b.end(), png.begin(), png.end());
    return ttf(cmap4(0x41, 3), 4, {{"sbix", b}});
}
Bytes cbdt_font(const Bytes& png) {
    Bytes cblc, cbdt;
    be32(cbdt, 0x00030000);
    cbdt.insert(cbdt.end(), {4, 4, 0, 4, 5});
    be32(cbdt, static_cast<std::uint32_t>(png.size()));
    cbdt.insert(cbdt.end(), png.begin(), png.end());
    be32(cblc, 0x00030000); be32(cblc, 1);
    be32(cblc, 56); be32(cblc, 20); be32(cblc, 1); be32(cblc, 0);
    cblc.resize(cblc.size() + 24, 0);
    be16(cblc, 3); be16(cblc, 3); cblc.insert(cblc.end(), {1, 1, 32, 1});
    be16(cblc, 3); be16(cblc, 3); be32(cblc, 8);
    be16(cblc, 1); be16(cblc, 17); be32(cblc, 4); be32(cblc, 0); be32(cblc, static_cast<std::uint32_t>(9 + png.size()));
    return ttf(cmap4(0x41, 3), 4, {{"CBLC", cblc}, {"CBDT", cbdt}});
}
std::vector<std::string> warnings_of(const std::function<void()>& run) {
    std::vector<std::string> said;
    void* user = nullptr;
    const jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) { if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(u)->emplace_back(d.message); }, &said);
    run();
    jage::core::replace_diagnostic_sink(sink, user);
    return said;
}

// a stop position that counts how often a search compares it
struct CountedPosition {
    float v = 0;
    std::size_t* compared = nullptr;
    bool operator<(float at) const { ++*compared; return v < at; }
};
struct CountedStop { CountedPosition t; };
}  // namespace

JAGE_TEST(font_malformed, a_table_read_whose_end_wraps_reads_nothing) {
    // the same wrap a 32-bit size_t makes of a file's offset near 2^32, here at the end of this host's size_t
    const Bytes b(32, 0xAB);
    const a::detail::Reader r(b.data() + 8, 16);
    constexpr std::size_t kEnd = static_cast<std::size_t>(-1);
    JAGE_CHECK(r.u16(14) == 0xABAB && r.u32(12) == 0xABABABABu && r.u16(15) == 0 && r.u32(13) == 0);
    JAGE_CHECK(r.u16(kEnd - 1) == 0);
    JAGE_CHECK(r.u32(kEnd - 3) == 0);
    // whole fonts with such offsets: they wrap only in the 32-bit builds
    a::Font f;
    std::string error;
    Bytes directory = ttf(cmap4(0x41, 3)), subtable = directory;
    const std::size_t cmap_entry = 12 + 6 * 16;
    const std::size_t cmap_at = std::size_t{directory[cmap_entry + 10]} << 8 | directory[cmap_entry + 11];
    set32(directory, cmap_entry + 8, 0xFFFFFFF0u); set32(directory, cmap_entry + 12, 0x20);
    JAGE_CHECK(!load(f, directory, error) && error == "font: no cmap");
    set32(subtable, cmap_at + 8, 0xFFFFFFFEu);
    JAGE_CHECK(!load(f, subtable, error) && error == "font: no usable cmap subtable");
}

JAGE_TEST(font_malformed, a_bitmap_glyph_scaled_past_1024_pixels_a_side_is_refused_with_a_warning) {
    a::Image img;
    img.width = img.height = 4;
    img.pixels.assign(4 * 4 * 4, 255);
    const Bytes png = a::encode_png(img);
    for (const Bytes& font : {sbix_font(png), cbdt_font(png)}) {
        a::Font f;
        std::string error;
        JAGE_CHECK(load(f, font, error) && f.has_color_glyph(3));
        a::ColorGlyph at_cap, past;
        bool drawn = false, refused = false;
        const bool quiet = warnings_of([&] { drawn = f.color_glyph(3, 256, at_cap); }).empty();
        const std::vector<std::string> said = warnings_of([&] { refused = !f.color_glyph(3, 257, past); });
        JAGE_CHECK(drawn && quiet && at_cap.width == 1024 && at_cap.height == 1024);
        JAGE_CHECK(refused && past.rgba.empty());
        JAGE_CHECK(said.size() == 1 && said[0].find("4 x 4 pixels scales past 1024 pixels") != std::string::npos);
    }
}

JAGE_TEST(font_malformed, a_bitmap_glyph_whose_png_is_over_1024_pixels_a_side_is_refused_from_its_header) {
    // a header that claims 16384 x 16384 with no pixels behind it: only a reader that stops at the header can name the size
    Bytes claim{137, 80, 78, 71, 13, 10, 26, 10};
    be32(claim, 13); claim.insert(claim.end(), {'I', 'H', 'D', 'R'}); be32(claim, 16384); be32(claim, 16384); claim.insert(claim.end(), {8, 6, 0, 0, 0}); be32(claim, 0);
    be32(claim, 0); claim.insert(claim.end(), {'I', 'E', 'N', 'D'}); be32(claim, 0);
    a::Image img;
    img.width = 1025; img.height = 1;
    img.pixels.assign(1025 * 4, 255);
    const Bytes whole = a::encode_png(img);
    for (const auto& [png, size] : {std::pair<Bytes, std::string>{claim, "16384 x 16384 pixels is over 1024"}, {whole, "1025 x 1 pixels is over 1024"}}) {
        a::Font f;
        std::string error;
        JAGE_CHECK(load(f, sbix_font(png, 1000), error) && f.has_color_glyph(3));
        a::ColorGlyph glyph;
        bool drawn = true;
        const std::vector<std::string> said = warnings_of([&] { drawn = f.color_glyph(3, 20, glyph); });
        JAGE_CHECK(!drawn && glyph.rgba.empty());
        JAGE_CHECK(said.size() == 1 && said[0].find(size) != std::string::npos);
    }
}

JAGE_TEST(font_malformed, a_pixel_of_a_gradient_of_1024_stops_compares_at_most_ten_of_them) {
    std::size_t compared = 0, most = 0;
    std::vector<CountedStop> line;
    for (int i = 0; i < 1024; ++i) line.push_back({{static_cast<float>(i / 2), &compared}});  // every position twice
    for (int k = -1; k <= 1024; ++k) {
        const float at = static_cast<float>(k) / 2;
        std::size_t first = 1;
        while (first < line.size() && line[first].t.v < at) ++first;
        compared = 0;
        const CountedStop* found = a::detail::next_stop(std::span<const CountedStop>(line), at);
        most = std::max(most, compared);
        JAGE_CHECK(found == line.data() + first);
    }
    std::printf("    at most %zu of 1024 stops compared\n", most);
    JAGE_CHECK(most <= 10);
    // the last stop comes first in the file: the reader sorts them, so both fonts draw the same picture
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stops(1024, {0, 0});
    stops[0] = {0x4000, 1};
    a::Font many, two;
    std::string error;
    JAGE_CHECK(load(many, gradient_font(stops), error) && load(two, gradient_font({{0, 0}, {0x4000, 1}}), error));
    a::ColorGlyph a_many, a_two;
    JAGE_CHECK(many.color_glyph(3, 1000, a_many) && two.color_glyph(3, 1000, a_two));
    JAGE_CHECK(a_many.width > 100 && a_many.rgba == a_two.rgba);
}

JAGE_TEST(font_malformed, a_color_line_named_by_hundreds_of_paint_nodes_is_charged_for_every_read) {
    a::Font many, two;
    std::string error;
    JAGE_CHECK(load(many, gradient_font(std::vector<std::pair<std::uint32_t, std::uint32_t>>(1024, {0, 0}), true), error) && load(two, gradient_font({{0, 0}, {0x4000, 1}}, true), error));
    a::ColorGlyph glyph;
    JAGE_CHECK(two.color_glyph(3, 100, glyph) && glyph.width >= 10);
    JAGE_CHECK(!many.color_glyph(3, 100, glyph));
}

namespace {
// A set of a 100-glyph font with 16-pixel pages: glyph 3 at 0,0 (4 x 4) on page 0, glyph 7 without pixels.
Bytes small_glyph_set() {
    a::GlyphPageSet set;
    set.font_hash = jage::core::sha256("font");
    set.font_glyphs = 100;
    set.page_size = 16;
    set.records = {{3, 0, 0, 0, 4, 4, 1.0f, 3.0f, 5.0f}, {7, a::kGlyphNoPage, 0, 0, 0, 0, 0.0f, 0.0f, 4.0f}};
    a::GlyphPageData page;
    page.cursor_x = 5;
    page.shelf_height = 4;
    page.pixels.assign(4 * 16, 0x80);
    set.pages.push_back(std::move(page));
    return a::write_glyph_pages(set);
}
void put_le(Bytes& b, std::size_t at, std::uint64_t v, int size) { for (int i = 0; i < size; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); }
}  // namespace

// The page set's reader refuses every inconsistency of its bytes and names it.
JAGE_TEST(font_malformed, a_glyph_page_set_refuses_what_its_bytes_cannot_hold) {
    const Bytes good = small_glyph_set();
    a::GlyphPageSet set;
    std::string error;
    JAGE_CHECK(good.size() == 204 && a::read_glyph_pages(good, set, error) && a::write_glyph_pages(set) == good);
    struct Case { const char* what; std::size_t at; std::uint32_t value; int size; };
    const Case cases[] = {
        {"magic", 0, 'X', 1}, {"format", 8, 2, 4}, {"font of no glyphs", 48, 0, 4}, {"page size", 64, 0, 4}, {"records beyond the bytes", 68, 0xFFFFFFFFu, 4},
        {"pages beyond the bytes", 72, 2, 4}, {"glyph beyond the font", 76, 100, 2}, {"glyph 0", 76, 0, 2}, {"records out of order", 100, 3, 2}, {"page beyond the count", 78, 1, 2},
        {"rectangle right of the page", 80, 14, 2}, {"rectangle below the used rows", 82, 1, 2}, {"empty rectangle on a page", 84, 0, 2}, {"advance not a number", 96, 0x7FC00000u, 4},
        {"a page no glyph uses", 78, a::kGlyphNoPage, 2}, {"unknown page kind", 124, 2, 1}, {"shelf outside the page", 136, 17, 4},
        {"a glyph where the shelf places the next one", 128, 0, 4}, {"a glyph across its shelf's top", 132, 2, 4}, {"more pages than records", 72, 3, 4},
    };
    for (const Case& c : cases) {
        Bytes bad = good;
        put_le(bad, c.at, c.value, c.size);
        if (std::string_view(c.what) == "a page no glyph uses") { put_le(bad, 80, 0, 8); }
        if (std::string_view(c.what) == "a glyph across its shelf's top") put_le(bad, 136, 2, 4);
        error.clear();
        const bool read = a::read_glyph_pages(bad, set, error);
        std::printf("    %s: %s\n", c.what, error.c_str());
        JAGE_CHECK(!read && !error.empty());
        if (std::string_view(c.what) == "more pages than records") JAGE_CHECK(error.find("more pages than records") != std::string::npos);  // refused before its pages are allocated
    }
    Bytes longer = good;
    longer.push_back(0);
    Bytes shorter(good.begin(), good.end() - 1);
    JAGE_CHECK(!a::read_glyph_pages(longer, set, error) && error.find("after its last page") != std::string::npos);
    JAGE_CHECK(!a::read_glyph_pages(shorter, set, error) && !error.empty());
    for (std::size_t n = 0; n < good.size(); n += 7) JAGE_CHECK(!a::read_glyph_pages(std::span<const std::uint8_t>(good.data(), n), set, error));
}

namespace {
// `count` pages of one kind with one glyph each at the origin, `size` x `size` pixels on 16-pixel pages.
a::GlyphPageSet origin_pages(std::uint32_t count, std::uint16_t size, a::GlyphPageKind kind) {
    a::GlyphPageSet set;
    set.font_hash = jage::core::sha256("font");
    set.font_glyphs = 1000;
    set.page_size = 16;
    for (std::uint32_t i = 0; i < count; ++i) {
        set.records.push_back({static_cast<std::uint16_t>(i + 1), static_cast<std::uint16_t>(i), 0, 0, size, size, 0.0f, 0.0f, 1.0f});
        a::GlyphPageData page;
        page.kind = kind;
        page.cursor_x = size + 1u;
        page.shelf_height = size;
        page.pixels.assign(std::size_t{size} * 16 * page.bytes_per_pixel(), 0x40);
        set.pages.push_back(std::move(page));
    }
    return set;
}
}  // namespace

// A set of one-row pages is refused, as is a page count over the cap of its kind, before adoption allocates a page for each.
JAGE_TEST(font_malformed, a_glyph_page_set_of_one_row_pages_or_over_its_page_cap_is_refused) {
    a::GlyphPageSet set;
    std::string error;
    const Bytes rows = a::write_glyph_pages(origin_pages(3, 1, a::GlyphPageKind::Sdf));
    const bool rows_read = a::read_glyph_pages(rows, set, error);
    std::printf("    3 one-row pages of %zu bytes: %s\n", rows.size(), error.c_str());
    JAGE_CHECK(!rows_read && error.find("page 0 is not full") != std::string::npos);
    // full pages (a 15 x 15 glyph fills a 16-pixel page under the packer's rule) pass up to the cap of their kind
    JAGE_CHECK(a::read_glyph_pages(a::write_glyph_pages(origin_pages(a::kGlyphSetMaxSdfPages, 15, a::GlyphPageKind::Sdf)), set, error));
    JAGE_CHECK(a::read_glyph_pages(a::write_glyph_pages(origin_pages(a::kGlyphSetMaxColorPages, 15, a::GlyphPageKind::Color)), set, error));
    for (const a::GlyphPageKind kind : {a::GlyphPageKind::Sdf, a::GlyphPageKind::Color}) {
        const std::uint32_t over = (kind == a::GlyphPageKind::Sdf ? a::kGlyphSetMaxSdfPages : a::kGlyphSetMaxColorPages) + 1;
        error.clear();
        const bool read = a::read_glyph_pages(a::write_glyph_pages(origin_pages(over, 15, kind)), set, error);
        std::printf("    %u full pages: %s\n", over, error.c_str());
        JAGE_CHECK(!read && error.find("a set holds at most") != std::string::npos);
    }
    // one-row pages whose origin glyph is as wide as the page: the packer never places a glyph without its 1 px gap
    a::GlyphPageSet wide;
    wide.font_glyphs = 1000;
    wide.page_size = 16;
    for (std::uint16_t i = 0; i < 3; ++i) {
        wide.records.push_back({static_cast<std::uint16_t>(i + 1), i, 0, 0, 16, 1, 0.0f, 0.0f, 1.0f});
        a::GlyphPageData page;
        page.cursor_x = 16;
        page.shelf_height = 1;
        page.pixels.assign(16, 0x40);
        wide.pages.push_back(std::move(page));
    }
    error.clear();
    const bool wide_read = a::read_glyph_pages(a::write_glyph_pages(wide), set, error);
    std::printf("    3 one-row pages of a glyph as wide as the page: %s\n", error.c_str());
    JAGE_CHECK(!wide_read && error.find("more than a page of 16 takes with its gap") != std::string::npos);
    // a page whose origin holds no glyph, or two
    a::GlyphPageSet shifted = origin_pages(1, 4, a::GlyphPageKind::Sdf), doubled = origin_pages(1, 4, a::GlyphPageKind::Sdf);
    shifted.records[0].x = 1;
    shifted.pages[0].cursor_x = 6;
    doubled.records.push_back({2, 0, 0, 0, 4, 4, 0.0f, 0.0f, 1.0f});
    for (const a::GlyphPageSet* bad : {&shifted, &doubled}) {
        error.clear();
        JAGE_CHECK(!a::read_glyph_pages(a::write_glyph_pages(*bad), set, error) && error.find("origin") != std::string::npos);
        std::printf("    %s\n", error.c_str());
    }
}

// Both glyph lists refuse records out of order, glyph 0, counts their bytes do not hold and a user list over its bound.
JAGE_TEST(font_malformed, the_glyph_lists_refuse_what_their_bytes_cannot_hold) {
    const std::vector<a::GlyphUse> list{{1, 5}, {1, 9}, {2, 1}};
    const Bytes good = a::write_glyph_list(list);
    std::vector<a::GlyphUse> out;
    std::string error;
    JAGE_CHECK(a::read_glyph_list(good, out, error) && out == list);
    Bytes unsorted = good, zero = good, pad = good, count = good, magic = good;
    put_le(unsorted, 12 + 12 + 8, 5, 2);
    put_le(zero, 12 + 8, 0, 2);
    put_le(pad, 12 + 10, 1, 2);
    put_le(count, 8, 4, 4);
    magic[7] = '2';
    for (const Bytes* b : {&unsorted, &zero, &pad, &count, &magic}) { error.clear(); JAGE_CHECK(!a::read_glyph_list(*b, out, error) && !error.empty()); std::printf("    list: %s\n", error.c_str()); }
    a::GlyphUserList user;
    a::record_glyph_start(user, list);
    a::record_glyph_start(user, std::vector<a::GlyphUse>{{1, 9}});
    const Bytes ugood = a::write_glyph_user_list(user);
    a::GlyphUserList uout;
    JAGE_CHECK(a::read_glyph_user_list(ugood, uout, error) && uout.records == user.records && uout.start == 2);
    Bytes later = ugood, never = ugood, over = ugood, uorder = ugood;
    put_le(later, 16 + 12, 3, 4);
    put_le(never, 16 + 12, 0, 4);
    put_le(over, 12, static_cast<std::uint32_t>(a::kGlyphUserListBound + 1), 4);
    put_le(uorder, 16 + 16 + 8, 5, 2);
    for (const Bytes* b : {&later, &never, &over, &uorder}) { error.clear(); JAGE_CHECK(!a::read_glyph_user_list(*b, uout, error) && !error.empty()); std::printf("    user list: %s\n", error.c_str()); }
}

// The glyph table reads what it writes and refuses another format, a path outside assets/ and fonts/, keys that are not hex, disorder.
JAGE_TEST(font_malformed, the_glyph_table_refuses_paths_keys_and_disorder) {
    a::GlyphTable table;
    table.sets.push_back({"fonts/NotoSansSC-Regular.otf", 0, jage::core::sha256("b"), jage::core::sha256("k2"), 190});
    table.sets.push_back({"assets/ui/Title.ttf", 0, jage::core::sha256("a"), jage::core::sha256("k1"), 412});
    const std::string text = a::glyph_table_json(table);
    a::GlyphTable back;
    std::string error;
    JAGE_CHECK(a::parse_glyph_table(text, back, error) && back.sets.size() == 2 && back.sets[0].file == "assets/ui/Title.ttf" && a::glyph_table_json(back) == text);
    const std::string key(64, 'a');
    const auto set = [&](const std::string& file, int face, const std::string& k) { return "{\"face\": " + std::to_string(face) + ", \"file\": \"" + file + "\", \"font\": \"" + key + "\", \"glyphs\": 3, \"key\": \"" + k + "\"}"; };
    const std::string bad[] = {
        "not json", "[]", "{\"format\": 2, \"sets\": []}", "{\"format\": 1}",
        "{\"format\": 1, \"sets\": [" + set("../x.ttf", 0, key) + "]}", "{\"format\": 1, \"sets\": [" + set("/abs/x.ttf", 0, key) + "]}",
        "{\"format\": 1, \"sets\": [" + set("assets/../x.ttf", 0, key) + "]}", "{\"format\": 1, \"sets\": [" + set("assets/x.ttf", 0, "ABC") + "]}",
        "{\"format\": 1, \"sets\": [" + set("assets/x.ttf", -1, key) + "]}",
        "{\"format\": 1, \"sets\": [" + set("fonts/b.ttf", 0, key) + ", " + set("assets/a.ttf", 0, key) + "]}",
        "{\"format\": 1, \"sets\": [" + set("assets/a.ttf", 0, key) + ", " + set("assets/a.ttf", 0, key) + "]}",
    };
    for (const std::string& t : bad) { error.clear(); JAGE_CHECK(!a::parse_glyph_table(t, back, error) && !error.empty()); std::printf("    table: %s\n", error.c_str()); }
}
