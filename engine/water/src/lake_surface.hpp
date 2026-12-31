#pragma once
#include <bit>
#include <unordered_map>
#include "wet_bank.hpp"

namespace jage::water::detail {

// The same vertices and edge distance reach both the depth and colour passes.
inline LakeMesh outlined_surface(const scene::Transform& t, const Water& w, const LakeShape& shape, std::uint32_t limit, bool banks = false) {
    LakeMesh mesh;
    const auto m = scene::Mat4::trs(t.position, t.rotation, t.scale);
    const auto f = lake_frame(m);
    const float extent = std::max((shape.hi.x - shape.lo.x) * std::abs(t.scale.x), (shape.hi.y - shape.lo.y) * std::abs(t.scale.z));
    const auto divisions = std::clamp(std::ceil(extent * (limit ? 4.0f : 0.5f)), 4.0f, limit ? float(limit) : 64.0f);
    const auto points = shape.triangles(banks ? 0u : static_cast<std::uint32_t>(divisions));
    std::unordered_map<std::uint64_t, std::uint32_t> indices;
    for (const Vec2 p : points) {
        const auto [it, fresh] = indices.try_emplace(std::bit_cast<std::uint64_t>(p), static_cast<std::uint32_t>(mesh.vertices.size()));
        mesh.indices.push_back(it->second);
        if (!fresh) continue;
        const Vec3 v = m.transform_point({p.x, w.size.y / 2, p.y});
        auto& vertex = mesh.vertices.emplace_back();
        vertex.px = v.x; vertex.py = v.y; vertex.pz = v.z;
        vertex.nx = f.up.x / f.ul; vertex.ny = f.up.y / f.ul; vertex.nz = f.up.z / f.ul;
        vertex.tx = f.ax.x / f.al; vertex.ty = f.ax.y / f.al; vertex.tz = f.ax.z / f.al; vertex.tw = 1;
        vertex.u0 = p.x; vertex.v0 = p.y;
        vertex.u1 = banks ? 0 : -shape.shore_distance(p, std::max(4.0f, extent / divisions));
        vertex.v1 = -0.25f;
        vertex.color = 0xFFFFFFFFu;
    }
    return mesh;
}

inline void outline_banks(BankList& banks, const scene::Transform& t, const Water& w, const LakeShape& shape, Vec3 drift, const WaterRow* flow) {
    auto grid = outlined_surface(t, w, shape, 0, true);
    for (auto& vertex : grid.vertices) { vertex.tx = drift.x; vertex.tz = drift.z; }
    banks.clear();
    bank_reach(banks, grid, grid.indices, flow);
}

}  // namespace jage::water::detail
