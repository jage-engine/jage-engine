#include "jage/animation/full_body_ik.hpp"

#include <algorithm>
#include <cmath>

#include "limb.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"

namespace jage::animation {
namespace {
using Rig = FullBodyRig;
using Joint = Rig::Joint;

constexpr std::array<std::string_view, Rig::Count> slots = {
    "LeftHand", "RightHand", "LeftFoot", "RightFoot", "Hips", "Head", "Spine", "Chest", "UpperChest", "Neck",
    "LeftShoulder", "RightShoulder", "LeftUpperArm", "RightUpperArm", "LeftLowerArm", "RightLowerArm",
    "LeftUpperLeg", "RightUpperLeg", "LeftLowerLeg", "RightLowerLeg"
};

struct Limb { Joint root, bend, tip, shoulder; };
constexpr Limb limbs[] = {
    {Rig::LeftUpperArm, Rig::LeftLowerArm, Rig::LeftHand, Rig::LeftShoulder},
    {Rig::RightUpperArm, Rig::RightLowerArm, Rig::RightHand, Rig::RightShoulder},
    {Rig::LeftUpperLeg, Rig::LeftLowerLeg, Rig::LeftFoot, Rig::Count},
    {Rig::RightUpperLeg, Rig::RightLowerLeg, Rig::RightFoot, Rig::Count}
};
// The goals of the tips, then one bend goal per limb.
constexpr std::size_t kTips = 6;
static_assert(kTips + std::size(limbs) == std::tuple_size_v<IkTargets>);

float unit(float value) { return std::clamp(value, 0.0f, 1.0f); }
Vec3 bounded(Vec3 v, float limit) {
    const float d = length(v);
    return d > limit && d > 0 ? mul(v, limit / d) : v;
}

bool below(const Skeleton& sk, int child, int root) {
    if (root < 0 || child <= root) return false;
    while (child > root) child = sk.parents[static_cast<std::size_t>(child)];
    return child == root;
}

struct Limit {
    float angle = 3.14159265f, mobility = 1;
};

// The axis times the angle, the short way round.
Vec3 turn_vector(Quat q) {
    const Vec3 v = mul(Vec3{q.x, q.y, q.z}, q.w < 0 ? -1.0f : 1.0f);
    const float s = length(v);
    return s > 1e-9f ? mul(v, 2 * core::detmath::atan2f(s, std::abs(q.w)) / s) : Vec3{};
}

struct Solver {
    PoseSpace& p;
    const Rig& rig;
    std::array<Limit, Rig::Count> limits{};
    IkTargets goals;
    struct Support { Vec3 point; float weight; };
    std::array<Support, 2> contacts{};
    Vec3 origin;
    float shift;
    Rig::JointMask simulated;

    bool has(Joint j) const { return j != Rig::Count && !simulated[j] && rig.bones[j] >= 0; }
    std::size_t index(Joint j) const { return static_cast<std::size_t>(rig.bones[j]); }
    const Bone& model(Joint j) const { return p.model[index(j)]; }
    Vec3 delta(Joint a, Joint b) const { return sub(model(b).t, model(a).t); }

    void update(Joint j) {
        const auto mask = 1u << j;
        for (const auto& link : rig.chain) {
            if (!(link.ancestors & mask)) continue;
            const auto b = link.bone;
            const int parent = p.skeleton->parents[b];
            p.model[b] = parent < 0 ? p.local[b] : compose(p.model[static_cast<std::size_t>(parent)], p.local[b]);
        }
    }

    void limit(Joint j) {
        const float angle = limits[j].angle;
        if (angle >= 3.14159265f) return;
        const Quat rest = p.skeleton->rest[index(j)].r;
        Quat& q = p.local[index(j)].r;
        const Quat d = qnormalize(qmul(qconj(rest), q));
        if (qangle(d) <= angle) return;
        const float sign = d.w < 0 ? -1.0f : 1.0f;
        q = qnormalize(qmul(rest, qaxis_angle(normalize(mul(Vec3{d.x,d.y,d.z}, sign)), angle)));
    }

    void rotate(Joint j, Quat turn, float share = 1) {
        const float weight = limits[j].mobility * share;
        if (weight > 0) apply(j, weight < 1 ? qnlerp({}, turn, weight) : turn);
    }

    // The whole turn, whatever the joint's stiffness.
    void apply(Joint j, Quat turn) {
        const Quat before = model(j).r;
        auto& q = p.local[index(j)].r;
        q = qnormalize(qmul(q, qmul(qconj(before), qmul(turn, before))));
        limit(j);
        update(j);
    }

    void orient(Joint j) {
        const auto& g = goals[j];
        if (g.rotation_weight > 0) rotate(j, qmul(g.model.r, qconj(model(j).r)), unit(g.rotation_weight));
    }

    bool active(const Limb& l) const {
        return has(l.tip) && has(l.root) && has(l.bend) && goals[l.tip].position_weight > 0;
    }

    float reach(const Limb& l) const { return length(delta(l.root, l.bend)) + length(delta(l.bend, l.tip)); }

    void orient_hips() {
        if (goals[Rig::Hips].rotation_weight <= 0) return;
        auto& rotation = p.local[index(Rig::Hips)].r;
        const Quat before = rotation;
        const Bone hips = model(Rig::Hips);
        orient(Rig::Hips);
        const Quat wanted = rotation;
        float fraction = 1;
        for (std::size_t i = 0; i < contacts.size(); ++i) {
            const auto& leg = limbs[i + 2];
            const auto& contact = contacts[i];
            if (contact.weight <= 0 || !active(leg)) continue;
            const float radius = reach(leg);
            const Vec3 offset = qrotate(qconj(model(Rig::Hips).r), delta(Rig::Hips, leg.root));
            const Vec3 center = sub(hips.t, contact.point);
            const auto supported = [&](float t) {
                const Quat turn = qmul(qconj(before), qnlerp(before, wanted, t));
                return length(add(center, qrotate(qmul(hips.r, turn), offset))) <= radius;
            };
            if (supported(1)) continue;
            float lo = 0, hi = 1;
            for (int k = 0; k < 12; ++k) {
                const float mid = (lo + hi) * .5f;
                if (supported(mid)) lo = mid;
                else hi = mid;
            }
            fraction = std::min(fraction, 1 - contact.weight * (1 - lo));
        }
        if (fraction < 1) {
            rotation = qnlerp(before, wanted, fraction);
            update(Rig::Hips);
        }
    }

    void move_hips(Vec3 step) {
        const auto& hips = model(Rig::Hips);
        const Vec3 from = sub(hips.t, origin);
        const Vec3 next = bounded(add(from, mul(step, limits[Rig::Hips].mobility)), shift);
        // Keep the new pelvis inside both planted legs' reach spheres.
        float fraction = 1;
        const Vec3 travel = sub(next, from);
        const float a = dot(travel, travel);
        if (a < 1e-14f) return;
        for (std::size_t i = 0; i < 2; ++i) {
            const Limb& l = limbs[2+i];
            const auto& contact = contacts[i];
            if (contact.weight <= 0 || !active(l)) continue;
            const Vec3 v = sub(model(l.root).t, contact.point);
            const float r = reach(l) + (1 - contact.weight) * shift;
            const float b = dot(travel, v), c = std::min(0.0f, dot(v,v) - r*r);
            fraction = std::min(fraction, (std::sqrt(b*b-a*c)-b)/a);
        }
        const int parent = p.skeleton->parents[index(Rig::Hips)];
        Vec3 change = mul(travel, fraction);
        if (parent >= 0) {
            const Bone inv = inverse(p.model[static_cast<std::size_t>(parent)]);
            change = mul(inv.s, qrotate(inv.r, change));
        }
        auto& local = p.local[index(Rig::Hips)].t;
        local = add(local, change);
        update(Rig::Hips);
    }

    void pull(Joint joint, Joint anchor, Vec3 offset, float share) {
        if (!has(joint) || !below(*p.skeleton, rig.bones[anchor], rig.bones[joint])) return;
        const Vec3 arm = delta(joint, anchor);
        if (dot(arm,arm) > 1e-10f) rotate(joint, qfrom_to(arm, add(arm, offset)), share);
    }

    void attached_goal(Joint tip) {
        auto& g = goals[tip];
        if (!g.on_other_hand || !has(tip)) return;
        const auto other = tip == Rig::LeftHand ? Rig::RightHand : Rig::LeftHand;
        if (!has(other)) return;
        Bone anchor = model(other);
        const auto& driver = goals[other];
        if (!driver.on_other_hand) {
            if (driver.position_weight > 0) anchor.t = driver.model.t;
            anchor.r = qnlerp(anchor.r, driver.model.r, unit(driver.rotation_weight));
        }
        const Bone grip = compose(anchor, g.offset);
        g.model.t = lerp(model(tip).t, grip.t, unit(g.position_weight));
        g.model.r = grip.r;
    }

    void foot_goal(Joint j, std::span<const float> weights) {
        const auto side = j - Rig::LeftFoot;
        auto& g = goals[j];
        const auto& foot = model(j);
        if (side >= weights.size()) {
            contacts[side] = {foot.t, 1 - unit(g.position_weight)};
            g.model.t = lerp(foot.t, g.model.t, unit(g.position_weight));
            g.model.r = qnlerp(foot.r, g.model.r, unit(g.rotation_weight));
            g.position_weight = g.rotation_weight = 1;
            return;
        }
        const float support = unit(weights[side]);
        contacts[side] = {foot.t, support};
        // Support takes its share first. The effector gets its weight of what remains.
        const auto share = [support](float& weight) {
            const float goal = unit(weight) * (1 - support);
            weight = support + goal;
            return weight > 0 ? goal / weight : 0;
        };
        g.model.t = lerp(foot.t, g.model.t, share(g.position_weight));
        g.model.r = qnlerp(foot.r, g.model.r, share(g.rotation_weight));
    }

    void balance(std::uint8_t passes) {
        for (unsigned pass = 0; pass < passes; ++pass) {
            attached_goal(Rig::LeftHand);
            attached_goal(Rig::RightHand);
            Vec3 step{};
            float count = 0;
            for (const Limb& l : limbs) {
                if (!active(l)) continue;
                const auto& g = goals[l.tip];
                if (l.shoulder == Rig::Count && g.position_weight <= contacts[l.tip - Rig::LeftFoot].weight) continue;
                const Vec3 to = sub(g.model.t, model(l.root).t);
                const Vec3 extra = sub(to, bounded(to, reach(l)));
                if (dot(extra, extra) < 1e-10f) continue;
                if (l.shoulder != Rig::Count) {
                    pull(l.shoulder, l.root, extra, .32f);
                    for (Joint j : {Rig::UpperChest, Rig::Chest, Rig::Spine}) pull(j, l.root, extra, .20f);
                }
                const Vec3 after = sub(goals[l.tip].model.t, model(l.root).t);
                Vec3 remaining = sub(after, bounded(after, reach(l)));
                if (l.shoulder == Rig::Count) remaining = mul(remaining, g.position_weight);
                step = add(step, remaining);
                count += 1;
            }
            if (has(Rig::Head) && goals[Rig::Head].position_weight > 0) {
                for (Joint j : {Rig::Neck, Rig::UpperChest, Rig::Chest, Rig::Spine}) {
                    const Vec3 offset = sub(goals[Rig::Head].model.t, model(Rig::Head).t);
                    pull(j, Rig::Head, offset, .5f);
                }
                const Vec3 extra = sub(goals[Rig::Head].model.t, model(Rig::Head).t);
                if (dot(extra,extra) > 1e-10f) { step = add(step, extra); count += 1; }
            }
            if (count == 0) break;
            move_hips(mul(step, (1 - unit(goals[Rig::Hips].position_weight)) / count));
        }
    }

    // Where a straight limb bends: an elbow down, a knee the way the avatar faces.
    Vec3 preferred(const Limb& l, Vec3 line) const {
        const Vec3 way = l.shoulder == Rig::Count ? rig.forward : Vec3{0,-1,0};
        const Vec3 pole = sub(way, mul(line, dot(way, line)));
        return dot(pole,pole) < 1e-9f ? cross(line, std::abs(line.x) < .9f ? Vec3{1,0,0} : Vec3{0,1,0}) : pole;
    }

    void bend(const Limb& l) {
        const Vec3 correction = sub(goals[l.tip].model.t, model(l.tip).t);
        if (dot(correction, correction) < 1e-14f) return;
        const Vec3 a = delta(l.root, l.bend), b = delta(l.bend, l.tip);
        const float upper = length(a), lower = length(b);
        if (upper < 1e-6f || lower < 1e-6f) return;
        const Vec3 target = sub(goals[l.tip].model.t, model(l.root).t);
        const float dist = std::clamp(length(target), std::max(1e-6f, std::abs(upper-lower)), upper+lower);
        const Vec3 axis = normalize(length(target) > 1e-6f ? target : add(a,b));
        // Transport the animated bend plane to the reach direction.
        const Vec3 line = normalize(add(a,b));
        Vec3 pole = sub(a, mul(line, dot(a, line)));
        if (dot(pole,pole) < 1e-9f) pole = preferred(l, line);
        const Vec3 normal = normalize(qrotate(qfrom_to(line, axis), pole));
        const float along = (upper*upper - lower*lower + dist*dist) / (2*dist);
        const float height = std::sqrt(std::max(0.0f, upper*upper-along*along));
        const Vec3 desired = add(mul(axis, along), mul(normal, height));
        rotate(l.root, qfrom_to(a, desired));
        rotate(l.bend, qfrom_to(delta(l.bend, l.tip), sub(mul(axis, dist), delta(l.root, l.bend))));
    }

    // How far a joint may turn about `line` from where it stands before its limit holds it.
    std::pair<float, float> free_turn(Joint j, Vec3 line) const {
        constexpr float kHalf = 3.14159265f;
        if (limits[j].angle >= kHalf) return {-1e9f, 1e9f};
        const Quat q = p.local[index(j)].r, rest = p.skeleton->rest[index(j)].r;
        const Vec3 n = qrotate(qmul(q, qconj(model(j).r)), line);
        const Quat side = qmul(Quat{n.x, n.y, n.z, 0}, q);
        const auto part = [&rest](const Quat& v) { return rest.x * v.x + rest.y * v.y + rest.z * v.z + rest.w * v.w; };
        const float sign = part(q) < 0 ? -1.0f : 1.0f, along = part(q) * sign, across = part(side) * sign;
        const float middle = core::detmath::atan2f(across, along);
        const float half = core::detmath::acosf(std::min(1.0f, core::detmath::cosf(limits[j].angle * .5f) / std::sqrt(along * along + across * across)));
        return {std::min(0.0f, 2 * (middle - half)), std::max(0.0f, 2 * (middle + half))};
    }

    // Turns a solved limb about the line through its ends until its joint points at the goal; the tip keeps its place.
    // `along`: what a stiff tip turns with it.
    BendMemory::Limb swivel(const Limb& l, const IkTarget& goal, const BendMemory::Limb& last, float seconds, float& along) {
        constexpr float kRound = detail::kRound, kNear = .1f, kStraight = .05f;  // radians, shares of the limb's length
        const Vec3 upper = delta(l.root, l.bend), across = delta(l.root, l.tip);
        const float size = reach(l);
        if (length(across) < 1e-3f * size || size < 1e-6f) return last;
        const Vec3 line = normalize(across);
        const auto off = [line](Vec3 v) { return sub(v, mul(line, dot(v, line))); };
        const auto angle = [line](Vec3 from, Vec3 to) { return core::detmath::atan2f(dot(cross(from, to), line), dot(from, to)); };
        // the animated side; a limb close to straight keeps the one its upper bone had
        Vec3 side = off(upper);
        if (const float missing = kStraight * size - length(side); missing > 0) {
            const Vec3 kept = normalize(last.live ? off(qrotate(model(l.root).r, last.side)) : preferred(l, line));
            side = add(side, mul(kept, missing));
            if (dot(side,side) < 1e-12f) side = kept;
        }
        side = normalize(side);
        const Vec3 wanted = off(sub(goal.model.t, model(l.root).t));
        const float away = length(wanted);
        Vec3 aim = away > 1e-5f * size ? normalize(wanted) : side;
        const float pace = detail::kTurnRate * seconds;
        if (last.live) {  // the goal's side moves at a joint's pace, slower close to the line, where a small step of the goal is a wide turn
            const Vec3 before = normalize(off(qrotate(qfrom_to(last.line, line), last.aim)));
            const float most = pace * std::min(1.0f, away / (kNear * size));
            aim = qrotate(qaxis_angle(line, std::clamp(angle(before, aim), -most, most)), before);
        }
        const float share = unit(goal.position_weight) * limits[l.root].mobility, loose = limits[l.tip].mobility;
        // a joint that takes a part of the turn, or whose range ends, goes on past the half turn, where the short way would throw it to the
        // other side; past three quarters it comes back. A free one that takes all goes the short way: its rounds are the tip's alone
        const auto [from, to] = free_turn(l.root, line);
        const bool limited = limits[l.root].angle < 3.14159265f;
        float turn = angle(side, aim), was = last.turn, stood = last.held, rounds = last.rounds;
        if (share >= 1 && !limited) {
            const float whole = std::round(stood / kRound);
            was -= whole * kRound, stood -= whole * kRound, rounds += whole;
        }
        const float on = turn + std::round((was - turn) / kRound) * kRound;
        if (last.live && (share < 1 || (limited && on >= from && on <= to))) turn = on;
        const bool back = std::abs(turn) > .75f * kRound;
        if (back) turn -= std::copysign(kRound, turn);
        // a limited joint stops at its limit, and passes from one end of its range to the other at the same pace
        float held = turn;
        if (held < from || held > to || back || (last.live && stood != was)) {
            held = std::clamp(held, from, to);
            if (last.live && std::abs(held - stood) > pace) held = std::clamp(stood + std::copysign(pace, held - stood), from, to);
        }
        if (last.live && loose > 0 && loose < 1) along = detail::turn_on(held, stood, rounds, pace) * share * (1 - loose);
        else along = held * share * (1 - loose), rounds = 0;
        const BendMemory::Limb now{line, aim, qrotate(qconj(model(l.root).r), side), turn, held, rounds, {}, {}, true, false};
        if (share > 0) apply(l.root, qaxis_angle(line, held * share));
        return now;
    }

    // The bend goal of a solved limb and its tip's rotation, worked out whole before the tip's limit cuts it.
    void finish(std::size_t limb, const BendMemory& last, BendMemory* memory) {
        const Limb& l = limbs[limb];
        const IkTarget &goal = goals[kTips + limb], &own = goals[l.tip];
        const BendMemory::Limb& was = last.limbs[limb];
        if (!has(l.tip)) return;
        const bool bends = goal.position_weight > 0 && has(l.root) && has(l.bend);
        if (!bends && !was.cut) return orient(l.tip);
        const float mobility = limits[l.tip].mobility, weight = mobility * unit(own.rotation_weight);
        Quat wanted = model(l.tip).r;
        float along = 0;
        BendMemory::Limb now;
        if (bends) now = swivel(l, goal, was, last.seconds, along);
        const Quat to_rest = qconj(p.skeleton->rest[index(l.tip)].r);
        const Quat& local = p.local[index(l.tip)].r;
        now.asked = qnormalize(qmul(to_rest, local));
        if (mobility > 0) {
            if (weight > 0) {
                const Quat turn = qmul(own.model.r, qconj(wanted));
                wanted = qmul(weight < 1 ? qnlerp({}, turn, weight) : turn, wanted);
            }
            if (bends) wanted = qmul(qaxis_angle(now.line, along * (1 - weight)), wanted);
            now.asked = qnormalize(qmul(now.asked, qmul(qconj(model(l.tip).r), wanted)));
            apply(l.tip, qmul(wanted, qconj(model(l.tip).r)));
        }
        now.tip = qnormalize(qmul(to_rest, local));
        now.cut = bends && limits[l.tip].angle < 3.14159265f && qangle(now.asked) > limits[l.tip].angle;
        if (was.cut || (was.live && now.cut)) pass(l.tip, was, now, detail::kTurnRate * last.seconds);
        if (memory) memory->limbs[limb] = now;
    }

    // Past half a turn from rest the nearest end of a tip's range is the other one: the tip goes there through the range, at a joint's pace
    // on top of what it was asked to turn.
    void pass(Joint tip, const BendMemory::Limb& was, BendMemory::Limb& now, float pace) {
        // straight in the turn's vector, which stays in the range; a turn is at most half / sin(half) times as long there
        const float angle = limits[tip].angle, half = std::max(1e-3f, angle * .5f);
        const Vec3 from = turn_vector(was.tip), step = sub(turn_vector(now.tip), from);
        const float far = length(step), most = pace + qangle(qmul(qconj(was.asked), now.asked)) * half / core::detmath::sinf(half);
        if (far <= most) return;
        const Vec3 at = add(from, mul(step, most / far));
        now.tip = qaxis_angle(at, std::min(length(at), angle));
        now.cut = true;
        p.local[index(tip)].r = qnormalize(qmul(p.skeleton->rest[index(tip)].r, now.tip));
        update(tip);
    }
};
}  // namespace

FullBodyRig::FullBodyRig(const Skeleton& rig, const Avatar* avatar) {
    bones.fill(-1);
    if (rig.parents.size() != rig.size()) return;
    if (avatar) forward = facing(*avatar);
    for (std::size_t j = 0; j < Count; ++j) {
        const int mapped = avatar ? avatar->bone_of(slots[j]) : -1;
        bones[j] = mapped >= 0 ? rig.find(avatar->skeleton.names[static_cast<std::size_t>(mapped)]) : rig.find(slots[j]);
    }
    for (std::size_t j = 0; j < Count; ++j)
        if (j != Hips && !below(rig, bones[j], bones[Hips])) bones[j] = -1;
    for (const auto& l : limbs)
        if (!below(rig, bones[l.tip], bones[l.bend]) || !below(rig, bones[l.bend], bones[l.root])) bones[l.bend] = -1;
    if (bones[Hips] < 0) return;
    // Keep only paths to mapped joints, including unmapped links between them.
    static_assert(Count < 32);
    std::vector<std::uint32_t> masks(rig.size());
    for (std::size_t j = 0; j < Count; ++j)
        if (bones[j] >= 0) masks[static_cast<std::size_t>(bones[j])] |= 1u << j;
    constexpr auto needed = 1u << Count;
    const auto hips = static_cast<std::size_t>(bones[Hips]);
    for (std::size_t i = masks.size(); i-- > hips + 1;)
        if (masks[i]) masks[static_cast<std::size_t>(rig.parents[i])] |= needed;
    chain.reserve(static_cast<std::size_t>(std::count_if(masks.begin(), masks.end(), [](auto mask) { return mask != 0; })));
    for (std::size_t i = hips; i < masks.size(); ++i) {
        if (!masks[i]) continue;
        if (i != hips) masks[i] |= masks[static_cast<std::size_t>(rig.parents[i])];
        chain.push_back({i, masks[i] & ~needed});
    }
}

void full_body_ik(PoseSpace& pose, const FullBodyRig& rig, const FullBodyIk& settings, const IkTargets& targets,
                  std::span<const float> contacts, FullBodyRig::JointMask simulated, BendMemory* memory) {
    JAGE_PROFILE_ZONE("animation.full_body_ik", "animation");
    const BendMemory last = memory ? *memory : BendMemory{};
    if (memory) memory->limbs = {};
    if (!settings.enabled || rig.bones[Rig::Hips] < 0 || !pose.skeleton || pose.model.size() != pose.skeleton->size() || pose.local.size() != pose.model.size()) return;
    if (pose.skeleton->rest.size() != pose.model.size() || pose.skeleton->parents.size() != pose.model.size()) return;
    for (const int bone : rig.bones) if (bone >= 0 && static_cast<std::size_t>(bone) >= pose.model.size()) return;
    if (simulated[Rig::Hips]) return;
    if (simulated.any()) for (const auto& l : limbs) {
        if (!simulated[l.root] && !simulated[l.bend] && !simulated[l.tip] && (l.shoulder == Rig::Count || !simulated[l.shoulder])) continue;
        simulated[l.root] = simulated[l.bend] = simulated[l.tip] = true;
        if (l.shoulder != Rig::Count) simulated[l.shoulder] = true;
    }
    Solver s{pose, rig, {}, targets, {}, {}, std::clamp(settings.max_shift, 0.0f, 2.0f), simulated};
    float influence = 0;
    for (std::size_t i = 0; i < kTips; ++i) {
        const auto j = static_cast<Joint>(i);
        if (!s.has(j)) continue;
        auto& g = s.goals[i];
        influence = std::max({influence, unit(g.position_weight), unit(g.rotation_weight)});
        if (j == Rig::LeftFoot || j == Rig::RightFoot) s.foot_goal(j, contacts);
        else g.model.t = lerp(s.model(j).t, g.model.t, unit(g.position_weight));
    }
    for (std::size_t i = 0; i < std::size(limbs); ++i)
        if (s.has(limbs[i].root) && s.has(limbs[i].bend) && s.has(limbs[i].tip)) influence = std::max(influence, unit(targets[kTips + i].position_weight));
    if (influence <= 0 && std::none_of(last.limbs.begin(), last.limbs.end(), [](const BendMemory::Limb& l) { return l.cut; })) return;
    for (const IkJoint& rule : settings.joints) {
        const auto name = schema::intern_text(rule.slot);
        const auto it = std::find(slots.begin(), slots.end(), name);
        if (it == slots.end()) continue;
        const auto j = static_cast<Joint>(it - slots.begin());
        if (!s.has(j)) continue;
        float angle = std::clamp(rule.max_angle, 0.0f, 180.0f) * (3.14159265f / 180);
        if (influence < 1) {
            const auto b = s.index(j);
            const float animated = qangle(qnormalize(qmul(qconj(pose.skeleton->rest[b].r), pose.local[b].r)));
            angle += (1 - influence) * std::max(0.0f, animated - angle);
        }
        s.limits[j] = {angle, 1-unit(rule.stiffness)};
    }
    if (influence <= 0) {
        for (std::size_t i = 0; i < std::size(limbs); ++i) if (last.limbs[i].cut) s.finish(i, last, memory);
        return pose.build();
    }
    if (!settings.joints.empty()) {
        for (std::size_t i = 0; i < Rig::Count; ++i) {
            const auto j = static_cast<Joint>(i);
            if (s.has(j)) s.limit(j);
        }
        s.update(Rig::Hips);
    }
    s.origin = s.model(Rig::Hips).t;
    s.orient_hips();
    if (s.goals[Rig::Hips].position_weight > 0) s.move_hips(sub(s.goals[Rig::Hips].model.t, s.origin));
    s.balance(std::clamp<std::uint8_t>(settings.iterations, 1, 16));
    for (std::size_t i = 0; i < std::size(limbs); ++i) {
        const Limb& l = limbs[i];
        if (s.goals[l.tip].on_other_hand) continue;
        if (s.active(l)) {
            auto& g = s.goals[l.tip];
            if (l.shoulder == Rig::Count) g.model.t = lerp(s.model(l.tip).t, g.model.t, g.position_weight);
            s.bend(l);
        }
        s.finish(i, last, memory);
    }
    for (std::size_t i = 0; i < std::size(limbs); ++i) {
        const Limb& l = limbs[i];
        auto& g = s.goals[l.tip];
        if (!g.on_other_hand || !s.has(l.tip) || l.shoulder == Rig::Count) continue;
        const auto other = l.tip == Rig::LeftHand ? Rig::RightHand : Rig::LeftHand;
        if (!s.has(other)) continue;
        const Bone grip = compose(s.model(other), g.offset);
        g.model.t = lerp(s.model(l.tip).t, grip.t, unit(g.position_weight));
        g.model.r = grip.r;
        if (s.active(l)) s.bend(l);
        s.finish(i, last, memory);
    }
    if (s.has(Rig::Head)) s.orient(Rig::Head);
    pose.build();
}

}  // namespace jage::animation
