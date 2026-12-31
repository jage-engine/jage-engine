#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "jage/animation/ik.hpp"
#include "jage/animation/interaction.hpp"
#include "jage/animation/record.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/probes.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {
using an::Bone;
using an::IkSlot;
using an::Quat;
using an::Vec3;
constexpr float dt = 1.0f / 60;
constexpr float kDeg = 57.29578f;

an::Skeleton rig_of(std::initializer_list<std::tuple<const char*, const char*, Vec3>> bones) {
    an::Skeleton s;
    for (const auto& [name, parent, at] : bones) {
        s.parents.push_back(*parent == 0 ? -1 : s.find(parent));
        s.names.emplace_back(name);
        s.rest.push_back(Bone{at});
    }
    return s;
}

an::Skeleton biped() {
    return rig_of({{"Hips", "", {0, .92f, 0}}, {"Spine", "Hips", {0, .1f, 0}}, {"Chest", "Spine", {0, .14f, .01f}}, {"UpperChest", "Chest", {0, .14f, 0}},
                   {"Neck", "UpperChest", {0, .16f, 0}}, {"Head", "Neck", {0, .1f, .02f}},
                   {"LeftShoulder", "UpperChest", {.05f, .1f, 0}}, {"LeftUpperArm", "LeftShoulder", {.13f, 0, 0}}, {"LeftLowerArm", "LeftUpperArm", {.28f, 0, -.03f}}, {"LeftHand", "LeftLowerArm", {.26f, 0, .03f}},
                   {"RightShoulder", "UpperChest", {-.05f, .1f, 0}}, {"RightUpperArm", "RightShoulder", {-.13f, 0, 0}}, {"RightLowerArm", "RightUpperArm", {-.28f, 0, -.03f}}, {"RightHand", "RightLowerArm", {-.26f, 0, .03f}},
                   {"LeftUpperLeg", "Hips", {.1f, 0, 0}}, {"LeftLowerLeg", "LeftUpperLeg", {0, -.42f, .03f}}, {"LeftFoot", "LeftLowerLeg", {0, -.42f, -.03f}}, {"LeftToes", "LeftFoot", {0, -.06f, .13f}},
                   {"RightUpperLeg", "Hips", {-.1f, 0, 0}}, {"RightLowerLeg", "RightUpperLeg", {0, -.42f, .03f}}, {"RightFoot", "RightLowerLeg", {0, -.42f, -.03f}}, {"RightToes", "RightFoot", {0, -.06f, .13f}}});
}

an::Skeleton quadruped() {
    return rig_of({{"pelvis", "", {0, .8f, -.45f}}, {"spine_a", "pelvis", {0, .03f, .22f}}, {"spine_b", "spine_a", {0, .02f, .22f}}, {"spine_c", "spine_b", {0, 0, .22f}},
                   {"neck_a", "spine_c", {0, .1f, .16f}}, {"neck_b", "neck_a", {0, .12f, .12f}}, {"neck_c", "neck_b", {0, .1f, .1f}}, {"head", "neck_c", {0, .04f, .12f}},
                   {"tail_a", "pelvis", {0, .02f, -.12f}}, {"tail_b", "tail_a", {0, -.02f, -.14f}}, {"tail_c", "tail_b", {0, -.02f, -.13f}}, {"tail_d", "tail_c", {0, -.01f, -.12f}},
                   {"hip_l", "pelvis", {.13f, -.05f, 0}}, {"knee_l", "hip_l", {0, -.28f, .1f}}, {"hock_l", "knee_l", {0, -.24f, -.16f}}, {"paw_hl", "hock_l", {0, -.17f, .05f}},
                   {"hip_r", "pelvis", {-.13f, -.05f, 0}}, {"knee_r", "hip_r", {0, -.28f, .1f}}, {"hock_r", "knee_r", {0, -.24f, -.16f}}, {"paw_hr", "hock_r", {0, -.17f, .05f}},
                   {"shoulder_l", "spine_c", {.13f, -.06f, .04f}}, {"elbow_l", "shoulder_l", {0, -.28f, -.1f}}, {"wrist_l", "elbow_l", {0, -.27f, .08f}}, {"paw_fl", "wrist_l", {0, -.18f, .03f}},
                   {"shoulder_r", "spine_c", {-.13f, -.06f, .04f}}, {"elbow_r", "shoulder_r", {0, -.28f, -.1f}}, {"wrist_r", "elbow_r", {0, -.27f, .08f}}, {"paw_fr", "wrist_r", {0, -.18f, .03f}}});
}

float gap(Vec3 a, Vec3 b) { return an::length(an::sub(a, b)); }
float turn(Quat a, Quat b) { return an::qangle(an::qnormalize(an::qmul(an::qconj(a), b))); }
an::PoseSpace rest_pose(const an::Skeleton& s) {
    an::PoseSpace p{&s, s.rest, {}};
    p.build();
    return p;
}
std::vector<int> chain_of(const an::Skeleton& s, const char* root, const char* tip) {
    std::vector<int> c;
    an::chain_bones(s, s.find(root), s.find(tip), c);
    return c;
}
// Places the chain can reach: where its tip lies when each joint turns by a share of `most`, a different way each time.
std::vector<Vec3> reachable(const an::Skeleton& s, const std::vector<int>& chain, float most) {
    std::vector<Vec3> out;
    for (int k = 0; k < 6; ++k) {
        an::PoseSpace p = rest_pose(s);
        for (std::size_t i = 0; i + 1 < chain.size(); ++i) {
            const auto a = static_cast<float>(k * 5 + static_cast<int>(i) * 2 + 1);
            const Vec3 axis = an::normalize(Vec3{std::sin(a), std::cos(a * 1.7f), std::sin(a * .6f + 1)});
            Quat& r = p.local[static_cast<std::size_t>(chain[i])].r;
            r = an::qmul(r, an::qaxis_angle(axis, most * (.4f + .1f * static_cast<float>(k))));
        }
        p.build();
        out.push_back(p.model[static_cast<std::size_t>(chain.back())].t);
    }
    return out;
}
// degrees between two directions, exact near zero where an arc cosine is not
float apart(Vec3 a, Vec3 b) { return static_cast<float>(std::atan2(static_cast<double>(an::length(an::cross(a, b))), static_cast<double>(an::dot(a, b)))) * kDeg; }
// The lean and the twist of a joint from its rest, read back independently of the solver's own clamp.
struct Turned { float swing = 0, twist = 0; };
Turned turned(const an::Skeleton& s, const an::PoseSpace& p, int bone, Vec3 axis) {
    const auto b = static_cast<std::size_t>(bone);
    const Quat q = an::qnormalize(an::qmul(an::qconj(s.rest[b].r), p.local[b].r));
    const double along = static_cast<double>(an::dot(Vec3{q.x, q.y, q.z}, axis));
    const Vec3 leaned = an::qrotate(q, axis);
    return {apart(leaned, axis),
            static_cast<float>(std::remainder(2 * std::atan2(along, static_cast<double>(q.w)), 6.283185307)) * kDeg};
}

void register_rig(const an::Skeleton& s, std::uint64_t id) {
    char clip_id[17];
    std::snprintf(clip_id, sizeof clip_id, "%016llx", static_cast<unsigned long long>(id));
    an::Avatar a;
    a.skeleton = s;
    if (s.find("Hips") >= 0) {
        a.profile = "humanoid";
        for (const auto& name : s.names) a.map.push_back({name, name, true});
    }
    an::register_avatar(id, a);
    an::ClipSource src;
    src.name = "Stand";
    src.duration = 1;
    src.sample_rate = 60;
    src.settings.loop = true;
    an::register_clip(id, an::compress(src, an::Compression{}, &s));
    an::Graph g;
    g.motions.push_back(an::Motion{"Stand", clip_id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::Layer l;
    l.name = "Base";
    an::State st;
    st.name = "Stand";
    st.path = "Base.Stand";
    st.motion = 0;
    l.states.push_back(st);
    an::Machine m;
    m.path = m.name = "Base";
    m.default_state = 0;
    m.states.push_back(0);
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::register_graph(id, g);
}

struct Scene {
    ecs::World w;
    an::Skeleton rig;
    std::uint64_t id;
    ecs::Entity actor;
    explicit Scene(const an::Skeleton& skeleton = biped(), std::uint64_t asset = 7) : rig(skeleton), id(asset) {
        an::reset_system();
        an::link_animation_components();
        register_rig(rig, id);
        actor = spawn();
    }
    ~Scene() { an::set_ground_probe({}); }
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;
    ecs::Entity spawn() {
        const auto e = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        w.get<an::Animator>(e)->graph.id = id;
        w.get<an::Animator>(e)->avatar.id = id;
        w.get<sc::LocalToWorld>(e)->value = an::matrix({});
        return e;
    }
    ecs::Entity thing(Vec3 at) {
        const auto e = w.create<sc::Transform, sc::LocalToWorld>();
        w.get<sc::Transform>(e)->position = at;
        w.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(at.x, at.y, at.z);
        return e;
    }
    template <class T> T& add(ecs::Entity e) { (void)w.add(e, ecs::type_id<T>()); return *w.get<T>(e); }
    template <class T> T& add() { return add<T>(actor); }
    an::Pose frame() {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        return shown(actor);
    }
    an::Pose shown(ecs::Entity e) const {
        an::Pose out;
        rig.to_model(an::last_pose(w, e), out);
        return out;
    }
    const Bone& of(const an::Pose& p, const char* bone) const { return p[static_cast<std::size_t>(rig.find(bone))]; }
};
jage::schema::StringId named(const char* text) { return jage::schema::intern(text); }

// a plane through the origin that rises by `slope` radians along the direction `heading` in the ground
an::GroundProbe hill(float slope, float heading) {
    const float rise = jage::core::detmath::sinf(slope) / jage::core::detmath::cosf(slope), gx = rise * jage::core::detmath::sinf(heading), gz = rise * jage::core::detmath::cosf(heading);
    return [gx, gz](Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
        const float y = gx * from.x + gz * from.z;
        if (from.y < y || to.y > y) return false;
        hit = {from.x, y, from.z};
        normal = an::normalize(Vec3{-gx, 1, -gz});
        return true;
    };
}
float off_hill(Vec3 foot, float height, float slope, float heading) {
    const float rise = jage::core::detmath::sinf(slope) / jage::core::detmath::cosf(slope), gx = rise * jage::core::detmath::sinf(heading), gz = rise * jage::core::detmath::cosf(heading);
    return std::abs(foot.y - (gx * foot.x + gz * foot.z) - height);
}
}  // namespace

JAGE_TEST(ik, every_solver_meets_its_target_on_a_biped_and_a_quadruped_within_twenty_passes) {
    const an::Skeleton two = biped(), four = quadruped();
    JAGE_CHECK(two.size() == 22 && four.size() == 28);
    struct Case { const an::Skeleton* rig; const char *root, *tip; };
    const Case chains[] = {{&two, "LeftShoulder", "LeftHand"}, {&two, "Spine", "RightHand"}, {&two, "LeftUpperLeg", "LeftFoot"}, {&four, "tail_a", "tail_d"}, {&four, "hip_l", "paw_hl"}, {&four, "spine_a", "head"}};
    for (const bool cyclic : {false, true}) {
        float worst = 0;
        std::uint32_t most = 0;
        for (const Case& c : chains) {
            const std::vector<int> chain = chain_of(*c.rig, c.root, c.tip);
            for (const Vec3 at : reachable(*c.rig, chain, .9f)) {
                an::PoseSpace p = rest_pose(*c.rig);
                an::ChainGoal goal{at};
                goal.passes = 20;
                const an::ChainResult r = cyclic ? an::ccd_ik(p, chain, goal) : an::fabrik_ik(p, chain, goal);
                worst = std::max(worst, gap(p.model[static_cast<std::size_t>(chain.back())].t, at));
                most = std::max(most, r.passes);
            }
        }
        std::printf("    %s: %.4f mm off at most, %u passes at most\n", cyclic ? "ccd" : "fabrik", 1000.0 * static_cast<double>(worst), most);
        JAGE_CHECK(worst < .001f && most <= 20);
    }
    float limb = 0, aim = 0;
    std::uint32_t most = 0;
    for (const Case& c : {Case{&two, "LeftUpperArm", "LeftHand"}, Case{&two, "RightUpperLeg", "RightFoot"}, Case{&four, "knee_l", "paw_hl"}, Case{&four, "elbow_r", "paw_fr"}})
        for (const Vec3 at : reachable(*c.rig, chain_of(*c.rig, c.root, c.tip), .9f)) {
            an::PoseSpace p = rest_pose(*c.rig);
            (void)an::limb_ik(p, c.rig->find(c.tip), an::ChainGoal{at});
            limb = std::max(limb, gap(p.model[static_cast<std::size_t>(c.rig->find(c.tip))].t, at));
            // a pole off the limb's own bend plane: the middle joint leans to it, the tip still arrives
            an::PoseSpace q = rest_pose(*c.rig);
            an::ChainGoal goal{at};
            goal.pole = {.3f, .2f, 1};
            const int tip = c.rig->find(c.tip), mid = c.rig->parents[static_cast<std::size_t>(tip)], root = c.rig->parents[static_cast<std::size_t>(mid)];
            (void)an::limb_ik(q, tip, goal);
            limb = std::max(limb, gap(q.model[static_cast<std::size_t>(tip)].t, at));
            const Vec3 line = an::normalize(an::sub(at, q.model[static_cast<std::size_t>(root)].t)), bend = an::sub(q.model[static_cast<std::size_t>(mid)].t, q.model[static_cast<std::size_t>(root)].t);
            JAGE_CHECK(an::dot(an::sub(bend, an::mul(line, an::dot(bend, line))), goal.pole) > 0);
        }
    for (const Case& c : {Case{&two, "Spine", "Head"}, Case{&two, "RightShoulder", "RightHand"}, Case{&four, "neck_a", "head"}, Case{&four, "spine_a", "head"}})
        for (const Vec3 at : {Vec3{2, 1.5f, 3}, {-3, .2f, 2}, {.5f, 4, 1}, {1, 1, -2.5f}}) {
            const std::vector<int> chain = chain_of(*c.rig, c.root, c.tip);
            an::PoseSpace p = rest_pose(*c.rig);
            an::ChainGoal goal{at};
            goal.pole = {0, 1, 0};
            goal.passes = 20;
            goal.tolerance = .001f;
            const an::ChainResult r = an::aim_ik(p, chain, {0, 0, 1}, {0, 1, 0}, goal);
            const Bone& tip = p.model[static_cast<std::size_t>(chain.back())];
            const Vec3 want = an::normalize(an::sub(at, tip.t)), up = an::qrotate(tip.r, {0, 1, 0});
            aim = std::max(aim, apart(an::qrotate(tip.r, {0, 0, 1}), want));
            // upright: the up axis has no part across the plane of the line and the pole
            JAGE_CHECK(std::abs(an::dot(up, an::normalize(an::cross(want, goal.pole)))) < .01f && up.y > 0);
            most = std::max(most, r.passes);
        }
    std::printf("    limb %.4f mm, aim %.5f degrees off at most in %u passes\n", 1000.0 * static_cast<double>(limb), static_cast<double>(aim), most);
    JAGE_CHECK(limb < .001f && aim < .5f && most <= 20);
}

JAGE_TEST(ik, joints_stay_inside_their_limits_whatever_the_target) {
    constexpr float kRad = 1 / kDeg;
    struct Joint { const char* bone; Vec3 axis; float swing, low, high; };
    const an::Skeleton two = biped(), four = quadruped();
    const Joint arm[] = {{"LeftUpperArm", {1, 0, 0}, 40, -20, 30}, {"LeftLowerArm", {0, 1, 0}, 0, -110, 5}, {"LeftHand", {1, 0, 0}, 25, -10, 10}};
    const Joint tail[] = {{"tail_a", {0, 0, 1}, 15, -5, 5}, {"tail_b", {0, 0, 1}, 20, -5, 5}, {"tail_c", {0, 1, 0}, 0, -30, 25}};
    float worst = 0;
    const auto measure = [&](const an::Skeleton& s, const an::PoseSpace& p, std::span<const Joint> joints) {
        for (const Joint& j : joints) {
            const Turned t = turned(s, p, s.find(j.bone), j.axis);
            worst = std::max({worst, t.swing - j.swing, t.twist - j.high, j.low - t.twist});
        }
    };
    const auto limits_of = [&](const an::Skeleton& s, std::span<const Joint> joints) {
        std::vector<an::JointLimit> out;
        for (const Joint& j : joints) out.push_back({s.find(j.bone), j.axis, j.swing * kRad, j.low * kRad, j.high * kRad});
        return out;
    };
    const Vec3 targets[] = {{.3f, 1.2f, .4f}, {-.4f, 1.6f, .2f}, {.2f, .4f, -.6f}, {.9f, 1.42f, 0}, {.1f, 2.4f, -1}, {0, .5f, -.9f}};
    for (const Vec3 at : targets) {
        for (int solver = 0; solver < 4; ++solver) {
            const auto run = [&](const an::Skeleton& s, const char* root, const char* tip, std::span<const Joint> joints) {
                an::PoseSpace p = rest_pose(s);
                an::ChainGoal goal{at, an::qaxis_angle({0, 1, 0}, 1.2f), 1, 1, {0, 0, -1}};
                const auto limits = limits_of(s, joints);
                const auto chain = chain_of(s, root, tip);
                if (solver == 0) (void)an::fabrik_ik(p, chain, goal, limits);
                else if (solver == 1) (void)an::ccd_ik(p, chain, goal, limits);
                else if (solver == 2) (void)an::aim_ik(p, chain, {0, 0, 1}, {0, 1, 0}, goal, limits);
                else (void)an::limb_ik(p, s.find(tip), goal, limits);
                measure(s, p, joints);
            };
            run(two, "LeftUpperArm", "LeftHand", arm);
            run(four, "tail_a", "tail_d", tail);
        }
    }
    std::printf("    %.5f degrees beyond a limit at most\n", static_cast<double>(worst));
    JAGE_CHECK(worst < .1f);
    // a place the hinge can reach is still met
    an::PoseSpace p = rest_pose(two);
    const auto limits = limits_of(two, std::span(arm).subspan(1, 1));
    const Vec3 at{.35f, 1.42f, .3f};
    const int hand = two.find("LeftHand");
    (void)an::limb_ik(p, hand, an::ChainGoal{at}, limits);
    std::printf("    a hinged elbow leaves the hand %.4f mm off\n", 1000.0 * static_cast<double>(gap(p.model[static_cast<std::size_t>(hand)].t, at)));
    JAGE_CHECK(gap(p.model[static_cast<std::size_t>(hand)].t, at) < .001f);
}

JAGE_TEST(ik, a_straight_chain_bends_to_its_pole_when_the_target_lies_on_its_line) {
    an::Skeleton s = rig_of({{"a", "", {0, 0, 0}}, {"b", "a", {0, .3f, 0}}, {"c", "b", {0, .3f, 0}}, {"d", "c", {0, .3f, 0}}, {"e", "d", {0, .3f, 0}}});
    for (const bool cyclic : {false, true}) for (const float side : {1.0f, -1.0f}) {
        an::PoseSpace p = rest_pose(s);
        an::ChainGoal goal{{0, .7f, 0}};
        goal.pole = {side, 0, 0};
        const auto chain = chain_of(s, "a", "e");
        (void)(cyclic ? an::ccd_ik(p, chain, goal) : an::fabrik_ik(p, chain, goal));
        JAGE_CHECK(gap(p.model[4].t, goal.position) < .001f);
        JAGE_CHECK(p.model[2].t.x * side > .1f);
    }
}

JAGE_TEST(ik, the_feet_of_a_biped_and_a_quadruped_stand_on_a_ten_degree_slope) {
    constexpr float slope = 10 / kDeg;
    float worst = 0;
    for (const float heading : {0.0f, 1.5707963f, 2.4f, -1.1f}) {
        {
            Scene s;
            auto& f = s.add<an::FootPlacement>();
            f.foot_height = .08f;
            f.max_step = .4f;
            an::set_ground_probe(hill(slope, heading));
            const an::Pose p = s.frame();
            for (const char* foot : {"LeftFoot", "RightFoot"}) worst = std::max(worst, off_hill(s.of(p, foot).t, .08f, slope, heading));
        }
        Scene s(quadruped());
        auto& f = s.add<an::FootPlacement>();
        f.body = named("pelvis");
        f.foot_height = .06f;
        f.body_tilt = 1;
        for (const auto& [foot, root] : {std::pair{"paw_hl", "hip_l"}, {"paw_hr", "hip_r"}, {"paw_fl", "shoulder_l"}, {"paw_fr", "shoulder_r"}}) f.legs.push_back({named(foot), named(root)});
        an::set_ground_probe(hill(slope, heading));
        const an::Pose p = s.frame();
        for (const char* foot : {"paw_hl", "paw_hr", "paw_fl", "paw_fr"}) worst = std::max(worst, off_hill(s.of(p, foot).t, .06f, slope, heading));
        const float lean = turn(Quat{}, s.of(p, "pelvis").r) * kDeg;
        std::printf("    heading %+.1f: the quadruped's body leans %.2f degrees\n", static_cast<double>(heading), static_cast<double>(lean));
        JAGE_CHECK(std::abs(lean - 10) < .5f);
    }
    std::printf("    a foot stands %.3f mm off its height at most\n", 1000.0 * static_cast<double>(worst));
    JAGE_CHECK(worst < .02f);
}

JAGE_TEST(ik, the_body_follows_the_ground_over_its_settle_time_and_a_skipped_probe_keeps_the_last_ground) {
    Scene s(quadruped());
    auto& f = s.add<an::FootPlacement>();
    f.body = named("pelvis");
    f.foot_height = .06f;
    f.settle = .2f;
    for (const auto& [foot, root] : {std::pair{"paw_hl", "hip_l"}, {"paw_hr", "hip_r"}, {"paw_fl", "shoulder_l"}, {"paw_fr", "shoulder_r"}}) f.legs.push_back({named(foot), named(root)});
    float level = 0;
    an::set_ground_probe([&level](Vec3 from, Vec3, Vec3& hit, Vec3& up) { hit = {from.x, level, from.z}; up = {0, 1, 0}; return true; });
    const float rest = s.of(s.frame(), "pelvis").t.y;
    level = -.2f;
    const float first = s.of(s.frame(), "pelvis").t.y;
    float most = 0, last = first;
    for (int i = 0; i < 180; ++i) {
        const float now = s.of(s.frame(), "pelvis").t.y;
        most = std::max(most, last - now);
        last = now;
    }
    const float settled = s.of(s.frame(), "pelvis").t.y;
    std::printf("    drop %.4f m after one frame, %.4f m a frame at most, %.4f m settled\n", static_cast<double>(rest - first), static_cast<double>(most), static_cast<double>(rest - settled));
    JAGE_CHECK(rest - first > 0 && rest - first < .005f && most < .03f && std::abs(rest - settled - .2f) < .001f);
    an::Budget budget;
    budget.probes_per_frame = 0;
    an::set_budget(budget);
    level = 0;  // the ground the probes would find now
    const an::Pose held = s.frame();
    an::set_budget({});
    JAGE_CHECK(std::abs(s.of(held, "pelvis").t.y - settled) < .001f && std::abs(s.of(held, "paw_fl").t.y - (.06f - .2f)) < .002f);
}

// Feet the probe budget skips on a lift that climbs three metres and after a jump across the map; a locked foot lets go of the floor it left.
JAGE_TEST(ik, a_foot_without_a_probe_stands_as_it_stood_on_a_lift_and_after_a_teleport) {
    for (const bool locked : {false, true}) {
        Scene s;
        const float stand = s.of(s.frame(), "LeftFoot").t.y;
        auto& f = s.add<an::FootPlacement>();
        f.foot_height = .08f;
        f.max_step = .4f;
        if (locked) {
            auto& lock = s.add<an::FootLock>();
            lock.source = an::FootContactSource::Curves;
            lock.left_contact = lock.right_contact = 1;
        }
        // the left foot stands 0.15 m lower than the right one
        an::set_ground_probe([](Vec3 from, Vec3, Vec3& hit, Vec3& up) { hit = {from.x, from.x > 0 ? -.15f : 0.0f, from.z}; up = {0, 1, 0}; return true; });
        for (int i = 0; i < 10; ++i) (void)s.frame();
        const an::Pose before = s.frame();
        an::Budget none;
        none.probes_per_frame = 0;
        an::set_budget(none);
        float worst = 0;
        const auto look = [&](Vec3 at) {
            s.w.get<sc::LocalToWorld>(s.actor)->value = sc::Mat4::translation(at.x, at.y, at.z);
            const an::Pose now = s.frame();
            for (const char* bone : {"Hips", "LeftFoot", "RightFoot"}) worst = std::max(worst, gap(s.of(now, bone).t, s.of(before, bone).t));
            return s.of(now, "LeftFoot").t.y;
        };
        float left = 0;
        for (int i = 1; i <= 60; ++i) left = look({0, .05f * static_cast<float>(i), 0});
        std::printf("    %s: after 3 m up the left foot stands %.4f m above the character, %.4f with the probe, %.4f in the clip\n", locked ? "locked" : "free", static_cast<double>(left), static_cast<double>(s.of(before, "LeftFoot").t.y), static_cast<double>(stand));
        if (locked) for (int i = 0; i < 30; ++i) left = look({0, 3, 0});
        JAGE_CHECK(std::abs(s.of(before, "LeftFoot").t.y - (.08f - .15f)) < .002f);
        if (locked) JAGE_CHECK(std::abs(left - stand) < .002f);
        else {
            left = look({400, -20, 90});
            JAGE_CHECK(worst < .001f && std::abs(left - (.08f - .15f)) < .002f);
        }
        an::set_budget({});
    }
}

JAGE_TEST(ik, a_goal_that_is_not_finite_leaves_the_pose) {
    const an::Skeleton s = biped();
    const std::vector<int> arm = chain_of(s, "LeftUpperArm", "LeftHand");
    const float none = std::numeric_limits<float>::infinity();
    for (const Vec3 at : {Vec3{none, 1, 0}, Vec3{0, std::numeric_limits<float>::quiet_NaN(), 0}}) {
        an::PoseSpace p = rest_pose(s);
        const an::ChainGoal goal{at};
        (void)an::limb_ik(p, arm.back(), goal, {});
        (void)an::fabrik_ik(p, arm, goal, {});
        (void)an::ccd_ik(p, arm, goal, {});
        (void)an::aim_ik(p, arm, {0, 0, 1}, {0, 1, 0}, goal, {});
        JAGE_CHECK(std::memcmp(p.local.data(), s.rest.data(), s.rest.size() * sizeof(Bone)) == 0);
    }
}

JAGE_TEST(ik, chains_follow_entities_through_the_component_and_name_a_wrong_bone) {
    Scene s(quadruped());
    const auto ball = s.thing({.2f, 1, -.7f});
    auto& set = s.add<an::IkChains>();
    auto& tail = set.chains.emplace_back();
    tail.root = named("tail_a");
    tail.tip = named("tail_d");
    tail.target.id = ball.id();
    tail.position = {0, -.05f, 0};
    auto& look = set.chains.emplace_back();
    look.solver = an::ChainSolver::Aim;
    look.root = named("neck_a");
    look.tip = named("head");
    look.target.id = ball.id();
    look.pole = {0, 1, 0};
    const an::Pose p = s.frame();
    JAGE_CHECK(gap(s.of(p, "tail_d").t, {.2f, .95f, -.7f}) < .001f);
    const Bone& head = s.of(p, "head");
    JAGE_CHECK(an::qangle(an::qfrom_to(an::qrotate(head.r, {0, 0, 1}), an::sub(Vec3{.2f, 1, -.7f}, head.t))) * kDeg < .5f);
    // a goal whose entity is gone holds nothing
    s.w.destroy(ball);
    const an::Pose alone = s.frame();
    an::Pose still;
    s.rig.to_model(s.rig.rest, still);
    JAGE_CHECK(gap(s.of(alone, "tail_d").t, s.of(still, "tail_d").t) < 1e-5f);
    static int told = 0;
    told = 0;
    void* user = nullptr;
    const auto before = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { told += d.message.find("'tail_z'") != std::string_view::npos || d.message.find("is not below") != std::string_view::npos; }, nullptr);
    auto& chains = s.w.get<an::IkChains>(s.actor)->chains;
    chains[0].tip = named("tail_z");
    chains[1].root = named("tail_a");
    for (int i = 0; i < 3; ++i) (void)s.frame();
    jage::core::set_diagnostic_sink(before, user);
    JAGE_CHECK(told == 2);
}

JAGE_TEST(ik, a_goal_reaches_with_the_adjusted_arm_and_the_hand_keeps_its_size) {
    Scene s;
    auto& body = s.add<an::BoneSpaceAdjuster>();
    body.bones.push_back({named("LeftUpperArm"), {}, {}, {1.3f, 1.3f, 1.3f}});
    body.bones.push_back({named("LeftLowerArm"), {}, {}, {1.3f, 1, 1}});
    const an::Pose shown = s.frame();
    const float upper = gap(s.of(shown, "LeftUpperArm").t, s.of(shown, "LeftLowerArm").t), lower = gap(s.of(shown, "LeftLowerArm").t, s.of(shown, "LeftHand").t);
    const Vec3 hand = s.of(shown, "LeftHand").s;
    JAGE_CHECK(std::abs(upper - 1.3f * an::length(Vec3{.28f, 0, -.03f})) < 1e-4f && lower > 1.29f * .26f);
    JAGE_CHECK(std::abs(hand.x - 1) < 1e-4f && std::abs(hand.y - 1) < 1e-4f && std::abs(hand.z - 1) < 1e-4f);
    // beyond the arm as it was, inside its new length
    const Vec3 far = an::add(s.of(shown, "LeftUpperArm").t, {.66f, 0, .1f});
    s.add<an::IkGoals>().goals.push_back({});
    auto& g = s.w.get<an::IkGoals>(s.actor)->goals[0];
    g.tip = named("LeftHand");
    g.position = far;
    g.weight = 1;
    const an::Pose reached = s.frame();
    std::printf("    the longer arm ends %.4f mm off\n", 1000.0 * static_cast<double>(gap(s.of(reached, "LeftHand").t, far)));
    JAGE_CHECK(gap(s.of(reached, "LeftHand").t, far) < .002f);
    s.w.get<an::BoneSpaceAdjuster>(s.actor)->bones[1].scale_children = true;
    JAGE_CHECK(std::abs(s.of(s.frame(), "LeftHand").s.x - 1.3f) < 1e-3f);
}

JAGE_TEST(ik, a_hinged_knee_holds_in_the_goals_and_the_ground_legs_of_a_character) {
    Scene s;
    s.add<an::RotationLimits>().joints.push_back({named("LeftLowerLeg"), {1, 0, 0}, 0, -5, 120});
    auto& f = s.add<an::FootPlacement>();
    f.foot_height = .08f;
    an::set_ground_probe([](Vec3 from, Vec3, Vec3& hit, Vec3& up) { hit = {from.x, from.x > 0 ? .25f : 0.0f, from.z}; up = {0, 1, 0}; return true; });
    const an::Pose p = s.frame();
    const an::Pose local = an::last_pose(s.w, s.actor);
    an::PoseSpace space{&s.rig, local, {}};
    space.build();
    const Turned knee = turned(s.rig, space, s.rig.find("LeftLowerLeg"), {1, 0, 0});
    std::printf("    knee %.3f degrees about its hinge, %.4f degrees off it, the foot %.4f mm off\n", static_cast<double>(knee.twist), static_cast<double>(knee.swing), 1000.0 * static_cast<double>(std::abs(s.of(p, "LeftFoot").t.y - .33f)));
    JAGE_CHECK(knee.swing < .1f && knee.twist > 10 && knee.twist < 120.1f);
    JAGE_CHECK(std::abs(s.of(p, "LeftFoot").t.y - .33f) < .002f);
}

JAGE_TEST(interaction, a_hand_reaches_holds_and_lets_go_with_its_events) {
    Scene s;
    const Vec3 grip{.25f, 1.35f, .35f};
    const auto lever = s.thing({.25f, 1.25f, .35f});
    auto& at = s.add<an::InteractionTarget>(lever);
    at.slot = IkSlot::LeftHand;
    at.position = {0, .1f, 0};
    at.reach = 6 * dt;
    at.hold = 4 * dt;
    at.release = 6 * dt;
    at.on_touch = named("touch");
    at.on_release = named("let_go");
    const Vec3 rest = s.of(s.frame(), "LeftHand").t;
    JAGE_CHECK(!an::start_interaction(s.w, s.actor, s.actor));
    JAGE_CHECK(an::start_interaction(s.w, s.actor, lever) && !an::start_interaction(s.w, s.actor, lever));
    std::string told;
    float last = 0;
    bool rises = true;
    int frames = 0, held = 0;
    for (; frames < 40 && !s.w.get_read<an::Interactions>(s.actor)->active.empty(); ++frames) {
        const float off = gap(s.of(s.frame(), "LeftHand").t, grip), share = 1 - off / gap(rest, grip);
        if (told.empty()) { rises &= share > last - 1e-4f; last = share; }
        held += off < .001f;
        for (const auto& e : s.w.get_read<an::AnimationEvents>(s.actor)->events) told += std::string(jage::schema::intern_text(e.name)) + "@" + std::to_string(frames) + " ";
    }
    std::printf("    %s, %d frames in all, %d on the grip\n", told.c_str(), frames, held);
    JAGE_CHECK(told == "touch@5 let_go@9 " && rises && held >= 4);
    JAGE_CHECK(gap(s.of(s.frame(), "LeftHand").t, rest) < 1e-4f);
}

JAGE_TEST(interaction, a_thing_says_where_the_elbow_goes_and_the_release_brings_it_back) {
    const Vec3 bend{.75f, 1.1f, .1f};
    float without = 0;
    for (const float weight : {0.0f, 1.0f}) {
        Scene s;
        const auto lever = s.thing({.25f, 1.25f, .35f});
        auto& at = s.add<an::InteractionTarget>(lever);
        at.slot = IkSlot::LeftHand;
        at.position = {0, .1f, 0};
        at.reach = at.release = 12 * dt;
        at.bend_position = an::sub(bend, {.25f, 1.25f, .35f});
        at.bend_weight = weight;
        Vec3 last = s.of(s.frame(), "LeftLowerArm").t;
        const Vec3 rest = last;
        float largest = 0;
        an::Pose p;
        const auto run = [&](int frames) {
            for (int i = 0; i < frames; ++i) {
                p = s.frame();
                largest = std::max(largest, gap(s.of(p, "LeftLowerArm").t, last));
                last = s.of(p, "LeftLowerArm").t;
            }
        };
        JAGE_CHECK(an::start_interaction(s.w, s.actor, lever));
        run(18);  // the touch, and some frames for the elbow to come after
        const Vec3 root = s.of(p, "LeftUpperArm").t, hand = s.of(p, "LeftHand").t, line = an::normalize(an::sub(hand, root));
        const auto off = [&](Vec3 v) { const Vec3 a = an::sub(v, root); return an::sub(a, an::mul(line, an::dot(a, line))); };
        const float angle = apart(off(last), off(bend));
        if (weight == 0) without = angle;
        JAGE_CHECK(gap(hand, {.25f, 1.35f, .35f}) < .001f && (weight == 0 ? angle > 15 : angle < .05f));
        s.w.destroy(lever);
        run(16);
        std::printf("    weight %.0f: the elbow stands %.3f degrees off the lever's place, moves %.1f mm in a frame at most and ends %.4f mm off its rest\n", static_cast<double>(weight), static_cast<double>(angle),
                    1000.0 * static_cast<double>(largest), 1000.0 * static_cast<double>(gap(last, rest)));
        JAGE_CHECK(largest < .08f && gap(last, rest) < 1e-4f);
    }
    JAGE_CHECK(without > 15);
}

JAGE_TEST(interaction, a_pause_an_interrupt_and_a_lost_target_leave_no_step) {
    Scene s;
    const auto cup = s.thing({.25f, 1.35f, .35f}), door = s.thing({-.1f, 1.2f, .45f});
    for (const auto e : {cup, door}) {
        auto& at = s.add<an::InteractionTarget>(e);
        at.slot = IkSlot::LeftHand;
        at.reach = at.release = 12 * dt;
    }
    Vec3 last = s.of(s.frame(), "LeftHand").t;
    float largest = 0;
    const auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            const Vec3 now = s.of(s.frame(), "LeftHand").t;
            largest = std::max(largest, gap(now, last));
            last = now;
        }
    };
    JAGE_CHECK(an::start_interaction(s.w, s.actor, cup));
    run(6);
    JAGE_CHECK(an::pause_interaction(s.w, s.actor, IkSlot::LeftHand, true));
    run(1);
    const Vec3 paused = last;
    run(5);
    JAGE_CHECK(gap(paused, last) < 1e-5f);
    JAGE_CHECK(an::pause_interaction(s.w, s.actor, IkSlot::LeftHand, false));
    run(12);
    JAGE_CHECK(gap(last, {.25f, 1.35f, .35f}) < .001f);
    JAGE_CHECK(an::start_interaction(s.w, s.actor, door, {}, true));
    run(1);
    JAGE_CHECK(s.w.get_read<an::Interactions>(s.actor)->active.size() == 2);
    run(20);
    JAGE_CHECK(gap(last, {-.1f, 1.2f, .45f}) < .001f && s.w.get_read<an::Interactions>(s.actor)->active.size() == 1);
    s.w.destroy(door);
    run(20);
    JAGE_CHECK(s.w.get_read<an::Interactions>(s.actor)->active.empty() && !an::stop_interaction(s.w, s.actor, IkSlot::LeftHand));
    std::printf("    the hand moves %.4f m in a frame at most\n", static_cast<double>(largest));
    JAGE_CHECK(largest < .12f);
}

JAGE_TEST(interaction, a_paused_hand_lets_go_of_a_target_that_is_gone) {
    Scene s;
    const auto cup = s.thing({.25f, 1.35f, .35f});
    auto& at = s.add<an::InteractionTarget>(cup);
    at.slot = IkSlot::LeftHand;
    at.reach = at.release = 12 * dt;
    const Vec3 rest = s.of(s.frame(), "LeftHand").t;
    JAGE_CHECK(an::start_interaction(s.w, s.actor, cup));
    for (int i = 0; i < 90; ++i) (void)s.frame();
    // an endless hold leaves the replicated state alone
    JAGE_CHECK(s.w.get_read<an::Interactions>(s.actor)->active[0].phase == an::InteractionPhase::Hold && s.w.get_read<an::Interactions>(s.actor)->active[0].time == 0);
    JAGE_CHECK(an::pause_interaction(s.w, s.actor, IkSlot::LeftHand, true));
    s.w.destroy(cup);
    for (int i = 0; i < 14; ++i) (void)s.frame();
    const std::size_t left = s.w.get_read<an::Interactions>(s.actor)->active.size();
    const float off = gap(s.of(s.frame(), "LeftHand").t, rest);
    std::printf("    %zu interactions left, the hand %.4f m from its animated place\n", left, static_cast<double>(off));
    JAGE_CHECK(left == 0 && off < 1e-4f);
}

// A cup that is taken away the moment the hand lets go of it: the release keeps its own second.
JAGE_TEST(interaction, a_target_that_goes_during_the_release_changes_nothing_of_it) {
    std::array<std::vector<float>, 2> weights;
    for (const bool gone : {false, true}) {
        Scene s;
        const auto cup = s.thing({.25f, 1.35f, .35f});
        auto& at = s.add<an::InteractionTarget>(cup);
        at.slot = IkSlot::LeftHand;
        at.reach = 6 * dt;
        at.hold = 6 * dt;
        at.release = 1;
        JAGE_CHECK(an::start_interaction(s.w, s.actor, cup));
        for (int i = 0; i < 90; ++i) {
            (void)s.frame();
            const auto& active = s.w.get_read<an::Interactions>(s.actor)->active;
            weights[gone ? 1 : 0].push_back(active.empty() ? 0 : active[0].weight);
            if (gone && s.w.alive(cup) && !active.empty() && active[0].phase == an::InteractionPhase::Release) s.w.destroy(cup);
        }
    }
    JAGE_CHECK(weights[0] == weights[1] && weights[0][40] > .4f && weights[0].back() == 0);
}

JAGE_TEST(interaction, a_replayed_tick_gives_the_same_weights_bit_for_bit) {
    Scene s;
    const auto cup = s.thing({.25f, 1.35f, .35f});
    s.add<an::InteractionTarget>(cup).reach = 9 * dt;
    (void)s.frame();
    JAGE_CHECK(an::start_interaction(s.w, s.actor, cup));
    for (int i = 0; i < 3; ++i) an::step_interactions(s.w, s.actor, static_cast<double>(dt));
    const an::Interactions saved = *s.w.get_read<an::Interactions>(s.actor);
    float weights[2][8]{};
    for (auto& run : weights) {
        *s.w.get<an::Interactions>(s.actor) = saved;
        for (float& weight : run) { an::step_interactions(s.w, s.actor, static_cast<double>(dt)); weight = s.w.get_read<an::Interactions>(s.actor)->active[0].weight; }
    }
    JAGE_CHECK(std::memcmp(weights[0], weights[1], sizeof weights[0]) == 0 && weights[0][0] > 0 && weights[0][7] == 1);
}

JAGE_TEST(ik, a_recorded_clip_plays_back_the_solved_pose) {
    Scene s(quadruped());
    const auto ball = s.thing({.2f, 1, -.7f});
    auto& tail = s.add<an::IkChains>().chains.emplace_back();
    tail.root = named("tail_a");
    tail.tip = named("tail_d");
    tail.target.id = ball.id();
    an::ClipSource out;
    out.name = "Tail";
    std::string error;
    JAGE_CHECK(an::record_clip(s.w, s.actor, .5f, 30, out, error));
    const an::Clip clip = an::compress(out, an::Compression{}, &s.rig);
    an::Pose pose = s.rig.rest, model;
    an::sample(clip, an::bind_clip(clip, s.rig), .25f, pose);
    s.rig.to_model(pose, model);
    std::printf("    %zu of %zu bones keyed, the tail %.4f mm off\n", out.bones.size(), s.rig.size(), 1000.0 * static_cast<double>(gap(s.of(model, "tail_d").t, {.2f, 1, -.7f})));
    JAGE_CHECK(out.bones.size() == 3 && gap(s.of(model, "tail_d").t, {.2f, 1, -.7f}) < .002f);
    JAGE_CHECK(!an::record_clip(s.w, ball, .5f, 30, out, error) && error.find("Animator") != std::string::npos);
    JAGE_CHECK(!an::record_clip(s.w, s.actor, 600, 240, out, error) && error.find("too long") != std::string::npos);
}

JAGE_TEST(ik, a_destroyed_world_leaves_no_instances_behind) {
    std::size_t during = 0;
    {
        Scene s;
        (void)s.frame();
        during = an::kept_worlds();
    }
    std::printf("    %zu world kept while it lives, %zu afterwards\n", during, an::kept_worlds());
    JAGE_CHECK(during == 1 && an::kept_worlds() == 0);
}

// Every modifier of the stack at once: the same bits on every machine.
JAGE_TEST(ik, the_modifier_stack_hashes_the_same_on_every_platform) {
    Scene s;
    const auto ball = s.thing({.3f, 1.5f, .5f});
    auto& at = s.add<an::InteractionTarget>(ball);
    at.slot = IkSlot::RightHand;
    at.position = {-.5f, -.2f, -.1f};
    s.add<an::BoneSpaceAdjuster>().bones.push_back({named("Chest"), {0, .01f, 0}, an::qaxis_angle({0, 1, 0}, .1f), {1.05f, 1.1f, 1.05f}});
    s.add<an::RotationLimits>().joints.push_back({named("LeftLowerLeg"), {1, 0, 0}, 0, -5, 120});
    auto& goal = s.add<an::IkGoals>().goals.emplace_back();
    goal.tip = named("LeftHand");
    goal.target.id = ball.id();
    goal.weight = .8f;
    auto& look = s.add<an::LookAt>();
    look.target.id = ball.id();
    look.weight = .5f;
    auto& feet = s.add<an::FootPlacement>();
    feet.foot_height = .08f;
    feet.body_tilt = .5f;
    feet.settle = .1f;
    s.add<an::FullBodyIk>();
    auto& chains = s.add<an::IkChains>().chains;
    for (const auto solver : {an::ChainSolver::Fabrik, an::ChainSolver::Ccd, an::ChainSolver::Aim}) {
        auto& c = chains.emplace_back();
        c.solver = solver;
        c.root = named(solver == an::ChainSolver::Aim ? "Neck" : "LeftShoulder");
        c.tip = named(solver == an::ChainSolver::Aim ? "Head" : "LeftHand");
        c.target.id = ball.id();
        c.position = {0, solver == an::ChainSolver::Ccd ? .1f : 0.0f, 0};
        c.weight = .7f;
        c.pole = {0, 1, 0};
    }
    an::set_ground_probe(hill(.12f, .7f));
    JAGE_CHECK(an::start_interaction(s.w, s.actor, ball));
    std::uint64_t hash = 0;
    for (int i = 0; i < 40; ++i) {
        s.w.get<sc::LocalToWorld>(ball)->value = sc::Mat4::translation(.3f - .01f * static_cast<float>(i), 1.5f, .5f);
        (void)s.frame();
        const an::Pose p = an::last_pose(s.w, s.actor);
        hash = jage::core::hash_combine(hash, jage::core::file_hash({reinterpret_cast<const char*>(p.data()), p.size() * sizeof(Bone)}));
    }
    std::printf("    pose hash %016llx\n", static_cast<unsigned long long>(hash));
    JAGE_CHECK(hash == 0xa709d1c2ee7edc5aull);
}

JAGE_TEST(ik, a_hundred_characters_with_ground_and_aim) {
    Scene s;
    an::Budget wide;
    wide.probes_per_frame = 1000;
    an::set_budget(wide);
    an::set_ground_probe(hill(.1f, .3f));
    std::vector<ecs::Entity> crowd{s.actor};
    while (crowd.size() < 100) crowd.push_back(s.spawn());
    const auto ball = s.thing({1, 1.8f, 3});
    const auto median = [&] {
        std::vector<double> us(61);
        for (double& t : us) {
            const auto begin = std::chrono::steady_clock::now();
            an::present_world(s.w, 1, dt);
            t = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count();
        }
        std::nth_element(us.begin(), us.begin() + 30, us.end());
        return us[30];
    };
    an::tick_world(s.w, static_cast<double>(dt));
    const double plain = median();
    for (const auto e : crowd) {
        s.add<an::FootPlacement>(e).foot_height = .08f;
        auto& c = s.add<an::IkChains>(e).chains.emplace_back();
        c.solver = an::ChainSolver::Aim;
        c.root = named("Spine");
        c.tip = named("Head");
        c.target.id = ball.id();
        c.pole = {0, 1, 0};
    }
    const double solved = median();
    std::printf("    100 characters: %.1f us posed, %.1f us with ground and aim, %.1f us for the two, load %.1f\n", plain, solved, solved - plain, jage::test::load_average_1min());
    an::set_budget({});
    JAGE_CHECK(an::stats().evaluated == 100 && an::stats().probes == 200);
}
