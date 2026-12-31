#pragma once
// The shore surf's foam texture (manual 37, "Shore surf"): the lace, the bubbles and the ripples the swash and the band draw with.
#include <vector>

#include "jage/assets/image.hpp"

namespace jage::water::detail {

// A tile of 512 texels a side with its mip chain, linear RGBA8: r the lace (cell borders, every value as frequent as any other),
// g the bubbles (likewise), b and a the ripple field's slope along u and v around 0.5
[[nodiscard]] std::vector<assets::Image> shore_foam_mips();

}  // namespace jage::water::detail
