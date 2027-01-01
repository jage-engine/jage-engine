// The triangles a ray meets.
// source: woop2013
#pragma once
#include <array>
#include <cmath>
#include <cstddef>

#include "jage/trace/triangle_tree.hpp"
#include "walk.hpp"

namespace jage::trace {

namespace detail {
// The ray turned so that it runs along z: then a shared edge gives both its triangles the same number, with the sign turned.
struct Sheared {
    std::array<double, 3> o;
    std::size_t kx, ky, kz;
    double sx, sy, sz;
    Sheared(Vec3 from, Vec3 d) noexcept : o{from.x, from.y, from.z} {
        const std::array<double, 3> dir{d.x, d.y, d.z};
        kz = std::fabs(d.x) > std::fabs(d.y) ? (std::fabs(d.x) > std::fabs(d.z) ? 0u : 2u) : (std::fabs(d.y) > std::fabs(d.z) ? 1u : 2u);
        kx = (kz + 1) % 3;
        ky = (kx + 1) % 3;
        if (dir[kz] < 0) std::swap(kx, ky);
        sx = dir[kx] / dir[kz];
        sy = dir[ky] / dir[kz];
        sz = 1 / dir[kz];
    }
    [[nodiscard]] bool meets(const Corners& t, Met& out) const noexcept {
        std::array<double, 3> x, y, z;
        for (std::size_t i = 0; i < 3; ++i) {
            z[i] = static_cast<double>(t[i][kz]) - o[kz];
            x[i] = static_cast<double>(t[i][kx]) - o[kx] - sx * z[i];
            y[i] = static_cast<double>(t[i][ky]) - o[ky] - sy * z[i];
        }
        const double a = x[2] * y[1] - y[2] * x[1], b = x[0] * y[2] - y[0] * x[2], c = x[1] * y[0] - y[1] * x[0];
        if ((a < 0 || b < 0 || c < 0) && (a > 0 || b > 0 || c > 0)) return false;
        const double det = a + b + c;
        if (det == 0) return false;
        out.t = (a * z[0] + b * z[1] + c * z[2]) * sz / det;
        if (!(out.t >= 0)) return false;
        out.u = b / det;
        out.v = c / det;
        out.front = det > 0;
        return true;
    }
};
}  // namespace detail

template <typename Take>
void TriangleTree::each_hit(Vec3 o, Vec3 d, const double& best, const Take& take) const {
    const detail::Sheared ray(o, d);
    const std::vector<std::uint32_t>& order = tree_.order();
    detail::walk(tree_, o, d, best, [&](std::uint32_t first, std::uint32_t count) {
        for (std::uint32_t i = first; i < first + count; ++i) {
            Met m;
            if (!ray.meets(triangles_[i], m) || !(m.t <= best)) continue;
            m.triangle = order[i];
            if (take(m, triangles_[i])) return true;
        }
        return false;
    });
}

}  // namespace jage::trace
