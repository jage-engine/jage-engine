// The OpenType layout reader: Font::load, then GSUB and GPOS lookups through Font::shape over Latin, Arabic and Thai runs.
#include <string>

#include "font_seeds.hpp"
#include "fuzz.hpp"
#include "jage/assets/font.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Font font;
    std::string error;
    if (!font.load(input, error) || !font.has_layout()) return 0;
    std::vector<jage::assets::ShapedGlyph> out;
    static constexpr char32_t kLatin[] = U"office AV fi ffl T.";
    static constexpr char32_t kArabic[] = {0x627, 0x644, 0x633, 0x644, 0x627, 0x645, 0x20, 0x644, 0x627};
    static constexpr char32_t kThai[] = {0xe01, 0xe33, 0xe48, 0xe19, 0xe49, 0xe33};
    jage::assets::ShapeOptions latin;
    latin.script = "Latn";
    (void)font.shape(std::span<const char32_t>(kLatin, std::size(kLatin) - 1), latin, out);
    jage::assets::ShapeOptions arabic;
    arabic.script = "Arab";
    arabic.right_to_left = true;
    (void)font.shape(kArabic, arabic, out);
    jage::assets::ShapeOptions thai;
    thai.script = "Thai";
    thai.language = "THA ";
    (void)font.shape(kThai, thai, out);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return jage::fuzz::font_seeds::fonts(); }

}  // namespace

JAGE_FUZZ_HARNESS(assets_font_layout, run, seeds);
