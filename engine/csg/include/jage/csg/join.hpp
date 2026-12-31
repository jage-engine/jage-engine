#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Closed shells joined into one surface, without a scene or an entity (manual 34, "Joined shells").
namespace jage::csg {

struct Shell {
    std::uint32_t stride = 3;              // numbers of a vertex: x, y, z, then what the join blends along every new edge
    std::vector<double> values;
    std::vector<std::uint32_t> triangles;  // counter-clockwise from outside, closed once `same` is followed
    std::vector<std::uint32_t> marks;      // one for each triangle, which its pieces keep
    std::vector<std::uint32_t> same_from, same_to;  // vertices at one place that differ in their other numbers
};

// One closed surface round all shells; what they enclose between each other goes.
[[nodiscard]] bool join(std::span<const Shell> shells, Shell& out, std::string& error);

}  // namespace jage::csg

JAGE_FP_STRICT_END
