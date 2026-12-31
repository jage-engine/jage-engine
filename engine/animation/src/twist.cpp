#include "jage/animation/twist.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "limb.hpp"

namespace jage::animation {
namespace {
std::size_t at(int bone) { return static_cast<std::size_t>(bone); }

bool below(const Skeleton& rig, int bone, int above) {
    if (above < 0) return false;
    while (bone > above) bone = rig.parents[at(bone)];
    return bone == above;
}

// more than the noise a solver leaves on a joint it holds
bool turned(Quat a, Quat b) {
    const float s = qdot(a, b) < 0 ? -1.0f : 1.0f;
    return std::max({std::abs(a.x - s * b.x), std::abs(a.y - s * b.y), std::abs(a.z - s * b.z), std::abs(a.w - s * b.w)}) > 1e-6f;
}

// a bone below or beside the limb's, in the limb bone's frame
Bone on_limb(const Skeleton& rig, const Pose& pose, const TwistLimb& l, int bone) {
    const int up = rig.parents[at(l.bone)];
    Bone b = bone == up ? Bone{} : pose[at(bone)];
    for (int p = bone == up ? up : rig.parents[at(bone)]; p != up; p = rig.parents[at(p)]) {
        if (p == l.bone) return b;
        b = compose(pose[at(p)], b);
    }
    return compose(inverse(pose[at(l.bone)]), b);
}

struct Rolls { float next, own; };
Rolls rolls(const Skeleton& rig, const Pose& pose, const TwistLimb& l) {
    const Quat rest = rig.rest[at(l.bone)].r;
    return {detail::roll_about(qmul(detail::segment(rig, pose, l.bone, l.next).r, qconj(l.rest)), l.axis),
            detail::roll_about(qmul(pose[at(l.bone)].r, qconj(rest)), qrotate(rest, l.axis))};
}

// on from the last frame's turn: a hand that passes the half turn or goes all the way round does not throw the forearm's twist round
float turn_on(float angle, TwistLimb::Turn& t, float step) {
    const float last = std::exchange(t.angle, std::remainder(angle, detail::kRound));
    return detail::turn_on(t.angle, last, t.rounds, step);
}
}  // namespace

std::vector<TwistLimb> bind_twists(const Avatar& avatar, const Skeleton& rig) {
    std::vector<TwistLimb> limbs;
    const Profile* profile = builtin_profile(avatar.profile);
    if (profile == nullptr || rig.parents.size() != rig.size() || rig.rest.size() != rig.size()) return limbs;
    const auto bone_of = [&](std::string_view slot) {
        const int b = avatar.bone_of(slot);
        return b >= 0 ? rig.find(avatar.skeleton.names[at(b)]) : -1;
    };
    std::vector<int> mapped;
    for (const SlotBinding& s : avatar.map) if (const int b = rig.find(s.bone); b >= 0) mapped.push_back(b);
    for (const TwistBinding& t : avatar.twists) {
        const int slot = t.slot == "Neck" ? profile->slot("Head") : detail::limb_child(*profile, t.slot);
        const int bone = rig.find(t.bone), a = bone_of(t.slot), b = slot >= 0 ? bone_of(profile->slots[at(slot)].name) : -1;
        if (bone < 0 || a < 0 || b < 0 || a == b || bone == a || !below(rig, b, a)) continue;
        const bool beside = !below(rig, bone, a), in_line = below(rig, b, bone);
        if (beside && (!below(rig, bone, rig.parents[at(a)]) || bone == rig.parents[at(a)])) continue;
        // it may carry the next slot's bone on, no other mapped bone
        if (std::any_of(mapped.begin(), mapped.end(), [&](int m) { return m == bone || (below(rig, m, bone) && !(in_line && below(rig, m, b))); })) continue;
        const Bone rest = detail::segment(rig, rig.rest, a, b);
        if (length(rest.t) < 1e-6f) continue;
        auto limb = std::find_if(limbs.begin(), limbs.end(), [&](const TwistLimb& l) { return l.bone == a; });
        if (limb == limbs.end()) {
            limb = limbs.insert(limbs.end(), TwistLimb{});
            limb->bone = a, limb->next = b, limb->axis = normalize(rest.t), limb->rest = rest.r;
            for (int p = b; p != a; p = rig.parents[at(p)]) limb->way.insert(limb->way.begin(), p);
        }
        if (std::none_of(limb->shares.begin(), limb->shares.end(), [&](const TwistLimb::Share& s) { return s.bone == bone; }))
            limb->shares.push_back({bone, t.child, t.undo, beside, false});
    }
    for (TwistLimb& l : limbs) {
        const auto shares = [&](int bone) { return std::any_of(l.shares.begin(), l.shares.end(), [&](const TwistLimb::Share& s) { return s.bone == bone; }); };
        const std::size_t listed = l.shares.size();
        for (std::size_t i = 0; i < listed; ++i) {
            TwistLimb::Share& s = l.shares[i];
            s.held = s.beside;
            for (int p = rig.parents[at(s.bone)]; s.held && p != rig.parents[at(l.bone)]; p = rig.parents[at(p)]) s.held = !shares(p);
        }
        for (std::size_t k = 0; k + 1 < l.way.size(); ++k)
            if (shares(l.way[k]) && !shares(l.way[k + 1])) l.shares.push_back({l.way[k + 1], 0, 0, false, true});
        std::sort(l.shares.begin(), l.shares.end(), [](const auto& x, const auto& y) { return x.bone < y.bone; });
        for (std::size_t b = 0; b < rig.size(); ++b)
            if (std::any_of(l.shares.begin(), l.shares.end(), [&](const TwistLimb::Share& s) { return below(rig, static_cast<int>(b), s.bone); })) l.carried.push_back(static_cast<int>(b));
        l.places.resize(l.shares.size());
    }
    return limbs;
}

std::size_t follow_twists(PoseSpace& p, const Pose& before, std::span<TwistLimb> limbs, float seconds) {
    const Skeleton& rig = *p.skeleton;
    if (before.size() != rig.size() || p.local.size() != rig.size() || p.model.size() != rig.size()) return 0;
    std::size_t followed = 0;
    for (TwistLimb& l : limbs) {
        const auto moved = [&](int bone) { return turned(before[at(bone)].r, p.local[at(bone)].r); };
        if (l.next_turn.rounds == 0 && l.own_turn.rounds == 0 && !moved(l.bone) && std::none_of(l.way.begin(), l.way.end(), moved)) {
            l.next_turn = l.own_turn = {};
            continue;
        }
        const Rolls was = rolls(rig, before, l), now = rolls(rig, p.local, l);
        const float step = detail::kTurnRate * seconds, next = turn_on(now.next - was.next, l.next_turn, step), own = turn_on(now.own - was.own, l.own_turn, step);
        for (std::size_t i = 0; i < l.shares.size(); ++i) l.places[i] = on_limb(rig, l.shares[i].beside ? before : p.local, l, l.shares[i].bone);
        for (std::size_t i = 0; i < l.shares.size(); ++i) {
            const TwistLimb::Share& s = l.shares[i];
            const int parent = rig.parents[at(s.bone)];
            const Quat want = qmul(qaxis_angle(l.axis, s.child * next - s.undo * own), l.places[i].r);
            const Bone above = parent == l.bone ? Bone{} : on_limb(rig, p.local, l, parent);
            Bone& local = p.local[at(s.bone)];
            if (s.held) local.t = compose(inverse(above), l.places[i]).t;
            local.r = qnormalize(qmul(qconj(above.r), want));
        }
        for (const int b : l.carried) {
            const int parent = rig.parents[at(b)];
            p.model[at(b)] = parent < 0 ? p.local[at(b)] : compose(p.model[at(parent)], p.local[at(b)]);
        }
        ++followed;
    }
    return followed;
}

}  // namespace jage::animation
