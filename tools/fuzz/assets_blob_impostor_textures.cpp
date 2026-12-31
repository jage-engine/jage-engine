// The GPU encoding of an impostor: deserialize_impostor_textures on any bytes returns the five texture containers or false.
#include "blob_checks.hpp"
#include "fuzz.hpp"
#include "jage/assets/impostor.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::PackedImpostor packed;
    if (jage::assets::deserialize_packed_impostor(input, packed)) {
        for (const jage::assets::TextureBlob* t : {&packed.textures.albedo, &packed.textures.normal, &packed.textures.depth, &packed.textures.surface, &packed.textures.emission}) jage::fuzz::blob_checks::require_texture(*t);
        JAGE_FUZZ_REQUIRE(jage::assets::impostor_textures_complete(packed.textures));
        (void)jage::assets::impostor_texture_bytes(packed.textures);
        return 0;
    }
    jage::assets::ImpostorTextures textures;
    if (!jage::assets::deserialize_impostor_textures(input, textures)) return 0;
    for (const jage::assets::TextureBlob* t : {&textures.albedo, &textures.normal, &textures.depth, &textures.surface, &textures.emission}) jage::fuzz::blob_checks::require_texture(*t);
    JAGE_FUZZ_REQUIRE(jage::assets::impostor_textures_complete(textures));
    (void)jage::assets::impostor_texture_bytes(textures);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::ImpostorTextures textures;
    textures.albedo.width = textures.albedo.height = 2;
    textures.albedo.mips = {{2, 2, jage::fuzz::Bytes(16, 0x7F)}};
    textures.normal = textures.depth = textures.surface = textures.albedo;
    jage::assets::PackedImpostor packed;
    packed.header.settings.frames = 2;
    packed.header.settings.frame_size = 16;
    packed.header.frame_width = packed.header.frame_height = 16;
    packed.header.atlas_width = packed.header.atlas_height = packed.header.atlas_size = 32;
    packed.header.radius = 1.0f;
    packed.textures = textures;
    return {jage::assets::serialize_impostor_textures(textures), jage::assets::serialize_packed_impostor(packed)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_impostor_textures, run, seeds);
