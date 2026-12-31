#include "jage/animation/constraint.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation {
namespace {

constexpr float kDegrees = 3.14159265f / 180.0f;

// the sources' normalised shares and their sum; false when no source with weight is there
struct Shares {
    float share[4] = {0, 0, 0, 0};
    float total = 0;
};
bool shares_of(const TransformConstraint& c, const ConstraintInputs& in, Shares& out) {
    const std::size_t n = std::min<std::size_t>({c.sources.size(), in.sources.size(), 4});
    for (std::size_t i = 0; i < n; ++i) if (in.sources[i] != nullptr && c.sources[i].weight > 0) out.total += c.sources[i].weight;
    if (!(out.total > 0)) return false;
    for (std::size_t i = 0; i < n; ++i) if (in.sources[i] != nullptr && c.sources[i].weight > 0) out.share[i] = c.sources[i].weight / out.total;
    return true;
}
template <class F> Vec3 blend_t(const ConstraintInputs& in, const Shares& sh, F&& of) {
    Vec3 sum{};
    for (std::size_t i = 0; i < in.sources.size() && i < 4; ++i) if (sh.share[i] > 0) sum = add(sum, mul(of(i), sh.share[i]));
    return sum;
}
template <class F> Quat blend_r(const ConstraintInputs& in, const Shares& sh, F&& of) {
    Quat first{}, sum{0, 0, 0, 0};
    bool have = false;
    for (std::size_t i = 0; i < in.sources.size() && i < 4; ++i) {
        if (!(sh.share[i] > 0)) continue;
        const Quat q = of(i);
        if (!have) { first = q; have = true; }
        const float s = qdot(first, q) < 0 ? -sh.share[i] : sh.share[i];
        sum = Quat{sum.x + q.x * s, sum.y + q.y * s, sum.z + q.z * s, sum.w + q.w * s};
    }
    return qnormalize(sum);
}
Vec3 masked(std::uint8_t axes, Vec3 want, Vec3 have) {
    return Vec3{(axes & 1) != 0 ? want.x : have.x, (axes & 2) != 0 ? want.y : have.y, (axes & 4) != 0 ? want.z : have.z};
}
Quat masked_rotation(std::uint8_t axes, Quat want, Quat have) {
    if ((axes & 7) == 7) return want;
    if ((axes & 7) == 0) return have;
    return from_euler_zxy(masked(axes, euler_zxy(want), euler_zxy(have)));
}
Bone parent_of_source(const Bone& src, const ConstraintSource& s) { return compose(src, Bone{s.position_offset, s.rotation_offset, {1, 1, 1}}); }

// the aimed rotation before rotation_offset
bool aimed(const TransformConstraint& c, const ConstraintInputs& in, const Shares& sh, Quat& out) {
    const Vec3 target = blend_t(in, sh, [&](std::size_t i) { return in.sources[i]->t; });
    const Vec3 to = sub(target, in.self.t);
    if (length(to) < 1e-6f) return false;
    const Vec3 dir = normalize(to);
    const bool look = c.kind == ConstraintKind::LookAt;
    const Vec3 aim_axis = look ? Vec3{0, 0, 1} : c.aim_axis, up_axis = look ? Vec3{0, 1, 0} : c.up_axis;
    const Quat aim = qfrom_to(aim_axis, dir);
    Quat r = aim;
    if (c.up != ConstraintUp::None) {
        Vec3 up = c.world_up;
        if (in.up_object != nullptr && c.up == ConstraintUp::Object) up = sub(in.up_object->t, in.self.t);
        if (in.up_object != nullptr && c.up == ConstraintUp::ObjectRotation) up = qrotate(in.up_object->r, c.world_up);
        // the up axis turned about the aim direction toward the up direction
        const Vec3 up_now = qrotate(aim, up_axis);
        const Vec3 up_want = sub(up, mul(dir, dot(up, dir)));
        const Vec3 up_proj = sub(up_now, mul(dir, dot(up_now, dir)));
        if (length(up_want) > 1e-6f && length(up_proj) > 1e-6f) r = qmul(qfrom_to(normalize(up_proj), normalize(up_want)), aim);
    }
    if (c.roll != 0) r = qmul(qaxis_angle(dir, c.roll * kDegrees), r);
    out = qnormalize(r);
    return true;
}

// the full-weight placement, every axis set, before the axis masks
bool target_of(const TransformConstraint& c, const ConstraintInputs& in, const Shares& sh, Bone& want) {
    want = in.self;
    switch (c.kind) {
        case ConstraintKind::Position: want.t = add(blend_t(in, sh, [&](std::size_t i) { return in.sources[i]->t; }), c.position_offset); return true;
        case ConstraintKind::Rotation: want.r = qnormalize(qmul(blend_r(in, sh, [&](std::size_t i) { return in.sources[i]->r; }), c.rotation_offset)); return true;
        case ConstraintKind::Scale: want.s = blend_t(in, sh, [&](std::size_t i) { return in.sources[i]->s; }); return true;
        case ConstraintKind::Parent:
            want.t = blend_t(in, sh, [&](std::size_t i) { return parent_of_source(*in.sources[i], c.sources[i]).t; });
            want.r = blend_r(in, sh, [&](std::size_t i) { return parent_of_source(*in.sources[i], c.sources[i]).r; });
            return true;
        case ConstraintKind::Aim: case ConstraintKind::LookAt: {
            Quat r;
            if (!aimed(c, in, sh, r)) return false;
            want.r = qnormalize(qmul(r, c.rotation_offset));
            return true;
        }
    }
    return false;
}

}  // namespace

Bone bone_of(const Mat4& m) noexcept {
    Bone b;
    b.t = {m.m[12], m.m[13], m.m[14]};
    const Vec3 sx{m.m[0], m.m[1], m.m[2]}, sy{m.m[4], m.m[5], m.m[6]}, sz{m.m[8], m.m[9], m.m[10]};
    b.s = {length(sx), length(sy), length(sz)};
    Mat4 r = m;
    for (int c = 0; c < 3; ++c) { const float s = c == 0 ? b.s.x : c == 1 ? b.s.y : b.s.z; if (s > 1e-12f) for (int k = 0; k < 3; ++k) r.m[c * 4 + k] /= s; }
    const float tr = r.m[0] + r.m[5] + r.m[10];
    Quat q;
    if (tr > 0) { const float s = std::sqrt(tr + 1) * 2; q = {(r.m[6] - r.m[9]) / s, (r.m[8] - r.m[2]) / s, (r.m[1] - r.m[4]) / s, 0.25f * s}; }
    else if (r.m[0] > r.m[5] && r.m[0] > r.m[10]) { const float s = std::sqrt(1 + r.m[0] - r.m[5] - r.m[10]) * 2; q = {0.25f * s, (r.m[4] + r.m[1]) / s, (r.m[8] + r.m[2]) / s, (r.m[6] - r.m[9]) / s}; }
    else if (r.m[5] > r.m[10]) { const float s = std::sqrt(1 + r.m[5] - r.m[0] - r.m[10]) * 2; q = {(r.m[4] + r.m[1]) / s, 0.25f * s, (r.m[9] + r.m[6]) / s, (r.m[8] - r.m[2]) / s}; }
    else { const float s = std::sqrt(1 + r.m[10] - r.m[0] - r.m[5]) * 2; q = {(r.m[8] + r.m[2]) / s, (r.m[9] + r.m[6]) / s, 0.25f * s, (r.m[1] - r.m[4]) / s}; }
    b.r = qnormalize(q);
    return b;
}

Vec3 euler_zxy(Quat q) noexcept {
    q = qnormalize(q);
    const float m12 = 2 * (q.y * q.z - q.w * q.x);
    const float x = core::detmath::asinf(std::clamp(-m12, -1.0f, 1.0f));
    if (std::abs(m12) < 0.99999f) {
        const float y = core::detmath::atan2f(2 * (q.x * q.z + q.w * q.y), 1 - 2 * (q.x * q.x + q.y * q.y));
        const float z = core::detmath::atan2f(2 * (q.x * q.y + q.w * q.z), 1 - 2 * (q.x * q.x + q.z * q.z));
        return {x, y, z};
    }
    const float y = core::detmath::atan2f(-2 * (q.x * q.z - q.w * q.y), 1 - 2 * (q.y * q.y + q.z * q.z));
    return {x, y, 0};
}

Quat from_euler_zxy(Vec3 a) noexcept {
    return qnormalize(qmul(qmul(qaxis_angle({0, 1, 0}, a.y), qaxis_angle({1, 0, 0}, a.x)), qaxis_angle({0, 0, 1}, a.z)));
}

bool constraint_place(const TransformConstraint& c, const ConstraintInputs& in, Bone& out) noexcept {
    out = in.self;
    if (!c.active || !(c.weight > 0)) return false;
    Shares sh;
    if (!shares_of(c, in, sh)) return false;
    Bone want;
    if (!target_of(c, in, sh, want)) return false;
    want.t = masked(c.axes, want.t, in.self.t);
    want.s = masked(c.axes, want.s, in.self.s);
    want.r = masked_rotation(c.rotation_axes, want.r, in.self.r);
    const float w = std::min(c.weight, 1.0f) * std::min(sh.total, 1.0f);
    out = w >= 1 ? want : lerp(in.self, want, w);
    return true;
}

TransformConstraint constraint_activated(const TransformConstraint& c, const ConstraintInputs& in) noexcept {
    TransformConstraint z = constraint_zeroed(c);
    Shares sh;
    if (!shares_of(z, in, sh)) return c;
    Bone base;
    if (!target_of(z, in, sh, base)) return c;
    switch (c.kind) {
        case ConstraintKind::Position: z.position_offset = sub(in.self.t, base.t); break;
        case ConstraintKind::Rotation: case ConstraintKind::Aim: case ConstraintKind::LookAt: z.rotation_offset = qnormalize(qmul(qconj(base.r), in.self.r)); break;
        case ConstraintKind::Parent:
            for (std::size_t i = 0; i < z.sources.size() && i < in.sources.size(); ++i) {
                if (in.sources[i] == nullptr) continue;
                const Bone local = compose(inverse(*in.sources[i]), in.self);
                z.sources[i].position_offset = local.t;
                z.sources[i].rotation_offset = qnormalize(local.r);
            }
            break;
        case ConstraintKind::Scale: break;
    }
    return z;
}

TransformConstraint constraint_zeroed(const TransformConstraint& c) noexcept {
    TransformConstraint z = c;
    z.position_offset = {};
    z.rotation_offset = {};
    for (ConstraintSource& s : z.sources) { s.position_offset = {}; s.rotation_offset = {}; }
    return z;
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
