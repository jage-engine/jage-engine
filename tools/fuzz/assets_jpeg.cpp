// The JPEG (baseline and progressive) reader: assets::decode_jpeg on any bytes returns a picture or an error; read_image_header on the same bytes gives its size and format.
#include <string>

#include "fuzz.hpp"
#include "image_header_check.hpp"
#include "jage/assets/image.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Image image;
    std::string error;
    const bool decoded = jage::assets::decode_jpeg(input, image, error);
    jage::fuzz::require_header_of(input, jage::assets::ImageFormat::Jpeg, decoded, image);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_jpeg, run, nullptr);
