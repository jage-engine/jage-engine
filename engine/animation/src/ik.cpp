#include "jage/animation/ik.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>

#include "jage/core/detmath.hpp"

namespace jage::animation {
namespace {

constexpr float kPi = 3.14159265f;

float wrapped(float radians) noexcept { return radians > kPi ? radians - 2 * kPi : radians < -kPi ? radians + 2 * kPi : radians; }
// the signed angle of a rotation about `axis`, -pi..pi
float angle_about(Quat q, Vec3 axis) noexcept { return wrapped(2 * core::detmath::atan2f(dot(Vec3{q.x, q.y, q.z}, axis), q.w)); }
Vec3 across(Vec3 v, Vec3 axis) noexcept { return sub(v, mul(axis, dot(v, axis))); }
Vec3 any_across(Vec3 axis) noexcept { return normalize(cross(axis, std::abs(axis.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0})); }
// the signed turn about a unit axis that takes `from` over `to`
float turn_about(Vec3 axis, Vec3 from, Vec3 to) noexcept {
    const Vec3 a = across(from, axis), b = across(to, axis);
    if (dot(a, a) < 1e-14f || dot(b, b) < 1e-14f) return 0;
    return core::detmath::atan2f(dot(axis, cross(a, b)), dot(a, b));
}

struct Link {
    Bone local, model, rest;
    Quat animated, kept;
    const JointLimit* limit = nullptr;
};

struct Chain {
    PoseSpace& p;
    std::span<const int> bones;
    std::vector<Link>& links;
    std::vector<Vec3>& points;
    Bone parent;

    Chain(PoseSpace& pose, std::span<const int> chain, std::span<const JointLimit> limits) : p(pose), bones(chain), links(scratch_links()), points(scratch_points()) {
        links.resize(chain.size());
        points.resize(chain.size());
        const int above = p.skeleton->parents[at(chain[0])];
        if (above >= 0) parent = p.model[at(above)];
        for (std::size_t i = 0; i < chain.size(); ++i) {
            Link& k = links[i];
            k.local = p.local[at(chain[i])];
            k.rest = p.skeleton->rest[at(chain[i])];
            k.animated = k.local.r;
            k.limit = nullptr;
            for (const JointLimit& l : limits) if (l.bone == chain[i]) k.limit = &l;
            if (k.limit != nullptr) k.local.r = limited(*k.limit, k.rest.r, k.local.r);
        }
        refresh(0);
    }

    static std::size_t at(int bone) noexcept { return static_cast<std::size_t>(bone); }
    static std::vector<Link>& scratch_links() { thread_local std::vector<Link> v; return v; }
    static std::vector<Vec3>& scratch_points() { thread_local std::vector<Vec3> v; return v; }
    [[nodiscard]] std::size_t size() const noexcept { return links.size(); }
    [[nodiscard]] Vec3 tip() const noexcept { return links.back().model.t; }

    void refresh(std::size_t first) {
        for (std::size_t i = first; i < links.size(); ++i) links[i].model = compose(i == 0 ? parent : links[i - 1].model, links[i].local);
    }
    // turns joint i in model space inside its limit; only its own model transform follows
    void turn(std::size_t i, Quat by) {
        Link& k = links[i];
        k.local.r = qnormalize(qmul(k.local.r, qmul(qconj(k.model.r), qmul(by, k.model.r))));
        if (k.limit != nullptr) k.local.r = limited(*k.limit, k.rest.r, k.local.r);
        k.model = compose(i == 0 ? parent : links[i - 1].model, k.local);
    }
    void turn_over(std::size_t i, Vec3 from, Vec3 to) {
        const Link& k = links[i];
        if (dot(from, from) < 1e-12f || dot(to, to) < 1e-12f) return;
        if (k.limit != nullptr && k.limit->swing <= 0) {
            const Vec3 axis = normalize(qrotate(k.model.r, k.limit->axis));
            turn(i, qaxis_angle(axis, turn_about(axis, from, to)));
        } else turn(i, qfrom_to(from, to));
    }

    // A straight chain has no side to bend to when the target lies on its line: bend it into the arc towards the pole that ends there.
    void curl(Vec3 target, Vec3 pole) {
        const Vec3 root = links[0].model.t, line = sub(tip(), root), to = sub(target, root);
        float total = 0;
        for (std::size_t i = 0; i + 1 < links.size(); ++i) total += length(sub(links[i + 1].model.t, links[i].model.t));
        const float straight = length(line), reach = length(to);
        if (total < 1e-6f || total - straight > 1e-4f * total || reach > total * 0.99999f) return;
        const Vec3 along = normalize(line);
        if (reach > 1e-6f && length(cross(along, mul(to, 1 / reach))) > 0.05f) return;
        const Vec3 side = across(pole, along);
        const Vec3 about = dot(side, side) > 1e-10f ? normalize(cross(along, side)) : any_across(along);
        // half the arc's angle a: its chord is sin(a) / a of its length
        const float ratio = reach / total, count = static_cast<float>(links.size() - 1);
        float half = std::sqrt(6 * (1 - ratio));
        for (int k = 0; k < 4; ++k) {
            const float slope = core::detmath::cosf(half) - ratio;
            if (std::abs(slope) > 1e-6f) half = std::clamp(half - (core::detmath::sinf(half) - ratio * half) / slope, 0.01f, kPi);
        }
        for (std::size_t i = 0; i + 1 < links.size(); ++i) {
            const JointLimit* l = links[i].limit;
            const float angle = i == 0 ? half * (1 - 1 / count) : -2 * half / count;
            if (l != nullptr && l->swing <= 0) turn(i, qaxis_angle(normalize(qrotate(links[i].model.r, l->axis)), l->twist_max >= -l->twist_min ? std::abs(angle) : -std::abs(angle)));
            else turn(i, qaxis_angle(about, angle));
            refresh(i + 1);
        }
    }

    void turn_tip(Quat rotation, float weight) {
        if (weight <= 0) return;
        Link& k = links.back();
        const Quat to = qmul(rotation, qconj(k.model.r));
        turn(links.size() - 1, weight >= 1 ? to : qnlerp({}, to, weight));
    }
    void write(float weight) {
        for (std::size_t i = 0; i < links.size(); ++i) p.local[at(bones[i])].r = weight >= 1 ? links[i].local.r : qnlerp(links[i].animated, links[i].local.r, weight);
        p.build_from(bones[0]);
    }
};

bool solvable(const ChainGoal& g) {
    const auto finite = [](std::initializer_list<float> all) { return std::all_of(all.begin(), all.end(), [](float v) { return std::isfinite(v); }); };
    return g.weight > 0 && finite({g.weight, g.rotation_weight, g.position.x, g.position.y, g.position.z, g.rotation.x, g.rotation.y, g.rotation.z, g.rotation.w, g.pole.x, g.pole.y, g.pole.z});
}

bool usable(const PoseSpace& p, std::span<const int> chain, std::size_t least, const ChainGoal& goal) {
    if (p.skeleton == nullptr || chain.size() < least || !solvable(goal)) return false;
    const std::size_t n = p.skeleton->size();
    if (p.local.size() != n || p.model.size() != n || p.skeleton->rest.size() != n) return false;
    return std::all_of(chain.begin(), chain.end(), [n](int b) { return b >= 0 && static_cast<std::size_t>(b) < n; });
}

// from the tip back to the root along the bones' lengths, then out again through the joints
void reach_pass(Chain& c, Vec3 target) {
    const std::size_t n = c.size();
    c.points[n - 1] = target;
    for (std::size_t i = n - 1; i-- > 1;) {
        const Vec3 from = c.points[i + 1], at = c.links[i].model.t;
        c.points[i] = add(from, mul(normalize(sub(at, from)), length(sub(c.links[i + 1].model.t, at))));
    }
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const Vec3 at = c.links[i].model.t;
        c.turn_over(i, sub(c.links[i + 1].model.t, at), sub(c.points[i + 1], at));
        for (std::size_t j = i + 1; j < std::min(n, i + 3); ++j) c.links[j].model = compose(c.links[j - 1].model, c.links[j].local);
    }
}

// each joint from the tip's parent to the root turns the tip at the target
void cyclic_pass(Chain& c, Vec3 target) {
    Vec3 held{};  // the tip in the frame of joint i
    for (std::size_t i = c.size() - 1; i-- > 0;) {
        const Bone& child = c.links[i + 1].local;
        held = add(child.t, qrotate(child.r, mul(child.s, held)));
        const Bone& m = c.links[i].model;
        c.turn_over(i, qrotate(m.r, mul(m.s, held)), sub(target, m.t));
    }
    c.refresh(0);
}

// One damped Gauss-Newton step over every joint, taken when it brings the tip closer: it ends what the passes only creep up to.
float polish(Chain& c, Vec3 target, float error) {
    const Vec3 tip = c.tip(), left = sub(target, tip);
    float xx = 0, yy = 0, zz = 0, xy = 0, xz = 0, yz = 0;
    const std::size_t n = c.size() - 1;
    const auto hinge = [&](const Link& k) { return k.limit != nullptr && k.limit->swing <= 0; };
    for (std::size_t i = 0; i < n; ++i) {
        const Link& k = c.links[i];
        const Vec3 arm = sub(tip, k.model.t);
        if (hinge(k)) {
            const Vec3 way = cross(normalize(qrotate(k.model.r, k.limit->axis)), arm);
            xx += way.x * way.x; yy += way.y * way.y; zz += way.z * way.z; xy += way.x * way.y; xz += way.x * way.z; yz += way.y * way.z;
        } else {
            const float square = dot(arm, arm);
            xx += square - arm.x * arm.x; yy += square - arm.y * arm.y; zz += square - arm.z * arm.z;
            xy -= arm.x * arm.y; xz -= arm.x * arm.z; yz -= arm.y * arm.z;
        }
    }
    const float damp = 1e-4f * (xx + yy + zz);
    xx += damp; yy += damp; zz += damp;
    const float a = yy * zz - yz * yz, b = xz * yz - xy * zz, d = xy * yz - xz * yy, det = xx * a + xy * b + xz * d;
    if (!(std::abs(det) > 1e-20f)) return error;
    const Vec3 pull = mul(Vec3{a * left.x + b * left.y + d * left.z,
                               b * left.x + (xx * zz - xz * xz) * left.y + (xy * xz - xx * yz) * left.z,
                               d * left.x + (xy * xz - xx * yz) * left.y + (xx * yy - xy * xy) * left.z}, 1 / det);
    for (Link& k : c.links) k.kept = k.local.r;
    for (std::size_t i = 0; i < n; ++i) {
        Link& k = c.links[i];
        Vec3 by = cross(sub(tip, k.model.t), pull);
        if (hinge(k)) { const Vec3 axis = normalize(qrotate(k.model.r, k.limit->axis)); by = mul(axis, dot(axis, by)); }
        k.model = compose(i == 0 ? c.parent : c.links[i - 1].model, k.local);
        const float angle = length(by);
        if (angle > 1e-7f) c.turn(i, qaxis_angle(mul(by, 1 / angle), std::min(angle, 0.5f)));
    }
    c.links[n].model = compose(c.links[n - 1].model, c.links[n].local);
    const float now = length(sub(c.tip(), target));
    if (now < error) return now;
    for (Link& k : c.links) k.local.r = k.kept;
    c.refresh(0);
    return error;
}

template <class Pass>
ChainResult solve(PoseSpace& p, std::span<const int> chain, const ChainGoal& goal, std::span<const JointLimit> limits, Pass pass) {
    if (!usable(p, chain, 2, goal)) return {};
    Chain c(p, chain, limits);
    ChainResult r;
    r.error = length(sub(c.tip(), goal.position));
    if (r.error > goal.tolerance) c.curl(goal.position, goal.pole);
    for (; r.passes < goal.passes && r.error > goal.tolerance; ++r.passes) {
        pass(c, goal.position);
        float now = length(sub(c.tip(), goal.position));
        if (now > goal.tolerance) now = polish(c, goal.position, now);
        const bool stalled = std::abs(r.error - now) < goal.tolerance * 0.001f;
        r.error = now;
        if (stalled) { ++r.passes; break; }
    }
    c.turn_tip(goal.rotation, std::clamp(goal.rotation_weight, 0.0f, 1.0f));
    c.write(goal.weight);
    return r;
}

}  // namespace

Quat limited(const JointLimit& l, Quat rest, Quat local) noexcept {
    Quat turn = qnormalize(qmul(qconj(rest), local));
    if (turn.w < 0) turn = {-turn.x, -turn.y, -turn.z, -turn.w};
    const Quat twist = qtwist(turn, l.axis);
    Quat lean = qnormalize(qmul(turn, qconj(twist)));
    if (lean.w < 0) lean = {-lean.x, -lean.y, -lean.z, -lean.w};
    const float about = angle_about(twist, l.axis);
    const float swing = 2 * core::detmath::atan2f(length(Vec3{lean.x, lean.y, lean.z}), lean.w);
    const bool rolled = about < l.twist_min || about > l.twist_max, leans = swing > std::max(l.swing, 1e-6f);
    if (!rolled && !leans) return local;
    const Quat roll = !rolled ? twist : qaxis_angle(l.axis, std::abs(wrapped(about - l.twist_min)) <= std::abs(wrapped(about - l.twist_max)) ? l.twist_min : l.twist_max);
    if (leans) lean = l.swing > 0 ? qaxis_angle(Vec3{lean.x, lean.y, lean.z}, l.swing) : Quat{};
    return qnormalize(qmul(rest, qmul(lean, roll)));
}

void chain_bones(const Skeleton& s, int root, int tip, std::vector<int>& out) {
    out.clear();
    if (root < 0 || tip < root || static_cast<std::size_t>(tip) >= s.size()) return;
    int b = tip;
    for (; b > root; b = s.parents[static_cast<std::size_t>(b)]) out.push_back(b);
    if (b != root) { out.clear(); return; }
    out.push_back(root);
    std::reverse(out.begin(), out.end());
}

ChainResult fabrik_ik(PoseSpace& p, std::span<const int> chain, const ChainGoal& goal, std::span<const JointLimit> limits) { return solve(p, chain, goal, limits, reach_pass); }
ChainResult ccd_ik(PoseSpace& p, std::span<const int> chain, const ChainGoal& goal, std::span<const JointLimit> limits) { return solve(p, chain, goal, limits, cyclic_pass); }

ChainResult aim_ik(PoseSpace& p, std::span<const int> chain, Vec3 axis, Vec3 up_axis, const ChainGoal& goal, std::span<const JointLimit> limits) {
    if (!usable(p, chain, 1, goal) || dot(axis, axis) < 1e-12f) return {};
    Chain c(p, chain, limits);
    const std::size_t n = c.size();
    // the tip in the frame of each joint: what a turn of the joint carries
    thread_local std::vector<Bone> held;
    held.resize(n);
    const bool upright = dot(goal.pole, goal.pole) > 1e-12f && dot(up_axis, up_axis) > 1e-12f;
    // the turn left at the tip: the shortest onto the target, then the roll that leans the up axis to the pole
    const auto rest_turn = [&](const Bone& tip, float& error) {
        const Vec3 now = normalize(qrotate(tip.r, axis)), want = sub(goal.position, tip.t);
        if (dot(want, want) < 1e-12f) { error = 0; return Quat{}; }
        const Quat onto = qfrom_to(now, want);
        error = qangle(onto);
        if (!upright) return onto;
        const Vec3 line = normalize(want);
        const float roll = turn_about(line, qrotate(qmul(onto, tip.r), up_axis), goal.pole);
        error = std::max(error, std::abs(roll));
        return qmul(qaxis_angle(line, roll), onto);
    };
    ChainResult r;
    (void)rest_turn(c.links.back().model, r.error);
    for (; r.passes < goal.passes && r.error > goal.tolerance; ++r.passes) {
        held[n - 1] = Bone{};
        for (std::size_t i = n - 1; i-- > 0;) held[i] = compose(c.links[i + 1].local, held[i + 1]);
        for (std::size_t i = 0; i < n; ++i) {
            c.links[i].model = compose(i == 0 ? c.parent : c.links[i - 1].model, c.links[i].local);
            float left = 0;
            const Quat by = rest_turn(compose(c.links[i].model, held[i]), left);
            const float share = 1.0f / static_cast<float>(n - i);
            const JointLimit* l = c.links[i].limit;
            if (l != nullptr && l->swing <= 0) {
                // a hinge takes the part of the turn about its own axis
                const Vec3 hinge = normalize(qrotate(c.links[i].model.r, l->axis));
                c.turn(i, qaxis_angle(hinge, angle_about(qtwist(by, hinge), hinge) * share));
            } else c.turn(i, share < 1 ? qnlerp({}, by, share) : by);
        }
        const float before = r.error;
        (void)rest_turn(c.links.back().model, r.error);
        if (std::abs(before - r.error) < goal.tolerance * 0.001f) { ++r.passes; break; }
    }
    c.write(goal.weight);
    return r;
}

namespace {
// The closed form about the pole. It misses where the pole lies off the limb's own bend plane: then the limb bends in that plane and rolls over to the pole.
void bend_limb(PoseSpace& p, const std::array<int, 3>& limb, const ChainGoal& goal, float weight, const Quat* rotation) {
    const auto at = [&](int i) -> Bone& { return p.model[static_cast<std::size_t>(limb[static_cast<std::size_t>(i)])]; };
    const std::array<Quat, 3> animated{p.local[static_cast<std::size_t>(limb[0])].r, p.local[static_cast<std::size_t>(limb[1])].r, p.local[static_cast<std::size_t>(limb[2])].r};
    const Vec3 to = lerp(at(2).t, goal.position, std::min(weight, 1.0f));
    const float reach = length(sub(at(1).t, at(0).t)) + length(sub(at(2).t, at(1).t));
    two_bone_ik(p, limb[2], goal.position, rotation, goal.pole, weight);
    if (length(sub(at(2).t, to)) <= goal.tolerance || length(sub(to, at(0).t)) >= reach - goal.tolerance || dot(goal.pole, goal.pole) < 1e-12f) return;
    for (std::size_t i = 0; i < 3; ++i) p.local[static_cast<std::size_t>(limb[i])].r = animated[i];
    p.build_from(limb[0]);
    two_bone_ik(p, limb[2], goal.position, nullptr, {}, weight);
    const Vec3 root = at(0).t, line = normalize(sub(at(2).t, root));
    const Quat turned = qmul(qaxis_angle(line, turn_about(line, sub(at(1).t, root), goal.pole)), at(0).r);
    p.set_model_rotation(limb[0], turned);
    if (rotation != nullptr) p.set_model_rotation(limb[2], qnlerp(at(2).r, *rotation, std::min(weight, 1.0f)));
}
}  // namespace

ChainResult limb_ik(PoseSpace& p, int tip, const ChainGoal& goal, std::span<const JointLimit> limits) {
    if (tip < 0 || p.skeleton == nullptr || !solvable(goal)) return {};
    const int mid = p.skeleton->parents[static_cast<std::size_t>(tip)];
    const int root = mid >= 0 ? p.skeleton->parents[static_cast<std::size_t>(mid)] : -1;
    if (root < 0) return {};
    const std::array<int, 3> chain{root, mid, tip};
    if (std::none_of(limits.begin(), limits.end(), [&](const JointLimit& l) { return l.bone == root || l.bone == mid || l.bone == tip; })) {
        bend_limb(p, chain, goal, goal.weight, goal.rotation_weight >= 1 ? &goal.rotation : nullptr);
        const float turn = std::min(goal.weight, 1.0f) * goal.rotation_weight;
        if (goal.rotation_weight > 0 && goal.rotation_weight < 1) p.set_model_rotation(tip, qnlerp(p.model[static_cast<std::size_t>(tip)].r, goal.rotation, turn));
        return {0, length(sub(p.model[static_cast<std::size_t>(tip)].t, goal.position))};
    }
    std::array<Quat, 3> animated;
    for (std::size_t i = 0; i < 3; ++i) animated[i] = p.local[static_cast<std::size_t>(chain[i])].r;
    ChainGoal full = goal;
    full.weight = 1;
    bend_limb(p, chain, goal, 1, nullptr);
    const ChainResult r = ccd_ik(p, chain, full, limits);
    if (goal.weight < 1) {
        for (std::size_t i = 0; i < 3; ++i) { Quat& q = p.local[static_cast<std::size_t>(chain[i])].r; q = qnlerp(animated[i], q, goal.weight); }
        p.build_from(root);
    }
    return r;
}

}  // namespace jage::animation
