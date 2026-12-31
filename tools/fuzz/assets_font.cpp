// The TrueType and CFF readers: Font::load (collections, cmap, kern, GPOS pairs, CFF DICTs and INDEXes), then the metrics and
// outlines of the first glyphs (glyf composites, Type 2 charstrings with subroutines).
#include <algorithm>
#include <string>

#include "font_seeds.hpp"
#include "fuzz.hpp"
#include "jage/assets/font.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Font font;
    std::string error;
    if (!font.load(input, error)) return 0;
    const std::uint16_t glyphs = std::min<std::uint16_t>(font.glyph_count(), 256);
    for (std::uint16_t g = 0; g < glyphs; ++g) {
        (void)font.metrics(g);
        jage::assets::GlyphOutline outline;
        (void)font.outline(g, outline);
        (void)font.kerning(g, static_cast<std::uint16_t>(g + 1));
    }
    for (const std::uint32_t cp : {0x41u, 0x66u, 0x3b1u, 0x4e00u, 0xe000u, 0x1f600u}) (void)font.glyph_index(cp);
    (void)font.coverage();
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return jage::fuzz::font_seeds::fonts(); }

}  // namespace

JAGE_FUZZ_HARNESS(assets_font, run, seeds);
