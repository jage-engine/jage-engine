// The sprite atlas derivation "JAGESPA1": deserialize_sprite_atlas on any bytes; an atlas it reads has its entries in order and inside
// their layers, layers of the header's size and levels, and what it writes reads back to the same bytes.
#include <cstdint>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/sprite_atlas.hpp"

namespace {

namespace a = jage::assets;

int run(std::span<const std::uint8_t> input) {
    a::SpriteAtlasBlob blob;
    if (!a::deserialize_sprite_atlas(input, blob)) return 0;
    JAGE_FUZZ_REQUIRE(blob.layer_count >= 1 && blob.layer_count <= a::kMaxSpriteAtlasLayers && blob.layers.size() == blob.layer_count);
    for (std::size_t i = 0; i < blob.entries.size(); ++i) {
        const a::SpriteAtlasEntry& e = blob.entries[i];
        JAGE_FUZZ_REQUIRE(i == 0 || blob.entries[i - 1].sprite.value < e.sprite.value);
        JAGE_FUZZ_REQUIRE(e.layer < blob.layer_count && std::uint64_t{e.x} + e.width <= blob.layer_size && std::uint64_t{e.y} + e.height <= blob.layer_size);
    }
    for (const a::TextureBlob& t : blob.layers) {
        JAGE_FUZZ_REQUIRE(t.width == blob.layer_size && t.height == blob.layer_size && t.mips.size() == blob.mip_levels);
        for (const a::TextureMip& m : t.mips) JAGE_FUZZ_REQUIRE(a::texture_mip_valid(t.format, m.width, m.height, m.bytes.size()));
    }
    const std::vector<std::uint8_t> written = a::serialize_sprite_atlas(blob);
    a::SpriteAtlasBlob again;
    JAGE_FUZZ_REQUIRE(a::deserialize_sprite_atlas(written, again) && a::serialize_sprite_atlas(again) == written && again.entries.size() == blob.entries.size());
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    a::Image img;
    img.width = 6; img.height = 5; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(6 * 5 * 4, 0);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = static_cast<std::uint8_t>(i); img.pixels[i + 3] = i % 8 == 0 ? 0 : 255; }
    a::Image linear = img;
    linear.srgb = false;
    std::vector<jage::fuzz::Bytes> out;
    // uncompressed with mips, BC7 with a border, linear BC7 at high quality
    const char* documents[] = {R"({"include": ["x"], "compression": "none", "mipmaps": true, "mip_levels": 2})", R"({"include": ["x"], "filter_mode": "bilinear"})", R"({"include": ["x"], "compression": "high"})"};
    for (std::size_t d = 0; d < 3; ++d) {
        a::SpriteAtlasInput in;
        std::string error;
        (void)a::parse_sprite_atlas(documents[d], in.doc, error);
        for (std::uint64_t id = 1; id <= 3; ++id) {
            a::SpriteAtlasMember m;
            m.sprite = a::AssetId{id};
            m.texture = a::AssetId{7};
            m.def.rect = a::SpriteRect{0, 0, 6, 5};
            if (d == 1 && id == 2) m.def.border[0] = 2;
            m.image = d == 2 ? &linear : &img;
            m.label = "seed";
            in.members.push_back(m);
        }
        a::SpriteAtlasBlob blob;
        if (a::pack_sprite_atlas(in, "desktop", blob, error)) out.push_back(a::serialize_sprite_atlas(blob));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_sprite_atlas, run, seeds);
