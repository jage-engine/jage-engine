#pragma once
#include <cstdint>
#include <span>

#include "jage/assets/image.hpp"

namespace jage::assets {

// Each reads the header its decoder validates first, with the same checks, and returns what the decoder would size its pixels by.
[[nodiscard]] bool png_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool jpeg_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool exr_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool hdr_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool tiff_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool bmp_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
[[nodiscard]] bool tga_header(std::span<const std::uint8_t> bytes, ImageHeader& out);

}  // namespace jage::assets
