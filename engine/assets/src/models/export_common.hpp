#pragma once
#include <string>
#include <vector>

#include "jage/assets/model.hpp"

namespace jage::assets::detail {

// A model checked for export plus its node tree, which both writers read.
struct ExportPlan {
    std::vector<int> parent;                 // effective parent of each node, -1 for a root
    std::vector<std::vector<int>> children;  // the node's own list first, then the nodes that name it as parent
    std::vector<int> roots;                  // Model::roots when it names root nodes, else every node without a parent
};

// False with the reason when an index, a triangle list or a position cannot be written, or the hierarchy has a cycle.
[[nodiscard]] bool plan_export(const Model& m, ExportPlan& plan, std::string& error);

// The double whose shortest decimal text reads back as the same float (JSON numbers stay short and exact).
[[nodiscard]] double short_float(float f);

// A primitive's attribute is usable when it has one entry per vertex.
[[nodiscard]] inline bool has_per_vertex(std::size_t count, std::size_t vertices) noexcept { return count != 0 && count == vertices; }

// Triangles of the primitive, 0 when it has no positions or no complete triangle.
[[nodiscard]] inline std::size_t triangle_count(const MeshPrimitive& p) noexcept { return p.positions.empty() ? 0 : p.indices.size() / 3; }

}  // namespace jage::assets::detail
