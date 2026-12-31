// The local lights in the fog (manual 15, "Lights in the fog"): a froxel volume of the light the lamps scatter towards the camera.
#pragma once

#include <cstdint>

namespace jage::rhi { class Device; }

namespace jage::renderer {

// The volume's froxels across, down and along the view ray, in an atlas of kFogLightsTiles slices a row; no slices: no volume.
struct FogLightsGrid {
    std::uint32_t width = 0, height = 0, slices = 0;
    [[nodiscard]] std::uint32_t froxels() const noexcept { return width * height * slices; }
};
inline constexpr std::uint32_t kFogLightsTiles = 8;
// The slices' near and far end along a view ray in metres.
inline constexpr float kFogLightsNear = 0.5f, kFogLightsFar = 128.0f;
// The grid of a tier: 0 none, 1 medium, 2 high.
[[nodiscard]] FogLightsGrid fog_lights_grid(std::uint32_t tier) noexcept;
// The lamps that light one froxel at most; further ones in the cluster's order add nothing.
[[nodiscard]] std::uint32_t fog_lights_limit(std::uint32_t tier) noexcept;
// A device that writes the volume: compute and storage textures with bindless reads; others keep the fog without the lamps.
[[nodiscard]] bool fog_lights_capable(const rhi::Device& device) noexcept;

}  // namespace jage::renderer
