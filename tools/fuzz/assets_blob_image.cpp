// The texture intermediate "JAGEIMG1": deserialize_image on any bytes returns the pixels and the role or false.
#include "fuzz.hpp"
#include "jage/assets/image.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Image image;
    jage::assets::TextureRole role = jage::assets::TextureRole::Color;
    if (!jage::assets::deserialize_image(input, image, role)) return 0;
    // every consumer walks width times height pixels of the declared format
    JAGE_FUZZ_REQUIRE(image.width >= 1 && image.height >= 1 && image.width <= jage::assets::kMaxImageSide && image.height <= jage::assets::kMaxImageSide);
    JAGE_FUZZ_REQUIRE(image.pixels.size() == std::size_t{image.width} * image.height * image.bytes_per_pixel());
    const jage::fuzz::Bytes written = jage::assets::serialize_image(image, role);
    jage::assets::Image again;
    jage::assets::TextureRole again_role = jage::assets::TextureRole::Color;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_image(written, again, again_role) && again_role == role && again.pixels == image.pixels);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    for (const jage::assets::PixelFormat format : {jage::assets::PixelFormat::RGBA8, jage::assets::PixelFormat::RGBA16, jage::assets::PixelFormat::RGBA32F}) {
        jage::assets::Image image;
        image.width = image.height = 3;
        image.format = format;
        image.pixels.assign(static_cast<std::size_t>(3 * 3) * image.bytes_per_pixel(), 0x55);
        out.push_back(jage::assets::serialize_image(image, jage::assets::TextureRole::Normal));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_image, run, seeds);
