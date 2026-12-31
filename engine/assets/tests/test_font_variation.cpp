// TrueType variable font instances (fvar, avar, gvar, HVAR), AAT trak and instance-keyed glyph pages.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/system_font.hpp"
#include "jage/test/test.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#endif
#endif

namespace a = jage::assets;
namespace p = jage::platform;

namespace {

struct Writer {
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t v) { b.push_back(v); }
    void s8(std::int8_t v) { b.push_back(static_cast<std::uint8_t>(v)); }
    void u16(std::uint16_t v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v & 0xFF)); }
    void s16(std::int16_t v) { u16(static_cast<std::uint16_t>(v)); }
    void u32(std::uint32_t v) { u16(static_cast<std::uint16_t>(v >> 16)); u16(static_cast<std::uint16_t>(v & 0xFFFF)); }
    void s32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
    void f16_16(float v) { s32(static_cast<std::int32_t>(std::round(v * 65536.0f))); }
    void f2_14(float v) { s16(static_cast<std::int16_t>(std::round(v * 16384.0f))); }
    void tag(const char t[4]) { for (int i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>(t[i])); }
    void bytes(const std::vector<std::uint8_t>& v) { b.insert(b.end(), v.begin(), v.end()); }
    void pad4() { while ((b.size() & 3u) != 0) b.push_back(0); }
};

struct Pt { std::int16_t x, y; bool on; };

std::vector<std::uint8_t> build_simple_glyph(const std::vector<std::vector<Pt>>& contours) {
    Writer w;
    if (contours.empty()) return w.b;
    std::int16_t xmin = 32767, ymin = 32767, xmax = -32768, ymax = -32768;
    std::vector<Pt> all;
    std::vector<std::uint16_t> ends;
    for (const auto& c : contours) {
        for (const Pt& pt : c) {
            xmin = std::min(xmin, pt.x); ymin = std::min(ymin, pt.y);
            xmax = std::max(xmax, pt.x); ymax = std::max(ymax, pt.y);
            all.push_back(pt);
        }
        ends.push_back(static_cast<std::uint16_t>(all.size() - 1));
    }
    w.s16(static_cast<std::int16_t>(contours.size()));
    w.s16(xmin); w.s16(ymin); w.s16(xmax); w.s16(ymax);
    for (const std::uint16_t e : ends) w.u16(e);
    w.u16(0);  // instructionLength
    for (const Pt& pt : all) w.u8(pt.on ? 1u : 0u);  // 16-bit signed deltas
    std::int16_t prev = 0;
    for (const Pt& pt : all) { w.s16(static_cast<std::int16_t>(pt.x - prev)); prev = pt.x; }
    prev = 0;
    for (const Pt& pt : all) { w.s16(static_cast<std::int16_t>(pt.y - prev)); prev = pt.y; }
    w.pad4();
    return w.b;
}

std::vector<std::uint8_t> build_composite_glyph(std::uint16_t g0, std::int16_t dx0, std::int16_t dy0, std::uint16_t g1, std::int16_t dx1, std::int16_t dy1) {
    Writer w;
    w.s16(-1);
    w.s16(0); w.s16(0); w.s16(600); w.s16(700);
    // flags: ARG_1_AND_2_ARE_WORDS (1) | ARGS_ARE_XY_VALUES (2) | MORE_COMPONENTS (0x20)
    w.u16(0x0023u); w.u16(g0); w.s16(dx0); w.s16(dy0);
    w.u16(0x0003u); w.u16(g1); w.s16(dx1); w.s16(dy1);
    w.pad4();
    return w.b;
}

void write_packed_points(Writer& w, const std::vector<std::uint16_t>& pts) {
    if (pts.empty()) { w.u8(0); return; }
    w.u8(static_cast<std::uint8_t>(pts.size()));
    w.u8(static_cast<std::uint8_t>(pts.size() - 1));  // byte-delta run
    std::uint16_t prev = 0;
    for (const std::uint16_t p_idx : pts) {
        w.u8(static_cast<std::uint8_t>(p_idx - prev));
        prev = p_idx;
    }
}

void write_packed_deltas_i16(Writer& w, const std::vector<std::int16_t>& deltas) {
    if (deltas.empty()) return;
    w.u8(static_cast<std::uint8_t>(0x40u | (deltas.size() - 1u)));  // DELTAS_ARE_WORDS
    for (const std::int16_t d : deltas) w.s16(d);
}

std::vector<std::uint8_t> assemble_sfnt(const std::map<std::string, std::vector<std::uint8_t>>& tables) {
    Writer w;
    const std::uint16_t n = static_cast<std::uint16_t>(tables.size());
    w.u32(0x00010000u);
    w.u16(n); w.u16(0); w.u16(0); w.u16(0);
    std::uint32_t offset = 12u + static_cast<std::uint32_t>(n) * 16u;
    for (const auto& [name, data] : tables) {
        w.tag(name.c_str());
        w.u32(0);
        w.u32(offset);
        w.u32(static_cast<std::uint32_t>(data.size()));
        offset += static_cast<std::uint32_t>((data.size() + 3u) & ~std::size_t{3});
    }
    for (const auto& [name, data] : tables) { w.bytes(data); w.pad4(); }
    return w.b;
}

// Synthetic TrueType fixture (upem 1000): .notdef (0), ' ' (1), 'I' (2), 'H' (3, with mid-stem points for IUP), 'K' (4, composite of 2 'I's).
std::vector<std::uint8_t> build_fixture_font(bool variable, bool with_hvar, bool static_bold) {
    const std::int16_t stem = static_bold ? 180 : 100;
    const std::int16_t adv_i = static_bold ? 380 : 300;
    const std::int16_t adv_h = static_bold ? 780 : 700;
    const std::int16_t adv_k = static_bold ? 740 : 600;
    const std::int16_t k_dx1 = static_bold ? 360 : 300;

    // 'I': 4 points clockwise in y-up space
    const std::vector<Pt> i_contour = {{100, 0, true}, {100, 700, true}, {static_cast<std::int16_t>(100 + stem), 700, true}, {static_cast<std::int16_t>(100 + stem), 0, true}};
    // 'H': 14 points clockwise; indices 5 and 11 are mid-stem points on the inner right edge of left stem and outer right edge of right stem (untouched in gvar -> IUP)
    const std::int16_t ls0 = 80, ls1 = static_cast<std::int16_t>(80 + stem);
    const std::int16_t rs0 = 520, rs1 = static_cast<std::int16_t>(520 + stem);
    const std::vector<Pt> h_contour = {
        {ls0, 0, true},     // 0
        {ls0, 700, true},   // 1
        {ls1, 700, true},   // 2
        {ls1, 400, true},   // 3
        {rs0, 400, true},   // 4
        {rs0, 550, true},   // 5 (mid-stem on rs0, untouched by gvar -> IUP keeps 520)
        {rs0, 700, true},   // 6
        {rs1, 700, true},   // 7
        {rs1, 350, true},   // 8 (mid-stem on rs1, untouched by gvar -> IUP interpolates to 700!)
        {rs1, 0, true},     // 9
        {rs0, 0, true},     // 10
        {rs0, 300, true},   // 11
        {ls1, 300, true},   // 12
        {ls1, 150, true},   // 13 (mid-stem on ls1, untouched by gvar -> IUP interpolates to 260!)
    };

    std::vector<std::vector<std::uint8_t>> glyphs(5);
    glyphs[0] = build_simple_glyph({{{50, 0, true}, {50, 500, true}, {250, 500, true}, {250, 0, true}}});
    glyphs[1] = {};  // space
    glyphs[2] = build_simple_glyph({i_contour});
    glyphs[3] = build_simple_glyph({h_contour});
    glyphs[4] = build_composite_glyph(2, 0, 0, 2, k_dx1, 0);

    Writer glyf, loca;
    for (const auto& g : glyphs) {
        loca.u32(static_cast<std::uint32_t>(glyf.b.size()));
        glyf.bytes(g);
    }
    loca.u32(static_cast<std::uint32_t>(glyf.b.size()));

    Writer head;
    head.u32(0x00010000u); head.u32(0x00010000u); head.u32(0); head.u32(0x5F0F3CF5u);
    head.u16(0); head.u16(1000);  // upem = 1000
    for (int i = 0; i < 4; ++i) head.u32(0);
    head.s16(0); head.s16(-200); head.s16(900); head.s16(800);
    head.u16(0); head.u16(8); head.s16(2); head.s16(1); head.s16(0);  // indexToLocFormat = 1 (long)

    Writer hhea;
    hhea.u32(0x00010000u); hhea.s16(800); hhea.s16(-200); hhea.s16(0);
    hhea.u16(900); hhea.s16(0); hhea.s16(0); hhea.s16(900);
    hhea.s16(1); hhea.s16(0); hhea.s16(0);
    for (int i = 0; i < 5; ++i) hhea.s16(0);
    hhea.u16(5);  // numberOfHMetrics

    Writer maxp;
    maxp.u32(0x00010000u); maxp.u16(5);

    Writer hmtx;
    const std::uint16_t advs[5] = {300, 300, static_cast<std::uint16_t>(adv_i), static_cast<std::uint16_t>(adv_h), static_cast<std::uint16_t>(adv_k)};
    const std::int16_t lsbs[5] = {50, 0, 100, 80, 100};
    for (int i = 0; i < 5; ++i) { hmtx.u16(advs[i]); hmtx.s16(lsbs[i]); }

    // cmap format 12: ' '->1, 'H'->3, 'I'->2, 'K'->4
    Writer cmap;
    cmap.u16(0); cmap.u16(1);
    cmap.u16(3); cmap.u16(10); cmap.u32(12);
    cmap.u16(12); cmap.u16(0); cmap.u32(16 + 4 * 12); cmap.u32(0); cmap.u32(4);
    cmap.u32(' '); cmap.u32(' '); cmap.u32(1);
    cmap.u32('H'); cmap.u32('H'); cmap.u32(3);
    cmap.u32('I'); cmap.u32('I'); cmap.u32(2);
    cmap.u32('K'); cmap.u32('K'); cmap.u32(4);

    std::map<std::string, std::vector<std::uint8_t>> tables = {
        {"head", head.b}, {"hhea", hhea.b}, {"maxp", maxp.b}, {"hmtx", hmtx.b}, {"cmap", cmap.b}, {"loca", loca.b}, {"glyf", glyf.b},
    };

    if (variable) {
        // fvar: axis 0 wght [400..400..700], axis 1 opsz [12..24..48]
        Writer fvar;
        fvar.u16(1); fvar.u16(0); fvar.u16(16); fvar.u16(2);
        fvar.u16(2); fvar.u16(20); fvar.u16(0); fvar.u16(0);
        fvar.tag("wght"); fvar.f16_16(400.0f); fvar.f16_16(400.0f); fvar.f16_16(700.0f); fvar.u16(0); fvar.u16(256);
        fvar.tag("opsz"); fvar.f16_16(12.0f); fvar.f16_16(24.0f); fvar.f16_16(48.0f); fvar.u16(0); fvar.u16(257);
        tables["fvar"] = fvar.b;

        // avar: non-linear wght (0.5 -> 0.25), linear opsz
        Writer avar;
        avar.u16(1); avar.u16(0); avar.u16(0); avar.u16(2);
        avar.u16(4);
        avar.f2_14(-1.0f); avar.f2_14(-1.0f);
        avar.f2_14(0.0f);  avar.f2_14(0.0f);
        avar.f2_14(0.5f);  avar.f2_14(0.25f);
        avar.f2_14(1.0f);  avar.f2_14(1.0f);
        avar.u16(3);
        avar.f2_14(-1.0f); avar.f2_14(-1.0f);
        avar.f2_14(0.0f);  avar.f2_14(0.0f);
        avar.f2_14(1.0f);  avar.f2_14(1.0f);
        tables["avar"] = avar.b;

        // gvar: 2 shared tuples: 0=(wght=+1, opsz=0), 1=(wght=0, opsz=-1)
        std::vector<std::vector<std::uint8_t>> gv_glyphs(5);
        // gid 2 ('I', 4 points + 4 phantom points = 8): all points, 2 tuples
        {
            Writer t0, t1;
            write_packed_deltas_i16(t0, {0, 0, 80, 80, 0, 80, 0, 0});
            write_packed_deltas_i16(t0, {0, 0, 0, 0, 0, 0, 0, 0});
            write_packed_deltas_i16(t1, {0, 0, 10, 10, 0, 40, 0, 0});
            write_packed_deltas_i16(t1, {0, 0, 0, 0, 0, 0, 0, 0});
            Writer g;
            g.u16(2);  // 2 tuples, no shared points -> all points
            g.u16(static_cast<std::uint16_t>(4 + 2 * 4));
            g.u16(static_cast<std::uint16_t>(t0.b.size())); g.u16(0x0000u);  // shared tuple 0
            g.u16(static_cast<std::uint16_t>(t1.b.size())); g.u16(0x0001u);  // shared tuple 1
            g.bytes(t0.b); g.bytes(t1.b);
            gv_glyphs[2] = g.b;
        }
        // gid 3 ('H', 14 points + 4 phantom = 18): private point numbers leaving mid-stem points 5, 8, 13 untouched (IUP!)
        {
            Writer t0;
            // Touch all corners 0,1,2,3,4,6,7,9,10,11,12 and phantom point 1 (index 15); leave 5, 8, 13 untouched!
            write_packed_points(t0, {0, 1, 2, 3, 4, 6, 7, 9, 10, 11, 12, 15});
            write_packed_deltas_i16(t0, {0, 0, 80, 80, 0, 0, 80, 80, 0, 0, 80, 80});
            write_packed_deltas_i16(t0, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
            Writer t1;
            write_packed_points(t1, {15});
            write_packed_deltas_i16(t1, {50});
            write_packed_deltas_i16(t1, {0});
            Writer g;
            g.u16(2);
            g.u16(static_cast<std::uint16_t>(4 + 2 * 4));
            g.u16(static_cast<std::uint16_t>(t0.b.size())); g.u16(0x2000u);  // PRIVATE_POINT_NUMBERS | shared 0
            g.u16(static_cast<std::uint16_t>(t1.b.size())); g.u16(0x2001u);  // PRIVATE_POINT_NUMBERS | shared 1
            g.bytes(t0.b); g.bytes(t1.b);
            gv_glyphs[3] = g.b;
        }
        // gid 4 ('K', composite of 2 components + 4 phantom = 6): component 1 dx=+60, phantom 1 dx=+140 on wght=+1; phantom 1 dx=+40 on opsz=-1
        {
            Writer t0;
            write_packed_points(t0, {1, 3});  // comp 1 and phantom point 1 (2 + 1 = 3)
            write_packed_deltas_i16(t0, {60, 140});
            write_packed_deltas_i16(t0, {0, 0});
            Writer t1;
            write_packed_points(t1, {3});
            write_packed_deltas_i16(t1, {40});
            write_packed_deltas_i16(t1, {0});
            Writer g;
            g.u16(2);
            g.u16(static_cast<std::uint16_t>(4 + 2 * 4));
            g.u16(static_cast<std::uint16_t>(t0.b.size())); g.u16(0x2000u);
            g.u16(static_cast<std::uint16_t>(t1.b.size())); g.u16(0x2001u);
            g.bytes(t0.b); g.bytes(t1.b);
            gv_glyphs[4] = g.b;
        }
        Writer gv_data;
        std::vector<std::uint32_t> gv_offs;
        for (const auto& gd : gv_glyphs) {
            gv_offs.push_back(static_cast<std::uint32_t>(gv_data.b.size()));
            gv_data.bytes(gd);
            if ((gv_data.b.size() & 1u) != 0) gv_data.u8(0);
        }
        gv_offs.push_back(static_cast<std::uint32_t>(gv_data.b.size()));
        const std::uint32_t shared_off = 20u + static_cast<std::uint32_t>(gv_offs.size()) * 4u;
        const std::uint32_t data_off = shared_off + 2u * 2u * 2u;  // 2 shared tuples * 2 axes * 2 bytes
        Writer gvar;
        gvar.u16(1); gvar.u16(0); gvar.u16(2); gvar.u16(2); gvar.u32(shared_off);
        gvar.u16(5); gvar.u16(1); gvar.u32(data_off);  // flags=1 (32-bit offsets)
        for (const std::uint32_t o : gv_offs) gvar.u32(o);
        // shared tuple 0: (1.0, 0.0), shared tuple 1: (0.0, -1.0)
        gvar.f2_14(1.0f); gvar.f2_14(0.0f);
        gvar.f2_14(0.0f); gvar.f2_14(-1.0f);
        gvar.bytes(gv_data.b);
        tables["gvar"] = gvar.b;

        if (with_hvar) {
            // HVAR with ItemVariationStore and DeltaSetIndexMap (format 0)
            Writer ivs;
            ivs.u16(1);       // format
            ivs.u32(12);      // regionListOffset (8 + 4)
            ivs.u16(1);       // itemVariationDataCount
            ivs.u32(12 + 4 + 2 * 2 * 6);  // dataOffset = 40
            // VariationRegionList: 2 axes, 2 regions
            ivs.u16(2); ivs.u16(2);
            // region 0: wght [0, 1, 1], opsz [0, 0, 0]
            ivs.f2_14(0.0f); ivs.f2_14(1.0f); ivs.f2_14(1.0f);
            ivs.f2_14(0.0f); ivs.f2_14(0.0f); ivs.f2_14(0.0f);
            // region 1: wght [0, 0, 0], opsz [-1, -1, 0]
            ivs.f2_14(0.0f); ivs.f2_14(0.0f); ivs.f2_14(0.0f);
            ivs.f2_14(-1.0f); ivs.f2_14(-1.0f); ivs.f2_14(0.0f);
            // ItemVariationData: 4 items, 2 word deltas (s16), 2 regions
            ivs.u16(4); ivs.u16(2); ivs.u16(2);
            ivs.u16(0); ivs.u16(1);
            ivs.s16(0);   ivs.s16(0);   // item 0 (.notdef, space)
            ivs.s16(80);  ivs.s16(40);  // item 1 ('I')
            ivs.s16(80);  ivs.s16(50);  // item 2 ('H')
            ivs.s16(140); ivs.s16(40);  // item 3 ('K')
            // DeltaSetIndexMap format 0: innerBits=4 (entryFormat=0x03), entrySize=1 byte, 5 glyphs
            Writer dmap;
            dmap.u8(0); dmap.u8(0x03u); dmap.u16(5);
            dmap.u8(0); dmap.u8(0); dmap.u8(1); dmap.u8(2); dmap.u8(3);
            Writer hvar;
            hvar.u16(1); hvar.u16(0);
            hvar.u32(20);
            hvar.u32(20u + static_cast<std::uint32_t>(ivs.b.size()));
            hvar.u32(0); hvar.u32(0);
            hvar.bytes(ivs.b);
            hvar.bytes(dmap.b);
            tables["HVAR"] = hvar.b;
        }

        // trak: horizontal format 0, track 0.0 at sizes [12, 24, 48] -> [+40, 0, -20] FUnits
        Writer trak;
        trak.u32(0x00010000u); trak.u16(0); trak.u16(12); trak.u16(0); trak.u16(0);
        // TrackData at 12: nTracks=1, nSizes=3, sizeTableOffset=28 (12+8+8)
        trak.u16(1); trak.u16(3); trak.u32(28);
        // TrackTableEntry at 20: track=0, nameIndex=0, offset=40 (28 + 3*4)
        trak.s32(0); trak.u16(0); trak.u16(40);
        // sizeTable at 28
        trak.f16_16(12.0f); trak.f16_16(24.0f); trak.f16_16(48.0f);
        // per-size values at 40
        trak.s16(40); trak.s16(0); trak.s16(-20);
        tables["trak"] = trak.b;
    }

    return assemble_sfnt(tables);
}

// Measures the horizontal stem width (in SDF pixels) across `row`, scanning left-to-right for the first rising/falling 128 crossing.
float measure_first_stem_width(const a::GlyphBitmap& bmp, std::uint32_t row) {
    if (bmp.width < 3 || row >= bmp.height) return 0.0f;
    const auto px = [&](std::uint32_t x) -> float { return static_cast<float>(bmp.pixels[static_cast<std::size_t>(row) * bmp.width + x]); };
    float left = -1.0f, right = -1.0f;
    for (std::uint32_t x = 0; x + 1 < bmp.width; ++x) {
        const float a = px(x), b = px(x + 1);
        if (left < 0.0f && a < 128.0f && b >= 128.0f) left = static_cast<float>(x) + (128.0f - a) / (b - a);
        else if (left >= 0.0f && a >= 128.0f && b < 128.0f) { right = static_cast<float>(x) + (a - 128.0f) / (a - b); break; }
    }
    return left >= 0.0f && right > left ? right - left : 0.0f;
}

// A font of 1000 units per em with one axis, wght 400 to 700: glyph 0 is empty, 'A' is glyph 1 and so on, every advance is 500.
std::map<std::string, std::vector<std::uint8_t>> one_axis_tables(const std::vector<std::vector<std::uint8_t>>& glyphs, std::string_view family) {
    const std::uint16_t count = static_cast<std::uint16_t>(glyphs.size() + 1);
    Writer glyf, loca, head, hhea, maxp, hmtx, cmap, fvar, name;
    loca.u32(0);
    for (const auto& g : glyphs) { loca.u32(static_cast<std::uint32_t>(glyf.b.size())); glyf.bytes(g); }
    loca.u32(static_cast<std::uint32_t>(glyf.b.size()));
    head.b.assign(54, 0); head.b[1] = 1; head.b[18] = 0x03; head.b[19] = 0xE8; head.b[51] = 1;
    hhea.b.assign(36, 0); hhea.b[4] = 0x03; hhea.b[5] = 0xE8; hhea.b[6] = 0xFF; hhea.b[7] = 0x38; hhea.b[35] = static_cast<std::uint8_t>(count);
    maxp.u32(0x00005000u); maxp.u16(count);
    for (std::uint16_t i = 0; i < count; ++i) { hmtx.u16(500); hmtx.s16(0); }
    cmap.u16(0); cmap.u16(1); cmap.u16(3); cmap.u16(10); cmap.u32(12);
    cmap.u16(12); cmap.u16(0); cmap.u32(28); cmap.u32(0); cmap.u32(1); cmap.u32('A'); cmap.u32('A' + count - 2u); cmap.u32(1);
    fvar.u16(1); fvar.u16(0); fvar.u16(16); fvar.u16(2); fvar.u16(1); fvar.u16(20); fvar.u16(0); fvar.u16(0);
    fvar.tag("wght"); fvar.f16_16(400.0f); fvar.f16_16(400.0f); fvar.f16_16(700.0f); fvar.u16(0); fvar.u16(256);
    const std::uint16_t bytes = static_cast<std::uint16_t>(family.size() * 2);
    name.u16(0); name.u16(1); name.u16(18); name.u16(3); name.u16(1); name.u16(0x0409); name.u16(1); name.u16(bytes); name.u16(0);
    for (const char c : family) name.u16(static_cast<std::uint8_t>(c));
    return {{"cmap", cmap.b}, {"fvar", fvar.b}, {"glyf", glyf.b}, {"head", head.b}, {"hhea", hhea.b}, {"hmtx", hmtx.b}, {"loca", loca.b}, {"maxp", maxp.b}, {"name", name.b}};
}

// An ItemVariationStore of one row that adds 1 for each of 256 regions of 256 axes at the end of axis 0: 65,536 region axes for one value of +256.
std::vector<std::uint8_t> widest_variation_store() {
    constexpr std::uint16_t kSide = 256;
    Writer w;
    w.u16(1); w.u32(12); w.u16(1); w.u32(12u + 4u + 6u * kSide * kSide);
    w.u16(kSide); w.u16(kSide);
    for (std::uint32_t region = 0; region < kSide; ++region) {
        w.f2_14(0.0f); w.f2_14(1.0f); w.f2_14(1.0f);
        for (std::uint32_t axis = 1; axis < kSide; ++axis) { w.s16(0); w.s16(0); w.s16(0); }
    }
    w.u16(1); w.u16(0); w.u16(kSide);
    for (std::uint16_t region = 0; region < kSide; ++region) w.u16(region);
    for (std::uint16_t region = 0; region < kSide; ++region) w.s8(1);
    return w.b;
}

struct Warnings { std::vector<std::string> messages; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; };

}  // namespace

JAGE_TEST(variation, fvar_avar_hvar_gvar_iup_composite_and_trak) {
    const std::vector<std::uint8_t> var_bytes = build_fixture_font(true, true, false);
    a::Font base;
    std::string error;
    JAGE_CHECK(base.load(var_bytes, error));
    JAGE_CHECK(base.is_variable() && base.variation_axes().size() == 2 && !base.has_variation() && base.variation_key() == 0);
    JAGE_CHECK(base.find_axis(a::kAxisWeight) != nullptr && base.find_axis(a::kAxisOpticalSize) != nullptr);
    JAGE_CHECK(base.has_tracking());

    const std::uint16_t gi = base.glyph_index('I'), gh = base.glyph_index('H'), gk = base.glyph_index('K');
    JAGE_CHECK(gi == 2 && gh == 3 && gk == 4);
    JAGE_CHECK(base.advance(gi) == 300.0f && base.advance(gh) == 700.0f && base.advance(gk) == 600.0f);

    // avar non-linear mapping: wght=550 -> raw 0.5 -> avar 0.25 -> delta = 80 * 0.25 = 20
    const a::VariationCoord mid_coords[] = {{a::kAxisWeight, 550.0f}};
    const std::shared_ptr<const a::Font> mid = base.instantiate(mid_coords);
    JAGE_CHECK(mid->has_variation() && mid->variation_key() != 0);
    JAGE_CHECK(std::fabs(mid->normalized_variation()[0] - 0.25f) < 1e-4f);
    JAGE_CHECK(std::fabs(mid->advance(gi) - 320.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(mid->metrics(gi).xmax - 220.0f) < 1e-3f);

    // HVAR advances on wght=700, opsz=12 and combined (wght=700, opsz=12)
    const a::VariationCoord bold_coords[] = {{a::kAxisWeight, 700.0f}};
    const a::VariationCoord small_coords[] = {{a::kAxisOpticalSize, 12.0f}};
    const a::VariationCoord both_coords[] = {{a::kAxisWeight, 700.0f}, {a::kAxisOpticalSize, 12.0f}};
    const std::shared_ptr<const a::Font> bold = base.instantiate(bold_coords);
    const std::shared_ptr<const a::Font> small = base.instantiate(small_coords);
    const std::shared_ptr<const a::Font> both = base.instantiate(both_coords);
    JAGE_CHECK(std::fabs(bold->advance(gi) - 380.0f) < 1e-3f && std::fabs(bold->advance(gh) - 780.0f) < 1e-3f && std::fabs(bold->advance(gk) - 740.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(small->advance(gi) - 340.0f) < 1e-3f && std::fabs(small->advance(gh) - 750.0f) < 1e-3f && std::fabs(small->advance(gk) - 640.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(both->advance(gi) - 420.0f) < 1e-3f && std::fabs(both->advance(gh) - 830.0f) < 1e-3f && std::fabs(both->advance(gk) - 780.0f) < 1e-3f);

    // gvar IUP on 'H' (points 5, 8, 13 untouched in gvar -> interpolated to 520, 700, 260)
    a::GlyphOutline h_out;
    JAGE_CHECK(bold->outline(gh, h_out) && h_out.contours.size() == 1 && h_out.contours[0].size() == 14);
    JAGE_CHECK(std::fabs(h_out.contours[0][5].x - 520.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(h_out.contours[0][8].x - 700.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(h_out.contours[0][13].x - 260.0f) < 1e-3f);

    // gvar composite component delta on 'K': second 'I' shifts from x=[400..500] to x=[460..640]
    a::GlyphOutline k_out;
    JAGE_CHECK(bold->outline(gk, k_out) && k_out.contours.size() == 2);
    float k_max = -1e9f;
    for (const a::GlyphPoint& pt : k_out.contours[1]) k_max = std::max(k_max, pt.x);
    JAGE_CHECK(std::fabs(k_max - 640.0f) < 1e-3f);

    // gvar phantom-point advance fallback when HVAR is omitted
    const std::vector<std::uint8_t> no_hvar_bytes = build_fixture_font(true, false, false);
    a::Font no_hvar;
    JAGE_CHECK(no_hvar.load(no_hvar_bytes, error));
    const std::shared_ptr<const a::Font> nh_bold = no_hvar.instantiate(bold_coords);
    JAGE_CHECK(std::fabs(nh_bold->advance(gi) - 380.0f) < 1e-3f && std::fabs(nh_bold->advance(gh) - 780.0f) < 1e-3f && std::fabs(nh_bold->advance(gk) - 740.0f) < 1e-3f);

    // trak linear interpolation and end clamping
    JAGE_CHECK(std::fabs(base.tracking(8.0f) - 40.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(12.0f) - 40.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(18.0f) - 20.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(24.0f) - 0.0f) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(36.0f) - (-10.0f)) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(48.0f) - (-20.0f)) < 1e-3f);
    JAGE_CHECK(std::fabs(base.tracking(72.0f) - (-20.0f)) < 1e-3f);

    // Instance-keyed glyph pages: default matches empty params, varied instance gets distinct key and derived set
    const jage::core::Sha256 hash = jage::core::sha256(var_bytes);
    const std::uint16_t list[] = {gi, gh};
    const a::GlyphPageParams p_default{};
    a::GlyphPageParams p_bold{};
    p_bold.variation.assign(bold->variation().begin(), bold->variation().end());
    JAGE_CHECK(!p_bold.variation.empty());
    JAGE_CHECK(a::glyph_pages_key(hash, 0, false, list, p_default) != a::glyph_pages_key(hash, 0, false, list, p_bold));
    const jage::test::TempDir tmp("font-var-pages", false);
    a::DerivationCache cache(tmp.path());
    a::GlyphPageSet set_reg, set_bold;
    JAGE_CHECK(a::derive_glyph_pages(cache, base, hash, 0, list, {}, set_reg, error));
    JAGE_CHECK(a::derive_glyph_pages(cache, *bold, hash, 0, list, {}, set_bold, error));
    JAGE_CHECK(cache.misses() == 2 && cache.hits() == 0);
    JAGE_CHECK(set_reg.records.size() == 2 && set_bold.records.size() == 2);
    JAGE_CHECK(set_bold.records[0].advance > set_reg.records[0].advance && set_bold.records[0].width > set_reg.records[0].width);
    (void)p::remove_directory(tmp.path());
}

// A gvar entry of 4095 tuples over 20000 points asks for 164 million deltas; an outline reads at most kMaxGvarWork of them, and charges what it read.
JAGE_TEST(variation, a_glyph_whose_variation_asks_for_more_than_the_work_limit_is_refused) {
    constexpr std::uint16_t kPoints = 20000, kTuples = 4095;
    Writer glyf, loca, head, hhea, maxp, hmtx, cmap, fvar, gvar;
    glyf.s16(1); glyf.s16(0); glyf.s16(0); glyf.s16(0); glyf.s16(0);
    glyf.u16(kPoints - 1); glyf.u16(0);
    for (std::uint32_t left = kPoints; left > 0;) {  // on the curve, x and y as the point before: no coordinate bytes
        const std::uint32_t run = std::min<std::uint32_t>(left, 256);
        glyf.u8(0x39u); glyf.u8(static_cast<std::uint8_t>(run - 1));
        left -= run;
    }
    glyf.pad4();
    loca.u32(0); loca.u32(0); loca.u32(static_cast<std::uint32_t>(glyf.b.size()));
    head.b.assign(54, 0); head.b[1] = 1; head.b[18] = 0x03; head.b[19] = 0xE8; head.b[51] = 1;
    hhea.b.assign(36, 0); hhea.b[4] = 0x03; hhea.b[5] = 0xE8; hhea.b[6] = 0xFF; hhea.b[7] = 0x38; hhea.b[35] = 2;
    maxp.u32(0x00005000u); maxp.u16(2);
    for (int i = 0; i < 2; ++i) { hmtx.u16(500); hmtx.s16(0); }
    cmap.u16(0); cmap.u16(1); cmap.u16(3); cmap.u16(10); cmap.u32(12);
    cmap.u16(12); cmap.u16(0); cmap.u32(28); cmap.u32(0); cmap.u32(1); cmap.u32('I'); cmap.u32('I'); cmap.u32(1);
    fvar.u16(1); fvar.u16(0); fvar.u16(16); fvar.u16(2); fvar.u16(1); fvar.u16(20); fvar.u16(0); fvar.u16(0);
    fvar.tag("wght"); fvar.f16_16(400.0f); fvar.f16_16(400.0f); fvar.f16_16(700.0f); fvar.u16(0); fvar.u16(256);
    Writer deltas;  // runs of 64 zero deltas: x of every point and phantom point, then y
    for (int axis = 0; axis < 2; ++axis) for (std::uint32_t left = kPoints + 4u; left > 0;) { const std::uint32_t run = std::min<std::uint32_t>(left, 64); deltas.u8(static_cast<std::uint8_t>(0x80u | (run - 1))); left -= run; }
    Writer entry;
    entry.u16(kTuples); entry.u16(static_cast<std::uint16_t>(4u + 4u * kTuples));
    for (std::uint32_t t = 0; t < kTuples; ++t) { entry.u16(static_cast<std::uint16_t>(deltas.b.size())); entry.u16(0); }
    for (std::uint32_t t = 0; t < kTuples; ++t) entry.bytes(deltas.b);
    entry.pad4();
    gvar.u16(1); gvar.u16(0); gvar.u16(1); gvar.u16(1); gvar.u32(32); gvar.u16(2); gvar.u16(1); gvar.u32(34);
    gvar.u32(0); gvar.u32(0); gvar.u32(static_cast<std::uint32_t>(entry.b.size()));
    gvar.f2_14(1.0f);
    gvar.bytes(entry.b);

    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(assemble_sfnt({{"cmap", cmap.b}, {"fvar", fvar.b}, {"glyf", glyf.b}, {"gvar", gvar.b}, {"head", head.b}, {"hhea", hhea.b}, {"hmtx", hmtx.b}, {"loca", loca.b}, {"maxp", maxp.b}}), error));
    a::GlyphOutline outline;
    JAGE_CHECK(font.is_variable() && font.outline(1, outline) && outline.contours.size() == 1 && outline.contours[0].size() == kPoints);
    const a::VariationCoord bold[] = {{a::kAxisWeight, 700.0f}};
    const std::shared_ptr<const a::Font> instance = font.instantiate(bold);
    std::size_t work = 0;
    const bool drawn = a::detail::font_outline_work(*instance, 1, outline, work);
    std::printf("    %u tuples over %u points: %s, work %zu\n", static_cast<unsigned>(kTuples), static_cast<unsigned>(kPoints), drawn ? "drawn" : "refused", work);
    JAGE_CHECK(instance->has_variation() && !drawn && outline.contours.empty() && work > (std::size_t{1} << 22) && work < std::size_t{5} << 20);
    JAGE_CHECK(instance->advance(1) == 500.0f);
}

// 16,384 regions of 43,691 axes are 2^32 + 32,768 bytes: the table is refused although it holds what remains of that in 32 bits.
JAGE_TEST(variation, a_region_list_whose_bytes_wrap_a_32_bit_size_moves_no_advance) {
    auto tables = one_axis_tables({build_simple_glyph({{{100, 0, true}, {100, 700, true}, {200, 700, true}, {200, 0, true}}})}, "Wrap");
    constexpr std::uint32_t kRegionBytes = 32768;
    Writer store, hvar;
    store.u16(1); store.u32(12); store.u16(1); store.u32(12u + 4u + kRegionBytes);
    store.u16(43691); store.u16(16384);
    for (std::uint32_t i = 0; i < kRegionBytes / 2; ++i) store.u16(0);
    store.u16(1); store.u16(0); store.u16(1); store.u16(0); store.s8(100);
    hvar.u16(1); hvar.u16(0); hvar.u32(20); hvar.u32(20u + static_cast<std::uint32_t>(store.b.size())); hvar.u32(0); hvar.u32(0);
    hvar.bytes(store.b);
    hvar.u8(0); hvar.u8(0); hvar.u16(1); hvar.u8(0);  // every glyph reads row 0
    tables["HVAR"] = hvar.b;
    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(assemble_sfnt(tables), error));
    const a::VariationCoord bold[] = {{a::kAxisWeight, 700.0f}};
    const std::shared_ptr<const a::Font> instance = font.instantiate(bold);
    JAGE_CHECK(instance->has_variation() && instance->advance(1) == 500.0f);
}

// Each glyph costs two rows of 65,536 region axes, its HVAR advance and its GPOS value: a short text is varied, a long one takes the default instance's values.
JAGE_TEST(variation, a_text_whose_variation_asks_for_more_than_the_shaping_limit_takes_the_default_instance) {
    auto tables = one_axis_tables({build_simple_glyph({{{100, 0, true}, {100, 700, true}, {200, 700, true}, {200, 0, true}}})}, "Heavy");
    const std::vector<std::uint8_t> store = widest_variation_store();
    Writer hvar, gdef, gpos;
    hvar.u16(1); hvar.u16(0); hvar.u32(20); hvar.u32(20u + static_cast<std::uint32_t>(store.size())); hvar.u32(0); hvar.u32(0);
    hvar.bytes(store);
    hvar.u8(0); hvar.u8(0); hvar.u16(1); hvar.u8(0);  // every glyph reads row 0
    gdef.u16(1); gdef.u16(3); for (int i = 0; i < 5; ++i) gdef.u16(0);
    gdef.u32(18);
    gdef.bytes(store);
    gpos.u16(1); gpos.u16(0); gpos.u16(10); gpos.u16(30); gpos.u16(44);
    gpos.u16(1); gpos.tag("DFLT"); gpos.u16(8); gpos.u16(4); gpos.u16(0); gpos.u16(0); gpos.u16(0xFFFF); gpos.u16(1); gpos.u16(0);
    gpos.u16(1); gpos.tag("kern"); gpos.u16(8); gpos.u16(0); gpos.u16(1); gpos.u16(0);
    gpos.u16(1); gpos.u16(4); gpos.u16(1); gpos.u16(0); gpos.u16(1); gpos.u16(8);
    gpos.u16(1); gpos.u16(10); gpos.u16(0x0044u); gpos.s16(10); gpos.u16(16);  // advance + 10 and its variation
    gpos.u16(1); gpos.u16(1); gpos.u16(1);
    gpos.u16(0); gpos.u16(0); gpos.u16(0x8000u);
    tables["HVAR"] = hvar.b; tables["GDEF"] = gdef.b; tables["GPOS"] = gpos.b;

    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(assemble_sfnt(tables), error));
    const a::VariationCoord bold[] = {{a::kAxisWeight, 700.0f}};
    const std::shared_ptr<const a::Font> instance = font.instantiate(bold);
    JAGE_CHECK(instance->has_variation() && instance->advance(1) == 756.0f);

    Warnings seen;
    seen.prev = jage::core::diagnostic_sink(&seen.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* w = static_cast<Warnings*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") w->messages.emplace_back(d.message);
        if (w->prev != nullptr) w->prev(d, w->prev_user);
    }, &seen);
    a::ShapeScratch scratch;
    std::vector<a::ShapedGlyph> glyphs;
    const auto shaped = [&](const a::Font& f, std::size_t length, float advance) {
        const std::u32string text(length, U'A');
        std::size_t work = 0;
        JAGE_CHECK(a::detail::font_shape_work(f, text, a::ShapeOptions{}, glyphs, scratch, work) && glyphs.size() == length);
        bool same = true;
        for (std::size_t i = 0; i < glyphs.size(); ++i) same = same && glyphs[i].glyph == 1 && glyphs[i].cluster == i && glyphs[i].x_advance == advance;
        std::printf("    %zu characters: advance %.0f, variation work %zu\n", length, static_cast<double>(glyphs[0].x_advance), work);
        JAGE_CHECK(same);
        return work;
    };
    JAGE_CHECK(shaped(*instance, 20, 756.0f + 10.0f + 256.0f) == 20u * 2u * 65536u && seen.messages.empty());
    // 100 characters ask for 13,107,200; the limit is 4,194,304 and 8,192 for each character.
    JAGE_CHECK(shaped(*instance, 100, 510.0f) == 4194304u + 100u * 8192u);
    JAGE_CHECK(seen.messages.size() == 1 && seen.messages[0].find("'Heavy'") != std::string::npos);
    JAGE_CHECK(shaped(*instance, 100, 510.0f) > 0 && shaped(font, 100, 510.0f) == 0 && seen.messages.size() == 1);
    jage::core::set_diagnostic_sink(seen.prev, seen.prev_user);
}

// The origin of a drawn glyph is its own varied left phantom point: a component keeps its varied place in the composite, unless USE_MY_METRICS makes its phantom points the composite's.
JAGE_TEST(variation, only_the_drawn_glyphs_own_left_phantom_point_moves_its_outline) {
    const auto composite = [](std::uint16_t component, std::int16_t dx, std::uint16_t flags) {
        Writer w;
        w.s16(-1); w.s16(0); w.s16(0); w.s16(0); w.s16(0);
        w.u16(static_cast<std::uint16_t>(0x0003u | flags)); w.u16(component); w.s16(dx); w.s16(0);
        w.pad4();
        return w.b;
    };
    // 'A' a stem, 'B' the stem at 300, 'C' that 'B', 'D' the stem at 300 whose metrics are the glyph's
    auto tables = one_axis_tables({build_simple_glyph({{{100, 0, true}, {100, 700, true}, {200, 700, true}, {200, 0, true}}}), composite(1, 300, 0), composite(2, 0, 0), composite(1, 300, 0x0200u)}, "Origins");
    const auto entry = [](const std::vector<std::int16_t>& dx) {
        Writer d;
        write_packed_deltas_i16(d, dx);
        write_packed_deltas_i16(d, std::vector<std::int16_t>(dx.size(), 0));
        Writer w;
        w.u16(1); w.u16(8); w.u16(static_cast<std::uint16_t>(d.b.size())); w.u16(0);
        w.bytes(d.b);
        w.pad4();
        return w.b;
    };
    // the stem and its origin move 30 to the right, the origin of 'B' 10
    const std::vector<std::vector<std::uint8_t>> entries = {{}, entry({30, 30, 30, 30, 30, 0, 0, 0}), entry({0, 10, 0, 0, 0}), {}, {}};
    Writer gvar, data;
    gvar.u16(1); gvar.u16(0); gvar.u16(1); gvar.u16(1); gvar.u32(44); gvar.u16(5); gvar.u16(1); gvar.u32(46);
    for (const auto& e : entries) { gvar.u32(static_cast<std::uint32_t>(data.b.size())); data.bytes(e); }
    gvar.u32(static_cast<std::uint32_t>(data.b.size()));
    gvar.f2_14(1.0f);
    gvar.bytes(data.b);
    tables["gvar"] = gvar.b;

    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(assemble_sfnt(tables), error));
    const a::VariationCoord bold[] = {{a::kAxisWeight, 700.0f}};
    const std::shared_ptr<const a::Font> instance = font.instantiate(bold);
    const auto left = [](const a::Font& f, std::uint16_t glyph) {
        a::GlyphOutline o;
        JAGE_CHECK(f.outline(glyph, o) && o.contours.size() == 1 && o.contours[0].size() == 4 && o.contours[0][2].x - o.contours[0][0].x == 100.0f);
        return o.contours[0][0].x;
    };
    std::printf("    left edges: %.0f, %.0f, %.0f, %.0f\n", static_cast<double>(left(*instance, 1)), static_cast<double>(left(*instance, 2)), static_cast<double>(left(*instance, 3)), static_cast<double>(left(*instance, 4)));
    JAGE_CHECK(left(font, 1) == 100.0f && left(font, 2) == 400.0f && left(font, 3) == 400.0f && left(font, 4) == 400.0f);
    JAGE_CHECK(left(*instance, 1) == 100.0f);
    JAGE_CHECK(left(*instance, 2) == 420.0f);
    JAGE_CHECK(left(*instance, 3) == 430.0f);
    JAGE_CHECK(left(*instance, 4) == 400.0f);
    // the advance and the left side bearing come from the same phantom points: 'D' has those of the stem, 'C' keeps its own
    JAGE_CHECK(instance->advance(1) == 470.0f && instance->advance(2) == 490.0f && instance->advance(3) == 500.0f && instance->advance(4) == 470.0f);
    JAGE_CHECK(instance->metrics(4).advance == 470.0f && instance->metrics(4).lsb == -30.0f && font.metrics(4).advance == 500.0f && font.metrics(4).lsb == 0.0f);
}

JAGE_TEST(variation, weight_700_variable_instance_matches_static_bold_twin_stem_within_2_percent) {
    const std::vector<std::uint8_t> var_bytes = build_fixture_font(true, true, false);
    const std::vector<std::uint8_t> static_bold_bytes = build_fixture_font(false, false, true);
    a::Font var_base, static_bold;
    std::string error;
    JAGE_CHECK(var_base.load(var_bytes, error) && static_bold.load(static_bold_bytes, error));
    const a::VariationCoord bold_coords[] = {{a::kAxisWeight, 700.0f}};
    const std::shared_ptr<const a::Font> var_bold = var_base.instantiate(bold_coords);

    for (const char ch : {'I', 'H'}) {
        const std::uint16_t gid = var_base.glyph_index(static_cast<std::uint32_t>(ch));
        a::GlyphBitmap bmp_reg, bmp_var, bmp_twin;
        JAGE_CHECK(a::render_sdf(var_base, gid, 64.0f, 6.0f, bmp_reg));
        JAGE_CHECK(a::render_sdf(*var_bold, gid, 64.0f, 6.0f, bmp_var));
        JAGE_CHECK(a::render_sdf(static_bold, gid, 64.0f, 6.0f, bmp_twin));
        const std::uint32_t row = bmp_var.height / 4;  // upper stem clear of H crossbar
        const float w_reg = measure_first_stem_width(bmp_reg, bmp_reg.height / 4);
        const float w_var = measure_first_stem_width(bmp_var, row);
        const float w_twin = measure_first_stem_width(bmp_twin, bmp_twin.height / 4);
        const float diff_pct = w_twin > 0.0f ? std::fabs(w_var - w_twin) / w_twin * 100.0f : 100.0f;
        std::printf("    '%c' stem @64px: reg=%.3f px, var(wght=700)=%.3f px, static_bold=%.3f px (diff=%.3f%%)\n",
                    ch, static_cast<double>(w_reg), static_cast<double>(w_var), static_cast<double>(w_twin), static_cast<double>(diff_pct));
        JAGE_CHECK(w_var > w_reg * 1.5f);
        JAGE_CHECK(w_twin > 0.0f && diff_pct <= 2.0f);
    }
}

#if defined(__APPLE__) && !TARGET_OS_IPHONE
JAGE_TEST(variation, apple_sf_advances_at_13_18_and_28_pt_match_coretext_within_half_percent) {
    p::SystemFont sys;
    JAGE_CHECK(p::system_ui_font(sys) && sys.optical_size && sys.apply_tracking);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(sys.regular, bytes));
    a::Font sf;
    std::string error;
    JAGE_CHECK(sf.load(bytes, error));
    JAGE_CHECK(sf.is_variable() && sf.find_axis(a::kAxisOpticalSize) != nullptr && sf.has_tracking());

    const char* const samples[] = {
        "The quick brown fox jumps over 13 lazy dogs.",
        "Packaging 18 pt Info text with AV, To, and over.",
    };
    const float sizes[] = {13.0f, 18.0f, 28.0f};
    for (const char* sample : samples) {
        std::vector<char32_t> cps;
        for (const char* q = sample; *q != '\0'; ++q) cps.push_back(static_cast<char32_t>(static_cast<unsigned char>(*q)));
        CFStringRef cf_str = CFStringCreateWithCString(nullptr, sample, kCFStringEncodingUTF8);
        JAGE_CHECK(cf_str != nullptr);
        for (const float pt : sizes) {
            CTFontRef ct_font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, static_cast<CGFloat>(pt), nullptr);
            const void* keys[] = {kCTFontAttributeName};
            const void* vals[] = {ct_font};
            CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFAttributedStringRef as = CFAttributedStringCreate(nullptr, cf_str, attrs);
            CTLineRef line = CTLineCreateWithAttributedString(as);
            const double ct_width = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
            CFRelease(line); CFRelease(as); CFRelease(attrs); CFRelease(ct_font);

            const a::VariationCoord opsz[] = {{a::kAxisOpticalSize, pt}};
            const std::shared_ptr<const a::Font> inst = sf.instantiate(opsz);
            a::ShapeOptions opts;
            opts.script = "Latn";
            std::vector<a::ShapedGlyph> shaped;
            JAGE_CHECK(inst->shape(cps, opts, shaped));
            const float track_fu = inst->tracking(pt);
            const float scale = pt / static_cast<float>(inst->units_per_em());
            double eng_width = 0.0;
            for (const a::ShapedGlyph& g : shaped) eng_width += static_cast<double>((g.x_advance + (g.x_advance != 0.0f ? track_fu : 0.0f)) * scale);

            // Also verify unvaried default instance without tracking drifts materially on small text
            std::vector<a::ShapedGlyph> raw_shaped;
            JAGE_CHECK(sf.shape(cps, opts, raw_shaped));
            double raw_width = 0.0;
            for (const a::ShapedGlyph& g : raw_shaped) raw_width += static_cast<double>(g.x_advance * scale);

            const double err_pct = std::fabs(eng_width - ct_width) / ct_width * 100.0;
            const double raw_err_pct = std::fabs(raw_width - ct_width) / ct_width * 100.0;
            std::printf("    SF @%.0f pt (\"%.18s...\"): engine=%.4f px, CoreText=%.4f px (diff=%.4f%%; unvaried=%.4f%%)\n",
                        static_cast<double>(pt), sample, eng_width, ct_width, err_pct, raw_err_pct);
            JAGE_CHECK(err_pct <= 0.5);
            if (pt <= 18.0f) JAGE_CHECK(raw_err_pct > 1.0);
        }
        CFRelease(cf_str);
    }
}
#endif
