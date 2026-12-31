#pragma once
#include <cstdint>
#include <vector>

#include "jage/water/water.hpp"

namespace jage::water::detail {

// each cell's shear (the velocity gradient's magnitude) and vorticity (dvz/dx - dvx/dz), 1/s, from central differences (one-sided at the border)
[[nodiscard]] std::vector<float> flow_shear(const FlowField& f);
// 0 to 1: how much the water of a cell breaks, from its turbulence and its speed over 2 m/s; 0 in a calm stretch whatever its banks do
[[nodiscard]] float water_breaks(const FlowCell& cell);
// that share for a field made from a river's banks: a stone's lee narrows downstream and has no straight sides
[[nodiscard]] std::vector<float> breaking_water(const FlowField& f);
// a field's texture in half floats, the cells on its left and their shear and vorticity on its right; the same bits on every machine
[[nodiscard]] std::vector<std::uint16_t> flow_texels(const FlowField& f);

}  // namespace jage::water::detail
