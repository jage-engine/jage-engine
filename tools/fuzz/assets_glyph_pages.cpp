// A glyph page set (manual 10, "Glyph page sets"): read_glyph_pages on any bytes; a set it reads lies inside its pages and writes back the same.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/glyph_pages.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::GlyphPageSet set;
    std::string error;
    if (!jage::assets::read_glyph_pages(input, set, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    namespace a = jage::assets;
    JAGE_FUZZ_REQUIRE(set.page_size <= a::kGlyphPageMaxSize && set.font_glyphs <= a::kGlyphFontMaxGlyphs);
    std::uint32_t kinds[2] = {0, 0};
    for (const a::GlyphPageData& p : set.pages) {
        // the run-time packer computes in 32 bits from these and writes rows by them
        JAGE_FUZZ_REQUIRE(p.kind == a::GlyphPageKind::Sdf || p.kind == a::GlyphPageKind::Color);
        JAGE_FUZZ_REQUIRE(p.cursor_x <= set.page_size && p.shelf_y + p.shelf_height <= set.page_size);
        JAGE_FUZZ_REQUIRE(p.pixels.size() == std::size_t{p.used_rows()} * set.page_size * p.bytes_per_pixel());
        ++kinds[static_cast<std::size_t>(p.kind)];
    }
    JAGE_FUZZ_REQUIRE(kinds[0] <= a::kGlyphSetMaxSdfPages && kinds[1] <= a::kGlyphSetMaxColorPages);
    std::vector<const a::GlyphPageRecord*> origin(set.pages.size(), nullptr);
    for (const a::GlyphPageRecord& r : set.records) {
        JAGE_FUZZ_REQUIRE(r.glyph != 0 && std::uint32_t{r.glyph} < set.font_glyphs);
        if (r.page == a::kGlyphNoPage) continue;
        JAGE_FUZZ_REQUIRE(std::size_t{r.page} < set.pages.size() && std::uint32_t{r.x} + std::uint32_t{r.width} <= set.page_size && std::uint32_t{r.y} + std::uint32_t{r.height} <= set.pages[r.page].used_rows());
        JAGE_FUZZ_REQUIRE(std::uint32_t{r.width} + 1 <= set.page_size && std::uint32_t{r.height} + 1 <= set.page_size);
        if (r.x == 0 && r.y == 0) origin[r.page] = &r;
    }
    // every page of a kind but its last is full: the next page's origin glyph does not fit it, so a page costs at least its rows' bytes
    std::size_t last[2] = {set.pages.size(), set.pages.size()};
    for (std::size_t j = 0; j < set.pages.size(); ++j) {
        JAGE_FUZZ_REQUIRE(origin[j] != nullptr);
        std::size_t& i = last[static_cast<std::size_t>(set.pages[j].kind)];
        if (i != set.pages.size()) {
            const a::GlyphPageData& p = set.pages[i];
            const std::uint32_t w = origin[j]->width, h = origin[j]->height;
            const std::uint32_t shelf_y = p.cursor_x + w + 1 > set.page_size ? p.shelf_y + p.shelf_height + 1 : p.shelf_y;
            JAGE_FUZZ_REQUIRE(w + 1 > set.page_size || shelf_y + h + 1 > set.page_size);
            JAGE_FUZZ_REQUIRE(std::size_t{p.used_rows()} + h + 1 >= set.page_size);
        }
        i = j;
    }
    const jage::fuzz::Bytes written = jage::assets::write_glyph_pages(set);
    JAGE_FUZZ_REQUIRE(written.size() == input.size() && std::equal(written.begin(), written.end(), input.begin()));
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::GlyphPageSet set;
    set.font_glyphs = 100;
    set.page_size = 16;
    set.records = {{3, 0, 0, 0, 4, 4, 1.0f, 3.0f, 5.0f}, {7, jage::assets::kGlyphNoPage, 0, 0, 0, 0, 0.0f, 0.0f, 4.0f}, {9, 1, 0, 0, 2, 2, 0.0f, 2.0f, 3.0f}};
    jage::assets::GlyphPageData sdf;
    sdf.cursor_x = 5;
    sdf.shelf_height = 4;
    sdf.pixels.assign(4 * 16, 0x80);
    jage::assets::GlyphPageData colour;
    colour.kind = jage::assets::GlyphPageKind::Color;
    colour.cursor_x = 3;
    colour.shelf_height = 2;
    colour.pixels.assign(2 * 16 * 4, 0xFF);
    set.pages = {sdf, colour};
    // two full SDF pages (a 15 x 15 glyph each) and a set of one-row pages the reader refuses
    jage::assets::GlyphPageSet full, rows, wide;
    full.font_glyphs = rows.font_glyphs = wide.font_glyphs = 100;
    full.page_size = rows.page_size = wide.page_size = 16;
    for (std::uint16_t i = 0; i < 3; ++i) {
        jage::assets::GlyphPageData page;
        page.cursor_x = i < 2 ? 16 : 2;
        page.shelf_height = i < 2 ? 15 : 1;
        page.pixels.assign(std::size_t{page.shelf_height} * 16, 0x20);
        const std::uint16_t size = i < 2 ? 15 : 1;
        full.records.push_back({static_cast<std::uint16_t>(i + 1), i, 0, 0, size, size, 0.0f, 0.0f, 1.0f});
        full.pages.push_back(page);
        page.cursor_x = 2;
        page.shelf_height = 1;
        page.pixels.assign(16, 0x20);
        rows.records.push_back({static_cast<std::uint16_t>(i + 1), i, 0, 0, 1, 1, 0.0f, 0.0f, 1.0f});
        rows.pages.push_back(page);
        page.cursor_x = 16;
        wide.records.push_back({static_cast<std::uint16_t>(i + 1), i, 0, 0, 16, 1, 0.0f, 0.0f, 1.0f});
        wide.pages.push_back(page);
    }
    return {jage::assets::write_glyph_pages(set), jage::assets::write_glyph_pages(full), jage::assets::write_glyph_pages(rows), jage::assets::write_glyph_pages(wide)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_glyph_pages, run, seeds);
