// A lake's wake patch (manual 37, "Wakes"): one mesh a tier in metres around a point of the lake, which the vertex shader places.
#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>

#include "jage/core/saturate.hpp"
#include "wake_render.hpp"

namespace jage::water::detail {
namespace {
constexpr float kPatchCell = 0.5f, kPatchSnap = 4;
// the lines of the mesh's outermost ring, which the shader's clamp brings to the lake's sides
constexpr float kPatchFar = 1e7f;
// the last level reaches at least this far; what lies beyond is one row of cells to the lake's side
constexpr float kPatchReach = 4096;

// A level's cells fill the square of `half` around the centre outside the level before it; both in cells of 0.5 m.
struct PatchLevel { std::int32_t cell = 1, half = 0; };
std::vector<PatchLevel> patch_levels(float radius) {
    const auto units = [](float metres) { return core::saturate_cast<std::int32_t>(std::round(metres / kPatchCell)); };
    std::vector<PatchLevel> levels;
    // to 16 m the whole patch at 0.5 m, above it the inner half at 0.5 m and the rest at 1 m
    if (radius > 16) levels.push_back({1, units(radius / 2)});
    levels.push_back({radius > 16 ? 2 : 1, units(radius)});
    // then rings of eight cells, each twice as wide as the one inside
    for (float half = radius; half < kPatchReach; half *= 2) levels.push_back({units(half / 8), units(half * 2)});
    return levels;
}
}  // namespace

LakeFrame lake_frame(const scene::Mat4& m) {
    LakeFrame f;
    f.o = m.transform_point({0, 0, 0});
    const schema::Vec3 uy = m.transform_point({0, 1, 0}), ux = m.transform_point({1, 0, 0}), uz = m.transform_point({0, 0, 1});
    f.up = {uy.x - f.o.x, uy.y - f.o.y, uy.z - f.o.z};
    f.ax = {ux.x - f.o.x, ux.y - f.o.y, ux.z - f.o.z};
    f.az = {uz.x - f.o.x, uz.y - f.o.y, uz.z - f.o.z};
    f.ul = std::sqrt(f.up.x * f.up.x + f.up.y * f.up.y + f.up.z * f.up.z);
    f.al = std::sqrt(f.ax.x * f.ax.x + f.ax.y * f.ax.y + f.ax.z * f.ax.z);
    f.zl = std::sqrt(f.az.x * f.az.x + f.az.y * f.az.y + f.az.z * f.az.z);
    return f;
}

bool lake_patch(const scene::Transform& t, const Water& w, double x, double z, float radius, LakePatch& out) {
    const scene::Mat4 m = scene::Mat4::trs(t.position, t.rotation, t.scale);
    const LakeFrame f = lake_frame(m);
    if (!(radius > 0) || f.ul < 1e-6f || f.al < 1e-6f || f.zl < 1e-6f) return false;
    // metres along the lake's axes from its centre, in 4 m steps
    const double al = static_cast<double>(f.al), zl = static_cast<double>(f.zl), snap = static_cast<double>(kPatchSnap), r = static_cast<double>(radius);
    const double px = x - static_cast<double>(f.o.x), pz = z - static_cast<double>(f.o.z);
    const double cx = std::round((px * static_cast<double>(f.ax.x) + pz * static_cast<double>(f.ax.z)) / al / snap) * snap;
    const double cz = std::round((px * static_cast<double>(f.az.x) + pz * static_cast<double>(f.az.z)) / zl / snap) * snap;
    const double hx = 0.5 * std::fabs(static_cast<double>(w.size.x) * al), hz = 0.5 * std::fabs(static_cast<double>(w.size.z) * zl);
    if (!(std::fabs(cx) - r < hx) || !(std::fabs(cz) - r < hz)) return false;
    out.x = {f.ax.x / f.al, f.ax.y / f.al, f.ax.z / f.al};
    out.z = {f.az.x / f.zl, f.az.y / f.zl, f.az.z / f.zl};
    out.up = {f.up.x / f.ul, f.up.y / f.ul, f.up.z / f.ul};
    out.centre = m.transform_point({static_cast<float>(cx / al), w.size.y / 2, static_cast<float>(cz / zl)});
    const auto side = [](double v) { return static_cast<float>(v); };
    out.sides[0] = side(-hx - cx); out.sides[1] = side(hx - cx); out.sides[2] = side(-hz - cz); out.sides[3] = side(hz - cz);
    out.uv[0] = side(cx / al); out.uv[1] = side(cz / zl); out.uv[2] = side(1 / al); out.uv[3] = side(1 / zl);
    out.radius = radius;
    return true;
}

LakePatchMesh lake_patch_mesh(float radius) {
    LakePatchMesh out;
    const std::vector<PatchLevel> levels = patch_levels(radius);
    const std::int32_t rim = levels.back().half;
    std::unordered_map<std::uint64_t, std::uint32_t> placed;
    const auto metres = [&](std::int32_t k) { return k == rim ? kPatchFar : k == -rim ? -kPatchFar : static_cast<float>(k) * kPatchCell; };
    const auto vertex = [&](std::int32_t x, std::int32_t z) {
        const auto [it, fresh] = placed.try_emplace(std::uint64_t{static_cast<std::uint32_t>(x)} << 32 | static_cast<std::uint32_t>(z), static_cast<std::uint32_t>(out.mesh.vertices.size()));
        if (fresh) {
            renderer::GpuVertex v{};
            v.px = metres(x); v.pz = metres(z); v.ny = 1; v.tx = 1; v.tw = 1; v.color = 0xFFFFFFFFu;
            out.mesh.vertices.push_back(v);
        }
        return it->second;
    };
    for (std::size_t k = 0; k < levels.size(); ++k) {
        const std::int32_t c = levels[k].cell, h = levels[k].half, in = k == 0 ? 0 : levels[k - 1].half, fine = k == 0 ? c : levels[k - 1].cell;
        for (std::int32_t z = -h; z < h; z += c)
            for (std::int32_t x = -h; x < h; x += c) {
                if (x >= -in && x < in && z >= -in && z < in) continue;
                // the corners in winding order; the edge that lies on the level inside takes that level's vertices too
                const std::array<std::array<std::int32_t, 2>, 4> p{{{x, z}, {x, z + c}, {x + c, z + c}, {x + c, z}}};
                const bool row = z >= -in && z < in, column = x >= -in && x < in;
                const int shared = row && x == in ? 0 : column && z + c == -in ? 1 : row && x + c == -in ? 2 : column && z == in ? 3 : -1;
                std::array<std::uint32_t, 4> v{};
                for (std::size_t i = 0; i < 4; ++i) v[i] = vertex(p[i][0], p[i][1]);
                if (shared < 0 || in == 0) { out.mesh.indices.insert(out.mesh.indices.end(), {v[0], v[1], v[3], v[3], v[1], v[2]}); continue; }
                const std::size_t a = static_cast<std::size_t>(shared), b = (a + 1) % 4;
                const std::uint32_t apex = v[(a + 3) % 4];
                std::uint32_t last = v[a];
                for (std::int32_t s = fine; s <= c; s += fine) {
                    const std::uint32_t next = s == c ? v[b] : vertex(p[a][0] + (p[b][0] - p[a][0]) / c * s, p[a][1] + (p[b][1] - p[a][1]) / c * s);
                    out.mesh.indices.insert(out.mesh.indices.end(), {apex, last, next});
                    last = next;
                }
                out.mesh.indices.insert(out.mesh.indices.end(), {apex, v[b], v[(a + 2) % 4]});
            }
        out.levels.push_back({metres(h), static_cast<std::uint32_t>(out.mesh.indices.size())});
        if (static_cast<float>(h) * kPatchCell <= radius) out.patch_vertices = static_cast<std::uint32_t>(out.mesh.vertices.size());
    }
    return out;
}

std::uint32_t lake_patch_indices(std::span<const LakePatchReach> levels, const LakePatch& patch) {
    float reach = 0;
    for (const float side : patch.sides) reach = std::max(reach, std::fabs(side));
    for (const LakePatchReach& l : levels) if (l.half >= reach) return l.indices;
    return levels.empty() ? 0u : levels.back().indices;
}
}  // namespace jage::water::detail
