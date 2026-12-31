// The colour glyph readers: Font::load, then COLR version 0 and 1 with CPAL, sbix and CBLC with CBDT through Font::color_glyph.
#include <algorithm>
#include <string>

#include "font_seeds.hpp"
#include "fuzz.hpp"
#include "jage/assets/font.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Font font;
    std::string error;
    if (!font.load(input, error) || !font.has_color()) return 0;
    const std::uint16_t glyphs = std::min<std::uint16_t>(font.glyph_count(), 16);
    for (std::uint16_t g = 0; g < glyphs; ++g) {
        if (!font.has_color_glyph(g)) continue;
        jage::assets::ColorGlyph glyph;
        (void)font.color_glyph(g, 24, glyph);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return jage::fuzz::font_seeds::fonts(); }

}  // namespace

JAGE_FUZZ_HARNESS(assets_font_color, run, seeds);
