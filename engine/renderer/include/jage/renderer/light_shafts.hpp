#pragma once
#include <cstdint>

namespace jage::rhi {
class Device;
}

// The light shafts' froxel volume (manual 38, "Light shafts"): the in-scatter the sun's shadows take from the Weather's fog.
namespace jage::renderer {

// The froxels across, down and along the view rays and the atlas' tiles across; slices 0: no volume.
struct LightShaftsGrid {
    std::uint32_t width = 0, height = 0, slices = 0, tiles = 0;
    [[nodiscard]] std::uint32_t rows() const noexcept { return tiles == 0 ? 0u : (slices + tiles - 1) / tiles; }
    [[nodiscard]] std::uint32_t froxels() const noexcept { return width * height * slices; }
};
// The grid of a FrameOverride::fog_shafts tier: 0 none, 1 the medium grid, 2 the high one.
[[nodiscard]] LightShaftsGrid light_shafts_grid(std::uint32_t tier) noexcept;
// A device that writes the volume: compute and storage textures with bindless reads; others keep the fog without shafts.
[[nodiscard]] bool light_shafts_capable(const rhi::Device& device) noexcept;
// The shadow lookups a slice takes at the tier.
[[nodiscard]] std::uint32_t light_shafts_taps(std::uint32_t tier) noexcept;
// The slices' near end along a view ray in metres; their far end covers the shadows of the scene and the clouds.
inline constexpr float kLightShaftsNear = 0.5f;
// The same for a camera `over` metres above the clouds' tops: the scene's shafts end over one more shadow distance of height, not at once.
[[nodiscard]] float light_shafts_near(float over, float shadow_distance) noexcept;
inline constexpr std::uint32_t kNoLightShafts = 0xFFFFFFFFu;

// CameraData's light shaft fields (common.slang): fog_shafts (w the mist's volume, FrameOverride::mist_volume), fog_shafts_grid, fog_shafts_volume (zw the lamps in the fog, fog_lights.hpp), fog_sun_share.
struct LightShaftsBlock {
    float range[4] = {0, kLightShaftsNear, 0, 0};
    float grid[4] = {0, 0, 1, 1};
    std::uint32_t volume[4] = {kNoLightShafts, 0, 0, 0};
    float sun_share[4] = {0, 0, 0.8f, 0};
};
static_assert(sizeof(LightShaftsBlock) == 64, "LightShaftsBlock mirrors CameraData's light shaft fields");

}  // namespace jage::renderer
