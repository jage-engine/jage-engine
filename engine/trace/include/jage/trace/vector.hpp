#pragma once
#include <array>
#include <cmath>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::trace {

struct Vec3 { double x = 0, y = 0, z = 0; };
[[nodiscard]] inline Vec3 operator+(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
[[nodiscard]] inline Vec3 operator-(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
[[nodiscard]] inline Vec3 operator*(Vec3 a, double k) noexcept { return {a.x * k, a.y * k, a.z * k}; }
[[nodiscard]] inline Vec3 cross(Vec3 a, Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
[[nodiscard]] inline double dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
[[nodiscard]] inline Vec3 wide(const std::array<float, 3>& v) noexcept { return {static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])}; }

using Corners = std::array<std::array<float, 3>, 3>;  // counter-clockwise seen from the front

// Where a mesh stands: the columns of its matrix and the inverse, so a ray goes into the mesh's space and a normal comes back.
struct Placed {
    Vec3 x, y, z, at;
    Vec3 rx, ry, rz;  // the rows of the inverse
    bool ok = false;  // false: a flat matrix, which shows nothing
    // `m`: 16 numbers, column by column; `origin` is added to its place
    explicit Placed(const float* m, Vec3 origin = {}) noexcept {
        const auto col = [m](int c) { return Vec3{static_cast<double>(m[c * 4]), static_cast<double>(m[c * 4 + 1]), static_cast<double>(m[c * 4 + 2])}; };
        x = col(0); y = col(1); z = col(2);
        at = col(3) + origin;
        const Vec3 yz = cross(y, z), zx = cross(z, x), xy = cross(x, y);
        const double det = dot(x, yz);
        if (!(std::fabs(det) > 1e-30)) return;
        const auto over = [det](Vec3 v) { return Vec3{v.x / det, v.y / det, v.z / det}; };
        rx = over(yz); ry = over(zx); rz = over(xy);
        ok = true;
    }
    [[nodiscard]] Vec3 out(Vec3 p) const noexcept { return {x.x * p.x + y.x * p.y + z.x * p.z + at.x, x.y * p.x + y.y * p.y + z.y * p.z + at.y, x.z * p.x + y.z * p.y + z.z * p.z + at.z}; }
    [[nodiscard]] Vec3 into(Vec3 v) const noexcept { return {dot(rx, v), dot(ry, v), dot(rz, v)}; }  // a direction, or a place less `at`
    [[nodiscard]] Vec3 normal(Vec3 n) const noexcept { return {rx.x * n.x + ry.x * n.y + rz.x * n.z, rx.y * n.x + ry.y * n.y + rz.y * n.z, rx.z * n.x + ry.z * n.y + rz.z * n.z}; }
};

}  // namespace jage::trace

JAGE_FP_STRICT_END
