#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/ragdoll.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ph = jage::physics;
namespace an = jage::animation;
namespace ecs = jage::ecs;
using jage::scene::Transform;

an::Avatar creature() {
    an::Avatar a;
    a.profile = "quadruped";
    auto add = [&](const std::string& slot, int parent, an::Vec3 t) {
        const auto i = static_cast<int>(a.skeleton.size());
        const auto name = "rig/" + slot;
        a.skeleton.names.push_back(name);
        a.skeleton.parents.push_back(parent);
        a.skeleton.rest.push_back(an::Bone{t, {}, {1, 1, 1}});
        if (slot != "helper") a.map.push_back({slot, name});
        return i;
    };
    add("Hips", -1, {0, 0.9f, -0.5f});
    add("Spine", 0, {0, 0, 0.5f});
    add("Chest", 1, {0, 0, 0.5f});
    add("helper", 2, {0, 0.08f, 0.05f});
    add("Head", 3, {0, 0.14f, 0.31f});
    for (const bool front : {true, false}) for (const bool left : {true, false}) {
        const std::string side = std::string(front ? "Front" : "Back") + (left ? "Left" : "Right");
        const int thigh = add(side + "UpperLeg", front ? 2 : 0, {left ? 0.22f : -0.22f, -0.09f, 0});
        const int shin = add(side + "LowerLeg", thigh, {0, -0.38f, 0.05f});
        add(side + "Foot", shin, {0, -0.36f, -0.05f});
    }
    return a;
}

std::uint64_t drop_creature(const std::vector<ph::RagdollPart>& parts) {
    ph::link_physics_components();
    ecs::World w;
    const auto floor = w.create<Transform, ph::Collider, ph::RigidBody>();
    w.get<Transform>(floor)->position.y = -0.5f;
    w.get<ph::Collider>(floor)->size = {40, 1, 40};
    w.get<ph::RigidBody>(floor)->motion = ph::MotionType::Static;
    std::vector<ecs::Entity> bodies;
    for (const auto& part : parts) {
        const auto body = w.create<Transform, ph::Collider, ph::RigidBody>();
        *w.get<Transform>(body) = part.transform;
        w.get<Transform>(body)->position.y += 2;
        *w.get<ph::Collider>(body) = part.collider;
        *w.get<ph::RigidBody>(body) = part.body;
        if (part.parent >= 0) {
            (void)w.add(body, ecs::type_id<ph::Joint>());
            auto& j = *w.get<ph::Joint>(body);
            j = part.joint;
            j.body_b.id = bodies[static_cast<std::size_t>(part.parent)].id();
        }
        bodies.push_back(body);
    }
    std::uint64_t hash = 0;
    int asleep = 0;
    for (int step = 1; step <= 600; ++step) {
        ph::step(w, 1.0f / 60);
        if (step % 30 == 0) hash = hash * 1099511628211ull ^ ph::state_hash(w);
        if (step == 30) JAGE_CHECK(w.get<Transform>(bodies.front())->position.y < 2);
        if (!asleep && std::all_of(bodies.begin(), bodies.end(), [&](auto e) { return w.get<ph::RigidBody>(e)->sleeping; })) asleep = step;
    }
    const auto stats = ph::joint_stats(w);
    const auto y = w.get<Transform>(bodies.front())->position.y;
    std::printf("    bodies %zu joints %u sleeping at %d hips y %.5f trajectory %016llx\n", bodies.size(), stats.joints, asleep,
                static_cast<double>(y), static_cast<unsigned long long>(hash));
    JAGE_CHECK(stats.joints == bodies.size() - 1 && stats.waiting == 0);
    JAGE_CHECK(asleep > 0 && y > -0.1f && y < 1);
    for (const auto e : bodies) JAGE_CHECK(w.get<ph::RigidBody>(e)->sleeping);
    return hash;
}
}  // namespace

JAGE_TEST(ragdoll, quadruped_falls_and_settles_with_a_repeatable_trajectory) {
    jage::core::ProfilerConsumer profiler;
    auto avatar = creature();
    std::vector<ph::RagdollPart> parts;
    std::string error;
    JAGE_CHECK(ph::build_ragdoll(avatar, 50, parts, error));
    const auto ns = jage::core::latest_value("physics.ragdoll", false);
    const auto count = jage::core::latest_value("ragdoll.bodies", true);
    std::printf("    physics.ragdoll %lld ns, ragdoll.bodies %lld\n", static_cast<long long>(ns), static_cast<long long>(count));
    JAGE_CHECK(ns >= 0 && count == 16);
    JAGE_CHECK(parts.size() == 16);
    if (parts.size() != 16) return;
    JAGE_CHECK(parts[3].parent == 2 && parts[3].bone == "rig/Head");
    JAGE_CHECK(parts[5].joint.kind == ph::JointKind::Hinge && parts[4].joint.kind == ph::JointKind::SwingTwist);
    float mass = 0;
    for (const auto& part : parts) mass += part.body.mass;
    JAGE_CHECK(std::abs(mass - 50) < 0.001f);
    const auto hash = drop_creature(parts);
    JAGE_CHECK(hash == 0xb45aad8fda20d946ull);
    std::reverse(avatar.map.begin(), avatar.map.end());
    JAGE_CHECK(ph::build_ragdoll(avatar, 50, parts, error));
    JAGE_CHECK(drop_creature(parts) == hash);
}

JAGE_TEST(ragdoll, malformed_mappings_leave_the_previous_build_intact) {
    auto a = creature();
    std::vector<ph::RagdollPart> parts;
    std::string error;
    JAGE_CHECK(ph::build_ragdoll(a, 50, parts, error));
    JAGE_CHECK(!ph::build_ragdoll(a, -1, parts, error));
    a.map.push_back(a.map.front());
    JAGE_CHECK(!ph::build_ragdoll(a, 50, parts, error));
    a.map.pop_back();
    a.skeleton.parents.back() = -1;
    JAGE_CHECK(!ph::build_ragdoll(a, 50, parts, error));
    a.skeleton.parents.back() = 100;
    JAGE_CHECK(!ph::build_ragdoll(a, 50, parts, error) && parts.size() == 16);
}

JAGE_TEST(ragdoll, duplicate_helper_names_do_not_make_a_body_ambiguous) {
    auto a = creature();
    std::vector<ph::RagdollPart> parts;
    std::string error;
    a.skeleton.parents.push_back(4);
    a.skeleton.names.emplace_back("rig/helper");
    a.skeleton.rest.emplace_back();
    JAGE_CHECK(ph::build_ragdoll(a, 50, parts, error) && parts.size() == 16);
    a.skeleton.names.back() = "rig/Head";
    JAGE_CHECK(!ph::build_ragdoll(a, 50, parts, error));
}

// Skin on a chest 36 by 22 cm and on shins 10 cm thick: a box and capsules of that size; bare parts keep their shape, the masses their sum.
JAGE_TEST(ragdoll, bodies_take_the_shape_of_the_skin_they_carry) {
    std::vector<ph::RagdollPart> parts;
    std::string error;
    JAGE_CHECK(ph::build_ragdoll(creature(), 50, parts, error));
    if (parts.size() != 16) return;
    std::vector<std::vector<jage::assets::SkinSpot>> skin(parts.size());
    const auto tube = [&](std::size_t part, float across, float deep, float share) {
        const auto& c = parts[part].collider;
        for (int i = 0; i <= 20; ++i) for (int k = 0; k < 48; ++k) {
            const float r = static_cast<float>(k) * 0.1308997f, t = (static_cast<float>(i) * 0.05f - 0.5f) * c.size.y * share;
            const auto at = an::add(c.center, an::qrotate(c.rotation, {across * std::cos(r), t, deep * std::sin(r)}));
            skin[part].push_back({{at.x, at.y, at.z}, 1});
        }
    };
    tube(1, 0.18f, 0.11f, 1);
    for (const std::size_t shin : {5u, 8u, 11u, 14u}) tube(shin, 0.05f, 0.05f, 1);
    const auto before = parts;
    ph::fit_ragdoll(parts, skin);
    const auto &chest = parts[1].collider, &shin = parts[5].collider;
    std::printf("    chest %.3f x %.3f x %.3f m %.2f kg (was %.3f thick, %.2f kg), shin %.3f thick, %.3f long\n", static_cast<double>(chest.size.x), static_cast<double>(chest.size.y), static_cast<double>(chest.size.z),
                static_cast<double>(parts[1].body.mass), static_cast<double>(before[1].collider.size.x), static_cast<double>(before[1].body.mass), static_cast<double>(shin.size.x), static_cast<double>(shin.size.y));
    JAGE_CHECK(chest.shape == ph::ShapeKind::Box && std::abs(chest.size.x - 0.36f) < 0.03f && std::abs(chest.size.z - 0.22f) < 0.02f && std::abs(chest.size.y - 0.5f) < 0.06f);
    JAGE_CHECK(shin.shape == ph::ShapeKind::Capsule && std::abs(shin.size.x - 0.1f) < 0.005f && an::length(an::sub(shin.center, before[5].collider.center)) < 0.01f);
    JAGE_CHECK(parts[0].collider.size.x == before[0].collider.size.x && parts[0].collider.shape == before[0].collider.shape);
    float mass = 0;
    for (const auto& part : parts) mass += part.body.mass;
    JAGE_CHECK(std::abs(mass - 50) < 0.001f && parts[1].body.mass > parts[5].body.mass * 8);
}

// A chest 37 cm wide, 28 deep and 26 high lies on its back and on its front with the skin on the floor, not on a ball inside it.
JAGE_TEST(ragdoll, a_lying_chest_touches_the_floor_with_its_skin) {
    ph::link_physics_components();
    std::vector<jage::assets::SkinSpot> skin;
    for (int i = 0; i <= 24; ++i) for (int k = 0; k < 48; ++k) {
        const float r = static_cast<float>(k) * 0.1308997f, t = static_cast<float>(i) / 12.0f - 1, round = std::sqrt(1 - 0.5f * t * t);
        // more folds of clothes at the front than at the back
        skin.push_back({{0.155f * round * std::cos(r), 0.13f * t, 0.125f * round * std::sin(r)}, round * (1 + 0.4f * std::sin(r))});
    }
    for (const float side : {-1.0f, 1.0f}) {
        std::vector<ph::RagdollPart> parts(1);
        parts[0].body.mass = 12;
        parts[0].collider.shape = ph::ShapeKind::Capsule;  // along the spine
        ph::fit_ragdoll(parts, std::vector<std::vector<jage::assets::SkinSpot>>{skin});
        ecs::World w;
        const auto floor = w.create<Transform, ph::Collider, ph::RigidBody>();
        w.get<Transform>(floor)->position.y = -0.5f;
        w.get<ph::Collider>(floor)->size = {4, 1, 4};
        w.get<ph::RigidBody>(floor)->motion = ph::MotionType::Static;
        const auto chest = w.create<Transform, ph::Collider, ph::RigidBody>();
        *w.get<ph::Collider>(chest) = parts[0].collider;
        *w.get<ph::RigidBody>(chest) = parts[0].body;
        w.get<Transform>(chest)->position.y = 0.25f;
        w.get<Transform>(chest)->rotation = an::qaxis_angle({1, 0, 0}, 1.5707963f * side);
        for (int k = 0; k < 120; ++k) ph::step(w, 1.0f / 60);
        float lowest = 1;
        for (const auto& s : skin) lowest = std::min(lowest, jage::scene::world_matrix(w, chest).transform_point({s.at.x, s.at.y, s.at.z}).y);
        std::printf("    lying on its %s its skin is %.4f m over the floor\n", side < 0 ? "back" : "front", static_cast<double>(lowest));
        JAGE_CHECK(std::abs(lowest) < 0.01f);
        ph::release(w);
    }
}

// Two thighs as thick as a real pair overlap at the hips: a character's bones that meet at one bone do not push each other apart.
JAGE_TEST(ragdoll, limbs_that_meet_at_a_bone_rest_against_each_other) {
    std::vector<ph::RagdollPart> parts;
    std::string error;
    JAGE_CHECK(ph::build_ragdoll(creature(), 50, parts, error));
    if (parts.size() != 16) return;
    float moved[2] = {};
    for (const bool character : {true, false}) {
        ph::link_physics_components();
        ecs::World w;
        w.get<ph::PhysicsSettings>(w.create<ph::PhysicsSettings>())->gravity = {};
        const auto actor = w.create<Transform>();
        std::vector<ecs::Entity> bodies;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& part = parts[i];
            const auto body = w.create<Transform, ph::Collider, ph::RigidBody>();
            *w.get<Transform>(body) = part.transform;
            *w.get<ph::Collider>(body) = part.collider;
            if (i == 4 || i == 7 || i == 10 || i == 13) w.get<ph::Collider>(body)->size.x = w.get<ph::Collider>(body)->size.z = 0.5f;
            *w.get<ph::RigidBody>(body) = part.body;
            if (character) {
                (void)w.add(body, ecs::type_id<an::RagdollBone>());
                w.get<an::RagdollBone>(body)->character.id = actor.id();
            }
            if (part.parent >= 0) {
                (void)w.add(body, ecs::type_id<ph::Joint>());
                *w.get<ph::Joint>(body) = part.joint;
                w.get<ph::Joint>(body)->body_b.id = bodies[static_cast<std::size_t>(part.parent)].id();
            }
            bodies.push_back(body);
        }
        for (int k = 0; k < 30; ++k) ph::step(w, 1.0f / 60);
        for (const std::size_t i : {5u, 8u, 11u, 14u}) moved[character ? 0 : 1] = std::max(moved[character ? 0 : 1], an::length(an::sub(w.get<Transform>(bodies[i])->position, parts[i].transform.position)));
        ph::release(w);
    }
    std::printf("    knees moved %.4f m as one character, %.4f m as loose bodies\n", static_cast<double>(moved[0]), static_cast<double>(moved[1]));
    JAGE_CHECK(moved[0] < 0.001f && moved[1] > 0.01f);
}

// Laid on its side a hand above the floor, a creature falls and is as still as a character that may get up within a second.
JAGE_TEST(ragdoll, a_fallen_creature_lies_still_within_a_second) {
    std::vector<ph::RagdollPart> parts;
    std::string error;
    JAGE_CHECK(ph::build_ragdoll(creature(), 50, parts, error));
    int still[2] = {601, 601};
    for (const bool relaxed : {true, false}) {
        ph::link_physics_components();
        ecs::World w;
        const auto floor = w.create<Transform, ph::Collider, ph::RigidBody>();
        w.get<Transform>(floor)->position.y = -0.5f;
        w.get<ph::Collider>(floor)->size = {40, 1, 40};
        w.get<ph::RigidBody>(floor)->motion = ph::MotionType::Static;
        const auto actor = w.create<Transform>();
        const an::Quat side = an::qaxis_angle({0, 0, 1}, 1.5707963f);
        std::vector<ecs::Entity> bodies;
        for (const auto& part : parts) {
            const auto body = w.create<Transform, ph::Collider, ph::RigidBody, an::RagdollBone>();
            w.get<Transform>(body)->position = an::add(an::qrotate(side, part.transform.position), {0, 0.45f, 0});
            w.get<Transform>(body)->rotation = an::qmul(side, part.transform.rotation);
            *w.get<ph::Collider>(body) = part.collider;
            *w.get<ph::RigidBody>(body) = part.body;
            w.get<an::RagdollBone>(body)->character.id = actor.id();
            if (part.parent >= 0) {
                (void)w.add(body, ecs::type_id<ph::Joint>());
                auto& j = *w.get<ph::Joint>(body);
                j = part.joint;
                j.body_b.id = bodies[static_cast<std::size_t>(part.parent)].id();
                if (!relaxed) j.friction = 0;
            }
            bodies.push_back(body);
        }
        const an::PhysicalAnimation limits;
        for (int step = 1; step <= 600; ++step) {
            ph::step(w, 1.0f / 60);
            const bool moves = std::any_of(bodies.begin(), bodies.end(), [&](auto e) {
                const auto& rb = *w.get_read<ph::RigidBody>(e);
                return an::length(rb.linear_velocity) > limits.rest_linear || an::length(rb.angular_velocity) > limits.rest_angular;
            });
            if (moves) still[relaxed ? 0 : 1] = step + 1;
        }
        ph::release(w);
    }
    std::printf("    still after %d ticks, %d with joints that resist nothing\n", still[0], still[1]);
    JAGE_CHECK(still[0] <= 60 && still[1] > still[0]);
}
