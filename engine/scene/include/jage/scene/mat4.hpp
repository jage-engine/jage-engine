#pragma once
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

// No fused multiply-adds in any including file's copy: world matrices are cull and bake inputs
JAGE_FP_STRICT_BEGIN

// Column-major 4x4 matrices shared by the transform system and the renderer, so their compositions agree bit for bit.
namespace jage::scene {

struct Mat4 {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // column-major: m[col * 4 + row]
    [[nodiscard]] float& at(int row, int col) noexcept JAGE_LIFETIMEBOUND { return m[col * 4 + row]; }
    [[nodiscard]] float at(int row, int col) const noexcept { return m[col * 4 + row]; }
    [[nodiscard]] static Mat4 identity() noexcept { return Mat4{}; }
    [[nodiscard]] static Mat4 translation(float x, float y, float z) noexcept { Mat4 r; r.at(0, 3) = x; r.at(1, 3) = y; r.at(2, 3) = z; return r; }
    [[nodiscard]] static Mat4 scale(float x, float y, float z) noexcept { Mat4 r; r.at(0, 0) = x; r.at(1, 1) = y; r.at(2, 2) = z; return r; }
    [[nodiscard]] static Mat4 rotation(const schema::Quat& q) noexcept;  // in mat4.cpp: no contraction, whatever the includer's flags
    [[nodiscard]] static Mat4 trs(const schema::Vec3& t, const schema::Quat& r, const schema::Vec3& s) noexcept { return translation(t.x, t.y, t.z) * rotation(r) * scale(s.x, s.y, s.z); }
    [[nodiscard]] static Mat4 perspective(float fov_y_radians, float aspect, float near_distance, float far_distance) noexcept {
        Mat4 r;
        const float f = 1.0f / static_cast<float>(core::detmath::tan(static_cast<double>(fov_y_radians / 2)));
        r.m[0] = f / aspect; r.m[5] = f; r.m[10] = far_distance / (near_distance - far_distance); r.m[11] = -1; r.m[14] = near_distance * far_distance / (near_distance - far_distance); r.m[15] = 0;
        return r;
    }
    [[nodiscard]] static Mat4 orthographic(float half_width, float half_height, float near_distance, float far_distance) noexcept {
        Mat4 r;
        r.m[0] = 1 / half_width; r.m[5] = 1 / half_height; r.m[10] = 1 / (near_distance - far_distance); r.m[14] = near_distance / (near_distance - far_distance);
        return r;
    }
    [[nodiscard]] static Mat4 look_at(const schema::Vec3& eye, const schema::Vec3& target, const schema::Vec3& up) noexcept;
    [[nodiscard]] Mat4 operator*(const Mat4& b) const noexcept;
    [[nodiscard]] schema::Vec4 transform(const schema::Vec4& v) const noexcept {
        return {at(0, 0) * v.x + at(0, 1) * v.y + at(0, 2) * v.z + at(0, 3) * v.w, at(1, 0) * v.x + at(1, 1) * v.y + at(1, 2) * v.z + at(1, 3) * v.w, at(2, 0) * v.x + at(2, 1) * v.y + at(2, 2) * v.z + at(2, 3) * v.w, at(3, 0) * v.x + at(3, 1) * v.y + at(3, 2) * v.z + at(3, 3) * v.w};
    }
    [[nodiscard]] schema::Vec3 transform_point(const schema::Vec3& p) const noexcept { const schema::Vec4 r = transform({p.x, p.y, p.z, 1}); return {r.x, r.y, r.z}; }
    [[nodiscard]] Mat4 inverse_rigid() const noexcept;  // for rotation + translation (camera view matrices)
    [[nodiscard]] Mat4 inverse() const noexcept;        // general
    [[nodiscard]] Mat4 transposed() const noexcept { Mat4 r; for (int c = 0; c < 4; ++c) for (int row = 0; row < 4; ++row) r.at(row, c) = at(c, row); return r; }
};

[[nodiscard]] inline schema::Vec3 normalize(const schema::Vec3& v) noexcept { const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); return l > 0 ? schema::Vec3{v.x / l, v.y / l, v.z / l} : v; }
[[nodiscard]] inline schema::Vec3 cross(const schema::Vec3& a, const schema::Vec3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
[[nodiscard]] inline float dot(const schema::Vec3& a, const schema::Vec3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
[[nodiscard]] inline float length(const schema::Vec3& v) noexcept { return std::sqrt(dot(v, v)); }
}  // namespace jage::scene

JAGE_SCHEMA_TRAITS_NAMED(jage::scene::Mat4, "Mat4");

JAGE_FP_STRICT_END
