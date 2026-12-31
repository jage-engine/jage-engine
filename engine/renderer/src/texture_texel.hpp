#pragma once
// source: own, manual 15 "Runtime textures"
#include "jage/renderer/runtime_texture.hpp"

namespace jage::renderer {

[[nodiscard]] float half_bits_to_float(std::uint16_t h) noexcept;
[[nodiscard]] schema::Color load_texel(rhi::Format format, const std::uint8_t* p) noexcept;
void store_texel(rhi::Format format, std::uint8_t* p, const schema::Color& c) noexcept;

}  // namespace jage::renderer
