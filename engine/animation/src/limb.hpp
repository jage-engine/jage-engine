#pragma once
#include <cmath>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN

// What retargeting, the bend goals and the twist after the solvers read of a limb.
namespace jage::animation::detail {

inline constexpr float kRound = 6.28318530718f, kTurnRate = kRound;  // radians, radians a second

// `angle` taken on from the last frame's across the half turn, with the `rounds` that went before; past three quarters of a round the turn
// goes back to `angle` itself, by at most `step` radians a frame.
inline float turn_on(float angle, float last, float& rounds, float step) {
    const float before = last + rounds * kRound;
    rounds += std::round((last - angle) / kRound);
    const float on = angle + rounds * kRound;
    if (rounds == std::trunc(rounds) && std::abs(on) <= .75f * kRound) return on;
    const float back = std::abs(angle - before) <= step ? angle : before + std::copysign(step, angle - before);
    rounds = (back - angle) / kRound;
    return back;
}

// the slot that continues a limb slot: lower arm, hand, lower leg or foot
inline int limb_child(const Profile& p, std::string_view slot) {
    for (std::size_t i = 0; i < p.slots.size(); ++i) {
        const ProfileSlot& c = p.slots[i];
        if (c.parent == slot && (c.kind == "lower_arm" || c.kind == "hand" || c.kind == "lower_leg" || c.kind == "foot")) return static_cast<int>(i);
    }
    return -1;
}

// the signed angle of q's twist about a unit axis, in radians
inline float roll_about(Quat q, Vec3 axis) {
    Quat t = qtwist(q, axis);
    if (t.w < 0) t = Quat{-t.x, -t.y, -t.z, -t.w};
    return 2.0f * core::detmath::atan2f(dot(Vec3{t.x, t.y, t.z}, axis), t.w);
}

// a bone in the frame of one above it, across any bones between them
inline Bone segment(const Skeleton& rig, const Pose& pose, int from, int to) {
    Bone b = pose[static_cast<std::size_t>(to)];
    for (int p = rig.parents[static_cast<std::size_t>(to)]; p >= 0 && p != from; p = rig.parents[static_cast<std::size_t>(p)])
        b = compose(pose[static_cast<std::size_t>(p)], b);
    return b;
}

Retarget clip_retarget(const Clip& clip, const Avatar& source, const Avatar& target);

// the target's twist bones after its slots; `rolls` (two per twist entry, 1e30 for none yet) keeps a clip's rolls continuous
void roll_twists(const Retarget& r, const Skeleton& target_rig, Pose& target, std::vector<float>* rolls, const Pose& model, const Pose* before = nullptr);

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
