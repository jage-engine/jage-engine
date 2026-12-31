// A sprite atlas document (.spriteatlas.json): parse_sprite_atlas on any text; a document it reads keeps its bounds and writes back the same.
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/sprite_atlas.hpp"

namespace {

namespace a = jage::assets;

int run(std::span<const std::uint8_t> input) {
    a::SpriteAtlasDocument doc;
    std::string error;
    if (!a::parse_sprite_atlas(jage::fuzz::text_of(input), doc, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    JAGE_FUZZ_REQUIRE(doc.max_page_size >= 256 && doc.max_page_size <= 8192 && (doc.max_page_size & (doc.max_page_size - 1)) == 0);
    JAGE_FUZZ_REQUIRE(doc.padding <= 16 && doc.extrude * 2 <= doc.padding && doc.mip_levels >= 1 && doc.mip_levels <= 8);
    for (const auto& [profile, shift] : doc.scale_shift) JAGE_FUZZ_REQUIRE(shift <= 3 && (profile == "desktop" || profile == "low" || profile == "mobile" || profile == "mobile-astc" || profile == "mobile-etc2"));
    const std::string text = a::sprite_atlas_json(doc);
    a::SpriteAtlasDocument again;
    JAGE_FUZZ_REQUIRE(a::parse_sprite_atlas(text, again, error) && a::sprite_atlas_json(again) == text);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(R"({"include": ["sprites/hero", "sprites/props/crate.png"], "exclude": [], "max_page_size": 2048, "padding": 2, "extrude": 1, "trim": true, "mipmaps": false, "mip_levels": 4, "scale": {"mobile": 0.5}})"),
            jage::fuzz::bytes_of(R"({"include": ["ui"], "filter_mode": "point", "compression": "none", "mipmaps": true, "mip_levels": 3, "scale": {"low": 0.25, "desktop": 1}})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_sprite_atlas_document, run, seeds);
