// The texture file "JAGETXA1" (2D, 3D and cube texels with their sampler state): deserialize_texture_file on any bytes returns the texels or false with a reason.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/texture_file.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::TextureFile texture;
    std::string error;
    if (!jage::assets::deserialize_texture_file(input, texture, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty() && texture.rgba8.empty() && texture.floats.empty());
        return 0;
    }
    // the reader's promises: a texture the writer takes, with the texels its sides, depth and format need
    JAGE_FUZZ_REQUIRE(jage::assets::texture_file_valid(texture, error));
    if (texture.kind == jage::assets::TextureFile::Kind::Texture2D) {
        const jage::assets::Image img = jage::assets::texture_file_image(texture);
        JAGE_FUZZ_REQUIRE(img.pixels.size() == img.row_bytes() * img.height);
    }
    if (texture.kind == jage::assets::TextureFile::Kind::Cube) JAGE_FUZZ_REQUIRE(jage::assets::texture_file_face(texture, 5).pixels.size() == static_cast<std::size_t>(texture.width) * texture.height * 4);
    // every accepted file is canonical: it writes back to the same bytes
    jage::fuzz::Bytes written;
    JAGE_FUZZ_REQUIRE(jage::assets::serialize_texture_file(texture, written, error) && written == jage::fuzz::Bytes(input.begin(), input.end()));
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::TextureFile flat, volume, cube;
    flat.name = "ramp";
    flat.width = 4; flat.height = 1;
    flat.rgba8.assign(16, 0x80);
    volume.kind = jage::assets::TextureFile::Kind::Texture3D;
    volume.width = volume.height = 2; volume.depth = 2;
    volume.rgba8.assign(32, 0x40);
    cube.kind = jage::assets::TextureFile::Kind::Cube;
    cube.width = cube.height = 1;
    cube.rgba8.assign(24, 0xC0);
    std::vector<jage::fuzz::Bytes> out(3);
    std::string error;
    (void)jage::assets::serialize_texture_file(flat, out[0], error);
    (void)jage::assets::serialize_texture_file(volume, out[1], error);
    (void)jage::assets::serialize_texture_file(cube, out[2], error);
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_texture_file, run, seeds);
