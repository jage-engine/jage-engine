#pragma once
#include <string>
#include <utility>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/image.hpp"

// Small sfnt fonts as seeds, the ones engine/assets/tests/test_fonts.cpp builds: four glyphs, cmap format 12, and COLR, sbix or CBDT.
namespace jage::fuzz::font_seeds {

inline void put16(Bytes& b, unsigned v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
inline void put32(Bytes& b, std::uint32_t v) { put16(b, v >> 16); put16(b, v & 0xFFFF); }

inline Bytes square_glyph(int x0, int y0, int x1, int y1) {
    Bytes g;
    put16(g, 1); put16(g, static_cast<unsigned>(x0)); put16(g, static_cast<unsigned>(y0)); put16(g, static_cast<unsigned>(x1)); put16(g, static_cast<unsigned>(y1));
    put16(g, 3); put16(g, 0);
    for (int i = 0; i < 4; ++i) g.push_back(1);
    const int xs[4] = {x0, x1, x1, x0}, ys[4] = {y0, y0, y1, y1};
    int px = 0, py = 0;
    for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((xs[i] - px) & 0xFFFF)); px = xs[i]; }
    for (int i = 0; i < 4; ++i) { put16(g, static_cast<unsigned>((ys[i] - py) & 0xFFFF)); py = ys[i]; }
    return g;
}

inline Bytes build_font(const std::vector<std::pair<std::string, Bytes>>& extra) {
    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf;
    head[1] = 1;
    head[18] = 0x03; head[19] = 0xE8;
    head[51] = 1;
    hhea[4] = 0x03; hhea[5] = 0xE8; hhea[6] = 0xFF; hhea[7] = 0x38;
    hhea[35] = 4;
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

inline Bytes solid_png(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    assets::Image img;
    img.width = img.height = 4;
    img.pixels.assign(4 * 4 * 4, 0);
    for (std::size_t i = 0; i < 16; ++i) { img.pixels[i * 4] = r; img.pixels[i * 4 + 1] = g; img.pixels[i * 4 + 2] = b; img.pixels[i * 4 + 3] = 255; }
    return assets::encode_png(img);
}

// The plain font, then one each with COLR version 0 and CPAL, an sbix strike and CBLC with CBDT.
inline std::vector<Bytes> fonts() {
    std::vector<Bytes> out = {build_font({})};
    Bytes colr, cpal;
    put16(colr, 0); put16(colr, 1); put32(colr, 14); put32(colr, 20); put16(colr, 2);
    put16(colr, 3); put16(colr, 0); put16(colr, 2);
    put16(colr, 1); put16(colr, 0); put16(colr, 2); put16(colr, 1);
    put16(cpal, 0); put16(cpal, 2); put16(cpal, 1); put16(cpal, 2); put32(cpal, 14); put16(cpal, 0);
    const std::uint8_t palette[8] = {0, 0, 255, 255, 255, 0, 0, 255};
    cpal.insert(cpal.end(), palette, palette + 8);
    out.push_back(build_font({{"COLR", colr}, {"CPAL", cpal}}));
    Bytes sbix;
    const Bytes green = solid_png(0, 255, 0);
    put16(sbix, 1); put16(sbix, 1); put32(sbix, 1); put32(sbix, 12);
    put16(sbix, 20); put16(sbix, 72);
    for (int i = 0; i < 4; ++i) put32(sbix, 24);
    put32(sbix, static_cast<std::uint32_t>(24 + 8 + green.size()));
    put16(sbix, 2); put16(sbix, static_cast<unsigned>(-3) & 0xFFFF); sbix.push_back('p'); sbix.push_back('n'); sbix.push_back('g'); sbix.push_back(' ');
    sbix.insert(sbix.end(), green.begin(), green.end());
    out.push_back(build_font({{"sbix", sbix}}));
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
    out.push_back(build_font({{"CBLC", cblc}, {"CBDT", cbdt}}));
    return out;
}

}  // namespace jage::fuzz::font_seeds
