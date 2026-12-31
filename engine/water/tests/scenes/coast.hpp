#pragma once
#include "jage/water/acceptance.hpp"

namespace jage::water::detail {

// the coast ground's height under a point, bilinear between its samples; NaN at a NaN position, the border beyond it
[[nodiscard]] float ground_height(const CoastGround& g, float x, float z);

}  // namespace jage::water::detail
