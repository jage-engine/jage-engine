#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "neighbours.hpp"

namespace jage::water::detail {

inline constexpr std::uint32_t kRippleMapSize = 256;  // texels a side: water_surface.slang's kRippleMapSize

// The distance from a lake's own ripples to the rivers with other ripples whose ribbons reach inside its box, R16Float: in 1.5 bands,
// below 0 on a ribbon; `range` the part of the box it covers in x and in z, packed as the sides' stretches (manual 37, "A body's own ripples")
struct RippleMap {
    std::vector<std::uint16_t> texels;
    Vec2 range{0, 0};
};
enum class RippleMapState : std::uint8_t { None, Same, Made };  // no such river; what `shape` was made from; a new map in `out`

// `edge` is the lake's band in its box's units; `shape` the key of what the last answer came from: the ribbons in the box's plane and the
// parts of them seen at the lake's surface
[[nodiscard]] RippleMapState ripple_map(ecs::World& world, std::span<const Neighbours::Body> bodies, const Neighbours::Body& lake, float edge, std::uint64_t& shape, RippleMap& out);

}  // namespace jage::water::detail
