#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace jage::assets {

// One PIZ block to its scanlines: `words` holds each channel's 16-bit words per pixel (1 half, 2 float or uint).
[[nodiscard]] bool piz_decode(std::span<const std::uint8_t> block, std::span<const std::uint8_t> words, std::uint32_t width, std::uint32_t lines, std::vector<std::uint8_t>& out, std::string& error);

}  // namespace jage::assets
