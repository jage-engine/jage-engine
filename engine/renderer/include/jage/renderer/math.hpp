#pragma once
#include <cmath>
#include <cstdint>

#include "jage/core/detmath.hpp"

#include "jage/scene/mat4.hpp"
#include "jage/schema/types.hpp"

// Small matrix and vector helpers: column-major 4x4, right-handed, camera looks down -z, clip depth 0..1.
namespace jage::renderer {

using scene::Mat4;
using scene::normalize;
using scene::cross;
using scene::dot;
using scene::length;

[[nodiscard]] inline schema::Quat quat_from_euler_degrees(float pitch, float yaw, float roll) noexcept {
    double sd = 0, cd = 1;
    core::detmath::sincos(static_cast<double>(roll * 3.14159265f / 360), sd, cd);
    const float cr = static_cast<float>(cd), sr = static_cast<float>(sd);
    core::detmath::sincos(static_cast<double>(pitch * 3.14159265f / 360), sd, cd);
    const float cp = static_cast<float>(cd), sp = static_cast<float>(sd);
    core::detmath::sincos(static_cast<double>(yaw * 3.14159265f / 360), sd, cd);
    const float cy = static_cast<float>(cd), sy = static_cast<float>(sd);
    return {sp * cy * cr + cp * sy * sr, cp * sy * cr - sp * cy * sr, cp * cy * sr - sp * sy * cr, cp * cy * cr + sp * sy * sr};
}

// The rotation of a world matrix (its basis columns normalised: scale removed) as a unit quaternion
[[nodiscard]] schema::Quat rotation_of(const Mat4& world) noexcept;
// The vector v rotated by the unit quaternion q (the grouping of common.slang's rotate_by_quat)
[[nodiscard]] schema::Vec3 rotate(const schema::Quat& q, const schema::Vec3& v) noexcept;
[[nodiscard]] inline schema::Quat inverse(const schema::Quat& q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
// The largest stretch a world matrix gives a vector, never below the true one: the largest axis scale without shear
[[nodiscard]] float max_scale(const Mat4& world) noexcept;

// Frustum planes from a view-projection matrix (Gribb/Hartmann), normalised; sphere test.
struct Frustum {
    float planes[6][4];
    [[nodiscard]] static Frustum from(const Mat4& view_projection) noexcept;
    [[nodiscard]] bool contains_sphere(const schema::Vec3& c, float radius) const noexcept { for (const float* p : planes) if (p[0] * c.x + p[1] * c.y + p[2] * c.z + p[3] < -radius) return false; return true; }
    // an axis-aligned box (min, max) against every plane: false when it lies wholly outside one
    [[nodiscard]] bool intersects_box(const schema::Vec3& lo, const schema::Vec3& hi) const noexcept { for (const float* p : planes) { const float x = p[0] >= 0 ? hi.x : lo.x, y = p[1] >= 0 ? hi.y : lo.y, z = p[2] >= 0 ? hi.z : lo.z; if (p[0] * x + p[1] * y + p[2] * z + p[3] < 0) return false; } return true; }
};

// The radical inverse of i in `base` (Halton's sequence): one division per digit in double, the same bits on every machine.
[[nodiscard]] double halton(std::uint32_t i, std::uint32_t base) noexcept;

}  // namespace jage::renderer
