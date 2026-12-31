#pragma once
#include <span>

#include "fuzz.hpp"
#include "jage/assets/image.hpp"

namespace jage::fuzz {

// A picture the decoder `format` returns has a header that reads, with its size and pixel format.
inline void require_header_of(std::span<const std::uint8_t> input, jage::assets::ImageFormat format, bool decoded, const jage::assets::Image& image) {
    jage::assets::ImageHeader header;
    const bool read = jage::assets::read_image_header(input, header);
    if (!decoded || jage::assets::image_format(input) != format) return;
    JAGE_FUZZ_REQUIRE(read && header.width == image.width && header.height == image.height && header.format == image.format);
}

}  // namespace jage::fuzz
