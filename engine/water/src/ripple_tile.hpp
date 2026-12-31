#pragma once
// The fine ripples' tile (manual 37): the slopes of two unlike patterns of small waves, made once.
#include <vector>

#include "jage/assets/image.hpp"

namespace jage::water::detail {

// A byte's step in units of the pattern's root mean square slope (a component's), 128 the level: +-4 of them fit; water_surface.slang's kNearStep
inline constexpr float kRippleTileStep = 1.0f / 31.75f;

// 512 texels a side with its mip chain, linear RGBA8: r and g one pattern's slope along u and v, b and a another's. Waves of a
// seventh to a seventieth of the tile, each octave as steep as the next
[[nodiscard]] std::vector<assets::Image> ripple_tile_mips();

}  // namespace jage::water::detail
