// What the glTF and FBX writers share: the consistency check of a model and its node tree.
#include "export_common.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace jage::assets::detail {
namespace {

bool finite3(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

}  // namespace

double short_float(float f) {
    if (!std::isfinite(f) || f == 0.0f) return 0.0;
    char text[32];
    for (int digits = 1; digits <= 9; ++digits) {
        std::snprintf(text, sizeof text, "%.*g", digits, static_cast<double>(f));
        const double d = std::strtod(text, nullptr);
        if (static_cast<float>(d) == f) return d;
    }
    return static_cast<double>(f);
}

bool plan_export(const Model& m, ExportPlan& plan, std::string& error) {
    for (std::size_t mi = 0; mi < m.meshes.size(); ++mi) {
        for (const MeshPrimitive& p : m.meshes[mi].primitives) {
            const std::string where = "mesh " + std::to_string(mi) + " '" + m.meshes[mi].name + "': ";
            if (p.indices.size() % 3 != 0) { error = where + "the index count " + std::to_string(p.indices.size()) + " is not a multiple of 3"; return false; }
            if (p.material >= static_cast<int>(m.materials.size())) { error = where + "material " + std::to_string(p.material) + " does not exist"; return false; }
            for (const Vec3& v : p.positions) if (!finite3(v)) { error = where + "a position is not finite"; return false; }
            for (const std::uint32_t i : p.indices) if (i >= p.positions.size()) { error = where + "index " + std::to_string(i) + " is past the " + std::to_string(p.positions.size()) + " vertices"; return false; }
        }
    }
    const std::size_t n = m.nodes.size();
    const int count = static_cast<int>(n);
    for (std::size_t i = 0; i < n; ++i) {
        const NodeData& nd = m.nodes[i];
        const std::string where = "node " + std::to_string(i) + " '" + nd.name + "': ";
        if (nd.mesh >= static_cast<int>(m.meshes.size())) { error = where + "mesh " + std::to_string(nd.mesh) + " does not exist"; return false; }
        if (nd.parent >= count || nd.parent == static_cast<int>(i)) { error = where + "parent " + std::to_string(nd.parent) + " is not another node"; return false; }
        if (!finite3(nd.translation) || !finite3(nd.scale) || !std::isfinite(nd.rotation.x) || !std::isfinite(nd.rotation.y) || !std::isfinite(nd.rotation.z) || !std::isfinite(nd.rotation.w)) { error = where + "the transform is not finite"; return false; }
        for (const int c : nd.children) if (c < 0 || c >= count || c == static_cast<int>(i)) { error = where + "child " + std::to_string(c) + " is not another node"; return false; }
    }
    plan.parent.assign(n, -1);
    for (std::size_t i = 0; i < n; ++i) for (const int c : m.nodes[i].children) if (plan.parent[static_cast<std::size_t>(c)] < 0) plan.parent[static_cast<std::size_t>(c)] = static_cast<int>(i);
    for (std::size_t i = 0; i < n; ++i) if (m.nodes[i].parent >= 0) plan.parent[i] = m.nodes[i].parent;
    for (std::size_t i = 0; i < n; ++i) {
        int at = static_cast<int>(i);
        for (std::size_t step = 0; at >= 0; ++step) {
            if (step > n) { error = "the node hierarchy has a cycle through node " + std::to_string(i); return false; }
            at = plan.parent[static_cast<std::size_t>(at)];
        }
    }
    plan.children.assign(n, {});
    std::vector<char> placed(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        for (const int c : m.nodes[i].children) {
            const std::size_t ci = static_cast<std::size_t>(c);
            if (plan.parent[ci] != static_cast<int>(i) || placed[ci] != 0) continue;
            plan.children[i].push_back(c);
            placed[ci] = 1;
        }
    }
    for (std::size_t c = 0; c < n; ++c) {
        if (plan.parent[c] < 0 || placed[c] != 0) continue;
        plan.children[static_cast<std::size_t>(plan.parent[c])].push_back(static_cast<int>(c));
        placed[c] = 1;
    }
    plan.roots.clear();
    std::vector<char> is_root(n, 0);
    for (const int r : m.roots) {
        if (r < 0 || r >= count || plan.parent[static_cast<std::size_t>(r)] >= 0 || is_root[static_cast<std::size_t>(r)] != 0) continue;
        plan.roots.push_back(r);
        is_root[static_cast<std::size_t>(r)] = 1;
    }
    if (plan.roots.empty()) for (std::size_t i = 0; i < n; ++i) if (plan.parent[i] < 0) plan.roots.push_back(static_cast<int>(i));
    return true;
}

}  // namespace jage::assets::detail
