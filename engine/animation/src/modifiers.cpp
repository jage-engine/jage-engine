#include "jage/animation/modifiers.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "foot_placement.hpp"
#include "jage/animation/ik.hpp"
#include "jage/core/detmath.hpp"

namespace jage::animation {
namespace {
float acos_clamped(float x) { return static_cast<float>(core::detmath::acos(static_cast<double>(std::clamp(x, -1.0f, 1.0f)))); }
Vec3 to_world_point(const Bone& w, Vec3 p) { return add(w.t, qrotate(w.r, mul(w.s, p))); }
Vec3 to_model_point(const Bone& w, Vec3 p) { const Bone inv = inverse(w); return add(inv.t, qrotate(inv.r, mul(inv.s, p))); }
Vec3 closest_on_segment(Vec3 a, Vec3 b, Vec3 p) {
    const Vec3 ab = sub(b, a);
    const float d = dot(ab, ab);
    const float t = d > 1e-12f ? std::clamp(dot(sub(p, a), ab) / d, 0.0f, 1.0f) : 0.0f;
    return add(a, mul(ab, t));
}
}  // namespace

void PoseSpace::build() { skeleton->to_model(local, model); }

void PoseSpace::build_from(int bone) {
    for (std::size_t i = bone < 0 ? 0 : static_cast<std::size_t>(bone); i < model.size(); ++i) {
        const int parent = skeleton->parents[i];
        model[i] = parent < 0 ? local[i] : compose(model[static_cast<std::size_t>(parent)], local[i]);
    }
}

void PoseSpace::set_model(int bone, const Bone& mb) {
    if (bone < 0 || static_cast<std::size_t>(bone) >= local.size()) return;
    const int parent = skeleton->parents[static_cast<std::size_t>(bone)];
    local[static_cast<std::size_t>(bone)] = parent < 0 ? mb : compose(inverse(model[static_cast<std::size_t>(parent)]), mb);
    build_from(bone);
}

void PoseSpace::set_model_rotation(int bone, Quat rotation) {
    if (bone < 0 || static_cast<std::size_t>(bone) >= local.size()) return;
    Bone mb = model[static_cast<std::size_t>(bone)];
    mb.r = qnormalize(rotation);
    set_model(bone, mb);
}

void two_bone_ik(PoseSpace& p, int tip, Vec3 target, const Quat* tip_rotation, Vec3 pole, float weight) {
    if (tip < 0 || weight <= 0) return;
    const int mid = p.skeleton->parents[static_cast<std::size_t>(tip)];
    if (mid < 0) return;
    const int root = p.skeleton->parents[static_cast<std::size_t>(mid)];
    if (root < 0) return;
    const Vec3 a = p.model[static_cast<std::size_t>(root)].t, b = p.model[static_cast<std::size_t>(mid)].t, c = p.model[static_cast<std::size_t>(tip)].t;
    const Vec3 t = lerp(c, target, std::clamp(weight, 0.0f, 1.0f));
    const float lab = length(sub(b, a)), lcb = length(sub(c, b));
    if (lab < 1e-6f || lcb < 1e-6f) return;
    const float lat = std::clamp(length(sub(t, a)), 1e-4f, lab + lcb - 1e-4f);
    const float ac_ab_0 = acos_clamped(dot(normalize(sub(c, a)), normalize(sub(b, a))));
    const float ba_bc_0 = acos_clamped(dot(normalize(sub(a, b)), normalize(sub(c, b))));
    const float ac_at_0 = acos_clamped(dot(normalize(sub(c, a)), normalize(sub(t, a))));
    const float ac_ab_1 = acos_clamped((lcb * lcb - lab * lab - lat * lat) / (-2 * lab * lat));
    const float ba_bc_1 = acos_clamped((lat * lat - lab * lab - lcb * lcb) / (-2 * lab * lcb));
    Vec3 axis0 = cross(sub(c, a), pole);
    if (dot(axis0, axis0) < 1e-10f) axis0 = cross(sub(c, a), sub(b, a));
    if (dot(axis0, axis0) < 1e-10f) axis0 = {1, 0, 0};
    axis0 = normalize(axis0);
    Vec3 axis1 = cross(sub(c, a), sub(t, a));
    const bool turn = dot(axis1, axis1) > 1e-12f;
    axis1 = turn ? normalize(axis1) : axis0;
    const Quat ra = p.model[static_cast<std::size_t>(root)].r, rb = p.model[static_cast<std::size_t>(mid)].r;
    const Quat r0 = qaxis_angle(qrotate(qconj(ra), axis0), ac_ab_1 - ac_ab_0);
    const Quat r1 = qaxis_angle(qrotate(qconj(rb), axis0), ba_bc_1 - ba_bc_0);
    const Quat r2 = turn ? qaxis_angle(qrotate(qconj(ra), axis1), ac_at_0) : Quat{};
    Bone& lr = p.local[static_cast<std::size_t>(root)];
    Bone& lm = p.local[static_cast<std::size_t>(mid)];
    lr.r = qnormalize(qmul(lr.r, qmul(r2, r0)));
    lm.r = qnormalize(qmul(lm.r, r1));
    p.build_from(root);
    if (tip_rotation != nullptr) p.set_model_rotation(tip, qnlerp(p.model[static_cast<std::size_t>(tip)].r, *tip_rotation, std::clamp(weight, 0.0f, 1.0f)));
}

void adjust_bones(const Skeleton& skeleton, Pose& local, std::span<const BoneAdjustment> bones, float weight) {
    weight = std::clamp(weight, 0.0f, 1.0f);
    if (weight <= 0) return;
    for (const BoneAdjustment& a : bones) {
        if (a.bone < 0 || static_cast<std::size_t>(a.bone) >= local.size()) continue;
        Bone& b = local[static_cast<std::size_t>(a.bone)];
        b.t = add(b.t, mul(a.offset, weight));
        b.r = qnormalize(qmul(b.r, qnlerp({}, a.rotation, weight)));
        const Vec3 scale = lerp(Vec3{1, 1, 1}, a.scale, weight);
        b.s = mul(b.s, scale);
        if (a.scale_children || (scale.x == 1 && scale.y == 1 && scale.z == 1)) continue;
        const Vec3 undo{scale.x != 0 ? 1 / scale.x : 0, scale.y != 0 ? 1 / scale.y : 0, scale.z != 0 ? 1 / scale.z : 0};
        for (std::size_t i = static_cast<std::size_t>(a.bone) + 1; i < local.size(); ++i) if (skeleton.parents[i] == a.bone) local[i].s = mul(local[i].s, undo);
    }
}

void look_at(PoseSpace& p, std::span<const int> chain, std::span<const float> shares, Vec3 forward_axis, Vec3 target, float clamp_radians, float weight) {
    if (chain.empty() || weight <= 0) return;
    float total = 0;
    for (std::size_t i = 0; i < chain.size(); ++i) {
        const int bone = chain[i];
        if (bone < 0) continue;
        const Bone& m = p.model[static_cast<std::size_t>(bone)];
        const Vec3 forward = qrotate(m.r, forward_axis);
        const Vec3 want = sub(target, m.t);
        if (dot(want, want) < 1e-8f) continue;
        Quat turn = qfrom_to(forward, want);
        const float angle = qangle(turn);
        const float room = std::max(0.0f, clamp_radians - total);
        if (angle > room && angle > 1e-6f) turn = qnlerp(Quat{}, turn, room / angle);
        const float share = std::clamp((i < shares.size() ? shares[i] : 1.0f) * weight, 0.0f, 1.0f);
        const Quat applied = qnlerp(Quat{}, turn, share);
        total += qangle(applied);
        p.set_model_rotation(bone, qmul(applied, m.r));
    }
}

Vec3 knee_pole(const PoseSpace& p, int foot) {
    const int knee = p.skeleton->parents[static_cast<std::size_t>(foot)];
    const int thigh = knee >= 0 ? p.skeleton->parents[static_cast<std::size_t>(knee)] : -1;
    if (thigh < 0) return {0, 0, 1};
    const Vec3 a = p.model[static_cast<std::size_t>(thigh)].t, b = p.model[static_cast<std::size_t>(knee)].t, c = p.model[static_cast<std::size_t>(foot)].t;
    const Vec3 line = sub(c, a);
    const float l2 = dot(line, line);
    const Vec3 off = l2 > 1e-12f ? sub(sub(b, a), mul(line, dot(sub(b, a), line) / l2)) : Vec3{};
    return dot(off, off) > 1e-8f ? normalize(off) : qrotate(p.model[static_cast<std::size_t>(knee)].r, Vec3{0, 0, 1});
}

void orientation_warp(PoseSpace& p, int hips, std::span<const int> spine, float radians, float spine_counter) {
    if (hips < 0 || static_cast<std::size_t>(hips) >= p.model.size() || radians == 0) return;
    const Vec3 up{0, 1, 0};
    Bone hb = p.model[static_cast<std::size_t>(hips)];
    hb.r = qnormalize(qmul(qaxis_angle(up, radians), hb.r));
    p.set_model(hips, hb);
    int bones = 0;
    for (const int b : spine) if (b >= 0) ++bones;
    const float counter = std::clamp(spine_counter, 0.0f, 1.0f);
    if (bones == 0 || counter <= 0) return;
    const Quat back = qaxis_angle(up, -radians * counter / static_cast<float>(bones));
    for (const int b : spine) if (b >= 0) p.set_model_rotation(b, qmul(back, p.model[static_cast<std::size_t>(b)].r));
}

void pin_limb(PoseSpace& p, int tip, Vec3 target, float weight, std::span<const JointLimit> limits) {
    if (tip < 0 || weight <= 0) return;
    (void)limb_ik(p, tip, ChainGoal{target, {}, weight, 0, knee_pole(p, tip)}, limits);
}

float stride_warp(PoseSpace& p, int hips, std::span<const int> feet, Vec3 direction, float ratio, float max_pelvis_drop, float raise) {
    direction.y = 0;
    if (hips < 0 || static_cast<std::size_t>(hips) >= p.model.size() || ratio == 1 || dot(direction, direction) < 1e-12f) return 0;
    direction = normalize(direction);
    struct Leg { int foot; Vec3 target; Quat rotation; Vec3 pole; };
    std::array<Leg, 4> legs{};
    std::size_t count = 0;
    float drop = 0, low = p.model[static_cast<std::size_t>(hips)].t.y;
    for (const int foot : feet) if (foot >= 0) low = std::min(low, p.model[static_cast<std::size_t>(foot)].t.y);
    for (const int foot : feet) {
        if (foot < 0 || count == legs.size()) continue;
        const int knee = p.skeleton->parents[static_cast<std::size_t>(foot)];
        const int thigh = knee >= 0 ? p.skeleton->parents[static_cast<std::size_t>(knee)] : -1;
        if (thigh < 0) continue;
        const Vec3 f = p.model[static_cast<std::size_t>(foot)].t, t = p.model[static_cast<std::size_t>(thigh)].t;
        const Vec3 target = add(f, mul(direction, dot(f, direction) * (ratio - 1)));
        // the drop that keeps this leg's animated reach over the longer horizontal offset
        const Vec3 was = sub(f, t), now = sub(target, t);
        const float flat_was = was.x * was.x + was.z * was.z, flat_now = now.x * now.x + now.z * now.z;
        const float height = t.y - f.y;
        if (height > 0 && flat_now > flat_was) {
            const float keep = dot(was, was) - flat_now;
            constexpr float kAir = 0.2f;  // a foot this share of the hips' height above the other one carries nothing
            const float air = std::clamp((f.y - low) / std::max(1e-6f, kAir * (t.y - low)), 0.0f, 1.0f);
            drop = std::max(drop, (height - (keep > 0 ? std::sqrt(keep) : 0.0f)) * (1 - air * air * (3 - 2 * air)));
        }
        legs[count++] = Leg{foot, target, p.model[static_cast<std::size_t>(foot)].r, knee_pole(p, foot)};
    }
    drop = std::min(drop, std::max(0.0f, max_pelvis_drop));
    if (drop != raise) {
        Bone hb = p.model[static_cast<std::size_t>(hips)];
        hb.t.y += raise - drop;
        p.set_model(hips, hb);
    }
    for (std::size_t i = 0; i < count; ++i) two_bone_ik(p, legs[i].foot, legs[i].target, &legs[i].rotation, legs[i].pole, 1);
    return drop;
}

float FootLockState::influence() const noexcept {
    const float u = std::clamp(weight, 0.0f, 1.0f);
    return u * u * (3 - 2 * u);
}

float FootLockState::step_lift(const FootLockSettings& s) const noexcept { return stepping ? s.step_height * 4 * weight * (1 - weight) : 0.0f; }

namespace {
float turned_by(const Bone& animated, const FootLockState& st) { return qangle(qtwist(qmul(animated.r, qconj(st.rotation)), Vec3{0, 1, 0})); }

// How far aside of `goal` a foot comes down so that it stands on its own side of `other`, by half the width the pose has between the two at least.
Vec3 aside(Vec3 goal, Vec3 other, float width, const FootLockSettings& s) {
    const float over = dot(sub(goal, other), s.across), lacks = 0.5f * std::abs(width) - (width < 0 ? -over : over);
    return lacks > 0 ? mul(s.across, width < 0 ? -lacks : lacks) : Vec3{};
}
}  // namespace

void foot_step(std::span<FootLockState> feet, std::span<const Bone> pose, std::span<const float> contacts, const Bone& to_world, const FootLockSettings& s, float dt) {
    if (feet.size() != pose.size() || contacts.size() != feet.size() || dt <= 0) return;
    constexpr float kStill = 0.1f;  // metres a second of the clip's foot
    FootLockState* worst = nullptr;
    const float way = length(s.ahead);
    float most = 0;
    bool standing = true;
    const auto kept = [&](std::size_t i) {
        Vec3 all{};
        const Vec3 own = compose(to_world, pose[i]).t;
        for (std::size_t j = 0; j < feet.size(); ++j)
            if (j != i && feet[j].planted && !feet[j].stepping) all = add(all, aside(add(own, s.ahead), feet[j].position, dot(sub(own, compose(to_world, pose[j]).t), s.across), s));
        return all;
    };
    for (std::size_t i = 0; i < feet.size(); ++i) {
        FootLockState& st = feet[i];
        const bool holds = st.planted && contacts[i] > 0.5f && length(sub(pose[i].t, st.pose)) * to_world.s.y <= kStill * dt;
        st.still = holds ? st.still + dt : 0.0f;
        st.pose = pose[i].t;
        standing = standing && !st.stepping && st.still >= s.stand;
        if (!st.planted) continue;
        const Bone animated = compose(to_world, pose[i]);
        const float far = s.step_distance > 0 ? std::min(length(sub(animated.t, st.position)), length(sub(add(animated.t, s.ahead), st.position))) / s.step_distance : 0.0f;
        const float round = s.step_turn > 0 ? turned_by(animated, st) / s.step_turn : 0.0f;
        const bool goes = dot(st.beside, st.beside) > 1e-6f && dot(kept(i), kept(i)) == 0;  // the other foot has made room since
        const float asks = std::max({far, round, goes ? 2.0f : 0.0f});
        if (asks <= 1) continue;
        // of two feet pushed the same way the one nearer to the end of the way steps first
        const float score = asks + (way > 0 ? dot(sub(animated.t, to_world.t), s.ahead) / (way * std::max(1e-3f, s.step_distance)) : 0.0f);
        if (worst == nullptr || score > most) { most = score; worst = &st; }
    }
    if (standing && worst != nullptr) worst->stepping = true;
    for (std::size_t i = 0; i < feet.size(); ++i) if (feet[i].stepping) feet[i].beside = kept(i); else if (!feet[i].planted) feet[i].beside = {};
}

namespace {
// a plant or a release moves the held lift at once: the shown lift keeps its offset from the clip and lets the jump go over `blend_out`
float carried_lift(FootLockState& st, float clip, float target, bool changed, const FootLockSettings& s, float dt) {
    if (changed && st.placed && s.blend_out > 0) {
        st.carry = clip + (st.lift - st.clip_lift) - target;
        st.carry_weight = 1;
    } else if (st.carry_weight > 0) {
        st.carry_weight = s.blend_out > 0 ? std::max(0.0f, st.carry_weight - std::max(0.0f, dt) / s.blend_out) : 0.0f;
    }
    const float u = st.carry_weight;
    const float shown = std::max(0.0f, target + st.carry * u * u * (3 - 2 * u));
    st.lift = shown;
    st.clip_lift = clip;
    st.placed = true;
    return shown;
}

// A leg as the roll over the toes needs it: the toes in the foot's own space and their height in the clip, the hip in the world and how far the leg reaches.
// `flat` is how far they are below the ankle when the avatar stands.
struct Leg { bool toes = false; Vec3 ball{}, hip{}; float height = 0, reach = 0, flat = 0; };

constexpr float kFlat = 0.001f;  // metres of the toes' height that a foot may be off and still counts as flat

// how far the toes are below the ankle of a foot turned like this
float toes_below(Quat foot, const Leg& leg, Vec3 scale) { return -compose(Bone{{}, foot, scale}, Bone{leg.ball, {}, {1, 1, 1}}).t.y; }

Leg leg_of(const PoseSpace& p, int foot, int toes, const Bone& to_world) {
    if (toes < 0 || static_cast<std::size_t>(toes) >= p.model.size()) return {.height = p.model[static_cast<std::size_t>(foot)].t.y * to_world.s.y};
    const auto parent = [&](int b) { return b < 0 ? -1 : p.skeleton->parents[static_cast<std::size_t>(b)]; };
    const int knee = parent(foot), hip = parent(knee);
    if (hip < 0) return {};
    const auto at = [&](int b) { return p.model[static_cast<std::size_t>(b)].t; };
    Leg leg{true, compose(inverse(p.model[static_cast<std::size_t>(foot)]), Bone{at(toes), {}, {1, 1, 1}}).t, compose(to_world, Bone{at(hip), {}, {1, 1, 1}}).t,
            at(toes).y * to_world.s.y, (length(sub(at(knee), at(hip))) + length(sub(at(foot), at(knee)))) * to_world.s.y};
    Quat stands = p.skeleton->rest[static_cast<std::size_t>(foot)].r;
    for (int up = knee; up >= 0; up = parent(up)) stands = qmul(p.skeleton->rest[static_cast<std::size_t>(up)].r, stands);
    leg.flat = toes_below(qnormalize(stands), leg, mul(to_world.s, p.model[static_cast<std::size_t>(foot)].s));
    return leg;
}

// The lift of a released foot on its way back to a clip place farther off than a step: an arc over the fade, less what the clip lifts it itself (`clip`).
float released_lift(FootLockState& st, float clip, const FootLockSettings& s, float dt) {
    if (s.release_height <= 0) return 0;
    const bool far = !st.planted && !st.stepping && st.offset.x * st.offset.x + st.offset.z * st.offset.z > s.step_distance * s.step_distance;
    const float arc = far ? s.release_height * 4 * st.weight * (1 - st.weight) : 0.0f;
    const float falls = s.release_height * 4 * std::max(0.0f, dt) / std::max(1e-3f, s.blend_out);  // a plant on the way ends the arc, not in one frame
    st.cleared = std::max({0.0f, arc - std::max(0.0f, clip), st.cleared - falls});
    return st.cleared;
}

// A foot that came down on its heel or its toes comes flat with the clip: it pitches alone, about the toes when it stands on them.
void come_flat(const Bone& animated, FootLockState& st, const Leg& leg, float step) {
    constexpr float kFastest = 15;  // radians a second
    const Vec3 was = compose(Bone{{}, st.rotation, animated.s}, Bone{leg.ball, {}, {1, 1, 1}}).t;
    const float below = -was.y, clip = toes_below(animated.r, leg, animated.s), reach = length(was), out = std::sqrt(was.x * was.x + was.z * was.z);
    if (std::abs(clip - leg.flat) >= std::abs(below - leg.flat) || out < 0.1f * reach) return;
    const float want = below > leg.flat ? std::max(clip, leg.flat) : std::min(clip, leg.flat), most = kFastest * step * reach;
    if (std::abs(want - below) <= kFlat) return;
    const float to = std::clamp(want + std::copysign(kFlat, below - want), below - most, below + most);
    const float level = std::sqrt(std::max(0.0f, reach * reach - to * to)) / out;
    const Vec3 now{was.x * level, -to, was.z * level};
    st.rotation = qnormalize(qmul(qfrom_to(mul(was, 1 / reach), mul(now, 1 / reach)), st.rotation));
    if (below > leg.flat) st.position = add(st.position, sub(was, now));
}

// How far a held foot still has to rise so that toes it stands on are no lower than in the clip's stance and the avatar's.
float toes_lack(const FootLockState& st, const Leg& leg, const Bone& held, float foot_height, float lift) {
    if (!leg.toes || st.influence() <= 0) return 0;
    const float stands = std::min(st.toe_low, foot_height - leg.flat);
    return std::max(0.0f, stands - kFlat - (foot_height + lift - toes_below(held.r, leg, held.s))) * st.influence();
}

// Turns the foot about the toes that stand; false once they leave the ground in the clip, the leg is stretched or the time is over.
bool roll_on(const Bone& animated, FootLockState& st, const Leg& leg, const FootLockSettings& s, float step) {
    constexpr float kLongest = 0.25f, kOff = 0.02f, kStretched = 0.998f;  // seconds, metres the clip lifts the toes, share of the leg
    st.rolled += step;
    if (!leg.toes || st.rolled > kLongest || leg.height > st.toe_height + kOff) return false;
    const Bone foot{{}, qnormalize(qmul(st.turn, animated.r)), animated.s};
    const Vec3 ankle = sub(st.toe, compose(foot, Bone{leg.ball, {}, {1, 1, 1}}).t), offset = sub(ankle, animated.t);
    if (length(sub(ankle, leg.hip)) > leg.reach * kStretched || length(offset) > s.max_distance) return false;
    st.offset = offset;
    return true;
}

Bone lock_target(const Bone& posed, FootLockState& st, bool contact, const FootLockSettings& s, float dt, const Leg& leg = {}) {
    const Bone animated = st.stepping ? Bone{add(add(posed.t, s.ahead), st.beside), posed.r, posed.s} : posed;
    // the foot as the state shows it: towards the lock while planted, by a fading offset from the animation after it
    auto shown = [&](float w) {
        if (st.planted) return Bone{lerp(animated.t, st.position, w), qnlerp(animated.r, st.rotation, w), animated.s};
        return Bone{add(animated.t, mul(st.offset, w)), qnlerp(animated.r, qmul(st.turn, animated.r), w), animated.s};
    };
    auto release = [&] {
        st.offset = sub(st.position, animated.t);
        st.turn = qnormalize(qmul(st.rotation, qconj(animated.r)));
        st.planted = st.rolling = false;
    };
    const float step = std::max(0.0f, dt);
    if (st.stepping) {
        if (st.planted) release();
        st.weight = std::max(0.0f, st.weight - step / std::max(1e-3f, s.step_seconds));
        if (st.weight > 0) return shown(st.influence());
        st.stepping = false;
    }
    if (!contact) {
        if (st.planted) {
            const bool rolls = leg.toes && st.weight >= 1;
            release();
            st.toe = compose(Bone{st.position, st.rotation, animated.s}, Bone{leg.ball, {}, {1, 1, 1}}).t;
            st.rolling = rolls;
            st.rolled = 0;
        }
        st.broken = false;
    } else if (!st.planted && !st.broken) {
        // planted where the foot is shown: no step at the plant, also on the way back from an earlier lock
        const Bone at = shown(st.influence());
        st.position = at.t;
        st.rotation = at.r;
        st.weight = s.blend_in > 0 && st.weight <= 0 ? 0.0f : 1.0f;
        st.planted = true;
        st.rolling = false;
        st.toe_low = leg.height;
    }
    if (st.planted) {
        st.toe_height = leg.height;
        st.toe_low = std::min(st.toe_low, leg.height);
        if (leg.toes) come_flat(animated, st, leg, step);
    }
    // the foot's turn about the vertical since the plant: its roll from heel to toe is no reason to let go
    const bool turned = st.planted && turned_by(animated, st) > s.max_turn;
    if (turned || (st.planted && std::min(length(sub(animated.t, st.position)), length(sub(add(posed.t, s.ahead), st.position))) > s.max_distance)) {
        // a lock out of reach lets go from no farther than the limit, so the leg is not drawn after it
        release();
        const float away = length(st.offset);
        if (away > s.max_distance) st.offset = mul(st.offset, std::max(0.0f, s.max_distance) / away);
        st.broken = true;
    }
    st.rolling = st.rolling && roll_on(animated, st, leg, s, step);
    if (st.planted) st.weight = s.blend_in > 0 ? std::min(1.0f, st.weight + step / s.blend_in) : 1.0f;
    else if (!st.rolling) st.weight = s.blend_out > 0 ? std::max(0.0f, st.weight - step / s.blend_out) : 0.0f;
    return st.weight > 0 ? shown(st.influence()) : animated;
}
}  // namespace

void foot_lock(PoseSpace& p, FootLockState& st, int foot, bool contact, const Bone& to_world, const FootLockSettings& s, float dt, int toes) {
    if (foot < 0 || static_cast<std::size_t>(foot) >= p.model.size()) return;
    const Bone animated = compose(to_world, p.model[static_cast<std::size_t>(foot)]);
    const Leg leg = leg_of(p, foot, toes, to_world);
    Bone held = lock_target(animated, st, contact, s, dt, leg);
    const float released = released_lift(st, leg.height - st.toe_height, s, dt);
    if (st.weight <= 0 && released <= 0) return;
    held.t = add(held.t, qrotate(to_world.r, Vec3{0, st.step_lift(s) + released, 0}));
    const Bone target = compose(inverse(to_world), held);
    two_bone_ik(p, foot, target.t, &target.r, knee_pole(p, foot), 1);
}

std::uint32_t foot_placement(PoseSpace& p, int hips, std::span<const int> feet, const Bone& to_world, const GroundProbe& probe, const FootSettings& s, std::uint32_t budget, std::span<const float> heights, std::span<float> support, const GroundRig& rig) {
    return detail::place_feet(p, hips, feet, to_world, probe, s, budget, heights, {}, support, rig);
}

namespace {
struct Plant { int foot; std::size_t leg; Vec3 target; Quat rotation; Vec3 animated; };

// how far the hips moved up by `rise` and leaning by `tilt` stand too high for a leg to reach its foot's place, model units
float legs_lack(const PoseSpace& p, std::span<const Plant> plants, const GroundRig& rig, Vec3 body, Quat tilt, float rise) {
    constexpr float kReach = 0.995f;
    float lacks = 0;
    for (const Plant& pl : plants) {
        const auto at = [&](int bone) { return p.model[static_cast<std::size_t>(bone)].t; };
        const auto parent = [&](int bone) { return bone < 0 ? -1 : p.skeleton->parents[static_cast<std::size_t>(bone)]; };
        const int top = pl.leg < rig.legs.size() && !rig.legs[pl.leg].empty() ? rig.legs[pl.leg].front() : parent(parent(pl.foot));
        float reach = 0;
        int bone = pl.foot;
        for (; bone >= 0 && bone != top; bone = parent(bone)) if (parent(bone) >= 0) reach += length(sub(at(bone), at(parent(bone))));
        if (bone < 0) continue;
        const Vec3 way = sub(add(body, qrotate(tilt, sub(at(top), body))), pl.target);
        const float flat = way.x * way.x + way.z * way.z, far = kReach * reach;
        if (flat < far * far) lacks = std::max(lacks, way.y + rise - std::sqrt(far * far - flat));
    }
    return lacks;
}

// the lean of the plane through the ground under the feet, least squares over how far each foot's ground lies above the character's base
Quat ground_tilt(std::span<const Plant> plants, const FootSettings& s) {
    if (plants.size() < 2) return {};
    const float each = 1.0f / static_cast<float>(plants.size());
    float mx = 0, mz = 0, mh = 0;
    for (const Plant& p : plants) { mx += p.animated.x * each; mz += p.animated.z * each; mh += (p.target.y - p.animated.y) * each; }
    float xx = 0, xz = 0, zz = 0, xh = 0, zh = 0;
    for (const Plant& p : plants) {
        const float x = p.animated.x - mx, z = p.animated.z - mz, h = p.target.y - p.animated.y - mh;
        xx += x * x; xz += x * z; zz += z * z; xh += x * h; zh += z * h;
    }
    const float trace = xx + zz, det = xx * zz - xz * xz;
    if (trace < 1e-8f) return {};
    // feet on one line give the slope along it alone
    const bool flat = det < 1e-3f * trace * trace;
    const float dx = flat ? xh / trace : (zz * xh - xz * zh) / det, dz = flat ? zh / trace : (xx * zh - xz * xh) / det;
    Quat lean = qfrom_to(Vec3{0, 1, 0}, Vec3{-dx, 1, -dz});
    const float angle = qangle(lean), limit = std::max(0.0f, s.max_tilt);
    if (angle > limit) lean = qnlerp({}, lean, limit / angle);
    return qnlerp({}, lean, std::clamp(s.body_tilt, 0.0f, 1.0f));
}
}  // namespace

namespace {
constexpr float kRiser = 0.02f, kLifted = 0.01f;      // metres of ground a frame that is a step, metres the clip lifts a swinging foot
constexpr float kAhead = 0.15f, kFarthest = 0.35f;    // seconds and metres it looks ahead for a riser
constexpr float kSteep = 0.5f, kOver = 0.03f;         // a riser's face by the up part of its normal, metres above a tread it is looked for
constexpr float kFit = 0.08f, kRest = 0.5f;           // metres a landing is moved at most, the share of the sole a tread has to carry
constexpr float kSettled = 0.03f;                     // seconds before the landing from which its place stands
constexpr float kClear = 0.005f;                      // metres above the sole at which a riser stops the toes
constexpr float kTip = 0.9f;                          // the points ahead and behind on the sole that keep a foot on its tread
constexpr float kGravity = 9.81f, kEasy = 6;           // m/s2, what the body falls with at most and what it goes down a tread with
constexpr float kRate = 30, kFastest = 2.2f;          // per second: a tread is taken in about 0.15 s; metres a second towards a landing

// How high the ground under a foot lies above the plane last seen there.
float above_plane(Vec3 ground, Vec3 point, Vec3 normal, Vec3 up) {
    const float n = dot(normal, up);
    return n > 0.1f ? dot(sub(ground, point), normal) / n : 0.0f;
}

// Where a foot that comes down at `at` on the plane (`ground`, `normal`) stands clear of the risers and rests on enough of a tread: sets `want` and `on`,
// returns the probes spent and in `top` the tread that carries it.
std::uint32_t fit_sole(GroundState::Step& st, const Sole& sole, float scale, Vec3 at, Vec3 normal, Vec3 up, const GroundProbe& probe, const FootSettings& s, Vec3& top) {
    const float rise = dot(normal, up), front = sole.front * scale, back = sole.back * scale, rest = kRest * (front + back);
    if (rise < kSteep) return 0;
    const Vec3 ground = sub(at, mul(up, dot(sub(at, top), normal) / rise));
    const Vec3 slant = sub(st.along, mul(up, dot(st.along, normal) / rise));  // on the plane, one metre along the sole
    const auto place = [&](float along, float over) { return add(add(ground, mul(slant, along)), mul(up, over)); };
    const auto face = [&](Vec3 from, Vec3 to, float& far) {
        Vec3 hit{}, n{};
        if (!probe(from, to, hit, n) || dot(n, up) > kSteep) return false;
        far = dot(sub(hit, ground), st.along);
        return true;
    };
    const auto put = [&](float move, float on) { st.want = mul(st.along, std::clamp(move, -kFit, kFit)); st.on = on; };
    float edge = 0;
    Vec3 tread{}, slope{0, 1, 0};
    if (face(place(0, kOver), place(front, kOver), edge)) {
        const float over = front - edge, forward = std::max(0.0f, rest - over), stays = st.on > 0.5f * front ? kOver : 0.0f;  // a foot on its way up keeps to it
        const bool found = probe(place(edge + kOver, s.max_step + 2 * kOver), place(edge + kOver, kOver), tread, slope) && dot(slope, up) > kSteep;
        const float height = found ? above_plane(tread, ground, normal, up) : 0.0f;
        // most of the sole over the next tread: that one carries it, the heel over the edge
        if (height > kRiser && height <= s.max_step && forward <= kFit + stays && forward < over + 2 * stays) {
            put(forward, front - 0.5f * (over + forward));
            top = tread;
        } else put(-over, 0);
        return 3;
    }
    const float ball = 0.6f * front;
    const bool level = probe(place(ball, s.probe_height), place(ball, -kOver), tread, slope);
    if (face(place(0, kOver), place(-back, kOver), edge)) { put(back + edge, level ? 0.5f * ball : 0.0f); return 4; }
    if (level) { put(0, 0.5f * ball); return 4; }
    // the front hangs over an edge: back until enough of it rests, or past the edge when that is nearer
    if (!face(place(ball, -kOver), place(0, -kOver), edge)) { put(0, 0); return 5; }
    const float lacks = std::max(0.0f, rest - back - edge);
    if (lacks <= edge + back) put(-lacks, 0.5f * (std::min(edge + lacks, front) - back));
    else put(edge + back, 0);
    return 5;
}

// Metres along `up` the shown ground lies off the probed one; `ride` the character's own way up, `raise` what the ground ahead rises above the one under the foot, `land` the seconds to its landing.
float step_over(GroundState::Step& st, Vec3 at, Vec3 probed, Vec3 hit, Vec3 normal, Vec3 up, float ride, bool held, float raise, float land, float dt) {
    const Vec3 way = sub(at, st.at);
    if (!st.seen || dot(way, way) > 1) st = GroundState::Step{.lift = st.lift, .fit = st.fit, .want = st.want};
    else {
        // an edge under a foot on its way; ground that moves under a still foot and a lift are followed at once
        const Vec3 moved = sub(probed, st.probed), flat = sub(moved, mul(up, dot(moved, up)));
        const float rise = held || dot(flat, flat) < 1e-6f ? 0.0f : above_plane(hit, st.point, st.normal, up);
        const bool lifted = std::abs(rise - ride) <= kRiser && std::abs(ride - st.ride) <= kRiser;  // a body that takes a riser rises for one frame only
        const float jump = std::abs(rise) > kRiser && !lifted ? rise : 0.0f;
        // critically damped towards the ground, and there when the foot lands if that takes no jump
        const float gone = core::detmath::expf(-kRate * dt), push = st.speed + kRate * st.offset, before = st.offset;
        st.offset = (before + push * dt) * gone;
        st.speed = (st.speed - kRate * push * dt) * gone;
        if (const float most = std::max(std::abs(before) * (1 - dt / std::max(1e-6f, land)), std::abs(before) - kFastest * dt); std::abs(st.offset) > most) {
            st.offset = std::copysign(std::max(0.0f, most), st.offset);
            st.speed = dt > 0 ? (st.offset - before) / dt : 0.0f;
        }
        st.offset -= jump + raise - st.raise;
        st.raise = raise;
    }
    st.at = at;
    st.probed = probed;
    st.ride = ride;
    st.point = hit;
    st.normal = normal;
    st.seen = true;
    return st.raise + st.offset;
}
}  // namespace

std::uint32_t detail::place_feet(PoseSpace& p, int hips, std::span<const int> feet, const Bone& to_world, const GroundProbe& probe,
                                 const FootSettings& s, std::uint32_t budget, std::span<const float> heights, const FootLocks& locks,
                                 std::span<float> support, const GroundRig& rig) {
    if (!probe || hips < 0 || static_cast<std::size_t>(hips) >= p.model.size() || feet.empty()) return 0;
    std::array<Plant, 2> pair{};
    std::vector<Plant> extra;
    std::span<Plant> plants = pair;
    if (feet.size() > pair.size()) {
        extra.resize(feet.size());
        plants = extra;
    }
    std::size_t count = 0;
    std::uint32_t spent = 0, ahead_spent = 0;
    float drop = 0, deeper = 0, lands_in = 0;  // the ground a swinging foot comes down on, and in how many seconds
    float carried = 0;                         // the way of the ground under the foot whose ground moves least
    bool carries = false;
    const Vec3 up_world = qrotate(to_world.r, Vec3{0, 1, 0}), went = rig.state != nullptr && rig.state->primed ? sub(to_world.t, rig.state->root) : Vec3{};
    Vec3 slopes{};                             // the normals under the feet, summed
    // how far the character's way of this frame leads up a ground with this normal
    const auto climbs = [&](Vec3 n) { return dot(went, up_world) - dot(went, n) / std::max(0.1f, dot(n, up_world)); };
    // along the ground from a foot's ankle to its toes, none without a toes bone
    const auto sole_way = [&](std::size_t i, Vec3 ankle) {
        if (i >= rig.soles.size() || rig.soles[i].toes < 0) return Vec3{};
        const Vec3 toes = sub(to_world_point(to_world, p.model[static_cast<std::size_t>(rig.soles[i].toes)].t), to_world_point(to_world, ankle));
        const Vec3 flat = sub(toes, mul(up_world, dot(toes, up_world)));
        return dot(flat, flat) > 1e-6f ? normalize(flat) : Vec3{};
    };
    if (rig.state != nullptr && rig.state->feet.size() != feet.size()) rig.state->feet.assign(feet.size(), {});
    if (rig.state != nullptr && rig.state->steps.size() != feet.size()) rig.state->steps.assign(feet.size(), {});
    for (std::size_t i = 0; i < feet.size(); ++i) {
        const int foot = feet[i];
        if (foot < 0 || static_cast<std::size_t>(foot) >= p.model.size()) continue;
        const Bone& pose = p.model[static_cast<std::size_t>(foot)];
        GroundState::Step* const st = rig.state != nullptr ? &rig.state->steps[i] : nullptr;
        Bone animated = compose(to_world, pose);
        if (st != nullptr) animated.t = add(animated.t, st->fit);
        FootLockState* lock = i < locks.states.size() && i < locks.contacts.size() ? &locks.states[i] : nullptr;
        GroundState::Foot* memory = !lock && rig.state != nullptr ? &rig.state->feet[i] : nullptr;
        if (!lock && spent >= budget && !(memory != nullptr && memory->found)) continue;
        Bone goal = animated;
        const bool was_planted = lock && lock->planted;
        const Leg bones = lock ? leg_of(p, foot, i < rig.soles.size() ? rig.soles[i].toes : -1, to_world) : Leg{};
        if (lock) goal = lock_target(animated, *lock, locks.contacts[i] > 0.5f, locks.settings, locks.dt, bones);
        const float lift = std::max(0.0f, (i < heights.size() ? heights[i] : pose.t.y) * to_world.s.y - s.foot_height);
        const float depth = s.probe_depth + lift;  // below the foot as it stands: a swing over a lower tread keeps its ground
        Vec3 hit{}, normal{0, 1, 0}, probed = goal.t;
        bool found = false;
        if (spent < budget) {
            ++spent;
            if (st != nullptr && st->on != 0) probed = add(goal.t, mul(st->along, st->on));
            found = probe(add(probed, mul(up_world, s.probe_height)), sub(probed, mul(up_world, depth)), hit, normal);
            // Only the standing ray chooses the support. A look ahead can hit another body.
            if (i < locks.supports.size() && locks.last_hit != nullptr)
                locks.supports[i] = {.body = found ? *locks.last_hit : 0, .sampled = found};
            // the tread that carries the foot, its plane under the ankle
            if (found && st != nullptr && st->on != 0) hit = sub(goal.t, mul(up_world, dot(sub(goal.t, hit), normal) / std::max(0.1f, dot(normal, up_world))));
            // a foot whose carrying point left the edge keeps its tread: a standing one while its tip is over it, one that leaves while its heel is
            const bool stands = (lock != nullptr && lock->influence() > 0) || lift <= kLifted, leaves = lift > kLifted && !(lock != nullptr && lock->planted);
            if (st != nullptr && !leaves) st->keeps = true;
            if (found && st != nullptr && st->seen && i < rig.soles.size() && rig.soles[i].toes >= 0 && ahead_spent < rig.ahead) {
                const float fell = above_plane(hit, st->bare, st->bare_normal, up_world), ride = dot(sub(to_world.t, st->from), up_world);
                const Vec3 toes = sub(to_world_point(to_world, p.model[static_cast<std::size_t>(rig.soles[i].toes)].t), to_world_point(to_world, pose.t));
                const Vec3 flat = sub(toes, mul(up_world, dot(toes, up_world)));
                for (const bool heel : {false, true}) {
                    if (!(fell < -kRiser && fell - ride < -kRiser && dot(flat, flat) > 1e-6f) || (heel ? !(leaves && st->keeps) : !stands) || ahead_spent >= rig.ahead) continue;
                    const float tip = kTip * (heel ? -rig.soles[i].back : rig.soles[i].front) * to_world.s.y;
                    const Vec3 along = normalize(flat), over = add(goal.t, mul(along, tip));
                    Vec3 tread{}, slope{0, 1, 0};
                    ++ahead_spent;
                    if (probe(add(over, mul(up_world, s.probe_height)), sub(over, mul(up_world, depth)), tread, slope) && std::abs(above_plane(tread, st->bare, st->bare_normal, up_world)) <= kRiser) {
                        st->along = along;
                        if (!heel) st->on = tip;
                        normal = st->bare_normal;
                        hit = sub(goal.t, mul(up_world, dot(sub(goal.t, st->bare), normal) / std::max(0.1f, dot(normal, up_world))));
                        break;
                    }
                }
                if (leaves && std::abs(above_plane(hit, st->bare, st->bare_normal, up_world)) > kRiser) st->keeps = false;
            }
            if (lock) {
                lock->grounded = found;
                if (found) { lock->ground = hit; lock->normal = normal; }
            }
            if (memory != nullptr) *memory = {hit, normal, to_world.t, found};
        } else if (const GroundState::Foot last = lock ? GroundState::Foot{lock->ground, lock->normal, to_world.t, lock->grounded} : memory != nullptr ? *memory : GroundState::Foot{};
                   last.found && dot(last.normal, up_world) > 0.1f) {
            // the plane of the last support under the goal, moved along with the character, no further away than a probe finds it
            const float above = dot(sub(goal.t, add(last.point, sub(to_world.t, last.from))), last.normal) / dot(last.normal, up_world);
            hit = sub(goal.t, mul(up_world, above));
            normal = last.normal;
            found = above >= -s.probe_height && above <= depth;
        }
        const Vec3 bare = hit, bare_normal = normal;
        const auto rest = [&](Vec3& at, Vec3& slope, bool sole) { if (rig.rest != nullptr) (*rig.rest)(i, sole, at, slope); };
        if (found) {
            rest(hit, normal, true);
            float shown_lift = lock && lock->planted ? lift * (1 - lock->influence()) : lift;
            if (lock) {
                shown_lift = carried_lift(*lock, lift, shown_lift, lock->planted != was_planted, locks.settings, locks.dt);
                shown_lift += lock->step_lift(locks.settings) + released_lift(*lock, bones.height - lock->toe_height + shown_lift - lift, locks.settings, locks.dt);
            }
            if (i < support.size()) {
                constexpr float release_height = .05f;
                support[i] = std::max(0.0f, 1 - shown_lift / release_height);
            }
            if (lock) shown_lift += toes_lack(*lock, bones, goal, s.foot_height, shown_lift);
            float over = 0;
            if (rig.state != nullptr) {
                GroundState::Step& step = rig.state->steps[i];
                const float dt = std::max(0.0f, rig.dt);
                const bool held = lock && lock->planted && lock->influence() >= 1, swings = !(lock && (lock->planted || lock->rolling)) && lift > kLifted;
                // from the clip's own descent
                const float fall = step.seen && dt > 0 ? (step.lift - lift) / dt : 0.0f, land = fall > 1e-3f ? lift / fall : 1e3f;
                step.lift = lift;
                step.landing = swings && land <= 1.5f * kAhead;
                if (swings != step.flies) {
                    if (!swings) { step.took = std::min(step.air, 1.0f); step.place = qrotate(qconj(to_world.r), sub(sub(goal.t, step.fit), to_world.t)); }
                    step.air = 0;
                    step.knows = false;
                    step.flies = swings;
                }
                step.air += dt;
                Vec3 comes{};
                float left = step.took - step.air;
                bool sees = false;
                if (swings && s.settle > 0 && rig.state->primed && dt > 0 && left > 0 && !step.knows && ahead_spent < rig.ahead) {
                    const Vec3 at = add(add(to_world.t, qrotate(to_world.r, step.place)), mul(sub(went, mul(up_world, dot(went, up_world))), left / dt));
                    Vec3 slope{0, 1, 0};
                    ++ahead_spent;
                    sees = probe(add(at, mul(up_world, s.probe_height)), sub(at, mul(up_world, s.probe_depth)), comes, slope);
                    if (sees) rest(comes, slope, true);
                }
                const Vec3 clip = sub(goal.t, step.fit);  // where the foot is without the fit
                float raise = 0;
                bool lands = false;
                if (swings && step.seen && dt > 0 && ahead_spent < rig.ahead) {
                    Vec3 ahead = sub(clip, step.at);
                    ahead = sub(ahead, mul(up_world, dot(ahead, up_world)));
                    // as the foot brakes: its way until it lands or stands, `pace` the last frame's
                    const float frames = std::min(kAhead, land) / dt, brakes = 1 - std::min(1.0f, length(ahead) / std::max(1e-6f, length(step.pace)));
                    const float runs = step.landing && brakes > 0 ? std::min(frames, 1 / brakes) : frames;
                    step.pace = ahead;
                    ahead = mul(ahead, runs * (1 - 0.5f * (step.landing ? brakes * runs : 0.0f)));
                    if (const float far = length(ahead); far > 1e-3f) {
                        lands = land <= kAhead && far <= kFarthest;
                        if (far > kFarthest) ahead = mul(ahead, kFarthest / far);
                        const Vec3 at = add(clip, ahead);
                        Vec3 next{}, slope{0, 1, 0};
                        ++ahead_spent;
                        if (probe(add(at, mul(up_world, s.probe_height)), sub(at, mul(up_world, depth)), next, slope)) {
                            if (lands && land > kSettled && i < rig.soles.size() && rig.soles[i].toes >= 0 && ahead_spent + 5 <= rig.ahead) {
                                if (const Vec3 way = sole_way(i, pose.t); dot(way, way) > 0) {
                                    step.along = way;
                                    ahead_spent += fit_sole(step, rig.soles[i], to_world.s.y, at, slope, up_world, probe, s, next);
                                    step.tread = next;
                                    rest(step.tread, slope, true);
                                    step.knows = true;
                                }
                            }
                            rest(next, slope, true);
                            float rise = above_plane(next, hit, normal, up_world);
                            // the toes come to a riser before the ankle does
                            if (const Vec3 way = sole_way(i, pose.t); !lands && dot(way, ahead) > 0 && ahead_spent < rig.ahead) {
                                const Vec3 tip = add(at, mul(way, rig.soles[i].front * to_world.s.y));
                                Vec3 tread{}, slant{0, 1, 0};
                                ++ahead_spent;
                                if (probe(add(tip, mul(up_world, s.probe_height)), sub(tip, mul(up_world, depth)), tread, slant) && dot(slant, up_world) > kSteep && (rest(tread, slant, false), true))
                                    if (const float over_toes = above_plane(tread, hit, normal, up_world); over_toes <= s.max_step) rise = std::max(rise, over_toes);
                            }
                            if (rise > kRiser && rise <= s.max_step) raise = rise;
                        }
                    }
                }
                if (swings && step.knows) { comes = step.tread; left = std::max(dt, land); sees = true; }
                if (const float deep = dot(sub(comes, to_world.t), up_world) - (sees ? climbs(normal) * left / dt : 0.0f); sees && deep < deeper && deep >= -s.max_step) { deeper = deep; lands_in = left; }
                if (swings) {
                    if (!lands) step.want = {};
                    const float share = lands ? std::min(1.0f, dt / std::max(dt, land)) : 1 - core::detmath::expf(-kRate * dt);
                    Vec3 way = mul(sub(step.want, step.fit), share);
                    if (const float far = length(way), most = kFastest * dt; far > most) way = mul(way, most / far);
                    step.fit = add(step.fit, way);
                }
                if (step.seen)
                    if (const float moved = above_plane(hit, step.point, step.normal, up_world); !carries || std::abs(moved) < std::abs(carried)) { carried = moved; carries = true; }
                over = step_over(step, clip, probed, hit, normal, up_world, dot(sub(to_world.t, step.from), up_world), held, raise, land, dt);
                step.from = to_world.t;
                step.bare = bare;
                step.bare_normal = bare_normal;
                // the toes wait in front of a riser until the sole is over it
                if (const Vec3 way = sole_way(i, pose.t); swings && !lands && raise > 0 && dot(way, way) > 0 && ahead_spent < rig.ahead) {
                    const Vec3 sole = add(hit, mul(up_world, shown_lift + over + kClear));
                    const float front = rig.soles[i].front * to_world.s.y;
                    Vec3 face{}, n{};
                    ++ahead_spent;
                    if (probe(sole, add(sole, mul(way, front)), face, n) && dot(n, up_world) <= kSteep) {
                        const Vec3 back = mul(way, std::max(dot(sub(face, sole), way) - front, std::min(0.0f, -front - dot(step.fit, way))));
                        step.fit = add(step.fit, back);
                        hit = add(hit, back);
                    }
                }
            }
            slopes = add(slopes, normal);
            goal.t = add(hit, mul(up_world, s.foot_height + shown_lift + over));
            goal.r = qmul(qfrom_to(up_world, normal), goal.r);
            drop = std::min(drop, dot(sub(goal.t, animated.t), up_world));
        } else {
            if (st != nullptr) *st = GroundState::Step{.fit = mul(st->fit, core::detmath::expf(-kRate * std::max(0.0f, rig.dt)))};
            const float released = lock ? released_lift(*lock, bones.height - lock->toe_height, locks.settings, locks.dt) : 0.0f;
            if ((!lock || lock->weight <= 0) && released <= 0 && (st == nullptr || dot(st->fit, st->fit) < 1e-8f)) continue;
            if (released > 0) goal.t = add(goal.t, mul(up_world, released));
        }
        plants[count++] = {foot, i, to_model_point(to_world, goal.t), qmul(qconj(to_world.r), goal.r), pose.t};
    }
    Quat tilt = s.body_tilt > 0 ? ground_tilt(plants.first(count), s) : Quat{};
    const float follow = rig.state != nullptr && rig.state->primed && s.settle > 0 ? 1 - core::detmath::expf(-std::max(0.0f, rig.dt) / s.settle) : 1.0f;
    if (follow < 1) tilt = qnlerp(rig.state->tilt, tilt, follow);
    const Vec3 body = p.model[static_cast<std::size_t>(hips)].t;
    const bool leaning = qangle(tilt) > 1e-6f;
    if (leaning) {
        // the lean carries every leg with it: the drop is what the lowest foot still lacks
        drop = 0;
        for (const Plant& pl : plants.first(count)) drop = std::min(drop, (pl.target.y - body.y - qrotate(tilt, sub(pl.animated, body)).y) * to_world.s.y);
    }
    drop = std::max(drop, -s.max_step);
    if (follow < 1) {
        GroundState& g = *rig.state;
        const float ride = dot(went, up_world), dt = std::max(0.0f, rig.dt), rate = 1 / s.settle, gone = 1 - follow;
        // a carrier and a slope take the body along, what else the character's own way changes does not
        const float along = carried + (dot(slopes, up_world) > 0 ? climbs(slopes) : 0.0f);
        const float at = g.drop + (carries ? std::clamp(along, std::min(ride, 0.0f), std::max(ride, 0.0f)) - ride : 0.0f);
        // it stands on the upper tread until the way down asks for that much of the free fall
        const bool foresees = deeper < drop && 6 * (at - deeper) >= kEasy * lands_in * lands_in;
        if (foresees) drop = deeper;
        const float before = std::abs(ride) > 1 ? 0.0f : at - drop;
        const float was = g.fall;
        float late = 0;
        if (foresees && before > 0 && lands_in > 0.05f) {
            // down in one move that ends as the foot lands
            g.fall -= (6 * before / lands_in + 4 * g.fall) / lands_in * dt;
            late = before + g.fall * dt;
        } else {
            const float push = g.fall + rate * before;
            late = (before + push * dt) * gone;
            g.fall = (g.fall - rate * push * dt) * gone;
        }
        const float lacks = late > 0 ? std::clamp(legs_lack(p, plants.first(count), rig, body, tilt, (drop + late) / std::max(1e-6f, to_world.s.y)) * to_world.s.y, 0.0f, late) : 0.0f;
        if (const float least = was - kGravity * dt; dt > 0 && (lacks > 0 || g.fall < least)) {
            // a leg that comes down deeper than foreseen: the body falls onto it, no faster than it can
            g.fall = std::max(least, (late - lacks - before) / dt);
            late = before + g.fall * dt;
        }
        drop += late;
    } else if (rig.state != nullptr) rig.state->fall = 0;
    if (rig.state != nullptr) { rig.state->tilt = tilt; rig.state->drop = drop; rig.state->root = to_world.t; rig.state->primed = true; }
    if (drop != 0 || leaning) {
        Bone hb = p.model[static_cast<std::size_t>(hips)];
        hb.t.y += drop / std::max(1e-6f, to_world.s.y);
        if (leaning) hb.r = qnormalize(qmul(tilt, hb.r));
        p.set_model(hips, hb);
    }
    for (const Plant& pl : plants.first(count)) {
        const std::span<const int> leg = pl.leg < rig.legs.size() ? std::span<const int>(rig.legs[pl.leg]) : std::span<const int>{};
        const ChainGoal goal{pl.target, pl.rotation, 1, 1, knee_pole(p, pl.foot)};
        if (leg.empty()) (void)limb_ik(p, pl.foot, goal, rig.limits);
        else (void)fabrik_ik(p, leg, goal, rig.limits);
    }
    return spent + ahead_spent;
}

void spring_chain_bones(const Skeleton& s, int root, std::vector<int>& out) {
    out.clear();
    if (root < 0) return;
    out.push_back(root);
    for (std::size_t i = static_cast<std::size_t>(root) + 1; i < s.size(); ++i) {
        const int parent = s.parents[i];
        if (std::find(out.begin(), out.end(), parent) != out.end()) out.push_back(static_cast<int>(i));
    }
}

std::uint32_t spring_substeps(SpringState& st, float dt) noexcept {
    constexpr std::uint64_t kMaxSteps = 8;
    const double sub = static_cast<double>(dt) * 60.0 * 4294967296.0;
    const std::uint64_t units = sub > 0 ? static_cast<std::uint64_t>(std::min(sub, 1099511627776.0) + 0.5) : 0;
    const std::uint64_t total = st.carry + units;
    if ((total >> 32) > kMaxSteps) { st.carry = 0; return static_cast<std::uint32_t>(kMaxSteps); }
    st.carry = static_cast<std::uint32_t>(total & 0xFFFFFFFFu);
    return static_cast<std::uint32_t>(total >> 32);
}

namespace {
// `at` as it stands beside `from`, carried rigidly to `to`
Vec3 carried(const Bone& from, const Bone& to, Vec3 at) { return add(to.t, qrotate(qmul(to.r, qconj(from.r)), sub(at, from.t))); }
}  // namespace

void spring_step(PoseSpace& p, SpringState& st, const SpringParams& params, std::span<const SpringCapsule> colliders, const Bone& to_world, float dt) {
    if (st.bones.size() < 2) return;
    const std::size_t n = st.bones.size();
    // the animated pose of the chain in the world, before any spring turns it
    st.animated.resize(n);
    for (std::size_t i = 0; i < n; ++i) st.animated[i] = to_world_point(to_world, p.model[static_cast<std::size_t>(st.bones[i])].t);
    const Bone root{st.animated[0], qnormalize(qmul(to_world.r, p.model[static_cast<std::size_t>(st.bones[0])].r)), {1, 1, 1}};
    if (!st.primed || st.position.size() != n) {
        st.position = st.animated;
        st.previous = st.animated;
        st.root = st.stepped = root;
        st.carry = 0;
        st.primed = true;
    }
    st.parent.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const int parent = p.skeleton->parents[static_cast<std::size_t>(st.bones[i])];
        st.parent[i] = static_cast<std::size_t>(std::find(st.bones.begin(), st.bones.end(), parent) - st.bones.begin());
    }
    // fixed steps of 1/60 s with the remainder carried to the next frame: the same motion at any refresh rate
    constexpr float kStep = 1.0f / 60.0f;
    const double before = static_cast<double>(st.carry) / 4294967296.0;
    const std::uint32_t steps = spring_substeps(st, dt);
    const double held = static_cast<double>(st.carry) / 4294967296.0, span = static_cast<double>(steps) + held - before;
    const Bone last = st.root;
    st.root = root;
    const Vec3 gravity_world = qrotate(to_world.r, Vec3{0, -params.gravity, 0});
    const float cosmax = static_cast<float>(core::detmath::cos(static_cast<double>(params.max_angle)));
    for (std::uint32_t k = 0; k < steps; ++k) {
        // the root at the sub-step's own moment between two frames; the particles are stepped beside the frame's root and carried back
        const float f = span > 0 ? static_cast<float>(std::clamp((static_cast<double>(k + 1) - before) / span, 0.0, 1.0)) : 1.0f;
        const bool now = f > 0.99999f;
        const Bone moment = now ? root : Bone{add(last.t, mul(sub(root.t, last.t), f)), qnlerp(last.r, root.r, f), {1, 1, 1}};
        if (!now) for (std::size_t i = 1; i < n; ++i) { st.previous[i] = carried(moment, root, st.previous[i]); st.position[i] = carried(moment, root, st.position[i]); }
        st.position[0] = root.t;
        for (std::size_t i = 1; i < n; ++i) {
            const std::size_t pi = st.parent[i];
            if (pi >= n) continue;
            // the bone hangs from its parent's particle the way the animation holds it
            const Vec3 anchor = st.position[pi];
            const Vec3 offset = sub(st.animated[i], st.animated[pi]);
            const Vec3 animated = add(anchor, offset);
            const float rest = length(offset);
            Vec3 pos = st.position[i];
            const Vec3 velocity = mul(sub(pos, st.previous[i]), 1.0f - std::clamp(params.damping + params.drag, 0.0f, 1.0f));
            st.previous[i] = pos;
            pos = add(add(pos, velocity), mul(gravity_world, kStep * kStep));
            pos = add(pos, mul(sub(animated, pos), std::clamp(params.stiffness, 0.0f, 1.0f)));
            // capsules on the body push the particle out, then the bone keeps its length and stays within max_angle of its
            // animated direction; a few rounds, so the length constraint cannot pull it back into a capsule
            const Vec3 adir = normalize(offset);
            for (int round = 0; round < 4; ++round) {
                bool pushed = false;
                for (const SpringCapsule& c : colliders) {
                    const Vec3 a = to_world_point(to_world, c.a), b = to_world_point(to_world, c.b);
                    const Vec3 q = closest_on_segment(a, b, pos);
                    const Vec3 d = sub(pos, q);
                    const float reach = c.radius * to_world.s.x + params.radius;
                    const float l = length(d);
                    if (l < reach) { pos = l > 1e-6f ? add(q, mul(d, reach / l)) : add(q, Vec3{0, reach, 0}); pushed = true; }
                }
                Vec3 dir = sub(pos, anchor);
                const float dl = length(dir);
                dir = dl > 1e-6f ? mul(dir, 1.0f / dl) : adir;
                if (dot(dir, adir) < cosmax) {
                    const Vec3 axis = normalize(cross(adir, dir));
                    dir = qrotate(qaxis_angle(dot(axis, axis) > 0 ? axis : Vec3{1, 0, 0}, params.max_angle), adir);
                }
                pos = add(anchor, mul(dir, rest));
                if (!pushed) break;
            }
            st.position[i] = pos;
        }
        if (!now) for (std::size_t i = 1; i < n; ++i) { st.previous[i] = carried(root, moment, st.previous[i]); st.position[i] = carried(root, moment, st.position[i]); }
        st.stepped = moment;
    }
    // the pose follows the particles: each parent turns so its bone points at its particle, carried on with the root since the last sub-step
    for (std::size_t i = 1; i < n; ++i) {
        const std::size_t pi = st.parent[i];
        if (pi >= n) continue;
        const int bone = st.bones[i];
        const int parent = st.bones[pi];
        const Vec3 at = to_world_point(to_world, p.model[static_cast<std::size_t>(parent)].t);
        const Vec3 now = to_world_point(to_world, p.model[static_cast<std::size_t>(bone)].t);
        if (length(sub(now, at)) < 1e-4f) continue;  // a twist joint on its parent has no direction to turn
        const Quat world_turn = qfrom_to(sub(now, at), sub(carried(st.stepped, root, st.position[i]), at));
        const Quat model_turn = qmul(qconj(to_world.r), qmul(world_turn, to_world.r));
        p.set_model_rotation(parent, qmul(model_turn, p.model[static_cast<std::size_t>(parent)].r));
    }
}

}  // namespace jage::animation
