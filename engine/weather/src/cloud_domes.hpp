#pragma once
#include <cstdint>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/weather/clouds.hpp"

JAGE_FP_STRICT_BEGIN

// The clouds as domes over the plan, for the weather map and for the clouds that stand at summits (manual 38, "The field of clouds").
namespace jage::weather::detail {

using Dome = CloudDome;

[[nodiscard]] std::uint32_t mix32(std::uint32_t x);
[[nodiscard]] float unit(std::uint32_t h);
// the domes that can be the nearest somewhere in the square at (x, z) from the box's corner, or blend with that one
void domes_of(const std::vector<Dome>& all, float x, float z, float side, std::vector<Dome>& out);
// the nearest dome at a point from the box's corner, no further than a reach of `far`
void field_at(const std::vector<Dome>& domes, float x, float z, float far, WeatherMapTexel& t);

}  // namespace jage::weather::detail

JAGE_FP_STRICT_END
