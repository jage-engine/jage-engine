#include "jage/animation/posture.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "jage/animation/full_body_ik.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

using jage::animation::BodyPlace, jage::animation::BodySide, jage::animation::PosturePart;

JAGE_ENUM(BodySide, {"None", 0}, {"Left", 1}, {"Right", 2}, {"Both", 3});
JAGE_ENUM(BodyPlace, {"Belly", 0}, {"Chest", 1}, {"LeftSide", 2}, {"RightSide", 3}, {"LowerBack", 4}, {"Neck", 5}, {"Head", 6}, {"LeftShoulder", 7}, {"RightShoulder", 8},
          {"LeftUpperArm", 9}, {"RightUpperArm", 10}, {"LeftThigh", 11}, {"RightThigh", 12}, {"LeftKnee", 13}, {"RightKnee", 14});

JAGE_STRUCT_IMPL(PosturePart, 1) {
    JAGE_FIELD(forward).doc("degrees the trunk bends forward, below zero back");
    JAGE_FIELD(side).doc("degrees the trunk bends to its right, below zero to its left");
    JAGE_FIELD(turn).doc("degrees the trunk turns to its right, below zero to its left");
    JAGE_FIELD(head_forward).doc("degrees neck and head bend forward, beside the trunk");
    JAGE_FIELD(head_side).doc("degrees neck and head bend to their right, beside the trunk");
    JAGE_FIELD(head_turn).doc("degrees neck and head turn to their right, beside the trunk");
    JAGE_FIELD(head_level).doc("0 to 1: how much of the trunk's bend neck and head take back; at 1 the eyes stay ahead");
    JAGE_FIELD(hips_lower).doc("how far the hips go down, of the leg's length; the knees bend, the feet stay");
    JAGE_FIELD(hangs).doc("the arm that hangs down by its own weight and swings with the body");
    JAGE_FIELD(hang).doc("0 to 1: how much it hangs, 0 leaves it to the animation");
    JAGE_FIELD(hand).doc("the hand that is held to a place of the body");
    JAGE_FIELD(to).doc("the place it is held to");
    JAGE_FIELD(hold).doc("0 to 1: how far the hand goes there");
    JAGE_FIELD(offset).doc("moves the hand from that place: to the figure's right, up and forward, of the leg's length");
}
namespace jage::animation {
namespace {
constexpr float kDegree = 3.14159265f / 180.0f;
constexpr Vec3 kUp{0, 1, 0};
const Bone& at(const PoseSpace& p, int bone) { return p.model[static_cast<std::size_t>(bone)]; }
Vec3 point_of(const Bone& space, Vec3 v) { return add(space.t, qrotate(space.r, mul(space.s, v))); }

// The turn that takes `along` to `to_along` and `side` as near to `to_side` as that leaves.
Quat turn_onto(Vec3 along, Vec3 side, Vec3 to_along, Vec3 to_side) {
    const Quat first = qfrom_to(along, to_along);
    const Vec3 is = qrotate(first, side), flat = sub(to_side, mul(to_along, dot(to_side, to_along))), own = sub(is, mul(to_along, dot(is, to_along)));
    if (dot(flat, flat) < 1e-8f || dot(own, own) < 1e-8f) return first;
    const Vec3 a = normalize(own), b = normalize(flat);
    const float angle = static_cast<float>(core::detmath::atan2(static_cast<double>(dot(cross(a, b), to_along)), static_cast<double>(dot(a, b))));
    return qnormalize(qmul(qaxis_angle(to_along, angle), first));
}
void keep_limit(PoseSpace& p, int bone, std::span<const JointLimit> limits) {
    for (const JointLimit& l : limits) {
        if (l.bone != bone) continue;
        const auto b = static_cast<std::size_t>(bone);
        p.local[b].r = limited(l, p.skeleton->rest[b].r, p.local[b].r);
        p.build();
    }
}
void turn_bone(PoseSpace& p, int bone, Quat by, std::span<const JointLimit> limits) {
    p.set_model_rotation(bone, qmul(by, at(p, bone).r));
    keep_limit(p, bone, limits);
}
}  // namespace

bool PostureDrawn::bends() const noexcept {
    return dot(trunk, trunk) > 0 || dot(head, head) > 0 || lower != 0 || dot(sway, sway) > 0;
}

void add_posture(PostureDrawn& out, const PosturePart& p, float s, float w) noexcept {
    if (!(w > 0)) return;
    out.trunk = add(out.trunk, mul(Vec3{p.forward.at(s), p.side.at(s), p.turn.at(s)}, w * kDegree));
    out.head = add(out.head, mul(Vec3{p.head_forward.at(s), p.head_side.at(s), p.head_turn.at(s)}, w * kDegree));
    out.level = std::max(out.level, std::clamp(p.head_level.at(s), 0.0f, 1.0f) * w);
    out.lower += p.hips_lower.at(s) * w;
    const float hang = std::clamp(p.hang.at(s), 0.0f, 1.0f) * w, hold = std::clamp(p.hold.at(s), 0.0f, 1.0f) * w;
    for (std::uint8_t arm = 0; arm < 2; ++arm) {
        const unsigned side = 1u << arm;
        if ((static_cast<unsigned>(p.hangs) & side) != 0) out.hang[arm] = std::max(out.hang[arm], hang);
        if ((static_cast<unsigned>(p.hand) & side) == 0 || hold <= 0) continue;
        if (out.held == out.holds.size()) {  // the lowest goes
            std::rotate(out.holds.begin(), out.holds.begin() + 1, out.holds.end());
            --out.held;
        }
        out.holds[out.held++] = {arm, p.to, hold, {p.offset.x, p.offset.y, p.offset.z}};
    }
}

void add_sway(PostureDrawn& out, const BalancePart& p, float s, float w, double seconds, std::uint32_t seed) noexcept {
    const float most = p.sway.at(s) * w * kDegree;
    if (most == 0) return;
    // two waves that never meet again, forward and aside each at its own place in them
    const double turn = 6.283185307179586 * seconds / static_cast<double>(std::max(0.2f, p.sway_seconds));
    const auto wave = [&](std::uint32_t shift) {
        const double begin = static_cast<double>((seed >> shift) & 0xffu) * (6.283185307179586 / 256);
        return static_cast<float>(0.7 * core::detmath::sin(turn + begin) + 0.3 * core::detmath::sin(1.618 * turn + 2 * begin));
    };
    out.sway = add(out.sway, Vec3{0.6f * most * wave(0), most * wave(8), 0});
}

std::string_view body_place_name(BodyPlace place) noexcept { return schema::EnumTraits<BodyPlace>::entries[static_cast<std::size_t>(place)].name; }
static_assert(std::size(schema::EnumTraits<BodyPlace>::entries) == kBodyPlaces);

BodyRig body_rig(const Skeleton& sk, const FullBodyRig& roles, std::span<const GaitLeg> legs, std::span<const SkinPlace> skin) {
    BodyRig r;
    sk.to_model(sk.rest, r.rest);
    const auto bone = [&](FullBodyRig::Joint j) { return roles.bones[j]; };
    const auto place = [&](int b) { return r.rest[static_cast<std::size_t>(b)].t; };
    r.hips = bone(FullBodyRig::Hips);
    r.neck = bone(FullBodyRig::Neck);
    r.head = bone(FullBodyRig::Head);
    r.front = roles.forward;
    for (const auto j : {FullBodyRig::Spine, FullBodyRig::Chest, FullBodyRig::UpperChest}) if (bone(j) >= 0) r.spine.push_back(bone(j));
    float count = 0;
    for (const GaitLeg& l : legs) if (l.foot >= 0) { r.legs.push_back(l); r.leg += l.length; count += 1; }
    r.leg = count > 0 ? r.leg / count : r.hips >= 0 ? place(r.hips).y : 0;
    for (std::size_t i = 0; i < 2; ++i) {
        BodyArm& a = r.arms[i];
        a.shoulder = bone(i == 0 ? FullBodyRig::LeftShoulder : FullBodyRig::RightShoulder);
        a.upper = bone(i == 0 ? FullBodyRig::LeftUpperArm : FullBodyRig::RightUpperArm);
        a.lower = bone(i == 0 ? FullBodyRig::LeftLowerArm : FullBodyRig::RightLowerArm);
        a.hand = bone(i == 0 ? FullBodyRig::LeftHand : FullBodyRig::RightHand);
        if (a.upper < 0 || a.lower < 0 || a.hand < 0) { a = {}; continue; }
        const Vec3 fore = sub(place(a.hand), place(a.lower));
        a.length = length(sub(place(a.lower), place(a.upper))) + length(fore);
        if (!(length(fore) > 1e-5f)) { a = {}; continue; }
        // a rest pose holds its palms down with the arms out, inward with the arms down; the hand's own axes: x to the fingers, y out of the palm
        const Vec3 fingers = normalize(fore), left = cross(kUp, r.front);
        const Vec3 inward = mul(left, i == 0 ? -1.0f : 1.0f);
        Vec3 palm = add(mul(kUp, -1.0f), mul(inward, 0.3f));
        palm = sub(palm, mul(fingers, dot(palm, fingers)));
        a.hand_axes = qnormalize(qmul(qconj(r.rest[static_cast<std::size_t>(a.hand)].r), turn_onto({1, 0, 0}, {0, 1, 0}, fingers, palm)));
        a.palm = 0.42f * length(fore);
    }
    for (const SkinPlace& s : skin) {
        if (s.place == "Palm") { r.arms[0].thick = s.left; r.arms[1].thick = s.right; continue; }
        for (std::size_t p = 0; p < kBodyPlaces; ++p) if (body_place_name(static_cast<BodyPlace>(p)) == s.place) r.skin[p].push_back({s.bone.empty() ? -1 : sk.find(s.bone), {s.left, s.right}});
    }
    return r;
}

BodyPart body_part_of(const Skeleton& sk, std::span<const int> roles, int bone) {
    using R = FullBodyRig;
    for (; bone >= 0; bone = sk.parents[static_cast<std::size_t>(bone)]) {
        for (std::size_t j = 0; j < roles.size(); ++j) {
            if (roles[j] != bone) continue;
            switch (static_cast<R::Joint>(j)) {
                case R::Hips: return BodyPart::Hips;
                case R::Spine: case R::Chest: case R::UpperChest: return BodyPart::Spine;
                case R::Neck: case R::Head: return BodyPart::Head;
                case R::LeftShoulder: case R::LeftUpperArm: case R::LeftLowerArm: case R::LeftHand: return BodyPart::LeftArm;
                case R::RightShoulder: case R::RightUpperArm: case R::RightLowerArm: case R::RightHand: return BodyPart::RightArm;
                case R::LeftUpperLeg: case R::LeftLowerLeg: case R::LeftFoot: return BodyPart::LeftLeg;
                case R::RightUpperLeg: case R::RightLowerLeg: case R::RightFoot: return BodyPart::RightLeg;
                case R::Count: break;
            }
        }
    }
    return BodyPart::Hips;
}

void draw_posture(PoseSpace& p, const BodyRig& rig, const PostureDrawn& d, std::span<const JointLimit> limits, Quat turned) {
    if (!d.bends()) return;
    const Vec3 front = qrotate(turned, rig.front), left = cross(kUp, front);
    const auto bent = [&](Vec3 angles, float share) {
        return qnormalize(qmul(qaxis_angle(kUp, -angles.z * share), qmul(qaxis_angle(front, angles.y * share), qaxis_angle(left, angles.x * share))));
    };
    if (rig.hips >= 0 && (d.lower != 0 || dot(d.sway, d.sway) > 0)) {
        struct Foot { Bone target; Vec3 pole; };
        std::array<Foot, kMostLegs> feet;
        const std::size_t count = std::min(rig.legs.size(), feet.size());
        for (std::size_t i = 0; i < count; ++i) feet[i] = {at(p, rig.legs[i].foot), knee_pole(p, rig.legs[i].foot)};
        Bone hips = at(p, rig.hips);
        const float high = count > 0 ? rig.leg : 0;
        hips.t = add(hips.t, add(mul(front, d.sway.x * high), mul(left, -d.sway.y * high)));
        hips.t.y -= std::clamp(d.lower, -0.1f, 0.6f) * high;
        // no higher than its legs reach the ground
        const Bone was = at(p, rig.hips);
        float over = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const Vec3 thigh = at(p, rig.legs[i].thigh).t, foot = feet[i].target.t;
            const float long_enough = std::max(0.998f * rig.legs[i].length, length(sub(thigh, foot)));
            const Vec3 off = sub(add(thigh, sub(hips.t, was.t)), foot);
            over = std::max(over, off.y - std::sqrt(std::max(0.0f, long_enough * long_enough - off.x * off.x - off.z * off.z)));
        }
        hips.t.y -= over;
        p.set_model(rig.hips, hips);
        for (std::size_t i = 0; i < count; ++i) (void)limb_ik(p, rig.legs[i].foot, ChainGoal{feet[i].target.t, feet[i].target.r, 1, 1, feet[i].pole}, limits);
    }
    // the neck takes half of a turn of the head
    const auto turn_head = [&](Quat to) {
        if (rig.neck >= 0) turn_bone(p, rig.neck, qnlerp(Quat{}, qmul(to, qconj(at(p, rig.head).r)), 0.5f), limits);
        turn_bone(p, rig.head, qmul(to, qconj(at(p, rig.head).r)), limits);
    };
    // the head takes `back` of the bend, a sway wholly
    const auto bend = [&](Vec3 trunk, float back) {
        if (!(dot(trunk, trunk) > 0) || rig.spine.empty()) return;
        const Quat was = rig.head >= 0 ? at(p, rig.head).r : Quat{}, share = bent(trunk, 1 / static_cast<float>(rig.spine.size()));
        for (const int b : rig.spine) turn_bone(p, b, share, limits);
        if (back > 0 && rig.head >= 0) turn_head(qnlerp(at(p, rig.head).r, was, back));
    };
    bend(d.trunk, std::clamp(d.level, 0.0f, 1.0f));
    bend(mul(d.sway, 0.5f), 1);
    if (dot(d.head, d.head) > 0 && rig.head >= 0) turn_head(qmul(bent(d.head, 1), at(p, rig.head).r));
}

bool body_spot(const Skeleton& sk, const BodyRig& rig, std::size_t arm, BodyPlace place, BodySpot& out) {
    if (rig.arms[arm].hand < 0 || rig.hips < 0) return false;
    const float leg = rig.leg, own = arm == 0 ? 1.0f : -1.0f;  // the hand's side, 1 left
    const Vec3 left = cross(kUp, rig.front);
    out = {};
    const auto rested = [&](int b) { return rig.rest[static_cast<std::size_t>(b)].t; };
    const auto axes = [&](float l, float u, float f) { return add(add(mul(left, l), mul(kUp, u)), mul(rig.front, f)); };
    // `off` and `deep` in lengths of a leg
    const auto body = [&](int on, Vec3 base, Vec3 off, Vec3 normal, float deep, Vec3 along) {
        if (on < 0) return false;
        out = {on, add(base, mul(off, leg)), normalize(normal), along, deep * leg};
        return true;
    };
    const auto limb = [&](int first, int second, float share, float deep, Vec3 out_of, Vec3 fingers) {
        if (first < 0 || second < 0) return false;
        const Vec3 a = rested(first), whole = sub(rested(second), a), bone = normalize(whole);
        out = {first, add(a, mul(whole, share)), normalize(sub(out_of, mul(bone, dot(out_of, bone)))),
               add(mul(bone, dot(fingers, kUp) < 0 ? 1.0f : 0.0f), sub(fingers, mul(bone, dot(fingers, bone)))), deep * leg};
        return true;
    };
    const auto leg_of = [&](float side) -> const GaitLeg* { for (const GaitLeg& l : rig.legs) if (l.side == side) return &l; return nullptr; };
    const auto on_leg = [&](float side, float share, float deep, Vec3 out_of, Vec3 fingers) {
        const GaitLeg* l = leg_of(side);
        return l != nullptr && limb(l->thigh, sk.parents[static_cast<std::size_t>(l->foot)], share, deep, out_of, fingers);
    };
    const int low = !rig.spine.empty() ? rig.spine.front() : rig.hips, high = !rig.spine.empty() ? rig.spine.back() : rig.hips;
    const Vec3 waist = mul(add(rested(rig.hips), rested(high)), 0.5f);
    bool there = false;
    switch (place) {
        case BodyPlace::Belly: there = body(low, waist, axes(0.02f * own, 0, 0), axes(0, 0, 1), 0.14f, axes(-own, -0.1f, 0)); break;
        case BodyPlace::Chest: there = body(high, rested(high), axes(-0.05f * own, 0.08f, 0), axes(0, 0.1f, 1), 0.15f, axes(-own, 0.45f, 0)); break;
        case BodyPlace::LeftSide: case BodyPlace::RightSide: {
            const float side = place == BodyPlace::LeftSide ? 1.0f : -1.0f;
            there = body(low, waist, {}, axes(side, 0, 0.35f), 0.165f, side == own ? axes(0, -0.2f, 1) : axes(0.35f * side, -0.1f, -1));
            break;
        }
        case BodyPlace::LowerBack: there = body(low, waist, axes(0.05f * own, -0.05f, 0), axes(0, 0, -1), 0.14f, axes(-own, -0.3f, 0)); break;
        case BodyPlace::Neck: {
            const int b = rig.neck >= 0 ? rig.neck : rig.head;
            there = b >= 0 && body(b, rested(b), axes(0, 0.03f, 0.02f), axes(own, 0, 0.4f), 0.07f, axes(0, -0.2f, -1));
            break;
        }
        case BodyPlace::Head: there = rig.head >= 0 && body(rig.head, rested(rig.head), axes(0, 0.1f, 0), axes(own, 0.1f, 0.3f), 0.1f, axes(0, 1, -0.5f)); break;
        case BodyPlace::LeftShoulder: case BodyPlace::RightShoulder: {
            const std::size_t i = place == BodyPlace::LeftShoulder ? 0 : 1;
            const int b = rig.arms[i].upper;
            const float side = i == 0 ? 1.0f : -1.0f;
            there = i != arm && b >= 0 && body(rig.arms[i].shoulder >= 0 ? rig.arms[i].shoulder : high, rested(b), {}, axes(0, 0.7f, 0.7f), 0.07f, axes(side, 0.35f, -0.35f));
            break;
        }
        case BodyPlace::LeftUpperArm: case BodyPlace::RightUpperArm: {
            const std::size_t i = place == BodyPlace::LeftUpperArm ? 0 : 1;
            there = i != arm && limb(rig.arms[i].upper, rig.arms[i].lower, 0.5f, 0.06f, axes(0, 0.2f, 1), axes(i == 0 ? 1.0f : -1.0f, 0.3f, 0));
            break;
        }
        case BodyPlace::LeftThigh: case BodyPlace::RightThigh: {
            const float side = place == BodyPlace::LeftThigh ? 1.0f : -1.0f;
            there = on_leg(side, 0.35f, 0.1f, axes(side == own ? 0.5f * side : 0.0f, 0, 1), axes(-0.35f * own, -1, 0));
            break;
        }
        case BodyPlace::LeftKnee: case BodyPlace::RightKnee: there = on_leg(place == BodyPlace::LeftKnee ? 1.0f : -1.0f, 0.95f, 0.075f, axes(0, 0, 1), axes(-0.2f * own, -1, 0)); break;
    }
    if (!there) return false;
    out.along = normalize(sub(out.along, mul(out.normal, dot(out.along, out.normal))));
    if (const auto& skin = rig.skin[static_cast<std::size_t>(place)]; !skin.empty()) {
        if (skin.front().out[arm] > 0) out.out = skin.front().out[arm];
        if (skin.front().bone >= 0) out.on = skin.front().bone;
    }
    return true;
}

namespace {
// Where an arm that does not reach a place holds its hand instead: on the way there, on the skin.
bool nearer_place(BodyPlace place, std::size_t arm, BodyPlace& out) {
    if (place == BodyPlace::LeftKnee) out = BodyPlace::LeftThigh;
    else if (place == BodyPlace::RightKnee) out = BodyPlace::RightThigh;
    else if (place == (arm == 0 ? BodyPlace::RightSide : BodyPlace::LeftSide)) out = BodyPlace::Belly;
    else return false;
    return true;
}
}  // namespace

bool place_on_body(const PoseSpace& p, const BodyRig& rig, std::size_t arm, BodyPlace place, Vec3 offset, Bone& out) {
    const BodyArm& a = rig.arms[arm];
    const Vec3 left = cross(kUp, rig.front);
    const Vec3 off = mul(add(add(mul(left, -offset.x), mul(kUp, offset.y)), mul(rig.front, offset.z)), rig.leg);
    // a place as it is posed: it goes with its bone
    const auto posed = [&](BodyPlace which, BodySpot& s) {
        if (!body_spot(*p.skeleton, rig, arm, which, s)) return false;
        const auto turned = [&](int bone) { return qnormalize(qmul(at(p, bone).r, qconj(rig.rest[static_cast<std::size_t>(bone)].r))); };
        const auto moved = [&](int bone, Vec3 point) { return add(at(p, bone).t, qrotate(turned(bone), add(sub(point, rig.rest[static_cast<std::size_t>(bone)].t), off))); };
        const BodySpot rested = s;
        s.base = moved(s.on, rested.base);
        s.normal = qrotate(turned(s.on), rested.normal);
        s.along = qrotate(turned(s.on), rested.along);
        // where the trunk bends, skin of another bone may stand out by now
        for (const BodyRig::Skin& skin : rig.skin[static_cast<std::size_t>(which)])
            if (skin.bone >= 0 && skin.out[arm] > 0) s.out = std::max(s.out, dot(sub(moved(skin.bone, add(rested.base, mul(rested.normal, skin.out[arm]))), s.base), s.normal));
        return true;
    };
    const auto hand_at = [&](const BodySpot& s) {
        const Vec3 palm = add(s.base, mul(s.normal, s.out + (a.thick > 0 ? a.thick : 0.02f * rig.leg)));
        return Bone{sub(palm, mul(s.along, a.palm)), qnormalize(qmul(turn_onto({1, 0, 0}, {0, 1, 0}, s.along, mul(s.normal, -1.0f)), qconj(a.hand_axes))), out.s};
    };
    BodySpot spot;
    if (!posed(place, spot)) return false;
    const Vec3 shoulder = at(p, a.upper).t;
    const float reach = 0.995f * a.length;
    const auto reached = [&](const Bone& hand) { return length(sub(hand.t, shoulder)) <= reach; };
    out = hand_at(spot);
    if (reached(out)) return true;
    BodyPlace nearer{};
    BodySpot before;
    if (nearer_place(place, arm, nearer) && posed(nearer, before)) {
        const auto between = [&](float u) {
            BodySpot s = spot;
            s.base = lerp(spot.base, before.base, u);
            s.normal = normalize(lerp(spot.normal, before.normal, u));
            s.along = lerp(spot.along, before.along, u);
            s.along = normalize(sub(s.along, mul(s.normal, dot(s.along, s.normal))));
            s.out = spot.out + (before.out - spot.out) * u;
            return hand_at(s);
        };
        out = hand_at(before);
        if (reached(out)) {
            float beyond = 0, there = 1;
            for (int k = 0; k < 8; ++k) { const float middle = 0.5f * (beyond + there); (reached(between(middle)) ? there : beyond) = middle; }
            out = between(there);
            return true;
        }
        spot = before;
    }
    // it stops before the place, as far over the skin as it would lie there, not in the body between
    const float ahead = dot(sub(out.t, shoulder), spot.normal), wide = reach * reach - ahead * ahead;
    const Vec3 middle = add(shoulder, mul(spot.normal, ahead)), to = sub(out.t, middle);
    if (wide > 0 && dot(to, to) > 0) out.t = add(middle, mul(to, std::sqrt(wide) / length(to)));
    return true;
}

namespace {
constexpr float kSwingStep = 1.0f / 120, kMostSwing = 0.9f;
Vec3 way_of(Vec3 v) { const float far = length(v); return far > 1e-5f ? mul(v, 1 / far) : Vec3{0, -1, 0}; }
constexpr float kHungUpper = -0.15f, kHungFore = 0.16f;  // radians forward: how the two hang at rest
// Two weights, elbow and hand, in even steps whatever the frame rate. They drag on the joint above them, not on the air; the muscles of a loose elbow pull it a little forward and it never bends back.
void swing(ArmSwing& s, Vec3 way, Vec3 forward, float upper, float fore) {
    constexpr float kGravity = 9.81f, kShoulderDrag = 2.5f, kElbowDrag = 3.5f, kTone = 25, kBend = 0.55f, kLeastBend = 0.04f, kMostBend = 0.93f;
    const auto ahead_of = [&](Vec3 one) { return way_of(sub(forward, mul(one, dot(forward, one)))); };
    const Vec3 elbow = s.elbow, hand = s.hand, before = way_of(sub(elbow, s.shoulder)), ahead = ahead_of(before);
    s.shoulder = add(s.shoulder, mul(way, kSwingStep));
    const Vec3 pull = mul(ahead, kTone * (kBend - dot(way_of(sub(hand, elbow)), ahead)) * fore), slower = mul(sub(s.hand_speed, s.elbow_speed), kElbowDrag);
    const Vec3 elbow_speed = add(s.elbow_speed, mul(sub(add(Vec3{0, -kGravity, 0}, mul(slower, 0.5f)), add(mul(sub(s.elbow_speed, way), kShoulderDrag), pull)), kSwingStep));
    const Vec3 hand_speed = add(s.hand_speed, mul(add(sub(Vec3{0, -kGravity, 0}, slower), pull), kSwingStep));
    s.elbow = add(elbow, mul(elbow_speed, kSwingStep));
    s.hand = add(hand, mul(hand_speed, kSwingStep));
    for (int k = 0; k < 4; ++k) {
        const Vec3 between = sub(s.hand, s.elbow);
        const float far = length(between);
        if (far > 1e-5f) { const Vec3 half = mul(between, 0.5f * (far - fore) / far); s.elbow = add(s.elbow, half); s.hand = sub(s.hand, half); }
        const Vec3 one = way_of(sub(s.elbow, s.shoulder)), over = ahead_of(one);
        s.elbow = add(s.shoulder, mul(one, upper));
        Vec3 two = way_of(sub(s.hand, s.elbow));
        const float bend = dot(two, over), kept = std::clamp(bend, kLeastBend, kMostBend);
        if (bend != kept) two = way_of(add(two, mul(over, kept - bend)));
        s.hand = add(s.elbow, mul(two, fore));
    }
    s.elbow_speed = mul(sub(s.elbow, elbow), 1 / kSwingStep);
    s.hand_speed = mul(sub(s.hand, hand), 1 / kSwingStep);
}
}  // namespace

void draw_arms(PoseSpace& p, const BodyRig& rig, const PostureDrawn& d, std::array<ArmSwing, 2>& swings, const Bone& to_world, float seconds, std::array<float, 2> kept, std::span<const JointLimit> limits) {
    const Vec3 left = cross(kUp, rig.front);
    const int chest = !rig.spine.empty() ? rig.spine.back() : rig.hips;
    for (std::size_t i = 0; i < 2; ++i) {
        const BodyArm& a = rig.arms[i];
        ArmSwing& s = swings[i];
        const float hang = d.hang[i] * kept[i];
        if (a.hand < 0 || hang <= 0 || chest < 0) { s.on = false; continue; }
        const auto rested = [&](int b) { return rig.rest[static_cast<std::size_t>(b)]; };
        const Quat face = qtwist(qmul(at(p, chest).r, qconj(rested(chest).r)), kUp);
        const Vec3 aside = qrotate(face, mul(left, i == 0 ? 1.0f : -1.0f)), ahead = qrotate(face, rig.front);
        const Vec3 shoulder = point_of(to_world, at(p, a.upper).t);
        const float scale = std::abs(to_world.s.y), upper = length(sub(rested(a.lower).t, rested(a.upper).t)), fore = a.length - upper;
        const Vec3 forward = qrotate(to_world.r, ahead);
        if (!s.on || seconds > 0.25f || length(sub(shoulder, s.shoulder)) > 4 * a.length * scale) {
            const auto hung = [&](float angle, float far) { return add(mul(forward, core::detmath::sinf(angle) * far), Vec3{0, -core::detmath::cosf(angle) * far, 0}); };
            const Vec3 elbow = add(shoulder, hung(kHungUpper, upper * scale));
            s = {elbow, add(elbow, hung(kHungFore, fore * scale)), {}, {}, shoulder, 0, true, true};
        }
        const float time = std::max(0.0f, seconds) + s.left_over;
        const int steps = static_cast<int>(time / kSwingStep);
        s.left_over = time - static_cast<float>(steps) * kSwingStep;
        const Vec3 way = time > 0 ? mul(sub(shoulder, s.shoulder), 1 / time) : Vec3{};
        // it was there before it began to hang: it goes along with the shoulder
        if (s.fresh && steps > 0) s.elbow_speed = s.hand_speed = way, s.fresh = false;
        for (int k = 0; k < steps; ++k) swing(s, way, forward, upper * scale, fore * scale);
        // from the world into the pose, never into the hip beside it
        const Vec3 upper_way = way_of(qrotate(qconj(to_world.r), sub(s.elbow, s.shoulder))), fore_way = way_of(qrotate(qconj(to_world.r), sub(s.hand, s.elbow)));
        float hip = 0;
        for (const GaitLeg& l : rig.legs) hip = std::max(hip, std::abs(dot(sub(rested(l.thigh).t, rested(rig.hips).t), left)));
        const float wide = std::abs(dot(sub(rested(a.upper).t, rested(rig.hips).t), left));
        const float clear = std::clamp((hip + 0.12f * rig.leg - wide) / a.length, 0.06f, 0.35f);
        const auto kept_off = [&](Vec3 to, float least) {
            const float out = std::clamp(dot(to, aside), least, kMostSwing), on = std::clamp(dot(to, ahead), -kMostSwing, kMostSwing);
            return normalize(add(add(mul(aside, out), mul(ahead, on)), mul(kUp, -std::sqrt(std::max(0.05f, 1 - out * out - on * on)))));
        };
        const Vec3 one = kept_off(upper_way, clear), two = kept_off(fore_way, std::max(-0.2f, (clear * a.length - dot(one, aside) * upper) / fore));
        const Quat hung = qmul(qfrom_to(normalize(qrotate(face, sub(rested(a.lower).t, rested(a.upper).t))), one), face), bent_on = qmul(qfrom_to(normalize(qrotate(hung, sub(rested(a.hand).t, rested(a.lower).t))), two), hung);
        const auto lay = [&](int bone, Quat wanted) {
            p.set_model_rotation(bone, qnlerp(at(p, bone).r, qmul(wanted, rested(bone).r), hang));
            keep_limit(p, bone, limits);
        };
        lay(a.upper, hung);
        lay(a.lower, bent_on);
        lay(a.hand, bent_on);
    }
    for (std::size_t k = 0; k < d.held; ++k) {
        const PostureDrawn::Hold& h = d.holds[k];
        const float weight = h.weight * kept[h.arm];
        const BodyArm& a = rig.arms[h.arm];
        Bone goal;
        if (weight <= 0 || !place_on_body(p, rig, h.arm, h.to, h.offset, goal)) continue;
        const Quat turned = chest >= 0 ? qmul(at(p, chest).r, qconj(rig.rest[static_cast<std::size_t>(chest)].r)) : Quat{};
        const Vec3 aside = mul(left, h.arm == 0 ? 1.0f : -1.0f);
        (void)limb_ik(p, a.hand, ChainGoal{goal.t, {}, weight, 0, knee_pole(p, a.hand)}, limits);
        // the elbow out and down, before the chest where the hand goes across it; the hand where it is
        const Vec3 over = qrotate(qconj(turned), sub(at(p, a.hand).t, at(p, chest >= 0 ? chest : rig.hips).t));
        const float across = std::clamp(0.5f - dot(over, aside) / (0.35f * a.length), 0.0f, 1.0f);
        const Vec3 pole = qrotate(turned, normalize(add(add(aside, mul(kUp, -0.7f)), mul(rig.front, -0.35f + 2.2f * across))));
        const Vec3 shoulder = at(p, a.upper).t, line = sub(at(p, a.hand).t, shoulder);
        if (dot(line, line) > 1e-10f) {
            const Vec3 axis = normalize(line), bend = sub(at(p, a.lower).t, shoulder);
            const Vec3 is = sub(bend, mul(axis, dot(bend, axis))), to = sub(pole, mul(axis, dot(pole, axis)));
            if (dot(is, is) > 1e-10f && dot(to, to) > 1e-6f) {
                const float angle = static_cast<float>(core::detmath::atan2(static_cast<double>(dot(cross(is, to), axis)), static_cast<double>(dot(is, to))));
                turn_bone(p, a.upper, qaxis_angle(axis, angle * weight), limits);
            }
        }
        p.set_model_rotation(a.hand, qnlerp(at(p, a.hand).r, goal.r, weight));
    }
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
