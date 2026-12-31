#pragma once
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/mat4.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Poses (manual chapter 32): local bone transforms, their blends and their model-space form; deterministic float arithmetic.
namespace jage::animation {

using schema::Quat;
using schema::Vec3;
using scene::Mat4;

[[nodiscard]] inline Vec3 add(Vec3 a, Vec3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
[[nodiscard]] inline Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
[[nodiscard]] inline Vec3 mul(Vec3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
[[nodiscard]] inline Vec3 mul(Vec3 a, Vec3 b) noexcept { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
[[nodiscard]] inline Vec3 lerp(Vec3 a, Vec3 b, float t) noexcept { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }
[[nodiscard]] inline float dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
[[nodiscard]] inline Vec3 cross(Vec3 a, Vec3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
[[nodiscard]] inline float length(Vec3 a) noexcept { return std::sqrt(dot(a, a)); }
// below the epsilon a stable direction (up), never a tiny vector that grows into noise
[[nodiscard]] inline Vec3 normalize(Vec3 a) noexcept { const float l = length(a); return l > 1e-12f ? mul(a, 1.0f / l) : Vec3{0, 1, 0}; }

[[nodiscard]] inline Quat qmul(Quat a, Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
[[nodiscard]] inline Quat qconj(Quat q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
[[nodiscard]] inline float qdot(Quat a, Quat b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
[[nodiscard]] inline Quat qnormalize(Quat q) noexcept {
    const float l = std::sqrt(qdot(q, q));
    return l > 1e-12f ? Quat{q.x / l, q.y / l, q.z / l, q.w / l} : Quat{};
}
// Normalised linear interpolation along the shorter arc.
[[nodiscard]] inline Quat qnlerp(Quat a, Quat b, float t) noexcept {
    const float s = qdot(a, b) < 0 ? -t : t;
    return qnormalize({a.x + (b.x * s - a.x * t), a.y + (b.y * s - a.y * t), a.z + (b.z * s - a.z * t), a.w + (b.w * s - a.w * t)});
}
[[nodiscard]] inline Vec3 qrotate(Quat q, Vec3 v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = mul(cross(u, v), 2.0f);
    return add(add(v, mul(t, q.w)), cross(u, t));
}
// The shortest rotation taking direction a onto direction b.
[[nodiscard]] Quat qfrom_to(Vec3 a, Vec3 b) noexcept;
// Rotation by `radians` about a unit axis (deterministic trigonometry).
[[nodiscard]] Quat qaxis_angle(Vec3 axis, float radians) noexcept;
// The angle of a unit quaternion in radians, 0..pi.
[[nodiscard]] float qangle(Quat q) noexcept;
// The twist of q about a unit axis (swing-twist decomposition) and the swing that remains.
[[nodiscard]] Quat qtwist(Quat q, Vec3 axis) noexcept;
// Rotation about y only: the heading of q.
[[nodiscard]] Quat qyaw(Quat q) noexcept;

// One bone's local transform relative to its parent.
struct Bone {
    Vec3 t{};
    Quat r{};
    Vec3 s{1, 1, 1};
};
[[nodiscard]] inline Bone compose(const Bone& parent, const Bone& child) noexcept {
    return {add(parent.t, qrotate(parent.r, mul(parent.s, child.t))), qmul(parent.r, child.r), mul(parent.s, child.s)};
}
[[nodiscard]] inline Bone inverse(const Bone& b) noexcept {
    const Quat ri = qconj(b.r);
    const Vec3 si{b.s.x != 0 ? 1 / b.s.x : 0, b.s.y != 0 ? 1 / b.s.y : 0, b.s.z != 0 ? 1 / b.s.z : 0};
    return {mul(si, qrotate(ri, mul(b.t, -1.0f))), ri, si};
}
[[nodiscard]] inline Bone lerp(const Bone& a, const Bone& b, float t) noexcept { return {lerp(a.t, b.t, t), qnlerp(a.r, b.r, t), lerp(a.s, b.s, t)}; }
[[nodiscard]] inline Mat4 matrix(const Bone& b) noexcept { return Mat4::trs(b.t, b.r, b.s); }

using Pose = std::vector<Bone>;

// out = a blended towards b by w per bone (w times the mask's weight when a mask is given).
void blend(Pose& out, const Pose& a, const Pose& b, float w, std::span<const float> mask = {});
// out = base with `delta` (an additive pose: rotations and translations relative to a reference) applied by w per bone.
void add_delta(Pose& out, const Pose& delta, float w, std::span<const float> mask = {});
// The additive pose of `pose` against `reference`: delta = reference^-1 * pose per bone.
void make_delta(Pose& out, const Pose& pose, const Pose& reference);

}  // namespace jage::animation

JAGE_FP_STRICT_END
