#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "jage/animation/constraint.hpp"
#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {
using an::IkSlot;
using an::Vec3;
constexpr float dt = 1.0f / 60;
constexpr Vec3 grip{0.25f, 1.35f, 0.39f};

an::Skeleton humanoid() {
    an::Skeleton s;
    s.names = {"pelvis", "back", "Chest", "Neck", "Head", "LeftShoulder", "LeftUpperArm", "LeftLowerArm", "wrist_L",
               "RightShoulder", "RightUpperArm", "RightLowerArm", "RightHand", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot",
               "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 3, 2, 5, 6, 7, 2, 9, 10, 11, 0, 13, 14, 0, 16, 17};
    for (const Vec3 p : {Vec3{0,.9f,0}, {0,.16f,0}, {0,.24f,0}, {0,.2f,0}, {0,.16f,0},
                          {.06f,.12f,0}, {.14f,0,0}, {.32f,0,-.05f}, {.30f,0,.05f},
                          {-.06f,.12f,0}, {-.14f,0,0}, {-.32f,0,-.05f}, {-.30f,0,.05f},
                          {.11f,0,0}, {0,-.41f,.12f}, {0,-.41f,-.12f}, {-.11f,0,0}, {0,-.41f,.12f}, {0,-.41f,-.12f}})
        s.rest.push_back(an::Bone{p});
    return s;
}

void register_rig(const an::Skeleton& s, std::uint64_t id, const char* clip_id) {
    an::Avatar a;
    a.profile = "humanoid";
    a.skeleton = s;
    for (const auto& name : s.names) {
        const std::string slot = name == "pelvis" ? "Hips" : name == "back" ? "Spine" : name == "wrist_L" ? "LeftHand" : name;
        a.map.push_back({slot, name, true});
    }
    an::register_avatar(id, a);
    an::ClipSource src;
    src.name = "Aim";
    src.duration = 1;
    src.sample_rate = 60;
    src.settings.loop = true;
    an::BoneCurves c;
    c.bone = s.names.back();
    c.has_t = true;
    const Vec3 p = s.rest.back().t;
    const float sweep = id == 2 ? .1f : 0;
    c.t[0].keys = {{0,p.x,0,0,false}, {1,p.x,0,0,false}};
    c.t[1].keys = {{0,p.y,0,0,false}, {0.5f,p.y+sweep,0,0,false}, {1,p.y,0,0,false}};
    c.t[2].keys = {{0,p.z,0,0,false}, {1,p.z,0,0,false}};
    src.bones.push_back(c);
    an::register_clip(id, an::compress(src, an::Compression{}, &s));
    an::Graph g;
    g.motions.push_back(an::Motion{"Aim", clip_id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::Layer l;
    l.name = "Base";
    an::State st;
    st.name = "Aim";
    st.path = "Base.Aim";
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
    ecs::Entity player;
    explicit Scene(const an::Skeleton& skeleton = humanoid()) : rig(skeleton) {
        an::reset_system();
        an::link_animation_components();
        register_rig(rig, 1, "0000000000000001");
        player = actor(1);
    }
    ecs::Entity actor(std::uint64_t id) {
        const auto e = w.create<an::Animator, an::FullBodyIk, sc::Transform, sc::LocalToWorld>();
        auto& a = *w.get<an::Animator>(e);
        a.graph.id = id;
        a.avatar.id = id;
        w.get<sc::LocalToWorld>(e)->value = an::matrix({});
        return e;
    }
    an::FullBodyIk& ik() { return *w.get<an::FullBodyIk>(player); }
    an::IkEffector& goal(IkSlot slot, Vec3 p) {
        auto& g = ik().effectors.emplace_back();
        g.slot = slot;
        g.position = p;
        return g;
    }
    an::Pose frame() {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        an::Pose out;
        rig.to_model(an::last_pose(w, player), out);
        return out;
    }
};
float gap(Vec3 a, Vec3 b) { return an::length(an::sub(a, b)); }
float turn(an::Quat a, an::Quat b) { return an::qangle(an::qnormalize(an::qmul(an::qconj(a), b))); }
}

JAGE_TEST(full_body_ik, a_mapped_hand_reaches_with_independent_rotation_weight) {
    Scene s;
    auto& goal = s.goal(IkSlot::LeftHand, grip);
    goal.rotation = an::qaxis_angle({0,1,0}, 1);
    goal.rotation_weight = 1;
    const auto hand = s.frame()[8];
    std::printf("    hand %.6f mm\n", 1000.0 * static_cast<double>(gap(hand.t, grip)));
    JAGE_CHECK(gap(hand.t, grip) < .001f);
    JAGE_CHECK(turn(hand.r, an::qaxis_angle({0,1,0}, 1)) < .001f);
}

JAGE_TEST(full_body_ik, unreachable_hand_pulls_spine_clavicle_and_hips_inside_limits) {
    Scene s;
    s.goal(IkSlot::LeftHand, {.35f,1.63f,2});
    s.ik().max_shift = .16f;
    s.ik().joints.push_back({jage::schema::intern("Spine"), 8, 0});
    s.ik().joints.push_back({jage::schema::intern("LeftShoulder"), 12, 0});
    s.ik().joints.push_back({jage::schema::intern("Chest"), 20, 1});
    const auto p = s.frame();
    const auto local = an::last_pose(s.w, s.player);
    const float spine = an::qangle(local[1].r), shoulder = an::qangle(local[5].r);
    const float shift = gap(p[0].t, s.rig.rest[0].t);
    std::printf("    pelvis %.4f m, spine %.3f deg, clavicle %.3f deg, reach %.5f m\n", static_cast<double>(shift), 57.29578 * static_cast<double>(spine), 57.29578 * static_cast<double>(shoulder), static_cast<double>(gap(p[6].t,p[8].t)));
    JAGE_CHECK(spine > .01f && spine <= .13965f && shoulder > .01f && shoulder <= .20946f);
    JAGE_CHECK(an::qangle(local[2].r) < .001f);
    JAGE_CHECK(shift > .15f && shift < .1601f && p[0].t.z > .1f);
    JAGE_CHECK(std::abs(gap(p[6].t,p[8].t) - .62802f) < .001f);
    JAGE_CHECK(p[8].t.z > .7f);
}

JAGE_TEST(full_body_ik, rifle_sockets_hold_both_hands_through_aim_and_crouch) {
    Scene s;
    an::Skeleton rifle;
    rifle.names = {"stock", "grip", "foregrip"};
    rifle.parents = {-1,0,0};
    rifle.rest = {an::Bone{}, an::Bone{{-.10f,0,.16f}}, an::Bone{{.08f,0,.36f}}};
    register_rig(rifle, 2, "0000000000000002");
    const auto gun = s.actor(2);
    for (const auto slot : {IkSlot::LeftHand, IkSlot::RightHand}) {
        auto& g = s.goal(slot, {});
        g.target.id = gun.id();
        g.socket = jage::schema::intern(slot == IkSlot::LeftHand ? "foregrip" : "grip");
        g.rotation_weight = 1;
    }
    s.goal(IkSlot::Hips, {});
    s.goal(IkSlot::LeftFoot, {.11f,.08f,0});
    s.goal(IkSlot::RightFoot, {-.11f,.08f,0});
    float worst = 0, rotation = 0, feet = 0, pelvis = 0;
    for (int i = 0; i <= 120; ++i) {
        const float u = static_cast<float>(i) / 120;
        const float crouch = .22f * (1 - std::abs(u * 2 - 1));
        s.ik().effectors[2].position = {0,.9f-crouch,0};
        const an::Bone root{{0,0,.1f*u}};
        s.w.get<sc::LocalToWorld>(s.player)->value = an::matrix(root);
        const an::Bone aim{{0,1.30f-crouch,.03f+root.t.z}, an::qaxis_angle({0,1,0}, (u-.5f)*3.14159265f)};
        s.w.get<sc::LocalToWorld>(gun)->value = an::matrix(aim);
        const auto p = s.frame();
        pelvis = std::max(pelvis, std::abs(p[0].t.y - (.9f-crouch)));
        feet = std::max(feet, std::max(gap(p[15].t, {.11f,.08f,-root.t.z}), gap(p[18].t, {-.11f,.08f,-root.t.z})));
        an::Pose weapon;
        rifle.to_model(an::last_pose(s.w, gun), weapon);
        for (const int side : {0, 1}) {
            const auto target = an::compose(aim, weapon[side == 0 ? 2u : 1u]);
            const auto hand = an::compose(root, p[side == 0 ? 8u : 12u]);
            worst = std::max(worst, gap(hand.t, target.t));
            rotation = std::max(rotation, turn(hand.r, target.r));
        }
    }
    std::printf("    grip %.6f mm, %.6f radians\n", 1000.0 * static_cast<double>(worst), static_cast<double>(rotation));
    JAGE_CHECK(worst < .001f && rotation < .001f && feet < .001f && pelvis < .001f);
}

JAGE_TEST(full_body_ik, rest_has_no_pose_drift_and_presentation_writes_no_state) {
    Scene s;
    s.goal(IkSlot::LeftHand, grip);
    s.goal(IkSlot::RightHand, {-.21f,1.32f,.45f});
    const auto first = s.frame();
    const auto hash = ecs::world_hash(s.w);
    float drift = 0;
    an::Pose next;
    for (int i = 0; i < 101; ++i) {
        an::present_world(s.w, 1, dt);
        s.rig.to_model(an::last_pose(s.w, s.player), next);
        for (std::size_t k = 0; k < first.size(); ++k) {
            drift = std::max(drift, gap(first[k].t, next[k].t));
            JAGE_CHECK(std::memcmp(&first[k].r, &next[k].r, sizeof(an::Quat)) == 0);
        }
    }
    std::printf("    drift %.9f m\n", static_cast<double>(drift));
    JAGE_CHECK(ecs::world_hash(s.w) == hash);
    JAGE_CHECK(gap(first[8].t, grip) < .001f && drift < 1e-6f);
}

JAGE_TEST(full_body_ik, entity_offset_fades_and_a_missing_target_releases) {
    Scene s;
    const auto e = s.w.create<sc::Transform, sc::LocalToWorld>();
    s.w.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(.15f,1.35f,.39f);
    auto& g = s.goal(IkSlot::LeftHand, {.10f,0,0});
    g.target.id = e.id();
    g.blend_in = g.blend_out = 2*dt;
    const Vec3 middle = an::lerp({.82f,1.42f,0}, grip, .5f);
    JAGE_CHECK(gap(s.frame()[8].t, middle) < .001f);
    JAGE_CHECK(gap(s.frame()[8].t, grip) < .001f);
    s.w.destroy(e);
    JAGE_CHECK(gap(s.frame()[8].t, middle) < .001f);
    JAGE_CHECK(gap(s.frame()[8].t, {.82f,1.42f,0}) < .001f);
}

JAGE_TEST(full_body_ik, locked_ground_contacts_survive_an_overreach) {
    Scene s;
    (void)s.w.add(s.player, ecs::type_id<an::FootLock>());
    (void)s.w.add(s.player, ecs::type_id<an::FootPlacement>());
    auto& lock = *s.w.get<an::FootLock>(s.player);
    lock.left_contact = lock.right_contact = 1;
    const auto start = s.frame();
    s.goal(IkSlot::RightHand, {-.3f,1.6f,1.3f});
    s.goal(IkSlot::LeftFoot, {.3f,.6f,.2f});
    const auto end = s.frame();
    JAGE_CHECK(end[12].t.z > .65f);
    JAGE_CHECK(gap(start[15].t, end[15].t) < .001f && gap(start[18].t, end[18].t) < .001f);
}

JAGE_TEST(full_body_ik, head_feet_and_pelvis_share_the_solve) {
    Scene s;
    s.goal(IkSlot::Hips, {0,.8f,0});
    s.goal(IkSlot::Head, {0,1.56f,0}).rotation_weight = 1;
    s.goal(IkSlot::LeftFoot, {.11f,.19f,.15f});
    s.goal(IkSlot::RightFoot, {-.11f,.08f,-.13f});
    const auto p = s.frame();
    JAGE_CHECK(gap(p[0].t,{0,.8f,0}) < .001f && gap(p[4].t,{0,1.56f,0}) < .001f);
    JAGE_CHECK(gap(p[15].t,{.11f,.19f,.15f}) < .001f && gap(p[18].t,{-.11f,.08f,-.13f}) < .001f);
}

JAGE_TEST(full_body_ik, one_and_eight_workers_match_bit_for_bit) {
    auto run = [](unsigned count) {
        Scene s;
        jage::jobs::start(count);
        an::Budget budget;
        budget.probes_per_frame = 11;
        an::set_budget(budget);
        an::set_ground_probe([](Vec3 from, Vec3, Vec3& hit, Vec3& up) {
            hit = {from.x,.075f,from.z};
            up = {0,1,0};
            return true;
        });
        std::vector<ecs::Entity> actors;
        for (int i = 0; i < 32; ++i) {
            s.player = s.actor(1);
            s.goal(IkSlot::LeftHand, {.25f,1.35f,.39f + .02f*static_cast<float>(i)});
            (void)s.w.add(s.player, ecs::type_id<an::FootPlacement>());
            actors.push_back(s.player);
        }
        (void)s.frame();
        an::Pose all;
        for (auto e : actors) {
            const auto p = an::last_pose(s.w,e);
            all.insert(all.end(),p.begin(),p.end());
        }
        jage::jobs::stop();
        an::set_ground_probe({});
        an::set_budget({});
        return all;
    };
    const auto a = run(1), b = run(8);
    JAGE_CHECK(a.size() == 32*19 && a.size() == b.size() && std::memcmp(a.data(),b.data(),a.size()*sizeof(an::Bone)) == 0);
    JAGE_CHECK(an::qangle(a[6].r) > .1f);
}

JAGE_TEST(full_body_ik, off_hand_tracks_a_weapon_attached_to_the_other_hand_in_the_same_frame) {
    Scene s;
    const auto gun = s.w.create<sc::Transform, sc::LocalToWorld, an::Attachment>();
    auto& at = *s.w.get<an::Attachment>(gun);
    at.character.id = s.player.id();
    at.bone = jage::schema::intern("RightHand");
    at.position = {.8f,0,.1f};
    const Vec3 offset{.08f,0,.32f};
    s.goal(IkSlot::LeftHand, offset).target.id = gun.id();
    s.goal(IkSlot::RightHand, {-.68f,1.42f,0}).rotation_weight = 1;
    float worst = 0;
    for (int i = 0; i <= 60; ++i) {
        s.w.get<an::Attachment>(gun)->rotation = an::qaxis_angle({0,1,0}, static_cast<float>(i)/60 - .5f);
        const auto p = s.frame();
        const auto* shown = an::presented(s.w).worlds;
        JAGE_CHECK(shown && shown->contains(gun.id()));
        if (!shown || !shown->contains(gun.id())) return;
        const auto& m = shown->at(gun.id()).m;
        const Vec3 point{m[12]+offset.x*m[0]+offset.z*m[8],m[13]+offset.x*m[1]+offset.z*m[9],m[14]+offset.x*m[2]+offset.z*m[10]};
        worst = std::max(worst,gap(point,p[8].t));
    }
    std::printf("    attached grip %.6f mm\n", 1000.0 * static_cast<double>(worst));
    JAGE_CHECK(worst < .001f);
}

JAGE_TEST(full_body_ik, headless_probe_reaches_and_pulls) {
    for (const auto& probe : jage::core::probes()) if (probe.subsystem == "animation" && probe.name == "full-body-ik") {
        JAGE_CHECK(probe.fn());
        return;
    }
    JAGE_CHECK(false);
}

JAGE_TEST(full_body_ik, locked_feet_bound_pelvis_roll_on_a_narrow_stance) {
    Scene s;
    (void)s.w.add(s.player, ecs::type_id<an::FootLock>());
    auto& lock = *s.w.get<an::FootLock>(s.player);
    lock.left_contact = lock.right_contact = 1;
    const auto start = s.frame();
    s.ik().max_shift = 0;
    auto& g = s.goal(IkSlot::Hips, {});
    g.position_weight = 0;
    g.rotation_weight = 1;
    g.rotation = an::qaxis_angle({0,0,1}, .9f);
    const auto end = s.frame();
    const float drift = std::max(gap(start[15].t, end[15].t), gap(start[18].t, end[18].t));
    std::printf("    foot under pelvis roll %.6f mm\n", 1000.0 * static_cast<double>(drift));
    JAGE_CHECK(turn(start[0].r, end[0].r) > .05f && drift < .001f);
}

JAGE_TEST(full_body_ik, world_goal_on_a_rotated_nonuniformly_scaled_actor) {
    Scene s;
    const an::Bone root{{3,1,-2}, an::qaxis_angle({0,1,0}, .85f), {2,1,.6f}};
    s.w.get<sc::LocalToWorld>(s.player)->value = an::matrix(root);
    const auto point = an::compose(root, an::Bone{grip}).t;
    s.goal(IkSlot::LeftHand, point);
    const float error = gap(point, an::compose(root, s.frame()[8]).t);
    std::printf("    scaled actor %.6f mm\n", 1000.0 * static_cast<double>(error));
    JAGE_CHECK(error < .001f);
}

JAGE_TEST(full_body_ik, overreach_holds_both_animated_feet_without_contact_modifiers) {
    Scene s;
    const auto start = s.frame();
    s.goal(IkSlot::RightHand, {-.3f,1.36f,2});
    const auto end = s.frame();
    const float slide = std::max(gap(start[15].t, end[15].t), gap(start[18].t, end[18].t));
    std::printf("    animated foot slide %.6f mm\n", 1000.0 * static_cast<double>(slide));
    JAGE_CHECK(gap(start[0].t, end[0].t) > .05f && slide < .001f);
    JAGE_CHECK(turn(start[15].r, end[15].r) < .001f && turn(start[18].r, end[18].r) < .001f);
}

JAGE_TEST(full_body_ik, planting_and_releasing_follow_the_lock_blend) {
    Scene s;
    (void)s.w.add(s.player, ecs::type_id<an::FootLock>());
    s.goal(IkSlot::Hips, {0,.9f,.12f});
    auto& lock = *s.w.get<an::FootLock>(s.player);
    lock.blend_in = lock.blend_out = 8*dt;
    float last = s.frame()[15].t.z;
    JAGE_CHECK(std::abs(last - .12f) < .001f);
    float step = 0;
    for (int i = 0; i < 16; ++i) {
        s.w.get<an::FootLock>(s.player)->left_contact = i < 8 ? 1.0f : 0.0f;
        const float z = s.frame()[15].t.z;
        if (i == 7) JAGE_CHECK(std::abs(z) < .001f);
        step = std::max(step, std::abs(z-last));
        last = z;
    }
    std::printf("    largest lock step %.3f mm\n", 1000.0 * static_cast<double>(step));
    JAGE_CHECK(step < .03f && std::abs(last - .12f) < .001f);
}

JAGE_TEST(full_body_ik, ground_clearance_blends_support_through_liftoff) {
    Scene s;
    (void)s.w.add(s.player, ecs::type_id<an::FootPlacement>());
    s.goal(IkSlot::Hips, {0,.9f,.12f});
    float last = s.frame()[15].t.z, step = 0;
    JAGE_CHECK(std::abs(last) < .001f);
    for (int i = 1; i <= 10; ++i) {
        s.w.get<an::FootPlacement>(s.player)->foot_height = .08f - .005f*static_cast<float>(i);
        const float z = s.frame()[15].t.z;
        step = std::max(step, std::abs(z-last));
        last = z;
    }
    std::printf("    largest clearance step %.3f mm\n", 1000.0 * static_cast<double>(step));
    JAGE_CHECK(step < .025f && std::abs(last - .12f) < .001f);
}

JAGE_TEST(full_body_ik, a_crouched_spine_fades_into_and_out_of_its_limit) {
    auto sk = humanoid();
    sk.names[0] = "Hips";
    sk.names[1] = "Spine";
    const an::FullBodyRig rig(sk);
    an::FullBodyIk ik;
    ik.joints.push_back({jage::schema::intern("Spine"), 20, 0});
    an::IkTargets goals{};
    constexpr float rad = 3.14159265f / 180;
    auto angle = [&](float weight) {
        an::PoseSpace ps{&sk, sk.rest, {}};
        ps.local[1].r = an::qaxis_angle({1,0,0}, 35*rad);
        ps.build();
        goals[an::FullBodyRig::RightHand].rotation_weight = weight;
        an::full_body_ik(ps, rig, ik, goals);
        return an::qangle(ps.local[1].r) / rad;
    };
    JAGE_CHECK(std::abs(angle(0) - 35) < .01f);
    JAGE_CHECK(std::abs(angle(.01f) - 34.85f) < .02f);
    JAGE_CHECK(std::abs(angle(1) - 20) < .01f);
    JAGE_CHECK(std::abs(angle(.5f) - 27.5f) < .02f);
}

namespace {
void check_grip(bool child, bool prop) {
    auto sk = humanoid();
    if (prop) {
        sk.names.push_back("weapon_mount");
        sk.parents.push_back(12);
        sk.rest.push_back(an::Bone{{.1f,0,0}});
    }
    Scene s(sk);
    const auto rifle = s.w.create<sc::Transform, sc::LocalToWorld, an::Attachment>();
    auto& at = *s.w.get<an::Attachment>(rifle);
    at.character.id = s.player.id();
    at.bone = jage::schema::intern(prop ? "weapon_mount" : "RightHand");
    at.position = {prop ? .65f : .75f,0,.1f};
    const auto target = child ? s.w.create<sc::Transform, sc::LocalToWorld>() : rifle;
    if (child) {
        JAGE_CHECK(ecs::set_parent(s.w, target, rifle));
        s.w.get<sc::Transform>(target)->position = {.08f,0,.22f};
    }
    auto& off = s.goal(IkSlot::LeftHand, {});
    off.rotation_weight = 1;
    off.target.id = target.id();
    auto& driver = s.goal(IkSlot::RightHand, {-.63f,1.32f,.08f});
    driver.rotation_weight = 1;
    driver.rotation = an::qaxis_angle({0,1,0}, .12f);
    const auto p = s.frame();
    const auto* shown = an::presented(s.w).worlds;
    JAGE_CHECK(shown && shown->contains(target.id()));
    if (!shown || !shown->contains(target.id())) return;
    const auto point = an::bone_of(shown->at(target.id()));
    const float miss = gap(point.t, p[8].t);
    std::printf("    grip miss %.6f mm\n", 1000.0 * static_cast<double>(miss));
    JAGE_CHECK(miss < .001f && turn(point.r, p[8].r) < .001f);
}
}

JAGE_TEST(full_body_ik, grip_child_tracks_the_solved_hand) { check_grip(true, false); }
JAGE_TEST(full_body_ik, prop_bone_below_the_driver_tracks_the_solved_hand) { check_grip(false, true); }

JAGE_TEST(full_body_ik, resuming_after_a_budget_skip_restores_only_active_grips) {
    Scene s;
    s.goal(IkSlot::LeftHand, grip).blend_in = 4*dt;
    s.goal(IkSlot::RightHand, {-.21f,1.32f,.45f}).blend_out = 6*dt;
    for (int i = 0; i < 4; ++i) (void)s.frame();
    an::Budget reduced;
    reduced.full_characters = 0;
    an::set_budget(reduced);
    s.ik().effectors[1].active = false;
    (void)s.frame();
    an::set_budget({});
    const auto p = s.frame();
    JAGE_CHECK(gap(p[8].t, grip) < .001f);
    JAGE_CHECK(gap(p[12].t, {-.82f,1.42f,0}) < .001f);
}

JAGE_TEST(full_body_ik, straight_knee_bends_towards_the_avatars_facing) {
    auto sk = humanoid();
    sk.rest[13].t = {0,0,-.11f};
    sk.rest[16].t = {0,0,.11f};
    sk.rest[14].t.z = sk.rest[15].t.z = 0;
    Scene s(sk);
    s.goal(IkSlot::LeftFoot, {0,.22f,-.11f});
    const auto p = s.frame();
    JAGE_CHECK(p[14].t.x > .1f && std::abs(p[14].t.z + .11f) < .001f);
    JAGE_CHECK(gap(p[15].t, {0,.22f,-.11f}) < .001f);
}

namespace {
struct Limb { IkSlot tip, joint; std::size_t root, bend, end; Vec3 reach; };
constexpr Limb kLimbs[] = {
    {IkSlot::LeftHand, IkSlot::LeftElbow, 6, 7, 8, grip}, {IkSlot::RightHand, IkSlot::RightElbow, 10, 11, 12, {-.21f,1.32f,.45f}},
    {IkSlot::LeftFoot, IkSlot::LeftKnee, 13, 14, 15, {.15f,.25f,.1f}}, {IkSlot::RightFoot, IkSlot::RightKnee, 16, 17, 18, {-.15f,.2f,-.1f}}};

Vec3 along(const an::Pose& p, const Limb& l) { return an::normalize(an::sub(p[l.end].t, p[l.root].t)); }
Vec3 beside(const an::Pose& p, const Limb& l, Vec3 at) {
    const Vec3 v = an::sub(at, p[l.root].t), line = along(p, l);
    return an::sub(v, an::mul(line, an::dot(v, line)));
}
// Metres between the joint and the place on its circle that lies in the plane through the limb's ends and the goal, on the goal's side.
float off_goal(const an::Pose& p, const Limb& l, Vec3 goal) {
    const Vec3 joint = beside(p, l, p[l.bend].t);
    return gap(joint, an::mul(an::normalize(beside(p, l, goal)), an::length(joint)));
}
}  // namespace

JAGE_TEST(full_body_ik, an_elbow_and_a_knee_bend_towards_their_goals_and_the_tips_stay) {
    float clip = 0, worst = 0, tips = 0, turned = 0, half = 0, held = 0;
    for (const bool reaches : {true, false})
        for (int k = 0; k < 8; ++k) {
            const float a = static_cast<float>(k) * .7854f + .2f;
            Scene plain, all, some, bound, stiff;
            for (Scene* s : {&plain, &all, &some, &bound, &stiff}) if (reaches) for (const Limb& l : kLimbs) s->goal(l.tip, l.reach);
            const auto from = plain.frame();
            std::array<Vec3, 4> goals;
            for (std::size_t i = 0; i < goals.size(); ++i) {
                const Limb& l = kLimbs[i];
                const Vec3 line = along(from, l), u = an::normalize(an::cross(line, Vec3{.3f, .4f, .86f})), v = an::cross(line, u);
                goals[i] = an::add(an::mul(an::add(from[l.root].t, from[l.end].t), .5f), an::add(an::mul(u, .5f * std::cos(a)), an::mul(v, .5f * std::sin(a))));
                all.goal(l.joint, goals[i]);
                some.goal(l.joint, goals[i]).position_weight = .5f;
                stiff.goal(l.joint, goals[i]);
            }
            for (Scene* s : {&bound, &stiff}) {
                s->ik().joints.push_back({jage::schema::intern("LeftUpperArm"), 180, .5f});
                s->ik().joints.push_back({jage::schema::intern("RightUpperLeg"), 40, 0});
            }
            const auto to = all.frame(), between = some.frame(), without = bound.frame(), slow = stiff.frame();
            for (std::size_t i = 0; i < goals.size(); ++i) {
                const Limb& l = kLimbs[i];
                clip = std::max(clip, off_goal(from, l, goals[i]));
                worst = std::max(worst, off_goal(to, l, goals[i]));
                tips = std::max(tips, gap(from[l.end].t, to[l.end].t));
                turned = std::max(turned, turn(from[l.end].r, to[l.end].r));
                held = std::max(held, gap(without[l.end].t, slow[l.end].t));
                const Vec3 was = beside(from, l, from[l.bend].t), now = beside(between, l, between[l.bend].t), wanted = beside(from, l, goals[i]);
                half = std::max(half, std::abs(turn(an::qfrom_to(was, now), {}) * 2 - turn(an::qfrom_to(was, wanted), {})));
            }
        }
    std::printf("    the joints stand %.1f mm off their goals' plane without them and %.4f mm with them; the tips move %.4f mm and turn %.5f degrees, %.4f mm with a stiff upper joint; half a weight is %.4f degrees off half the way\n",
                1000.0 * static_cast<double>(clip), 1000.0 * static_cast<double>(worst), 1000.0 * static_cast<double>(tips), 57.29578 * static_cast<double>(turned), 1000.0 * static_cast<double>(held), 57.29578 * static_cast<double>(half));
    JAGE_CHECK(clip > .2f && worst < 1e-4f);
    JAGE_CHECK(tips < 1e-4f && turned < 1e-3f && held < 1e-3f);
    JAGE_CHECK(half < .002f);
}

JAGE_TEST(full_body_ik, a_bend_goal_that_crosses_or_circles_the_limb_never_flips_the_joint) {
    // through the line, past it by a hair, and round it at half a turn a second
    enum class Way { Through, Past, Round };
    struct Case { float weight, limit, stiffness, tip_stiffness; };
    for (const Way way : {Way::Through, Way::Past, Way::Round})
        for (const auto [weight, limit, stiffness, tip_stiffness] : {Case{1, 180, 0, 0}, {.5f, 180, 0, 0}, {1, 60, 0, 0}, {1, 180, .5f, 0}, {1, 180, 0, .5f}, {.75f, 60, .25f, .5f}})
            for (const Limb& l : {kLimbs[0], kLimbs[3]}) {
                Scene s;
                s.goal(l.tip, l.reach);
                s.ik().joints.push_back({jage::schema::intern(l.root == 6 ? "LeftUpperArm" : "RightUpperLeg"), limit, stiffness});
                s.ik().joints.push_back({jage::schema::intern(l.root == 6 ? "LeftHand" : "RightFoot"), 180, tip_stiffness});
                const auto from = s.frame();
                const Vec3 middle = an::mul(an::add(from[l.root].t, from[l.end].t), .5f);
                const Vec3 u = an::normalize(beside(from, l, an::add(from[l.bend].t, {.03f, .02f, .01f}))), v = an::cross(along(from, l), u);
                s.goal(l.joint, {}).position_weight = weight;
                an::Pose last;
                float largest = 0, radius = 0, tip = 0, lean = 0, twist = 0, behind = 0;
                Vec3 at{};
                const int frames = way == Way::Round ? 300 : 30;
                for (int i = 0; i < frames + 60; ++i) {
                    const float t = std::min(1.0f, static_cast<float>(i) / static_cast<float>(frames)), a = 15.70796f * t;
                    at = way == Way::Round ? an::add(an::mul(u, .4f * std::cos(a)), an::mul(v, .4f * std::sin(a)))
                                           : an::add(an::mul(u, .4f - .8f * t), an::mul(v, way == Way::Past ? .002f : 0));
                    at = an::add(middle, at);
                    s.ik().effectors[1].position = at;
                    const auto now = s.frame();
                    if (!last.empty()) { largest = std::max(largest, gap(now[l.bend].t, last[l.bend].t)); twist = std::max(twist, turn(last[l.end].r, now[l.end].r)); }
                    radius = std::max(radius, an::length(beside(now, l, now[l.bend].t)));
                    tip = std::max(tip, gap(now[l.end].t, from[l.end].t));
                    lean = std::max(lean, 57.29578f * turn(an::last_pose(s.w, s.player)[l.root].r, humanoid().rest[l.root].r));
                    behind = std::max(behind, off_goal(now, l, at));
                    last = now;
                }
                const float off = off_goal(last, l, at);
                std::printf("    %s, weight %.2f, limit %.0f, stiffness %.2f and %.2f: a joint %.3f m off its line moves %.1f mm in a frame at most, in the end %.4f mm off; its bone leans %.2f degrees at most, the tip moves %.4f mm and turns %.2f degrees in a frame at most\n",
                            way == Way::Through ? "through the line" : way == Way::Past ? "2 mm past the line" : "round the line", static_cast<double>(weight), static_cast<double>(limit), static_cast<double>(stiffness), static_cast<double>(tip_stiffness),
                            static_cast<double>(radius), 1000.0 * static_cast<double>(largest), 1000.0 * static_cast<double>(off), static_cast<double>(lean), 1000.0 * static_cast<double>(tip), 57.29578 * static_cast<double>(twist));
                JAGE_CHECK(largest < radius * 6.2832f * dt * 1.02f && tip < 1e-4f && lean < limit + .05f);
                JAGE_CHECK(weight < 1 || limit < 180 || stiffness > 0 || off < 1e-4f);
                // a joint that takes all of the turn stands at a goal slower than its pace, whatever its tip does
                if (weight == 1 && limit == 180 && stiffness == 0 && way == Way::Round) {
                    std::printf("      the joint is %.4f mm off the goal's side at most on the way\n", 1000.0 * static_cast<double>(behind));
                    JAGE_CHECK(behind < 1e-4f);
                }
                JAGE_CHECK(twist < 6.2832f * dt * tip_stiffness * 1.02f + 1e-3f);
            }
}

// Bug: a stiff upper joint took the square of its share of the way.
JAGE_TEST(full_body_ik, a_stiff_limb_goes_its_share_of_the_way_to_a_bend_goal) {
    for (const Limb& l : {kLimbs[0], kLimbs[3]}) for (const float stiffness : {.25f, .5f, .75f, 1.0f}) {
        Scene s;
        s.goal(l.tip, l.reach);
        s.ik().joints.push_back({jage::schema::intern(l.root == 6 ? "LeftUpperArm" : "RightUpperLeg"), 180, stiffness});
        const auto from = s.frame();
        const Vec3 was = beside(from, l, from[l.bend].t);
        s.goal(l.joint, an::add(an::mul(an::add(from[l.root].t, from[l.end].t), .5f), an::mul(an::normalize(an::cross(along(from, l), was)), .4f)));
        const auto to = s.frame();
        const float went = 57.29578f * turn(an::qfrom_to(was, beside(to, l, to[l.bend].t)), {});
        std::printf("    stiffness %.2f: a goal 90 degrees off turns the joint by %.3f degrees\n", static_cast<double>(stiffness), static_cast<double>(went));
        JAGE_CHECK(std::abs(went - 90 * (1 - stiffness)) < .05f);
    }
}

// Bug: below the full weight whole rounds of the goal added up: a character that turned once beside it kept its knee on the far side.
JAGE_TEST(full_body_ik, a_bend_goal_that_went_all_the_way_round_leaves_the_joint_where_it_was) {
    for (const auto [weight, stiffness] : {std::pair{.5f, 0.0f}, {.25f, 0.0f}, {.75f, .5f}, {1.0f, .5f}}) for (const float rounds : {1.0f, -1.0f, 3.0f}) for (const Limb& l : {kLimbs[0], kLimbs[2]}) {
        Scene s;
        s.goal(l.tip, l.reach);
        s.ik().joints.push_back({jage::schema::intern(l.root == 6 ? "LeftUpperArm" : "LeftUpperLeg"), 180, stiffness});
        const auto from = s.frame();
        const Vec3 middle = an::mul(an::add(from[l.root].t, from[l.end].t), .5f), u = an::normalize(beside(from, l, from[l.bend].t)), v = an::cross(along(from, l), u);
        s.goal(l.joint, {}).position_weight = weight;
        const int frames = static_cast<int>(120 * std::abs(rounds));
        float largest = 0;
        an::Pose last;
        for (int i = 0; i <= frames + 60; ++i) {
            const float a = 6.2831853f * rounds * std::min(1.0f, static_cast<float>(i) / static_cast<float>(frames));
            s.ik().effectors[1].position = an::add(middle, an::add(an::mul(u, .4f * std::cos(a)), an::mul(v, .4f * std::sin(a))));
            const auto now = s.frame();
            if (!last.empty()) largest = std::max(largest, gap(now[l.bend].t, last[l.bend].t));
            last = now;
        }
        const float left = gap(last[l.bend].t, from[l.bend].t);
        std::printf("    weight %.2f, stiffness %.2f, %+.0f rounds: %.3f mm from the pose without a goal, %.1f mm in a frame at most\n", static_cast<double>(weight), static_cast<double>(stiffness), static_cast<double>(rounds), 1000.0 * static_cast<double>(left), 1000.0 * static_cast<double>(largest));
        JAGE_CHECK(left < 1e-4f && largest < an::length(beside(from, l, from[l.bend].t)) * 6.2832f * dt * 1.02f);
    }
}

namespace {
// The solver on one arm with a goal for its elbow. The clip turns the arm `round` degrees about its line from the rest its limits count from.
struct Arm {
    static constexpr float kDegrees = 57.29578f;
    an::Skeleton rig;
    an::FullBodyIk ik;
    an::BendMemory memory;
    an::Pose clip, local, model;
    Vec3 middle, u, v;
    explicit Arm(float round = 0) : rig(humanoid()) {
        rig.names[0] = "Hips", rig.names[1] = "Spine", rig.names[8] = "LeftHand";
        clip = rig.rest;
        rig.to_model(clip, model);
        clip[6].r = an::qaxis_angle(along(model, kLimbs[0]), round / kDegrees);
        rig.to_model(clip, model);
        middle = an::mul(an::add(model[6].t, model[8].t), .5f);
        u = an::normalize(beside(model, kLimbs[0], model[7].t));
        v = an::cross(along(model, kLimbs[0]), u);
        memory.seconds = dt;
    }
    void joint(const char* slot, float limit, float stiffness) { ik.joints.push_back({jage::schema::intern(slot), limit, stiffness}); }
    // The goal `degrees` round from the clip's side; the degrees the elbow and the hand's own bone turned since the last frame.
    struct Step { float elbow, hand; };
    Step frame(float degrees, float weight, const an::Quat* own = nullptr) {
        const Vec3 at = an::add(middle, an::add(an::mul(u, .4f * std::cos(degrees / kDegrees)), an::mul(v, .4f * std::sin(degrees / kDegrees))));
        an::IkTargets goals{};
        goals[static_cast<std::size_t>(IkSlot::LeftElbow)] = {an::Bone{at}, weight};
        if (own != nullptr) goals[static_cast<std::size_t>(IkSlot::LeftHand)] = {an::Bone{model[8].t, *own}, 0, 1};
        an::PoseSpace pose;
        pose.skeleton = &rig;
        pose.local = clip;
        pose.build();
        const Vec3 before = beside(model, kLimbs[0], model[7].t);
        const an::Quat hand = local.empty() ? clip[8].r : local[8].r;
        an::full_body_ik(pose, an::FullBodyRig(rig), ik, goals, {}, {}, &memory);
        local = pose.local, model = pose.model;
        return {kDegrees * turn(an::qfrom_to(before, beside(model, kLimbs[0], model[7].t)), {}), kDegrees * turn(hand, local[8].r)};
    }
    // What a limited hand may turn in a frame beyond the elbow's own turn there: 360 degrees a second.
    static float over(Step step, float limit) { return step.hand - step.elbow * (limit / kDegrees / 2) / std::sin(limit / kDegrees / 2) - 6; }
    // Degrees the hand's own bone is off its clip.
    float hand_off() const { return kDegrees * turn(clip[8].r, local[8].r); }
    // Degrees between the elbow and the goal's side.
    float off(float degrees) const {
        const Vec3 side = an::add(an::mul(u, std::cos(degrees / kDegrees)), an::mul(v, std::sin(degrees / kDegrees)));
        return kDegrees * turn(an::qfrom_to(an::normalize(beside(model, kLimbs[0], model[7].t)), side), {});
    }
};
}  // namespace

// Bug: a limit cut the way back to the hand's own rotation before its stiff part went on with the limb: a stiff hand stood 60 degrees off.
JAGE_TEST(full_body_ik, a_limited_hand_is_turned_once_and_stands_where_its_stiffness_puts_it) {
    for (const auto [stiffness, stands] : {std::pair{1.0f, 0.0f}, {.5f, 60.0f}, {0.0f, 60.0f}}) for (const float way : {1.0f, -1.0f}) {
        Arm arm;
        arm.joint("LeftHand", 60, stiffness);
        (void)arm.frame(120 * way, 1);
        const float off = arm.hand_off(), aside = arm.off(120 * way);
        float most = 0;
        for (int i = 1; i <= 360; ++i) most = std::max(most, arm.frame((120 + 3 * static_cast<float>(std::min(i, 300))) * way, 1).hand);
        std::printf("    stiffness %.1f, way %+.0f: with the elbow 120 degrees round the hand stands %.2f degrees off its clip in the arm, the elbow %.3f off its goal; a goal that circles turns the hand %.2f degrees in a frame at most\n",
                    static_cast<double>(stiffness), static_cast<double>(way), static_cast<double>(off), static_cast<double>(aside), static_cast<double>(most));
        JAGE_CHECK(std::abs(off - stands) < .1f && aside < .1f && most < (stiffness < 1 ? 13.0f : .1f));
    }
}

// Bug: past half a turn a limited hand jumped from one end of its range to the other in a frame.
JAGE_TEST(full_body_ik, a_limited_hand_goes_through_its_range_to_the_other_end_and_arrives) {
    for (const float way : {1.0f, -1.0f}) {
        Arm arm;
        arm.joint("LeftHand", 120, 0);
        float most = 0, over = -1e9f;
        for (int i = 0; i <= 180; ++i) {
            const auto step = arm.frame(3 * static_cast<float>(std::min(i, 90)) * way, 1);
            if (i > 0) most = std::max(most, step.hand), over = std::max(over, Arm::over(step, 120));
        }
        std::printf("    way %+.0f: a goal that comes to rest 270 degrees round leaves the hand %.2f degrees off its clip, %.2f degrees in a frame at most\n", static_cast<double>(way), static_cast<double>(arm.hand_off()), static_cast<double>(most));
        JAGE_CHECK(over < .1f && std::abs(arm.hand_off() - 90) < .1f);
    }
}

// A limited hand's own goal is never held back, whatever the frame rate.
JAGE_TEST(full_body_ik, a_limited_hand_follows_its_own_goal_at_every_frame_rate) {
    for (const int rate : {60, 120}) for (const float way : {1.0f, -1.0f}) {
        Arm arm;
        arm.joint("LeftHand", 60, 0);
        arm.memory.seconds = 1.0f / static_cast<float>(rate);
        const an::Quat clip = arm.model[8].r;
        float most = 0;
        for (int i = -3; i <= rate / 4; ++i) {
            const float asked = 80 - 120 * std::clamp(static_cast<float>(i) / (.08f * static_cast<float>(rate)), 0.0f, 1.0f);
            const an::Quat own = an::qmul(clip, an::qaxis_angle({1, 0, 0}, asked * way / Arm::kDegrees));
            (void)arm.frame(0, 1, &own);
            most = std::max(most, Arm::kDegrees * turn(own, arm.model[8].r) - std::max(0.0f, asked - 60));
        }
        std::printf("    %d frames a second, way %+.0f: a hand goal from 80 to -40 degrees in 80 ms has the hand %.2f degrees behind what its limit of 60 allows\n", rate, static_cast<double>(way), static_cast<double>(most));
        JAGE_CHECK(most < .1f);
    }
}

// The bend goal goes while the hand is still on its way to the other end of its range.
JAGE_TEST(full_body_ik, a_limited_hand_on_its_way_arrives_without_a_jump_when_the_bend_goal_goes) {
    for (const float way : {1.0f, -1.0f}) {
        float over = -1e9f, after = 0;
        bool same = true;
        for (int held = 60; held <= 80; ++held) {
            Arm arm;
            arm.joint("LeftHand", 80, 0);
            for (int i = 0; i <= held + 60; ++i) {
                const float weight = std::clamp(static_cast<float>(held + 6 - i) / 6, 0.0f, 1.0f);
                const auto step = arm.frame(3 * static_cast<float>(std::min(i, held)) * way, weight);
                if (i > 0) over = std::max(over, Arm::over(step, 80));
                if (weight <= 0) after = std::max(after, step.hand - step.elbow);
            }
            same = same && std::memcmp(arm.local.data(), arm.clip.data(), arm.clip.size() * sizeof(an::Bone)) == 0;
        }
        std::printf("    way %+.0f: let go in 6 frames, 180 to 240 degrees round, the hand turns %.2f degrees a frame at most once the goal is gone; most over its pace %.2f\n", static_cast<double>(way), static_cast<double>(after), static_cast<double>(over));
        JAGE_CHECK(over < .1f && after < 6.2f && same);
    }
}

// The clip holds the hand near one end of its range, so the way back is longer than what the elbow's own way back gives.
JAGE_TEST(full_body_ik, a_limited_hand_goes_on_to_its_clip_when_the_bend_goal_is_gone) {
    float first[2] = {-1e9f, -1e9f};  // over its pace in the first frame without the goal, from the lower and the upper end of the range
    int stood[2] = {};
    for (const float way : {1.0f, -1.0f}) for (const float own : {100.0f, -100.0f}) {
        float over = -1e9f, after = 0;
        bool same = true;
        for (int held = 5; held <= 115; ++held) {
            Arm arm;
            arm.joint("LeftHand", 120, 0);
            const Vec3 axis = an::qrotate(an::qconj(arm.model[8].r), along(arm.model, kLimbs[0]));
            arm.clip[8].r = an::qmul(arm.clip[8].r, an::qaxis_angle(axis, own / Arm::kDegrees));
            for (int i = 0; i <= held + 60; ++i) {
                float from = 0;
                if (i == held + 1) {
                    const an::Quat q = an::qmul(an::qconj(arm.rig.rest[8].r), arm.local[8].r);
                    from = 2 * Arm::kDegrees * std::atan(an::dot({q.x, q.y, q.z}, axis) / q.w);
                }
                const auto step = arm.frame(3 * static_cast<float>(std::min(i, held)) * way, i <= held ? 1.0f : 0.0f);
                if (i > 0) over = std::max(over, Arm::over(step, 120));
                if (i > held + 1) after = std::max(after, step.hand);
                if (std::abs(from) > 119.9f) ++stood[from > 0], first[from > 0] = std::max(first[from > 0], Arm::over(step, 120));
            }
            same = same && std::memcmp(arm.local.data(), arm.clip.data(), arm.clip.size() * sizeof(an::Bone)) == 0;
        }
        std::printf("    way %+.0f, the clip's hand %+.0f degrees from rest: the hand goes on with %.2f degrees a frame after the goal is gone; most over its pace %.2f\n", static_cast<double>(way), static_cast<double>(own), static_cast<double>(after), static_cast<double>(over));
        JAGE_CHECK(over < .1f && after > 5.8f && after < 6.2f && same);
    }
    for (const int end : {0, 1}) {
        std::printf("    the goal gone with the hand at the %s end of its range, %d times: %.2f degrees over its pace in the first frame\n", end ? "upper" : "lower", stood[end], static_cast<double>(first[end]));
        JAGE_CHECK(stood[end] > 0 && first[end] < .1f);
    }
}

// Bug: at the full weight a whole round was taken off a limited joint, whose range does not repeat: the elbow jumped to its other end.
JAGE_TEST(full_body_ik, a_limited_elbow_stays_at_its_goal_beyond_the_half_turn_when_the_weight_becomes_whole) {
    for (const float hand : {0.0f, .5f}) for (const float way : {1.0f, -1.0f}) {
        Arm arm(-60 * way);
        arm.joint("LeftUpperArm", 150, 0);
        arm.joint("LeftHand", 180, hand);
        float most = 0;
        for (int i = 0; i <= 65; ++i) most = std::max(most, arm.frame(3 * static_cast<float>(i) * way, .9f).elbow);
        for (int i = 1; i <= 120; ++i) most = std::max(most, arm.frame(195 * way, std::min(1.0f, .9f + .01f * static_cast<float>(i))).elbow);
        const float off = arm.off(195 * way);
        std::printf("    hand stiffness %.1f, way %+.0f: the elbow turns %.2f degrees in a frame at most and ends %.3f degrees off its goal\n", static_cast<double>(hand), static_cast<double>(way), static_cast<double>(most), static_cast<double>(off));
        JAGE_CHECK(most < 10 && off < .1f);
    }
}

// Bug: the rounds of a stiff hand became the elbow's as the weight went: 45 degrees round, it swung 315 degrees back.
JAGE_TEST(full_body_ik, an_elbow_whose_goal_goes_leaves_it_the_short_way) {
    for (const float round : {225.0f, 315.0f}) for (const float way : {1.0f, -1.0f}) {
        Arm arm;
        arm.joint("LeftHand", 180, .5f);
        float went = 0, most = 0;
        for (int i = 0; 3 * i <= static_cast<int>(round); ++i) (void)arm.frame(3 * static_cast<float>(i) * way, 1);
        for (int i = 11; i >= 0; --i) {
            const float step = arm.frame(round * way, static_cast<float>(i) / 12).elbow;
            went += step, most = std::max(most, step);
        }
        std::printf("    a goal %.0f degrees round, way %+.0f, gone in 0.2 s: the elbow turns %.1f degrees, %.1f in a frame at most\n", static_cast<double>(round), static_cast<double>(way), static_cast<double>(went), static_cast<double>(most));
        JAGE_CHECK(went < 360 - round + 1 && most < 20);
    }
}

JAGE_TEST(full_body_ik, a_bend_goal_without_weight_changes_no_bit_and_fades_without_a_step) {
    Scene plain, with;
    for (Scene* s : {&plain, &with}) for (const Limb& l : kLimbs) s->goal(l.tip, l.reach);
    for (const Limb& l : kLimbs) {
        auto& g = with.goal(l.joint, an::add(l.reach, {.4f, .3f, -.4f}));
        g.position_weight = 0;
        g.blend_in = g.blend_out = 20 * dt;
    }
    const auto same = [&] {
        for (Scene* s : {&plain, &with}) s->ik().effectors[0].position.z += .001f;
        (void)plain.frame();
        const auto shown = with.frame();
        const auto &a = an::last_pose(plain.w, plain.player), &b = an::last_pose(with.w, with.player);
        return std::pair{std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Bone)) == 0, shown};
    };
    int equal = 0, apart = 0;
    float largest = 0;
    an::Pose last;
    for (int i = 0; i < 100; ++i) {
        if (i == 5) for (std::size_t k = 4; k < 8; ++k) with.ik().effectors[k].active = false;
        if (i == 30) for (std::size_t k = 4; k < 8; ++k) { with.ik().effectors[k].active = true; with.ik().effectors[k].position_weight = 1; }
        if (i == 60) for (std::size_t k = 4; k < 8; ++k) with.ik().effectors[k].active = false;
        const auto [bits, now] = same();
        equal += bits && (i < 30 || i >= 80);
        apart += !bits && i >= 30 && i < 79;
        if (!last.empty()) for (const Limb& l : kLimbs) largest = std::max(largest, gap(now[l.bend].t, last[l.bend].t));
        last = now;
    }
    std::printf("    %d of 50 frames without a weight have the same bits, %d of 49 with one differ; a joint moves %.1f mm in a frame at most\n", equal, apart, 1000.0 * static_cast<double>(largest));
    JAGE_CHECK(equal == 50 && apart == 49);
    JAGE_CHECK(largest < .06f);
}

// Out to a straight arm and back: the elbow keeps to its side and the upper arm does not spin where it lies on the line.
JAGE_TEST(full_body_ik, a_limb_that_goes_straight_keeps_the_side_of_its_bend_goal) {
    Scene s;
    s.ik().max_shift = 0;
    for (const char* joint : {"Spine", "Chest", "LeftShoulder"}) s.ik().joints.push_back({jage::schema::intern(joint), 0, 1});
    s.goal(IkSlot::LeftHand, grip);
    s.goal(IkSlot::LeftElbow, {.9f, 1.5f, .3f});
    float straight = 1, off = 0, spin = 0, step = 0;
    an::Pose last;
    for (int i = 0; i <= 120; ++i) {
        s.ik().effectors[0].position.z = .39f + .4f * (1 - std::abs(static_cast<float>(i) / 60 - 1));
        const auto now = s.frame();
        const float bent = an::length(beside(now, kLimbs[0], now[7].t));
        straight = std::min(straight, bent);
        if (bent > .04f) off = std::max(off, off_goal(now, kLimbs[0], {.9f, 1.5f, .3f}));
        if (!last.empty()) { spin = std::max(spin, turn(last[6].r, now[6].r)); step = std::max(step, gap(last[7].t, now[7].t)); }
        last = now;
    }
    std::printf("    the elbow comes to %.2f mm of the line, %.4f mm off its plane; the upper arm turns %.2f degrees in a frame at most, the elbow moves %.1f mm\n",
                1000.0 * static_cast<double>(straight), 1000.0 * static_cast<double>(off), 57.29578 * static_cast<double>(spin), 1000.0 * static_cast<double>(step));
    JAGE_CHECK(straight < .001f && off < 1e-4f && spin < .2f && step < .05f);
}

JAGE_TEST(full_body_ik, full_humanoid_reach_cost_and_helper_transforms) {
    jage::assets::Model model;
    an::Skeleton sk;
    std::string error;
    std::vector<int> joints;
    const auto file = JAGE_ANIMATION_FIXTURES "/ue5-mannequin/ue5-mannequin-apose.gltf";
    JAGE_CHECK(an::load_model_file(file, model, error) && an::skeleton_from_model(model, 0, sk, joints, error));
    JAGE_CHECK(sk.size() >= 100);
    if (sk.size() < 100) return;
    Scene s(sk);
    const auto avatar = an::auto_map(sk, *an::builtin_profile("humanoid"));
    an::register_avatar(1, avatar);
    const int hand = avatar.bone_of("LeftHand"), finger = sk.find("index_03_l");
    JAGE_CHECK(hand >= 0 && finger >= 0);
    if (hand < 0 || finger < 0) return;
    const auto ring = s.w.create<sc::Transform, sc::LocalToWorld, an::Attachment>();
    auto& at = *s.w.get<an::Attachment>(ring);
    at.character.id = s.player.id();
    at.bone = jage::schema::intern("index_03_l");
    s.goal(IkSlot::LeftHand, grip);
    s.goal(IkSlot::RightHand, {-.21f,1.32f,.35f});
    const auto near_pose = s.frame();
    JAGE_CHECK(gap(near_pose[static_cast<std::size_t>(hand)].t, grip) < .001f);
    const auto micros = [](auto run) {
        const auto start = std::chrono::steady_clock::now();
        run();
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    };
    using Samples = std::array<double, 101>;
    const auto median = [](Samples& samples) {
        std::sort(samples.begin(), samples.end());
        return samples[samples.size()/2];
    };
    const auto show = [&] { an::present_world(s.w, 1, dt); };
    Samples close{}, far{};
    for (double& sample : close) sample = micros(show);
    s.ik().effectors[0].position.z = 2;
    show();
    for (double& sample : far) sample = micros(show);
    s.ik().effectors[1].position.z = 2;
    const auto far_pose = s.frame();
    JAGE_CHECK(far_pose[static_cast<std::size_t>(hand)].t.z > .55f);
    const auto* shown = an::presented(s.w).worlds;
    JAGE_CHECK(shown && shown->contains(ring.id()));
    if (shown && shown->contains(ring.id()))
        JAGE_CHECK(gap(an::bone_of(shown->at(ring.id())).t, far_pose[static_cast<std::size_t>(finger)].t) < .00001f);
    an::Pose scratch;
    jage::test::timing_bound("two unreachable hands", jage::test::Bound::Below, 32, "full skeleton passes", [&] {
        Samples both{}, passes{}, ratios{};
        for (std::size_t i = 0; i < both.size(); ++i) {
            both[i] = micros(show);
            passes[i] = micros([&] {
                for (int k = 0; k < 8; ++k) sk.to_model(sk.rest, scratch);
            }) / 8;
            ratios[i] = both[i] / std::max(.001, passes[i]);
        }
        std::printf("    %zu bones, %u passes, both near %.3f us, one far %.3f us, both far %.3f us, FK %.3f us\n",
                    sk.size(), static_cast<unsigned>(s.ik().iterations), median(close), median(far), median(both), median(passes));
        return median(ratios);
    });
    s.ik().effectors[0].position = grip;
    s.ik().effectors[1].position = {-.21f,1.32f,.35f};
    Samples hands{}, bent{};
    show();
    for (double& sample : hands) sample = micros(show);
    for (const auto slot : {IkSlot::LeftElbow, IkSlot::RightElbow, IkSlot::LeftKnee, IkSlot::RightKnee}) s.goal(slot, {.5f, .9f, .6f});
    show();
    for (double& sample : bent) sample = micros(show);
    const double without = median(hands), with = median(bent);
    std::printf("    both hands %.3f us, with goals for both elbows and knees %.3f us\n", without, with);
}

JAGE_TEST(full_body_ik, physics_owns_the_driven_arm_and_both_hands_during_a_rise) {
    Scene s;
    JAGE_CHECK(s.w.set(s.player, an::PhysicalAnimation{}));
    const auto body = s.w.create<sc::Transform, sc::LocalToWorld, an::RagdollBone, an::RagdollDrive>();
    const auto hand = s.w.create<sc::Transform, sc::LocalToWorld, an::Attachment>();
    const auto wrist = jage::schema::intern("wrist_L");
    *s.w.get<an::RagdollBone>(body) = {{s.player.id()}, wrist};
    *s.w.get<an::Attachment>(hand) = {{s.player.id()}, wrist};
    const Vec3 driven{.4f, .8f, -.3f}, other{-.25f, 1.35f, .39f};
    s.w.get<sc::Transform>(body)->position = driven;
    s.w.get<sc::LocalToWorld>(body)->value = an::matrix({driven});
    s.goal(IkSlot::LeftHand, grip);
    s.goal(IkSlot::RightHand, other);
    const auto both = s.frame();
    JAGE_CHECK(gap(both[8].t, grip) < .001f && gap(both[12].t, other) < .001f);

    s.w.get<an::RagdollDrive>(body)->blend = 1;
    const auto partial = s.frame();
    const auto* shown = an::presented(s.w).worlds;
    JAGE_CHECK(shown && shown->contains(hand.id()) && gap(shown->at(hand.id()).transform_point({}), driven) < .001f);
    JAGE_CHECK(gap(partial[8].t, grip) > .1f && gap(partial[12].t, other) < .001f);

    auto& control = *s.w.get<an::PhysicalAnimation>(s.player);
    control.limp = true;
    JAGE_CHECK(gap(s.frame()[12].t, other) > .1f);
    control.limp = false;
    control.rising = true;
    s.w.get<an::RagdollDrive>(body)->blend = 0;
    const auto rising = s.frame();
    JAGE_CHECK(gap(rising[8].t, grip) > .1f && gap(rising[12].t, other) > .1f);
    control.rising = false;
    JAGE_CHECK(gap(s.frame()[8].t, grip) < .001f);
}

JAGE_TEST(lod, reduced_ik_blends_solved_endpoints_and_advances_the_grip_by_elapsed_time) {
    Scene s;
    const auto reference = s.actor(1);
    const auto settings = s.w.create<an::AnimationBudget>();
    s.w.get<an::AnimationBudget>(settings)->local_player.id = reference.id();
    an::AnimationLod lod;
    lod.close.period = 3;
    JAGE_CHECK(s.w.set(s.player, lod));
    s.goal(IkSlot::LeftHand, grip).blend_in = 15 * dt;
    *s.w.get<an::FullBodyIk>(reference) = s.ik();
    Vec3 expected{};
    int age = 0, endpoints = 0;
    float worst = 0;
    for (int i = 0; i < 18; ++i) {
        const auto shown = s.frame();
        if (an::stats().evaluated == 2) {
            an::Pose model;
            s.rig.to_model(an::last_pose(s.w, reference), model);
            expected = model[8].t;
            age = 0;
        } else if (++age == 2 && an::stats().interpolated == 1) {
            worst = std::max(worst, gap(shown[8].t, expected));
            ++endpoints;
        }
    }
    std::printf("    reduced grip %.5f mm over %d endpoints\n", 1000.0 * static_cast<double>(worst), endpoints);
    JAGE_CHECK(endpoints >= 4 && worst < .001f);
    JAGE_CHECK(gap(expected, grip) < .001f);
}

JAGE_TEST(lod, an_offscreen_ragdoll_keeps_its_socket_until_the_first_released_pose) {
    Scene s;
    const auto settings = s.w.create<an::AnimationBudget>();
    s.w.get<an::AnimationBudget>(settings)->frame_us = 1;
    an::AnimationLod lod;
    lod.cost_us = 50;
    JAGE_CHECK(s.w.set(s.player, lod));
    s.w.get<an::Animator>(s.player)->culling_mode = an::AnimatorCulling::CullCompletely;
    an::set_preview_view(s.w, [](Vec3, float) { return an::LodProjection{100, 0, false}; });
    const auto body = s.w.create<sc::Transform, sc::LocalToWorld, an::RagdollBone>();
    const auto socket = s.w.create<sc::Transform, an::Attachment>();
    const auto wrist = jage::schema::intern("wrist_L");
    *s.w.get<an::RagdollBone>(body) = {{s.player.id()}, wrist};
    *s.w.get<an::Attachment>(socket) = {{s.player.id()}, wrist};
    const Vec3 other{-.25f, 1.35f, .39f};
    s.goal(IkSlot::RightHand, other);
    for (int frame = 0; frame < 5; ++frame) {
        s.ik().enabled = frame % 2 == 0;
        const Vec3 target{.4f, .8f, -.3f + static_cast<float>(frame) * .1f};
        s.w.get<sc::LocalToWorld>(body)->value = an::matrix({target});
        const auto pose = s.frame();
        const auto* shown = an::presented(s.w).worlds;
        JAGE_CHECK(an::stats().protected_poses == 1 && an::stats().reserved_us == 50 && an::stats().interpolated == 0);
        JAGE_CHECK(shown && shown->contains(socket.id()) && gap(shown->at(socket.id()).transform_point({}), target) < .001f);
        JAGE_CHECK(pose.size() > 12 && (gap(pose[12].t, other) < .001f) == s.ik().enabled);
    }
    s.w.set_enabled(body, false);
    (void)s.frame();
    const auto* shown = an::presented(s.w).worlds;
    JAGE_CHECK(an::stats().protected_poses == 1 && an::stats().evaluated == 1);
    JAGE_CHECK(shown && shown->contains(socket.id()) && shown->at(socket.id()).transform_point({}).x > .7f);
    (void)s.frame();
    JAGE_CHECK(an::stats().hidden == 1 && an::stats().evaluated == 0);
}
