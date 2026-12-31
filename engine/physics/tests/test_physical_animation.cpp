#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "jage/animation/constraint.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/physics/ragdoll.hpp"
#include "jage/net/link.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace {
namespace an = jage::animation;
namespace ph = jage::physics;
namespace ecs = jage::ecs;
namespace jobs = jage::jobs;
using jage::scene::Transform;
using jage::schema::intern;
constexpr float dt = 1.0f / 60;

an::Avatar biped() {
    an::Avatar a;
    a.profile = "humanoid";
    const auto add = [&](std::string name, int parent, an::Vec3 t) {
        a.skeleton.names.push_back(name);
        a.skeleton.parents.push_back(parent);
        a.skeleton.rest.push_back({t, {}, {1, 1, 1}});
        a.map.push_back({name, name});
    };
    add("Hips", -1, {0, 1, 0});
    add("Spine", 0, {0, 0.4f, 0});
    add("LeftUpperArm", 1, {0.25f, 0, 0});
    add("LeftLowerArm", 2, {0.3f, 0, 0});
    add("LeftHand", 3, {0.25f, 0, 0});
    for (const int side : {1, -1}) {
        const std::string prefix = side == 1 ? "Left" : "Right";
        const int i = static_cast<int>(a.skeleton.size());
        add(prefix + "UpperLeg", 0, {0.15f * static_cast<float>(side), 0, 0});
        add(prefix + "LowerLeg", i, {0, -0.5f, 0});
        add(prefix + "Foot", i + 1, {0, -0.5f, 0});
    }
    return a;
}

void clips(const an::Skeleton& sk) {
    an::Graph g;
    auto& l = g.layers.emplace_back();
    auto& m = l.machines.emplace_back();
    l.name = m.name = m.path = "Base";
    m.default_state = 0;
    for (int i = 0; i < 3; ++i) {
        an::ClipSource c;
        c.name = i == 0 ? "Walk" : i == 1 ? "Back" : "Front";
        c.duration = 1;
        c.settings.loop = i == 0;
        const auto turn = [&](const char* bone, an::Vec3 axis, float angle) {
            auto& b = c.bones.emplace_back();
            b.bone = bone;
            b.has_r = true;
            for (int k = 0; k <= 4; ++k) {
                const float t = static_cast<float>(k) * 0.25f;
                const auto q = an::qaxis_angle(axis, angle * (i ? 1 - t : k == 1 ? 1.0f : k == 3 ? -1.0f : 0.0f));
                const float values[]{q.x, q.y, q.z, q.w};
                for (int j = 0; j < 4; ++j) b.r[j].keys.push_back({t, values[j]});
            }
        };
        if (i == 0) {
            turn("LeftUpperLeg", {1, 0, 0}, 0.28f);
            turn("RightUpperLeg", {1, 0, 0}, -0.28f);
            turn("LeftUpperArm", {0, 1, 0}, 0.24f);
            turn("LeftLowerArm", {0, 1, 0}, -0.14f);
        } else {
            turn("Hips", {1, 0, 0}, i == 1 ? -1.57f : 1.57f);
            auto& hips = c.bones.front();
            hips.has_t = true;
            hips.t[1].keys = {{0, 0.15f}, {1, 1}};
            hips.t[0].keys = hips.t[2].keys = {{0, 0}, {1, 0}};
        }
        an::register_clip(0x10u + static_cast<unsigned>(i), an::compress(c, {}, &sk));
        auto& motion = g.motions.emplace_back();
        motion.name = c.name;
        motion.clip = "000000000000001" + std::to_string(i);
        auto& state = l.states.emplace_back();
        state.name = c.name;
        state.path = "Base." + c.name;
        state.motion = i;
        m.states.push_back(i);
    }
    an::register_graph(1, g);
}

struct Rig {
    ecs::World w;
    jage::sim::Simulation sim{w, 60};
    ecs::Entity actor = w.create<an::Animator, an::PhysicalAnimation, Transform>();
    std::vector<ecs::Entity> bodies;
    an::Avatar avatar = biped();

    explicit Rig(bool ground = false) {
        an::link_animation_components();
        an::register_avatar(2, avatar);
        clips(avatar.skeleton);
        auto* animator = w.get<an::Animator>(actor);
        animator->graph.id = 1;
        animator->avatar.id = 2;
        control().face_up = intern("Back");
        control().face_down = intern("Front");
        const auto settings = w.create<ph::PhysicsSettings>();
        w.get<ph::PhysicsSettings>(settings)->parallel_bodies = 1;
        if (ground) {
            const auto floor = w.create<Transform, ph::Collider>();
            w.get<Transform>(floor)->position.y = -0.5f;
            w.get<ph::Collider>(floor)->size = {30, 1, 30};
        }
        std::vector<ph::RagdollPart> parts;
        std::string error;
        JAGE_CHECK(ph::build_ragdoll(avatar, 65, parts, error) && parts.size() == 11);
        for (const auto& p : parts) {
            const auto e = w.create<Transform, ph::RigidBody, ph::Collider, an::RagdollBone, an::RagdollDrive>();
            JAGE_CHECK(ecs::set_parent(w, e, actor));
            *w.get<Transform>(e) = p.transform;
            *w.get<ph::RigidBody>(e) = p.body;
            *w.get<ph::Collider>(e) = p.collider;
            *w.get<an::RagdollBone>(e) = {{actor.id()}, intern(p.bone)};
            auto& d = *w.get<an::RagdollDrive>(e);
            d.group = intern(bodies.size() >= 2 && bodies.size() <= 4 ? "arm" : "body");
            d.recovery = 0.25f;
            d.strength = 20;
            d.max_force = 10000;
            if (p.parent >= 0) {
                w.add(e, ecs::type_id<ph::Joint>());
                auto& j = *w.get<ph::Joint>(e);
                j = p.joint;
                j.body_b.id = bodies[static_cast<std::size_t>(p.parent)].id();
            }
            bodies.push_back(e);
        }
    }
    an::PhysicalAnimation& control() { return *w.get<an::PhysicalAnimation>(actor); }
    an::RagdollDrive& drive(std::size_t i) { return *w.get<an::RagdollDrive>(bodies[i]); }
    Transform& tr(std::size_t i) { return *w.get<Transform>(bodies[i]); }
    ph::RigidBody& rb(std::size_t i) { return *w.get<ph::RigidBody>(bodies[i]); }
    an::Pose target() {
        an::Pose pose, model;
        const auto def = an::definition_of(w, actor);
        an::evaluate(*def, *w.get_read<an::AnimatorState>(actor), 1, false, pose);
        def->skeleton.to_model(pose, model);
        return model;
    }
    void power(float strength) {
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            drive(i).weight = 1;
            drive(i).strength = strength;
        }
    }
};

float distance(an::Vec3 a, an::Vec3 b) { return an::length(an::sub(a, b)); }

// The world becomes a Flat one, its origin 810 km out, and the root stands there by its WorldPosition.
void stand_far_out(ecs::World& w, ecs::Entity root) {
    auto& origin = *w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
    origin.space = jage::scene::WorldSpace::Flat;
    origin.ecef = {810000, 0, 0};
    (void)w.add(root, ecs::type_id<jage::scene::WorldPosition>());
    const auto at = w.get_read<Transform>(root)->position;
    w.get<jage::scene::WorldPosition>(root)->ecef = {810000 + static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z)};
}

std::uint64_t walk(unsigned workers, bool measure, const jage::scene::SceneOrigin* origin = nullptr) {
    if (jobs::started()) jobs::stop();
    jobs::start(workers);
    Rig r;
    if (origin) *r.w.get<jage::scene::SceneOrigin>(r.w.create<jage::scene::SceneOrigin>()) = *origin;
    r.power(60);
    float worst = 0, angle = 0;
    std::uint64_t hash = 0;
    for (int k = 0; k < 120; ++k) {
        r.w.get<Transform>(r.actor)->position.z += dt;
        r.sim.step_once();
        hash = hash * 1099511628211ull ^ ph::state_hash(r.w);
        const auto target = r.target();
        for (std::size_t i = 0; i < r.bodies.size(); ++i) {
            worst = std::max(worst, distance(r.tr(i).position, target[i].t));
            angle = std::max(angle, an::qangle(an::qmul(r.tr(i).rotation, an::qconj(target[i].r))));
        }
    }
    std::printf("    %u workers walk max %.6f m %.6f rad hash %016llx\n", workers, static_cast<double>(worst), static_cast<double>(angle), static_cast<unsigned long long>(hash));
    JAGE_CHECK(ph::stats(r.w).job_steps == 120 && jage::core::latest_value("ragdoll.motors", true) == 11);
    if (measure) JAGE_CHECK(worst < 0.02f && angle < 0.015f);
    return hash;
}

void rise(bool up, float yaw = 0, ph::MotionType floor = ph::MotionType::Static, bool parented = false, bool above = false, bool flat = false) {
    Rig r(true);
    if (parented) {
        const auto parent = r.w.create<Transform>();
        r.w.get<Transform>(parent)->rotation = an::qaxis_angle({0, 1, 0}, 0.6f);
        JAGE_CHECK(ecs::set_parent(r.w, r.actor, parent));
    }
    auto capsule = r.actor;
    if (above) {
        capsule = r.w.create<Transform>();
        JAGE_CHECK(ecs::set_parent(r.w, r.actor, capsule));
    }
    const float height = floor == ph::MotionType::Static ? 0.0f : 1.0f;
    if (height > 0) {
        const auto deck = r.w.create<Transform, ph::Collider, ph::RigidBody>();
        r.w.get<Transform>(deck)->position.y = 0.5f;
        r.w.get<ph::Collider>(deck)->size = {12, 1, 12};
        r.w.get<ph::RigidBody>(deck)->motion = floor;
        r.w.get<ph::RigidBody>(deck)->mass = 10000;
        r.w.get<Transform>(r.actor)->position.y = height;
    }
    const auto socket = r.w.create<Transform, an::Attachment>();
    r.w.get<an::Attachment>(socket)->character.id = r.actor.id();
    r.w.get<an::Attachment>(socket)->bone = intern("Hips");
    if (flat) stand_far_out(r.w, capsule);
    (void)r.w.add(capsule, ecs::type_id<ph::CharacterMotor>());
    r.w.get<ph::CharacterMotor>(capsule)->ground.id = r.w.get<ph::CharacterMotor>(capsule)->carrier.id = socket.id();
    r.w.get<ph::CharacterMotor>(capsule)->carried_velocity = {3, 0, 0};
    r.control().limp = true;
    r.sim.step_once();
    const auto heading = an::qaxis_angle({0, 1, 0}, yaw);
    const auto rotation = an::qmul(heading, an::qaxis_angle({1, 0, 0}, up ? -1.5707963f : 1.5707963f));
    an::Pose rest;
    r.avatar.skeleton.to_model(r.avatar.skeleton.rest, rest);
    for (std::size_t i = 0; i < r.bodies.size(); ++i) {
        r.tr(i).rotation = rotation;
        r.tr(i).position = an::add({3, 0.19f, 2}, an::qrotate(rotation, an::sub(rest[i].t, rest[0].t)));
        r.rb(i).linear_velocity = {};
        r.rb(i).angular_velocity = {};
    }
    r.control().get_up = true;
    an::Vec3 pelvis{};
    for (int k = 0; k < 600 && r.control().limp; ++k) {
        pelvis = ph::body_state(r.w, r.bodies[0]).position;
        r.sim.step_once();
        if (k == 1) {
            JAGE_CHECK(!r.control().rising);
            r.sim.present(16666667, 1);
            an::Pose shown;
            r.avatar.skeleton.to_model(an::last_pose(r.w, r.actor), shown);
            JAGE_CHECK(shown.size() == r.bodies.size());
            for (std::size_t i = 0; i < shown.size(); ++i)
                JAGE_CHECK(distance(jage::scene::world_matrix(r.w, r.actor).transform_point(shown[i].t), jage::scene::world_matrix(r.w, r.bodies[i]).transform_point({})) < 0.001f);
        }
    }
    JAGE_CHECK(r.control().rising && r.control().supine == up);
    if (flat) jage::scene::sync_world_transforms(r.w);  // as every tick of the engine does
    const auto root = an::bone_of(jage::scene::world_matrix(r.w, r.actor)).t;
    r.sim.present(16666667, 1);
    const auto* shown = an::presented(r.w).worlds;
    JAGE_CHECK(shown && shown->contains(socket.id()));
    if (!shown || !shown->contains(socket.id())) return;
    const auto snap = shown->at(socket.id()).transform_point({});
    const auto root_rotation = r.w.get<Transform>(capsule)->rotation;
    const auto world_rotation = an::bone_of(jage::scene::world_matrix(r.w, r.actor)).r;
    const auto first = an::qmul(an::qconj(world_rotation), an::bone_of(shown->at(socket.id())).r);
    const auto error = an::qangle(an::qmul(first, an::qconj(r.target()[0].r)));
    std::printf("    get-up first key error %.6f rad, ground %.6f m\n", static_cast<double>(error), static_cast<double>(root.y));
    const auto axis = an::qrotate(first, {0, 1, 0});
    JAGE_CHECK(std::abs(axis.x) < 0.001f && error < 0.105f);
    JAGE_CHECK(an::qangle(an::qmul(root_rotation, an::qconj(heading))) < 0.08f);
    const auto& motor = *r.w.get_read<ph::CharacterMotor>(capsule);
    JAGE_CHECK(motor.carrier.id == 0 && motor.carried_velocity.x == 0);
    if (above) JAGE_CHECK(distance(r.w.get_read<Transform>(r.actor)->position, {}) < 1e-6f && distance(r.w.get_read<Transform>(capsule)->position, root) < 1e-4f);
    JAGE_CHECK(std::abs(motor.yaw * 0.0174532925f - yaw) < 0.08f && motor.ground.id == 0);
    r.sim.step_once();
    r.sim.present(16666667, 1);
    const auto second = an::presented(r.w).worlds->at(socket.id()).transform_point({});
    JAGE_CHECK(distance(snap, second) < 0.05f);
    JAGE_CHECK(distance(snap, pelvis) < 0.001f);
    JAGE_CHECK(distance(root, {pelvis.x, height, pelvis.z}) < 0.001f);
    const auto def = an::definition_of(r.w, r.actor);
    const auto& state = *r.w.get_read<an::AnimatorState>(r.actor);
    JAGE_CHECK(an::current_state(*def, state, 0, {}).name == (up ? "Back" : "Front"));
    r.sim.run(60);
    const auto left = root.y + r.tr(7).position.y - height, right = root.y + r.tr(10).position.y - height;
    std::printf("    %s feet %.6f %.6f m\n", up ? "back" : "front", static_cast<double>(left), static_cast<double>(right));
    JAGE_CHECK(!r.control().rising && !r.control().limp && std::abs(left) < 0.001f && std::abs(right) < 0.001f);
}
// A whole man of 1.75 m and 75 kg at rest with his arms out, who stands with them hanging.
an::Avatar man() {
    an::Avatar a;
    a.profile = "humanoid";
    const auto add = [&](const std::string& name, const char* parent, an::Vec3 t) {
        a.skeleton.parents.push_back(a.skeleton.find(parent));
        a.skeleton.names.push_back(name);
        a.skeleton.rest.push_back({t, {}, {1, 1, 1}});
        a.map.push_back({name, name});
    };
    add("Hips", "", {0, 0.96f, 0});
    add("Spine", "Hips", {0, 0.1f, 0});
    add("Chest", "Spine", {0, 0.11f, 0});
    add("UpperChest", "Chest", {0, 0.12f, 0});
    add("Neck", "UpperChest", {0, 0.22f, 0});
    add("Head", "Neck", {0, 0.09f, 0.02f});
    for (const float side : {1.0f, -1.0f}) {
        const std::string p = side > 0 ? "Left" : "Right";
        add(p + "Shoulder", "UpperChest", {0.03f * side, 0.15f, 0});
        add(p + "UpperArm", (p + "Shoulder").c_str(), {0.15f * side, 0, 0});
        add(p + "LowerArm", (p + "UpperArm").c_str(), {0.28f * side, 0, 0});
        add(p + "Hand", (p + "LowerArm").c_str(), {0.27f * side, 0, 0});
        add(p + "UpperLeg", "Hips", {0.09f * side, -0.03f, 0});
        add(p + "LowerLeg", (p + "UpperLeg").c_str(), {0, -0.45f, 0});
        add(p + "Foot", (p + "LowerLeg").c_str(), {0, -0.42f, 0});
    }
    return a;
}

struct Man {
    ecs::World w;
    jage::sim::Simulation sim{w, 60};
    ecs::Entity actor = w.create<an::Animator, an::PhysicalAnimation, Transform>();
    an::Avatar avatar = man();
    std::vector<ecs::Entity> bodies;
    an::Vec3 up{0, 1, 0};

    // On ground that rises towards +z by `slope`.
    explicit Man(float slope = 0) {
        an::link_animation_components();
        an::register_avatar(4, avatar);
        an::ClipSource c;
        c.name = "Stand";
        c.duration = 1;
        c.settings.loop = true;
        for (const float side : {1.0f, -1.0f}) {
            auto& b = c.bones.emplace_back();
            b.bone = side > 0 ? "LeftUpperArm" : "RightUpperArm";
            b.has_r = true;
            const auto q = an::qaxis_angle({0, 0, 1}, -1.45f * side);
            const float values[]{q.x, q.y, q.z, q.w};
            for (int j = 0; j < 4; ++j) b.r[j].keys = {{0, values[j]}, {1, values[j]}};
        }
        an::register_clip(0x20, an::compress(c, {}, &avatar.skeleton));
        an::Graph g;
        auto& motion = g.motions.emplace_back();
        motion.name = "Stand";
        motion.clip = "0000000000000020";
        auto& l = g.layers.emplace_back();
        auto& m = l.machines.emplace_back();
        l.name = m.name = m.path = "Base";
        auto& state = l.states.emplace_back();
        state.name = "Stand";
        state.path = "Base.Stand";
        state.motion = 0;
        m.states.push_back(0);
        m.default_state = 0;
        an::register_graph(3, g);
        auto* animator = w.get<an::Animator>(actor);
        animator->graph.id = 3;
        animator->avatar.id = 4;
        w.get<ph::PhysicsSettings>(w.create<ph::PhysicsSettings>())->parallel_bodies = 1;
        const auto floor = w.create<Transform, ph::Collider>();
        const auto tilt = an::qaxis_angle({1, 0, 0}, -slope);
        up = an::qrotate(tilt, {0, 1, 0});
        w.get<Transform>(floor)->rotation = tilt;
        w.get<Transform>(floor)->position = an::mul(up, -0.5f);
        w.get<ph::Collider>(floor)->size = {30, 1, 30};
        std::vector<ph::RagdollPart> parts;
        std::string error;
        JAGE_CHECK(ph::build_ragdoll(avatar, 75, parts, error) && parts.size() == avatar.skeleton.size());
        for (const auto& p : parts) {
            const auto e = w.create<Transform, ph::RigidBody, ph::Collider, an::RagdollBone, an::RagdollDrive>();
            JAGE_CHECK(ecs::set_parent(w, e, actor));
            *w.get<Transform>(e) = p.transform;
            *w.get<ph::RigidBody>(e) = p.body;
            *w.get<ph::Collider>(e) = p.collider;
            *w.get<an::RagdollBone>(e) = {{actor.id()}, intern(p.bone)};
            const bool upper = p.bone.find("Leg") == std::string::npos && p.bone.find("Foot") == std::string::npos && p.bone != "Hips";
            w.get<an::RagdollDrive>(e)->group = intern(upper ? "upper" : "legs");
            w.get<an::RagdollDrive>(e)->strength = 4;
            if (p.parent >= 0) {
                w.add(e, ecs::type_id<ph::Joint>());
                *w.get<ph::Joint>(e) = p.joint;
                w.get<ph::Joint>(e)->body_b.id = bodies[static_cast<std::size_t>(p.parent)].id();
            }
            bodies.push_back(e);
        }
    }
    an::PhysicalAnimation& control() { return *w.get<an::PhysicalAnimation>(actor); }
    [[nodiscard]] std::size_t bone(const char* name) const { return static_cast<std::size_t>(avatar.skeleton.find(name)); }
    [[nodiscard]] ph::BodyState body(const char* name) { return ph::body_state(w, bodies[bone(name)]); }
    // The lowest point of a bone's sphere or capsule over the ground.
    float height(const char* name) {
        const auto at = body(name);
        const auto& c = *w.get_read<ph::Collider>(bodies[bone(name)]);
        const float radius = 0.5f * c.size.x, half = c.shape == ph::ShapeKind::Capsule ? std::max(0.0f, 0.5f * c.size.y - radius) : 0.0f;
        const auto axis = an::qrotate(an::qmul(at.rotation, c.rotation), {0, half, 0});
        const auto middle = an::add(at.position, an::qrotate(at.rotation, c.center));
        return an::dot(middle, up) - std::abs(an::dot(axis, up)) - radius;
    }
    bool hit(an::Vec3 impulse) { return ph::apply_hit(w, actor, "UpperChest", an::add(body("UpperChest").position, {0, 0.05f, 0}), impulse); }
};

struct Landing {
    int hand = 0, head = 0;  // the tick each first touches, 0: never
    float speed = 0;         // of the head towards the ground as it touches
    float knee = 0;          // most bent, degrees
};
Landing knock_down(an::Vec3 push, float slope, float brace) {
    Man r(slope);
    r.sim.run(5);
    r.control().brace = brace;
    r.control().step_angle = 26;  // both take the hit with the whole body
    JAGE_CHECK(r.hit(push));
    r.control().limp = true;
    Landing out;
    float before = 0;
    for (int k = 1; k <= 240; ++k) {
        before = -an::dot(r.body("Head").linear_velocity, r.up);
        r.sim.step_once();
        if (out.hand == 0 && std::min(r.height("LeftHand"), r.height("RightHand")) < 0.01f) out.hand = k;
        if (out.head == 0 && r.height("Head") < 0.01f) { out.head = k; out.speed = std::max(0.0f, before); }
        for (const char* side : {"Left", "Right"}) {
            const auto thigh = r.body((std::string(side) + "UpperLeg").c_str()).rotation, shin = r.body((std::string(side) + "LowerLeg").c_str()).rotation;
            if (out.hand == 0) out.knee = std::max(out.knee, an::qangle(an::qmul(an::qconj(thigh), shin)) * 57.29578f);
        }
    }
    return out;
}
}  // namespace

// Pushed from every side on the level and on a slope, a braced body catches itself with its hands; a lifeless one falls as before.
JAGE_TEST(physical_animation, a_braced_fall_meets_the_ground_with_the_hands_and_spares_the_head) {
    const struct { const char* name; an::Vec3 push; } sides[] = {{"back", {0, 0, -1}}, {"front", {0, 0, 1}}, {"left", {1, 0, 0}}, {"right", {-1, 0, 0}}};
    float speeds[2]{};
    for (const float slope : {0.0f, 0.2617994f}) for (const auto& side : sides) {
        const auto push = an::mul(side.push, 130);
        const Landing limp = knock_down(push, slope, 0), braced = knock_down(push, slope, 1);
        std::printf("    %-5s %2.0f deg: limp hand %3d head %3d at %.2f m/s knee %3.0f, braced hand %3d head %3d at %.2f m/s knee %3.0f\n", side.name, static_cast<double>(slope) * 57.29578,
                    limp.hand, limp.head, static_cast<double>(limp.speed), static_cast<double>(limp.knee), braced.hand, braced.head, static_cast<double>(braced.speed), static_cast<double>(braced.knee));
        JAGE_CHECK(braced.hand > 0 && (braced.head == 0 || braced.hand < braced.head));
        JAGE_CHECK(braced.knee > 35);
        speeds[0] += limp.speed / 8;
        speeds[1] += braced.speed / 8;
    }
    std::printf("    the head comes down at %.2f m/s on average, %.2f braced\n", static_cast<double>(speeds[0]), static_cast<double>(speeds[1]));
    JAGE_CHECK(speeds[1] < 0.4f * speeds[0]);
}

// A hit that tips him by less than the angle: the near foot steps to where he comes to rest, the other follows, and no foot slides.
JAGE_TEST(physical_animation, a_hit_short_of_a_fall_is_caught_with_a_step) {
    const struct { const char* name; an::Vec3 push; float wall; } hits[] = {{"back", {0, 0, -100}, 0}, {"left", {100, 0, 0}, 0}, {"right", {-100, 0, 0}, 0}, {"wall", {0, 0, -100}, 0.5f}};
    for (const auto& h : hits) {
        Man r;
        (void)r.w.add(r.actor, ecs::type_id<an::FootPlacement>());
        r.w.get<an::FootPlacement>(r.actor)->foot_height = 0;  // his ankles are his soles
        (void)r.w.add(r.actor, ecs::type_id<an::FootLock>());
        r.w.get<an::FootLock>(r.actor)->left_contact = r.w.get<an::FootLock>(r.actor)->right_contact = 1;
        (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
        const float skin = r.w.get_read<ph::CharacterMotor>(r.actor)->skin;
        r.w.get<Transform>(r.actor)->position.y = skin;
        if (h.wall > 0) {
            const auto wall = r.w.create<Transform, ph::Collider>();
            r.w.get<Transform>(wall)->position = {0, 1, -h.wall - 0.5f};
            r.w.get<ph::Collider>(wall)->size = {4, 2, 1};
        }
        r.control().step_angle = 26;
        const ph::MotorInput rest{.gait = ph::Gait::Idle};
        an::Pose shown;
        an::Vec3 feet[2]{}, start[2]{};
        float slid = 0, lifted[2]{};
        const auto show = [&] {
            (void)ph::motor_step(r.w, r.actor, rest, dt);
            r.sim.step_once();
            r.sim.present(16666667, 1);
            r.avatar.skeleton.to_model(an::last_pose(r.w, r.actor), shown);
            const auto world = jage::scene::world_matrix(r.w, r.actor);
            for (const std::size_t i : {0u, 1u}) {
                const auto foot = world.transform_point(shown[r.bone(i == 0 ? "LeftFoot" : "RightFoot")].t);
                if (foot.y < 0.003f) slid = std::max(slid, distance({foot.x, 0, foot.z}, {feet[i].x, 0, feet[i].z}));
                lifted[i] = std::max(lifted[i], foot.y);
                feet[i] = foot;
            }
        };
        for (int k = 0; k < 30; ++k) show();
        const auto stood = r.w.get_read<Transform>(r.actor)->position;
        start[0] = feet[0]; start[1] = feet[1];
        slid = lifted[0] = lifted[1] = 0;
        JAGE_CHECK(r.hit(h.push));
        const float lean = r.control().lean;
        for (int k = 0; k < 180; ++k) show();
        const auto way = an::sub(r.w.get_read<Transform>(r.actor)->position, stood);
        const float moved = an::length({way.x, 0, way.z}), under = std::max(distance(an::sub(feet[0], start[0]), way), distance(an::sub(feet[1], start[1]), way));
        std::printf("    %-5s tipped %.1f deg, moved %.3f m, feet %.4f m from under him, lifted %.3f and %.3f m, slid %.4f m in a frame\n", h.name, static_cast<double>(lean), static_cast<double>(moved),
                    static_cast<double>(under), static_cast<double>(lifted[0]), static_cast<double>(lifted[1]), static_cast<double>(slid));
        JAGE_CHECK(lean > 15 && lean < 26 && r.control().push.x == 0 && r.control().push.z == 0 && !r.control().limp);
        JAGE_CHECK(under < 0.02f && slid < 0.004f && std::min(lifted[0], lifted[1]) > 0.03f);
        JAGE_CHECK(h.wall > 0 ? moved > 0.1f && moved < 0.25f : moved > 0.3f && moved < 0.5f);
    }
}

namespace {
// The momentum a man's bodies have in the tick after a hit of 130 N s along `way` more than without it.
float gains(an::Vec3 way, float step_angle, float brace, float speed, bool grounded, bool falls) {
    float along[2]{};
    for (const int struck : {0, 1}) {
        Man r;
        r.sim.run(5);
        (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
        auto& motor = *r.w.get<ph::CharacterMotor>(r.actor);
        motor.grounded = grounded;
        motor.planar_velocity = {0, 0, speed};
        r.control().step_angle = step_angle;
        r.control().brace = brace;
        if (struck == 1) JAGE_CHECK(r.hit(an::mul(way, 130)));
        r.control().limp = falls;
        r.sim.step_once();
        for (const auto e : r.bodies) along[struck] += r.w.get_read<ph::RigidBody>(e)->mass * an::dot(ph::body_state(r.w, e).linear_velocity, way);
    }
    return along[1] - along[0];
}
}  // namespace

// In a Flat world the step moves his WorldPosition too, with a motor and without one.
JAGE_TEST(physical_animation, a_step_against_a_hit_moves_the_place_in_a_flat_world) {
    for (const bool motor : {false, true}) {
        an::Vec3 way[2]{};
        for (const bool flat : {false, true}) {
            Man r;
            if (motor) {
                (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
                r.w.get<Transform>(r.actor)->position.y = r.w.get_read<ph::CharacterMotor>(r.actor)->skin;
            }
            if (flat) stand_far_out(r.w, r.actor);
            r.control().step_angle = 26;
            const auto run = [&](int ticks) {
                for (int k = 0; k < ticks; ++k) {
                    if (motor) (void)ph::motor_step(r.w, r.actor, {.gait = ph::Gait::Idle}, dt);
                    r.sim.step_once();
                    if (flat) jage::scene::sync_world_transforms(r.w);
                }
            };
            run(30);
            const auto stood = r.w.get_read<Transform>(r.actor)->position;
            JAGE_CHECK(r.hit({0, 0, -100}));
            run(180);
            way[flat ? 1 : 0] = an::sub(r.w.get_read<Transform>(r.actor)->position, stood);
        }
        std::printf("    %s: stepped %.4f m, %.4f m in a Flat world\n", motor ? "motor" : "no motor", static_cast<double>(way[0].z), static_cast<double>(way[1].z));
        JAGE_CHECK(way[0].z < -0.3f && distance(way[0], way[1]) < 0.01f);
    }
}

// A runner, one in the air and one that takes no steps get the whole hit, felled in the same tick or not.
JAGE_TEST(physical_animation, a_hit_on_a_runner_arrives_whole) {
    const an::Vec3 way{0, 0, 1};
    for (const bool falls : {false, true}) {
        const float plain = gains(way, 0, 0, 3, true, falls), runs = gains(way, 26, 1, 3, true, falls), flies = gains(way, 26, 1, 0, false, falls), stays = gains(way, 0, 1, 0, true, falls);
        std::printf("    a hit of 130 N s%s: %.0f N s without the two fields, %.0f on a runner, %.0f in the air, %.0f without steps\n", falls ? " that fells him" : "", static_cast<double>(plain),
                    static_cast<double>(runs), static_cast<double>(flies), static_cast<double>(stays));
        for (const float got : {runs, flies, stays}) JAGE_CHECK(got > 0.8f * plain && got < 1.25f * plain);
    }
}

// Nobody steps up out of the way: the part of a hit that goes up or down arrives whole, at a run, in the air and on a stand.
JAGE_TEST(physical_animation, an_uppercut_arrives_whole) {
    const an::Vec3 way{0, 1, 0};
    for (const bool falls : {false, true}) {
        const float plain = gains(way, 0, 0, 3, true, falls), runs = gains(way, 26, 1, 3, true, falls), flies = gains(way, 26, 1, 0, false, falls), stands = gains(way, 26, 1, 0, true, falls);
        std::printf("    an uppercut of 130 N s%s: %.0f N s without the two fields, %.0f on a runner, %.0f in the air, %.0f on a stand\n", falls ? " that fells him" : "", static_cast<double>(plain),
                    static_cast<double>(runs), static_cast<double>(flies), static_cast<double>(stands));
        for (const float got : {runs, flies, stands}) JAGE_CHECK(got > 0.8f * plain && got < 1.25f * plain);
    }
}

// Shoved backwards he bends that way and his arms fly up before him; on his feet again he stands as before.
JAGE_TEST(physical_animation, a_shoved_man_bends_and_throws_up_his_arms) {
    Man r;
    (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
    r.w.get<ph::CharacterMotor>(r.actor)->grounded = true;
    r.w.get<Transform>(r.actor)->position.y = r.w.get_read<ph::CharacterMotor>(r.actor)->skin;
    r.control().step_angle = 26;
    struct Look { float hand, ahead, bent; };
    const auto look = [&] {
        const auto a = r.body("LeftHand").position, b = r.body("RightHand").position, chest = an::qrotate(r.body("UpperChest").rotation, {0, 1, 0});
        return Look{std::min(a.y, b.y), std::min(a.z, b.z) - r.body("Neck").position.z, jage::core::detmath::atan2f(-chest.z, chest.y) * 57.29578f};
    };
    r.sim.run(240);
    const Look before = look();
    JAGE_CHECK(r.hit({0, 0, -120}));
    Look most = before;
    for (int k = 0; k < 30; ++k) {
        r.sim.step_once();
        const Look now = look();
        most = {std::max(most.hand, now.hand), std::max(most.ahead, now.ahead), std::max(most.bent, now.bent)};
    }
    r.sim.run(240);
    const Look after = look();
    std::printf("    his hands rise %.2f m and come %.2f m before him, his trunk bends %.1f deg back; four seconds on %.3f m, %.3f m and %.2f deg are left\n", static_cast<double>(most.hand - before.hand),
                static_cast<double>(most.ahead), static_cast<double>(most.bent - before.bent), static_cast<double>(after.hand - before.hand), static_cast<double>(after.ahead - before.ahead), static_cast<double>(after.bent - before.bent));
    JAGE_CHECK(most.hand - before.hand > 0.15f && most.ahead > 0.2f && most.bent - before.bent > 8);
    JAGE_CHECK(std::abs(after.hand - before.hand) < 0.02f && std::abs(after.ahead - before.ahead) < 0.02f && std::abs(after.bent - before.bent) < 1);
}

// Let go in the middle of his step he falls on at the speed he goes at, and faster only by what no step could have caught.
JAGE_TEST(physical_animation, a_fall_out_of_a_step_goes_on_at_its_speed) {
    const auto speeds = [](float impulse) {
        Man r;
        (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
        r.w.get<ph::CharacterMotor>(r.actor)->grounded = true;
        r.control().step_angle = 26;
        r.sim.run(5);
        JAGE_CHECK(r.hit({0, 0, -impulse}));
        r.sim.run(15);
        const auto speed = [&] {
            float sum = 0, mass = 0;
            for (const auto e : r.bodies) {
                const float m = r.w.get_read<ph::RigidBody>(e)->mass;
                sum -= m * ph::body_state(r.w, e).linear_velocity.z;
                mass += m;
            }
            return sum / mass;
        };
        const float before = speed();
        r.control().limp = true;
        r.sim.step_once();
        return std::pair{before, speed()};
    };
    const auto light = speeds(80), heavy = speeds(180);
    std::printf("    he goes at %.2f m/s and falls at %.2f after 80 N s, at %.2f and %.2f after 180\n", static_cast<double>(light.first), static_cast<double>(light.second), static_cast<double>(heavy.first), static_cast<double>(heavy.second));
    JAGE_CHECK(light.second > 0.75f * light.first && light.second < 1.3f * light.first);
    JAGE_CHECK(heavy.second > 1.3f * heavy.first && heavy.second < 180.0f / 75);
}

// `lean` is the last hit's: a light touch does not carry the one before it, on a runner or on one that gets up.
JAGE_TEST(physical_animation, a_light_touch_tips_nobody_after_a_heavy_hit) {
    Man r;
    r.sim.run(5);
    (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
    r.w.get<ph::CharacterMotor>(r.actor)->grounded = true;
    r.control().step_angle = 26;
    JAGE_CHECK(r.hit({0, 0, 130}));
    const float heavy = r.control().lean;
    r.sim.run(180);
    r.w.get<ph::CharacterMotor>(r.actor)->planar_velocity = {0, 0, 3};
    JAGE_CHECK(r.hit({0, 0, 5}));
    const float touch = r.control().lean;
    r.control().lean = heavy;
    r.control().rising = true;
    JAGE_CHECK(r.hit({0, 0, 5}));
    std::printf("    tipped %.1f deg by 130 N s, %.1f by 5 N s at a run, %.1f as he gets up\n", static_cast<double>(heavy), static_cast<double>(touch), static_cast<double>(r.control().lean));
    JAGE_CHECK(heavy > 26 && touch < 3 && r.control().lean < 3);
}

// Arms that hang at his sides are no reason for the joints of a limp body to push: without gravity they stay there.
JAGE_TEST(physical_animation, a_released_body_keeps_the_pose_it_stood_in) {
    Man r;
    for (const auto e : r.bodies) r.w.get<ph::RigidBody>(e)->gravity_scale = 0;
    const auto hangs = [&] { return an::qangle(an::qmul(an::qconj(r.body("LeftShoulder").rotation), r.body("LeftUpperArm").rotation)) * 57.29578f; };
    r.sim.run(5);
    const float before = hangs();
    r.control().limp = true;
    r.sim.run(60);
    std::printf("    an arm that hangs %.1f degrees down from its rest hangs %.1f a second after the release\n", static_cast<double>(before), static_cast<double>(hangs()));
    JAGE_CHECK(before > 80 && std::abs(hangs() - before) < 2);
}

JAGE_TEST(physical_animation, a_braced_fall_and_a_step_go_on_from_a_snapshot) {
    for (const bool falls : {true, false}) {
        Man r;
        r.sim.run(5);
        r.control().brace = 1;
        r.control().step_angle = 26;
        JAGE_CHECK(r.hit({0, 0, -100}));
        r.control().limp = falls;
        r.sim.run(20);
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(ecs::capture(r.w, bytes, error));
        const auto saved = ecs::Snapshot::open(std::move(bytes), error);
        r.sim.run(20);
        const auto hash = ph::state_hash(r.w);
        const auto at = r.w.get_read<Transform>(r.actor)->position;
        JAGE_CHECK(saved && ecs::restore(r.w, *saved, error));
        JAGE_CHECK(falls ? r.control().fall_ticks == 20 : r.control().push.z < 0);
        r.sim.run(20);
        JAGE_CHECK(ph::state_hash(r.w) == hash && r.w.get_read<Transform>(r.actor)->position.z == at.z);
    }
}

// The motor's capsule encloses the character's own kinematic bones, which move with it.
JAGE_TEST(physical_animation, a_motor_and_a_query_pass_the_characters_own_bones) {
    Rig r(true);
    r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
    r.w.get<ph::CharacterMotor>(r.actor)->height = 1.6f;
    r.w.get<ph::CharacterMotor>(r.actor)->walk_speed = 1;
    const float skin = r.w.get_read<ph::CharacterMotor>(r.actor)->skin;
    r.w.get<Transform>(r.actor)->position.y = skin;
    for (int i = 0; i < 30; ++i) r.sim.step_once();
    ph::MotorInput in;
    in.gait = ph::Gait::Walk;
    const auto walk_on = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            (void)ph::motor_step(r.w, r.actor, in, dt);
            r.sim.step_once();
        }
        return r.w.get_read<Transform>(r.actor)->position;
    };
    const auto stood = walk_on(60);
    in.y = 1;
    const auto walked = walk_on(120);
    std::printf("    stood at %.4f %.4f %.4f, walked to %.4f %.4f %.4f\n", static_cast<double>(stood.x), static_cast<double>(stood.y), static_cast<double>(stood.z), static_cast<double>(walked.x), static_cast<double>(walked.y), static_cast<double>(walked.z));
    JAGE_CHECK(an::length(an::sub(stood, {0, skin, 0})) < 0.001f);
    JAGE_CHECK(std::abs(walked.x) < 0.001f && std::abs(walked.y - skin) < 0.001f && walked.z > 1.9f);
    const auto rider = r.w.create<Transform>();
    const ph::Vec3 from{walked.x, 1.2f, walked.z - 3};
    ph::Hit hit;
    ph::QueryFilter filter;
    filter.ignore = rider;
    JAGE_CHECK(ph::raycast(r.w, from, {0, 0, 1}, 5, hit, filter) && r.w.has<an::RagdollBone>(hit.body));
    filter.ignore = ph::caster_of(r.w, r.actor);
    JAGE_CHECK(filter.ignore == r.actor && !ph::raycast(r.w, from, {0, 0, 1}, 5, hit, filter));
    // an animator below the capsule is a part of the same character
    JAGE_CHECK(ecs::set_parent(r.w, r.actor, rider));
    r.w.remove(r.actor, ecs::type_id<ph::CharacterMotor>());
    filter.ignore = rider;
    JAGE_CHECK(!ph::raycast(r.w, from, {0, 0, 1}, 5, hit, filter));
}

// The step he takes against a hit goes as far with a solid object below him, which starts around his capsule.
JAGE_TEST(physical_animation, a_step_against_a_hit_passes_what_hangs_below_him) {
    an::Vec3 way[2]{};
    for (const bool plate : {false, true}) {
        Man r;
        (void)r.w.add(r.actor, ecs::type_id<ph::CharacterMotor>());
        r.w.get<Transform>(r.actor)->position.y = r.w.get_read<ph::CharacterMotor>(r.actor)->skin;
        if (plate) {
            const auto part = r.w.create<Transform, ph::Collider>();
            r.w.get<Transform>(part)->position = {0, 0.9f, 0};
            r.w.get<ph::Collider>(part)->size = {0.5f, 1.8f, 0.5f};
            r.w.get<ph::Collider>(part)->collides_with = 0;  // no contact with his bones, which it stands in
            JAGE_CHECK(ecs::set_parent(r.w, part, r.actor));
        }
        r.control().step_angle = 26;
        const auto run = [&](int ticks) {
            for (int k = 0; k < ticks; ++k) {
                (void)ph::motor_step(r.w, r.actor, {.gait = ph::Gait::Idle}, dt);
                r.sim.step_once();
            }
        };
        run(30);
        const auto stood = r.w.get_read<Transform>(r.actor)->position;
        JAGE_CHECK(r.hit({0, 0, -100}));
        run(180);
        way[plate ? 1 : 0] = an::sub(r.w.get_read<Transform>(r.actor)->position, stood);
    }
    std::printf("    stepped %.4f m, %.4f m with a plate\n", static_cast<double>(way[0].z), static_cast<double>(way[1].z));
    JAGE_CHECK(way[0].z < -0.3f && distance(way[0], way[1]) < 1e-4f);
}

JAGE_TEST(physical_animation, powered_walk_and_worker_count) {
    jage::core::ProfilerConsumer profiler;
    const auto hash = walk(1, true);
    JAGE_CHECK(hash == walk(8, false));
    const auto ns = jage::core::latest_value("physics.physical_animation", false);
    const auto motors = jage::core::latest_value("physics.ragdoll_motors", false);
    std::printf("    fixed targets %lld ns, motor setup %lld ns\n", static_cast<long long>(ns), static_cast<long long>(motors));
    JAGE_CHECK(ns >= 0 && motors >= 0);
}

JAGE_TEST(physical_animation, powered_walk_far_from_the_world_origin) {
    jage::scene::SceneOrigin origin;
    origin.space = jage::scene::WorldSpace::Flat;
    origin.ecef = {405000.123, 0, -404000.321};
    (void)walk(1, true, &origin);
    origin.space = jage::scene::WorldSpace::Geodetic;
    origin.ecef = {3950000.123, 500000.456, 4970000.789};
    (void)walk(1, true, &origin);
}

JAGE_TEST(physical_animation, powered_and_free_fixed_step_cost) {
    Rig powered, free;
    powered.power(60);
    free.w.remove(free.actor, ecs::type_id<an::PhysicalAnimation>());
    for (const auto body : free.bodies) free.w.remove(body, ecs::type_id<an::RagdollDrive>());
    const auto measure = [](Rig& r) {
        const auto start = std::chrono::steady_clock::now();
        r.sim.step_once();
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    };
    std::vector<double> driven, bare;
    powered.sim.run(30);
    free.sim.run(30);
    for (int k = 0; k < 241; ++k) {
        driven.push_back(measure(powered));
        bare.push_back(measure(free));
    }
    std::sort(driven.begin(), driven.end());
    std::sort(bare.begin(), bare.end());
    JAGE_CHECK(powered.drive(0).powered && !free.rb(0).sleeping);
    std::printf("    fixed step median powered %.3f us, free %.3f us\n", driven[120], bare[120]);
}

JAGE_TEST(physical_animation, unpowered_assembly_matches_free_fall) {
    Rig free, zero;
    free.w.remove(free.actor, ecs::type_id<an::PhysicalAnimation>());
    for (auto e : free.bodies) free.w.remove(e, ecs::type_id<an::RagdollDrive>());
    zero.power(0);
    for (int k = 0; k < 30; ++k) {
        free.sim.step_once();
        zero.sim.step_once();
        JAGE_CHECK(ph::state_hash(free.w) == ph::state_hash(zero.w));
    }
    JAGE_CHECK(zero.drive(0).sampled && !zero.drive(0).powered && zero.tr(0).position.y < 0);
}

JAGE_TEST(physical_animation, forearm_hit_releases_only_one_chain_until_recovered) {
    Rig r;
    r.sim.run(3);
    JAGE_CHECK(!ph::apply_hit(r.w, r.actor, "Missing", {}, {}));
    JAGE_CHECK(ph::apply_hit(r.w, r.actor, "LeftLowerArm", r.tr(3).position, {0, 0, 14}));
    float movement = 0;
    for (int i = 0; i < 15; ++i) {
        r.sim.step_once();
        const auto target = r.target();
        movement = std::max(movement, distance(r.tr(4).position, target[4].t));
        JAGE_CHECK(r.rb(0).motion == ph::MotionType::Kinematic && distance(r.tr(7).position, target[7].t) < 1e-5f);
        if (i == 0) JAGE_CHECK(r.drive(2).blend > 0.8f && r.drive(4).blend > 0.8f && r.drive(1).blend == 0);
    }
    std::printf("    hand deflection %.6f m\n", static_cast<double>(movement));
    JAGE_CHECK(movement > 0.001f && r.rb(3).motion == ph::MotionType::Kinematic && r.drive(3).blend == 0);
    JAGE_CHECK(distance(r.tr(4).position, r.target()[4].t) < 1e-5f);
}

JAGE_TEST(physical_animation, tired_muscles_give_way_further_and_a_tired_man_loses_his_footing_sooner) {
    constexpr std::uint64_t kTired = 0x7a11;
    float moved[3]{};
    for (int with = 0; with < 3; ++with) {  // his own strength, a tired left arm, a tired right one
        Rig r;
        r.sim.run(3);
        if (with > 0) {
            an::MoveModifier tired;
            std::vector<std::string> issues;
            jage::core::json::Value v;
            jage::core::json::ParseError error;
            const std::string side = with == 1 ? "LeftArm" : "RightArm";
            JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-move-modifier","name":"tired","in":0,"out":0,"parts":[{"kind":"balance","footing":[1,0.5],"muscles":[1,0.1],"body":[")" + side + "\"]}]}", v, error));
            JAGE_CHECK(an::modifier_from_json(v, tired, issues) && issues.empty());
            an::register_modifier(kTired, tired);
            if (!r.w.has<an::PhysicalAnimation>(r.actor)) JAGE_CHECK(false);
            r.w.get<an::PhysicalAnimation>(r.actor)->step_angle = 26;
            JAGE_CHECK(an::put_modifier(r.w, r.actor, kTired));
            r.sim.run(2);
            JAGE_CHECK(std::abs(ph::step_angle_of(r.w, r.actor) - 13) < 1e-4f);
            r.w.get<an::PhysicalAnimation>(r.actor)->step_angle = 0;
        }
        JAGE_CHECK(ph::apply_hit(r.w, r.actor, "LeftLowerArm", r.tr(3).position, {0, 0, 14}));
        for (int i = 0; i < 15; ++i) {
            r.sim.step_once();
            moved[with] = std::max(moved[with], distance(r.tr(4).position, r.target()[4].t));
        }
    }
    std::printf("    the struck hand goes %.1f mm, with a tired arm %.1f, with the other arm tired %.1f\n", static_cast<double>(moved[0] * 1000), static_cast<double>(moved[1] * 1000), static_cast<double>(moved[2] * 1000));
    JAGE_CHECK(moved[1] > 1.5f * moved[0] && std::abs(moved[2] - moved[0]) < 0.05f * moved[0]);
}

// A fall of a reaction lies as long as its asset says; a figure that lay already belongs to somebody else and is not raised.
JAGE_TEST(physical_animation, a_reactions_fall_raises_only_whom_it_threw_down) {
    constexpr std::uint64_t kThrown = 0x7a12;
    jage::core::json::Value v;
    jage::core::json::ParseError error;
    an::MoveModifier thrown;
    std::vector<std::string> issues;
    JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-move-modifier","name":"thrown","in":0,"hold":"parts","out":0,"parts":[{"kind":"stagger","way":1,"seconds":0.5},{"kind":"fall","after":0.25,"brace":1,"down":1.2}]})", v, error));
    JAGE_CHECK(an::modifier_from_json(v, thrown, issues) && issues.empty());
    for (const bool dead : {false, true}) {
        Rig r(true);
        an::register_modifier(kThrown, thrown);
        r.sim.run(5);
        if (dead) r.control().limp = true, r.sim.run(1);
        JAGE_CHECK(an::react(r.w, r.actor, kThrown, {0, 0, 1}));
        int down = 0, asked = 0, up = 0, over = 0;
        for (int i = 1; i <= 900; ++i) {
            r.sim.step_once();
            const auto& c = r.control();
            if (down == 0 && c.limp) down = i;
            if (asked == 0 && c.get_up) asked = i;
            if (up == 0 && down != 0 && !c.limp && !c.rising) up = i;
            if (!r.w.get<an::MoveModifiers>(r.actor)->active.empty()) over = i;
        }
        std::printf("    %s: lies from tick %d, is to get up from %d, stands at %d, the modifier was there until %d\n", dead ? "lay already" : "stood", down, asked, up, over);
        JAGE_CHECK(r.control().brace == (dead ? 0.0f : 1.0f));
        if (dead) JAGE_CHECK(down == 1 && asked == 0 && up == 0 && over >= 86 && over <= 88);
        else JAGE_CHECK(down == 15 && asked == 87 && up > asked && !r.control().limp && over >= up && over <= up + 1);  // it is over as the figure stands
    }
}

// Bug: put on again, or with a stronger one of its group on top, a reaction left the player the body of a figure that lay.
JAGE_TEST(physical_animation, nobody_steers_a_figure_that_lies_whatever_hits_it_again) {
    constexpr std::uint64_t kThrown = 0x7a12, kHarder = 0x7a13;
    const auto document = [](std::uint64_t id, const std::string& text) {
        jage::core::json::Value v;
        jage::core::json::ParseError error;
        an::MoveModifier m;
        std::vector<std::string> issues;
        JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-move-modifier","group":"reaction","in":0,"hold":"parts","out":0,"parts":[{"kind":"stagger","way":1,"seconds":0.5})" + text + "]}", v, error));
        JAGE_CHECK(an::modifier_from_json(v, m, issues) && issues.empty());
        an::register_modifier(id, m);
    };
    for (const std::uint64_t again : {kThrown, kHarder}) {
        Rig r(true);
        document(kThrown, R"(,{"kind":"fall","after":0.25,"down":1.2})");
        document(kHarder, "");
        r.sim.run(5);
        JAGE_CHECK(an::react(r.w, r.actor, kThrown, {0, 0, 1}, {.strength = 0.8f}));
        int lies = 0, steered = 0, went = 0, up = 0;
        std::vector<std::uint8_t> bytes;
        std::string error;
        std::uint64_t hash = 0;
        const auto tick = [&](int i) {
            r.sim.step_once();
            const auto& c = r.control();
            const an::MovePace pace = an::pace_of(r.w, r.actor);
            if (up == 0 && lies != 0 && !c.limp && !c.rising) up = i;
            if (!c.limp && !c.rising) return;
            ++lies;
            steered += pace.control > 0 || pace.can(an::MoveAbility::Jump) || pace.can(an::MoveAbility::Dodge) ? 1 : 0;
            went += an::length(pace.push) > 0 && lies > 1 ? 1 : 0;
        };
        for (int i = 1; i <= 900; ++i) {
            if (i == 40) JAGE_CHECK(an::react(r.w, r.actor, again, {1, 0, 0}, {.strength = 1}));
            if (i == 45) JAGE_CHECK(ecs::capture(r.w, bytes, error));
            tick(i);
            if (i == 75) hash = ph::state_hash(r.w);
        }
        std::printf("    %s: it lay for %d ticks and stood at %d; in %d of them its player had it, in %d it was pushed on\n", again == kThrown ? "the same again" : "a stronger one", lies, up, steered, went);
        JAGE_CHECK(lies > 100 && up > 0 && steered == 0 && went == 0);
        // put back while it lies it goes on as it did
        const auto saved = ecs::Snapshot::open(std::move(bytes), error);
        JAGE_CHECK(saved && ecs::restore(r.w, *saved, error));
        const int stood = up;
        up = 0, lies = 1;
        for (int i = 45; i <= 900; ++i) {
            tick(i);
            if (i == 75) JAGE_CHECK(ph::state_hash(r.w) == hash);
        }
        JAGE_CHECK(up == stood && steered == 0);
    }
}

JAGE_TEST(physical_animation, longest_recovery_ends_on_the_authored_tick) {
    Rig r;
    r.sim.step_once();
    for (std::size_t i = 2; i <= 4; ++i) r.drive(i).recovery = 30;
    JAGE_CHECK(ph::apply_hit(r.w, r.actor, "LeftLowerArm", r.tr(3).position, {0, 0, 1}));
    r.sim.run(1799);
    JAGE_CHECK(std::abs(r.drive(3).blend - 1.0f / 1800) < 1e-6f);
    r.sim.step_once();
    JAGE_CHECK(r.drive(3).blend == 0 && r.rb(3).motion == ph::MotionType::Kinematic);
}

JAGE_TEST(physical_animation, invalid_motor_warns_once) {
    Rig r;
    r.power(20);
    r.drive(2).damping = 5;
    const auto warnings = jage::core::diagnostic_counts().warning;
    r.sim.run(3);
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings + 1);
}

// Joints without friction, so the step after the release shows the release alone.
JAGE_TEST(physical_animation, release_preserves_linear_and_angular_momentum) {
    Rig r;
    for (const auto e : r.bodies) if (auto* j = r.w.get<ph::Joint>(e)) j->friction = 0;
    for (int k = 0; k < 10; ++k) {
        r.w.get<Transform>(r.actor)->position.x += 2 * dt;
        r.sim.step_once();
    }
    const auto before = ph::body_state(r.w, r.bodies[0]);
    const auto arm = ph::body_state(r.w, r.bodies[2]);
    r.control().limp = true;
    r.sim.step_once();
    const auto after = ph::body_state(r.w, r.bodies[0]);
    const float linear = distance(before.linear_velocity, after.linear_velocity);
    const float angular = distance(arm.angular_velocity, ph::body_state(r.w, r.bodies[2]).angular_velocity);
    std::printf("    release delta %.6f m/s %.6f rad/s\n", static_cast<double>(linear), static_cast<double>(angular));
    JAGE_CHECK(before.linear_velocity.x > 1.99f && an::length(arm.angular_velocity) > 0.5f);
    JAGE_CHECK(after.motion == ph::MotionType::Dynamic && linear < 0.25f && angular < 0.25f);
}
JAGE_TEST(physical_animation, rise_from_back) { rise(true); }
JAGE_TEST(physical_animation, rise_from_front) { rise(false); }

JAGE_TEST(physical_animation, turns_with_the_fallen_pelvis) { rise(true, 1.5707963f); }
JAGE_TEST(physical_animation, turns_from_the_front_under_a_rotated_parent) { rise(false, -1.5707963f, ph::MotionType::Static, true); }
JAGE_TEST(physical_animation, rises_on_a_lift_above_a_static_floor) { rise(false, 0, ph::MotionType::Kinematic); }
JAGE_TEST(physical_animation, takes_the_capsule_above_the_animator_along) { rise(true, 1.1f, ph::MotionType::Static, false, true); }
JAGE_TEST(physical_animation, rises_on_a_dynamic_plank) { rise(true, 0, ph::MotionType::Dynamic); }
JAGE_TEST(physical_animation, rises_where_he_lies_in_a_flat_world) {
    rise(false, 0, ph::MotionType::Static, false, false, true);
    rise(true, 1.1f, ph::MotionType::Static, false, true, true);
}

// One foot over a hollow lowers the hips by foot placement, which the bodies know nothing of: a hit and a fall start where he is shown.
JAGE_TEST(physical_animation, a_hit_and_a_fall_start_from_the_pose_the_ground_gave) {
    Rig r;
    const auto slab = [&](float x, float top) {
        const auto e = r.w.create<Transform, ph::Collider>();
        r.w.get<Transform>(e)->position = {x, top - 0.5f, 0};
        r.w.get<ph::Collider>(e)->size = {4, 1, 8};
    };
    slab(2, 0);
    slab(-2, -0.12f);
    (void)r.w.add(r.actor, ecs::type_id<an::FootPlacement>());
    const auto& skeleton = r.avatar.skeleton;
    an::Pose shown, before;
    const auto show = [&] {
        r.sim.step_once();
        r.sim.present(16666667, 1);
        before = shown;
        skeleton.to_model(an::last_pose(r.w, r.actor), shown);
    };
    const auto farthest = [&] {
        float far = 0;
        for (std::size_t i = 0; i < shown.size(); ++i) far = std::max(far, distance(shown[i].t, before[i].t));
        return far;
    };
    float usual = 0;
    for (int i = 0; i < 90; ++i) {
        show();
        if (i >= 30) usual = std::max(usual, farthest());
    }
    const float lowered = r.target()[0].t.y - shown[0].t.y;
    JAGE_CHECK(lowered > 0.03f);
    JAGE_CHECK(ph::apply_hit(r.w, r.actor, "LeftLowerArm", r.tr(3).position, {}));
    show();
    const float hit = farthest();
    JAGE_CHECK(r.drive(4).blend > 0.8f);
    r.sim.run(20);
    for (int i = 0; i < 3; ++i) show();
    r.control().limp = true;
    show();
    const float fall = farthest();
    std::printf("    hips %.3f m lower, a bone moves %.4f m a frame, %.4f m at the hit, %.4f m at the fall\n", static_cast<double>(lowered), static_cast<double>(usual), static_cast<double>(hit), static_cast<double>(fall));
    JAGE_CHECK(hit < usual + 0.01f && fall < usual + 0.01f);
    for (int i = 0; i < 20; ++i) show();
    for (std::size_t i = 0; i < shown.size(); ++i)
        JAGE_CHECK(distance(jage::scene::world_matrix(r.w, r.actor).transform_point(shown[i].t), jage::scene::world_matrix(r.w, r.bodies[i]).transform_point({})) < 0.001f);
}

// An arm that lay over the head goes into the clip over blend_seconds instead of snapping there.
JAGE_TEST(physical_animation, the_lying_pose_runs_into_the_clip_over_the_whole_blend) {
    Rig r;
    r.sim.step_once();
    r.sim.present(16666667, 1);
    const auto& skeleton = r.avatar.skeleton;
    an::Pose lying = an::last_pose(r.w, r.actor), model, shown;
    JAGE_CHECK(lying.size() == skeleton.size());
    const an::Quat clip = lying[2].r;
    lying[2].r = an::qmul(an::qaxis_angle({0, 0, 1}, 2.4f), clip);
    skeleton.to_model(lying, model);
    r.control().rising = true;
    an::capture_get_up(r.w, r.actor, model);
    float fastest = 0, half = 0, left = 0;
    an::Vec3 hand = model[4].t;
    for (int i = 0; i <= 60; ++i) {
        r.sim.present(16666667, 1);
        const auto pose = an::last_pose(r.w, r.actor);
        skeleton.to_model(pose, shown);
        fastest = std::max(fastest, distance(shown[4].t, hand) * 60);
        hand = shown[4].t;
        left = an::qangle(an::qmul(pose[2].r, an::qconj(clip))) / 2.4f;
        if (i == 15) half = left;
    }
    std::printf("    %.3f of the way left after a quarter of the blend, %.4f at its end, the hand at most %.2f m/s\n", static_cast<double>(half), static_cast<double>(left), static_cast<double>(fastest));
    JAGE_CHECK(half > 0.4f && half < 0.6f && left < 0.015f && fastest < 4);
}

// On a slope foot placement leaves the lying pose alone and takes the feet over as the hips come up.
JAGE_TEST(physical_animation, a_get_up_on_a_slope_starts_from_the_pose_that_lay_there) {
    Rig r;
    const auto slope = an::qaxis_angle({1, 0, 0}, -0.14f);
    const auto floor = r.w.create<Transform, ph::Collider>();
    r.w.get<Transform>(floor)->position = an::qrotate(slope, {0, -0.5f, 0});
    r.w.get<Transform>(floor)->rotation = slope;
    r.w.get<ph::Collider>(floor)->size = {30, 1, 30};
    (void)r.w.add(r.actor, ecs::type_id<an::FootPlacement>());
    r.w.get<an::FootPlacement>(r.actor)->foot_height = 0;  // the biped's ankles are its soles
    const auto& skeleton = r.avatar.skeleton;
    r.control().limp = true;
    r.sim.step_once();
    const auto back = an::qmul(slope, an::qaxis_angle({1, 0, 0}, -1.5707963f));
    an::Pose rest;
    skeleton.to_model(skeleton.rest, rest);
    for (std::size_t i = 0; i < r.bodies.size(); ++i) {
        r.tr(i).rotation = back;
        r.tr(i).position = an::add(an::qrotate(slope, {0, 0.19f, 0}), an::qrotate(back, an::sub(rest[i].t, rest[0].t)));
        r.rb(i).linear_velocity = r.rb(i).angular_velocity = {};
    }
    r.control().get_up = true;
    std::vector<an::Vec3> shown, before;
    const auto show = [&] {
        r.sim.step_once();
        r.sim.present(16666667, 1);
        an::Pose model;
        skeleton.to_model(an::last_pose(r.w, r.actor), model);
        before.swap(shown);
        shown.clear();
        const auto world = jage::scene::world_matrix(r.w, r.actor);
        for (const auto& bone : model) shown.push_back(world.transform_point(bone.t));
        float far = 0;
        for (std::size_t i = 0; i < before.size(); ++i) far = std::max(far, distance(shown[i], before[i]));
        return far;
    };
    for (int k = 0; k < 600 && r.control().limp; ++k) {
        const float far = show();
        if (!r.control().rising) continue;
        std::printf("    a bone moves %.4f m in the first frame of the get-up", static_cast<double>(far));
        JAGE_CHECK(far < 0.02f);
    }
    float fastest = 0;
    int frames = 0;
    for (; r.control().rising && frames < 300; ++frames) fastest = std::max(fastest, show());
    fastest = std::max(fastest, show());
    std::printf(", at most %.4f m a frame in the %d after it\n", static_cast<double>(fastest), frames);
    JAGE_CHECK(frames > 30 && fastest < 0.06f);
    for (const std::size_t foot : {std::size_t{7}, std::size_t{10}}) JAGE_CHECK(std::abs(an::qrotate(an::qconj(slope), shown[foot]).y) < 0.01f);
}

JAGE_TEST(physical_animation, missing_ground_warns_once_and_consumes_request) {
    Rig r;
    for (const auto body : r.bodies) r.w.get<ph::RigidBody>(body)->gravity_scale = 0;
    r.control().rest_seconds = 0.5f;
    r.control().limp = r.control().get_up = true;
    r.sim.run(29);
    JAGE_CHECK(r.control().get_up);
    const auto warnings = jage::core::diagnostic_counts().warning;
    r.sim.run(60);
    JAGE_CHECK(r.control().limp && !r.control().get_up && !r.control().rising);
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings + 1);
}

JAGE_TEST(physical_animation, powered_step_restores_without_motor_state_in_the_snapshot) {
    Rig r;
    r.power(15);
    r.sim.run(4);
    JAGE_CHECK(r.drive(1).powered);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(ecs::capture(r.w, bytes, error));
    const auto saved = ecs::Snapshot::open(std::move(bytes), error);
    r.sim.run(3);
    const auto hash = ph::state_hash(r.w);
    JAGE_CHECK(saved && ecs::restore(r.w, *saved, error));
    r.sim.run(3);
    JAGE_CHECK(ph::state_hash(r.w) == hash);
}

JAGE_TEST(physical_animation, ghost_takes_the_server_clip_and_root_without_a_local_ground_decision) {
    Rig r;
    jage::net::LoopbackHub hub;
    jage::net::LoopbackLink link(hub, 1);
    jage::net::Client transport(link);
    const jage::replication::ClientReplication client(r.w, r.sim, transport);
    JAGE_CHECK(r.w.set(r.actor, jage::replication::NetGhost{}));
    r.control().limp = true;
    r.sim.run(3);
    const auto old = ph::body_state(r.w, r.bodies[0]).position;
    const auto socket = r.w.create<Transform, an::Attachment>();
    r.w.get<an::Attachment>(socket)->character.id = r.actor.id();
    r.w.get<an::Attachment>(socket)->bone = intern("Hips");
    r.w.get<Transform>(r.actor)->position = {2, 0, 3};
    r.control().limp = false;
    r.control().rising = true;
    r.control().supine = true;
    r.control().rise_serial = 1;
    r.sim.step_once();
    r.sim.present(16666667, 1);
    const auto* shown = an::presented(r.w).worlds;
    JAGE_CHECK(shown && shown->contains(socket.id()) && distance(shown->at(socket.id()).transform_point({}), old) < 0.001f);
    JAGE_CHECK(r.control().applied_serial == 1 && r.w.get<Transform>(r.actor)->position.z == 3);
    r.sim.step_once();
    const auto def = an::definition_of(r.w, r.actor);
    const auto info = an::current_state(*def, *r.w.get_read<an::AnimatorState>(r.actor), 0, {});
    JAGE_CHECK(info.name == "Back" && info.normalized_time > 0);
}
