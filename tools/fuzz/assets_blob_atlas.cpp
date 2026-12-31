// The font atlas derivation: deserialize_atlas on any bytes returns the glyph bitmaps, metrics and kerning or false.
#include "fuzz.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::FontAtlas atlas;
    if (!jage::assets::deserialize_atlas(input, atlas)) return 0;
    // the pixels are the atlas the sides declare, and what the reader accepted writes out and reads back the same
    JAGE_FUZZ_REQUIRE(atlas.width <= jage::assets::kMaxImageSide && atlas.height <= jage::assets::kMaxImageSide && atlas.pixels.size() == std::size_t{atlas.width} * atlas.height);
    const jage::fuzz::Bytes written = jage::assets::serialize_atlas(atlas);
    jage::assets::FontAtlas again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_atlas(written, again) && jage::assets::serialize_atlas(again) == written);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::FontAtlas atlas;
    atlas.width = atlas.height = 8;
    atlas.pixel_size = 48;
    atlas.radius = 6;
    atlas.ascender = 40;
    atlas.descender = -10;
    atlas.pixels.assign(64, 0x80);
    atlas.glyphs = {{0x41, 1, 0, 0, 4, 4, 1.0f, 3.0f, 5.0f}, {0x56, 2, 4, 0, 4, 4, 1.0f, 3.0f, 5.0f}};
    atlas.kerning = {{jage::assets::kerning_key(0x41, 0x56), -1.5f}};
    return {jage::assets::serialize_atlas(atlas)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_atlas, run, seeds);
