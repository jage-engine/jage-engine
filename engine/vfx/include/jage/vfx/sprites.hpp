#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/assets/image.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/vfx.hpp"

// The built-in sprites (manual chapter 31, "The default look"): what a ParticleRenderer without a material draws with.
namespace jage::vfx {

inline constexpr std::uint32_t kSpriteSize = 64;
[[nodiscard]] std::string_view sprite_name(ParticleSprite sprite) noexcept;
// The sprite as white RGBA8 with its shape in alpha, from arithmetic alone: the same texels on every machine, none on the border.
[[nodiscard]] assets::Image sprite_image(ParticleSprite sprite);
// One key per look: the sprite, the blend, the soft distance in millimetres and the brightness in 256ths.
[[nodiscard]] std::uint64_t sprite_material_key(const ParticleRenderer& rd) noexcept;
// The material of that key: Particles Unlit, transparent, both faces, the fade into the scene behind over the soft distance.
[[nodiscard]] renderer::MaterialAsset sprite_material(std::uint64_t key);
// A VFX graph output's own material (manual 49, "Materials"): Particles Lit or Unlit with the look's blend, brightness, flipbook blend, soft fade,
// smoothness and metallic, quantised as the key counts them; `base` and `normal` texture store keys (an empty base: the Disc sprite, white for an unbound texture).
[[nodiscard]] std::uint64_t graph_output_material_key(const GraphOutputDraw& look, std::string_view base, std::string_view normal, std::string_view positive = {}, std::string_view negative = {}) noexcept;
[[nodiscard]] renderer::MaterialAsset graph_output_material(const GraphOutputDraw& look, std::string_view base, std::string_view normal, std::string_view positive = {}, std::string_view negative = {});
// Loads "jage:particle/<name>" as the sprite's image (the texture loader of sprite_material).
[[nodiscard]] bool load_sprite(const std::string& reference, assets::Image& out);

// The built-in collision decal looks (manual 31, "Collision decals"): RGBA8 from arithmetic alone, the shape in alpha.
[[nodiscard]] std::string_view decal_look_name(ParticleDecalLook look) noexcept;
[[nodiscard]] assets::Image decal_image(ParticleDecalLook look);
// The look's decal material: Scorch a dark burn mark, Wet a dark glossy spot (Affect MAOS, smoothness 0.85).
[[nodiscard]] renderer::MaterialAsset decal_material(ParticleDecalLook look);
// Loads "jage:decal/<name>" (the texture loader of decal_material).
[[nodiscard]] bool load_decal(const std::string& reference, assets::Image& out);

}  // namespace jage::vfx
