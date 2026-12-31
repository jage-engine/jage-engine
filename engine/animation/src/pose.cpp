#include "jage/animation/pose.hpp"

#include <algorithm>

#include "jage/core/detmath.hpp"

namespace jage::animation {

Quat qfrom_to(Vec3 a, Vec3 b) noexcept {
    a = normalize(a);
    b = normalize(b);
    const float d = dot(a, b);
    if (d >= 1.0f - 1e-7f) return Quat{};
    if (d <= -1.0f + 1e-7f) {
        Vec3 axis = cross(Vec3{1, 0, 0}, a);
        if (dot(axis, axis) < 1e-8f) axis = cross(Vec3{0, 1, 0}, a);
        axis = normalize(axis);
        return Quat{axis.x, axis.y, axis.z, 0};
    }
    const Vec3 c = cross(a, b);
    return qnormalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

Quat qaxis_angle(Vec3 axis, float radians) noexcept {
    const double h = static_cast<double>(radians) * 0.5;
    const float s = static_cast<float>(core::detmath::sin(h));
    axis = normalize(axis);
    return Quat{axis.x * s, axis.y * s, axis.z * s, static_cast<float>(core::detmath::cos(h))};
}

float qangle(Quat q) noexcept {
    const float w = std::clamp(std::abs(q.w), 0.0f, 1.0f);
    return static_cast<float>(2.0 * core::detmath::acos(static_cast<double>(w)));
}

Quat qtwist(Quat q, Vec3 axis) noexcept {
    const Vec3 v{q.x, q.y, q.z};
    const Vec3 p = mul(axis, dot(v, axis));
    const Quat t{p.x, p.y, p.z, q.w};
    const float l = std::sqrt(qdot(t, t));
    return l > 1e-9f ? Quat{t.x / l, t.y / l, t.z / l, t.w / l} : Quat{};
}

Quat qyaw(Quat q) noexcept { return qtwist(q, Vec3{0, 1, 0}); }

void blend(Pose& out, const Pose& a, const Pose& b, float w, std::span<const float> mask) {
    const std::size_t n = std::min(a.size(), b.size());
    out.resize(std::max(a.size(), b.size()));
    for (std::size_t i = 0; i < n; ++i) {
        const float t = mask.empty() ? w : w * (i < mask.size() ? mask[i] : 0.0f);
        out[i] = t <= 0 ? a[i] : t >= 1 ? b[i] : lerp(a[i], b[i], t);
    }
    for (std::size_t i = n; i < a.size(); ++i) out[i] = a[i];
}

void add_delta(Pose& out, const Pose& delta, float w, std::span<const float> mask) {
    const std::size_t n = std::min(out.size(), delta.size());
    for (std::size_t i = 0; i < n; ++i) {
        const float t = mask.empty() ? w : w * (i < mask.size() ? mask[i] : 0.0f);
        if (t <= 0) continue;
        const Quat r = t >= 1 ? delta[i].r : qnlerp(Quat{}, delta[i].r, t);
        out[i].r = qnormalize(qmul(out[i].r, r));
        out[i].t = add(out[i].t, mul(delta[i].t, t));
        out[i].s = mul(out[i].s, lerp(Vec3{1, 1, 1}, delta[i].s, t));
    }
}

void make_delta(Pose& out, const Pose& pose, const Pose& reference) {
    const std::size_t n = std::min(pose.size(), reference.size());
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i].r = qnormalize(qmul(qconj(reference[i].r), pose[i].r));
        out[i].t = sub(pose[i].t, reference[i].t);
        const Vec3 rs = reference[i].s;
        out[i].s = {rs.x != 0 ? pose[i].s.x / rs.x : 1, rs.y != 0 ? pose[i].s.y / rs.y : 1, rs.z != 0 ? pose[i].s.z / rs.z : 1};
    }
}

}  // namespace jage::animation
