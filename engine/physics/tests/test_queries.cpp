// Physics queries, the character motor with a large-world game's movement values, moving ground and the pose history (manual 35).
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

#include "far_worlds.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/persist/journal.hpp"
#include "jage/persist/records.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace jage::physics::detail {
bool start_contact(ecs::World& world, Vec3 position, const MoveSettings& settings, float& depth, Vec3& normal);
bool slide_cast(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& settings, Hit& hit);
}  // namespace jage::physics::detail

namespace {

e::Entity solid(e::World& w, p::Vec3 at, p::Vec3 size, p::Quat rotation = {}) {
    p::link_physics_components();
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = at;
    w.get<Transform>(x)->rotation = rotation;
    w.get<p::Collider>(x)->size = size;
    return x;
}

bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

e::Entity character(e::World& w, p::Vec3 at) {
    const e::Entity c = w.create<Transform, p::CharacterMotor>();
    w.get<Transform>(c)->position = at;
    return c;
}

void settle(e::World& w, e::Entity c, float dt) {
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 20; ++i) (void)p::motor_step(w, c, idle, dt);
}

p::Quat about_x(float degrees) {
    const float r = degrees * 3.14159265f / 360.0f;
    return {std::sin(r), 0, 0, std::cos(r)};
}

}  // namespace

// Acceptance: rays, sweeps and overlaps find colliders in distance order, filter by layer, mask, ignored body and triggers.
JAGE_TEST(queries, rays_sweeps_and_overlaps_order_and_filter) {
    e::World w;
    const e::Entity a = solid(w, {2, 0, 0}, {1, 1, 1});
    const e::Entity b = solid(w, {4, 0, 0}, {1, 1, 1});
    const e::Entity c = solid(w, {6, 0, 0}, {1, 1, 1});
    const e::Entity t = solid(w, {1, 0, 0}, {0.2f, 1, 1});
    w.get<p::Collider>(t)->trigger = true;
    w.get<p::Collider>(b)->layer = 3;
    p::sync(w);
    const std::vector<p::Hit> all = p::raycast_all(w, {0, 0, 0}, {1, 0, 0}, 10);
    JAGE_CHECK(all.size() == 3 && all[0].entity == a && all[1].entity == b && all[2].entity == c);
    JAGE_CHECK(near(all[0].distance, 1.5f, 1e-4f) && near(all[1].distance, 3.5f, 1e-4f) && near(all[0].normal.x, -1, 1e-4f));
    p::QueryFilter f;
    f.triggers = true;
    p::Hit h;
    JAGE_CHECK(p::raycast(w, {0, 0, 0}, {1, 0, 0}, 10, h, f) && h.entity == t);
    p::QueryFilter skip;
    skip.ignore = a;
    skip.layers = static_cast<std::uint16_t>(p::kAllLayers & ~(1u << 3));
    JAGE_CHECK(p::raycast(w, {0, 0, 0}, {1, 0, 0}, 10, h, skip) && h.entity == c);
    p::QueryShape ball;
    ball.size = {1, 1, 1};
    JAGE_CHECK(p::sweep(w, ball, {0, 0, 0}, {1, 0, 0}, 10, h) && h.entity == a && near(h.distance, 1, 1e-3f));
    JAGE_CHECK(p::overlap(w, ball, {4, 0.6f, 0}).size() == 1 && p::overlap(w, ball, {4, 0.6f, 0})[0].entity == b);
    // masks: a body on layer 1 that does not collide with layer 2 falls through a floor on layer 2
    const e::Entity floor = solid(w, {20, -0.5f, 0}, {10, 1, 10});
    w.get<p::Collider>(floor)->layer = 2;
    const e::Entity ghost = solid(w, {20, 2, 0}, {1, 1, 1});
    w.add(ghost, e::type_id<p::RigidBody>());
    w.get<p::Collider>(ghost)->layer = 1;
    w.get<p::Collider>(ghost)->collides_with = static_cast<std::uint16_t>(p::kAllLayers & ~(1u << 2));
    const e::Entity crate = solid(w, {22, 2, 0}, {1, 1, 1});
    w.add(crate, e::type_id<p::RigidBody>());
    for (int i = 0; i < 90; ++i) p::step(w, 1.0f / 60);
    JAGE_CHECK(w.get_read<Transform>(ghost)->position.y < -1 && near(w.get_read<Transform>(crate)->position.y, 0.5f, 0.02f));
    p::release(w);
}

JAGE_TEST(queries, a_foot_gathers_only_the_near_deck_among_a_thousand_distant_crates) {
    e::World w;
    for (int i = 0; i <= 1000; ++i) {
        const float x = i == 0 ? 0.0f : 100.0f + static_cast<float>(i);
        const auto b = solid(w, {x, -0.05f, 0}, {0.8f, 0.1f, 0.8f});
        w.add(b, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(b)->motion = i == 0 ? p::MotionType::Kinematic : p::MotionType::Dynamic;
    }
    p::sync(w);
    jage::scene::TransformSystem transforms;
    (void)transforms.update(w);
    p::Vec3 point{}, normal{};
    JAGE_CHECK(jage::animation::probe_ground(w, {0, 1, 0}, {0, -1, 0}, point, normal));
    JAGE_CHECK(jage::core::latest_value("foot-ground-movers", true) == 1);
    JAGE_CHECK(!jage::animation::probe_ground(w, {10, 1, 0}, {10, -1, 0}, point, normal));
    JAGE_CHECK(jage::core::latest_value("foot-ground-movers", true) == 0);
}

JAGE_TEST(queries, the_foot_ray_passes_figures_their_parts_and_trigger_leaves) {
    namespace an = jage::animation;
    e::World w;
    jage::scene::TransformSystem transforms;
    const auto settle = [&] {
        p::sync(w);
        (void)transforms.update(w);
    };
    const auto body = [&](float y, p::MotionType motion) {
        const auto b = solid(w, {0, y - 0.05f, 0}, {2, 0.1f, 2});
        w.add(b, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(b)->motion = motion;
        return b;
    };
    const auto deck = body(0.3f, p::MotionType::Kinematic);
    const auto sensor = solid(w, {0, 0.25f, 0}, {1, 0.1f, 1});
    w.get<p::Collider>(sensor)->trigger = true;
    JAGE_CHECK(e::set_parent(w, sensor, deck));
    const auto actor = character(w, {});
    for (const auto capsule : {actor, character(w, {})}) {
        w.add(capsule, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(capsule)->motion = p::MotionType::Kinematic;
        w.add(capsule, e::type_id<p::Collider>());
        w.get<p::Collider>(capsule)->shape = p::ShapeKind::Capsule;
        w.get<p::Collider>(capsule)->size = {0.4f, 1.8f, 0.4f};
        w.get<p::Collider>(capsule)->center.y = 0.9f;
    }
    const auto bone = body(0.6f, p::MotionType::Dynamic);
    w.add(bone, e::type_id<an::RagdollBone>());
    w.get<an::RagdollBone>(bone)->character.id = actor.id();
    const auto carried = body(0.7f, p::MotionType::Kinematic);
    JAGE_CHECK(e::set_parent(w, carried, actor));
    const auto socket = body(0.8f, p::MotionType::Static);
    w.add(socket, e::type_id<an::Attachment>());
    w.get<an::Attachment>(socket)->character.id = actor.id();
    settle();
    p::Vec3 point{}, normal{};
    const auto stands = [&](float height) {
        return an::probe_ground(w, {0, 1, 0}, {0, -1, 0}, point, normal) && near(point.y, height, 1e-5f) && normal.y > 0.999f;
    };
    JAGE_CHECK(stands(0.3f));
    const auto crate = body(0.4f, p::MotionType::Dynamic);
    settle();
    JAGE_CHECK(stands(0.4f));
    const auto platform = body(0.45f, p::MotionType::Static);
    settle();
    JAGE_CHECK(stands(0.45f));
    w.destroy(platform);
    w.destroy(crate);
    settle();
    w.get<Transform>(deck)->position = {4, 0.25f, 0};
    (void)transforms.update(w);
    JAGE_CHECK(!an::probe_ground(w, {0, 1, 0}, {0, -1, 0}, point, normal));
    JAGE_CHECK(an::probe_ground(w, {4, 1, 0}, {4, -1, 0}, point, normal) && near(point.y, 0.3f, 1e-5f));
    p::Hit hit;
    JAGE_CHECK(p::raycast(w, {0.8f, 0.35f, 0}, {0, -1, 0}, 1, hit) && hit.body == deck);
    p::release(w);
}

// Acceptance: two colliders a ray or a sweep meets at the same distance go to the lower collider id, whichever body the broad phase visits first.
JAGE_TEST(queries, equal_distances_go_to_the_lower_collider_id) {
    for (const bool low_in_later_body : {false, true}) {
        e::World w;
        e::Entity low, high;
        if (!low_in_later_body) {
            low = solid(w, {0, 0, 5}, {4, 4, 2});
            high = solid(w, {1, 0, 5}, {4, 4, 2});
        } else {
            // the lowest id is a child of a body made last, so its body is the later one
            low = solid(w, {1, 0, 5}, {4, 4, 2});
            high = solid(w, {0, 0, 5}, {4, 4, 2});
            const e::Entity owner = w.create<Transform, p::RigidBody>();
            w.get<p::RigidBody>(owner)->motion = p::MotionType::Static;
            JAGE_CHECK(e::set_parent(w, low, owner));
        }
        JAGE_CHECK(low.id() < high.id());
        p::sync(w);
        p::Hit h;
        JAGE_CHECK(p::raycast(w, {0.5f, 0, 0}, {0, 0, 1}, 20, h) && near(h.distance, 4, 1e-5f));
        JAGE_CHECK(h.entity == low);
        p::QueryShape ball;
        ball.size = {1, 1, 1};
        JAGE_CHECK(p::sweep(w, ball, {0.5f, 0, 0}, {0, 0, 1}, 20, h) && near(h.distance, 3.5f, 1e-3f));
        JAGE_CHECK(h.entity == low);
        p::release(w);
    }
}

// Acceptance (a large-world game's movement values): a 1 m jump peaks within 0.003 m of 1 m at 30, 60 and
// 120 Hz, the arc follows the continuous curve within 0.00004 m, a run jump at 4 m/s covers 3.53 to 3.60 m on a flat floor.
JAGE_TEST(character, jump_apex_arc_and_run_jump) {
    for (const float hz : {30.0f, 60.0f, 120.0f}) {
        e::World w;
        (void)solid(w, {0, -0.5f, 0}, {200, 1, 200});
        p::sync(w);
        const float dt = 1 / hz;
        const e::Entity c = character(w, {0, 0.1f, 0});
        settle(w, c, dt);
        JAGE_CHECK(w.get_read<p::CharacterMotor>(c)->grounded);
        const float y0 = w.get_read<Transform>(c)->position.y;
        p::MotorInput jump;
        jump.gait = p::Gait::Idle;
        jump.jump = true;
        const float v0 = std::sqrt(2 * 9.8f * 1.0f);
        float apex = y0, worst = 0;
        for (int i = 1; i <= static_cast<int>(hz); ++i) {
            (void)p::motor_step(w, c, jump, dt);
            jump.jump = false;
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            const float y = w.get_read<Transform>(c)->position.y;
            apex = std::max(apex, y);
            const float t = static_cast<float>(i) * dt;
            if (!m.grounded && m.vertical_velocity > -v0 + 0.5f) worst = std::max(worst, std::fabs((y - y0) - (v0 * t - 0.5f * 9.8f * t * t)));
        }
        std::printf("%.0f Hz: apex %.5f m, arc error %.6f m\n", static_cast<double>(hz), static_cast<double>(apex - y0), static_cast<double>(worst));
        JAGE_CHECK(std::fabs(apex - y0 - 1) <= 0.003f);
        JAGE_CHECK(worst <= 0.00004f);
    }
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {200, 1, 200});
    p::sync(w);
    const float dt = 1.0f / 30;
    const e::Entity c = character(w, {0, 0.1f, -50});
    settle(w, c, dt);
    p::MotorInput run;
    run.y = 1;
    run.gait = p::Gait::Run;
    for (int i = 0; i < 30; ++i) (void)p::motor_step(w, c, run, dt);
    JAGE_CHECK(near(w.get_read<p::CharacterMotor>(c)->planar_velocity.z, 4, 1e-4f));
    const float z0 = w.get_read<Transform>(c)->position.z;
    run.jump = true;
    (void)p::motor_step(w, c, run, dt);
    run.jump = false;
    int guard = 0;
    while (!w.get_read<p::CharacterMotor>(c)->grounded && ++guard < 100) (void)p::motor_step(w, c, run, dt);
    const float distance = w.get_read<Transform>(c)->position.z - z0;
    std::printf("run jump %.4f m\n", static_cast<double>(distance));
    JAGE_CHECK(distance >= 3.53f && distance <= 3.60f);
    p::release(w);
}

// A NaN stick, an endless yaw, a bonus below -1 or beyond any speed moves the character within its bounds and never off the numbers.
JAGE_TEST(character, a_non_finite_or_extreme_input_moves_within_bounds) {
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {4000, 1, 4000});
    p::sync(w);
    const float dt = 1.0f / 30;
    const e::Entity c = character(w, {0, 0.1f, 0});
    settle(w, c, dt);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto step = [&](const p::MotorInput& in, int ticks, float& speed, float& height) {
        speed = 0;
        height = 0;
        for (int i = 0; i < ticks; ++i) {
            (void)p::motor_step(w, c, in, dt);
            const Transform& t = *w.get_read<Transform>(c);
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            JAGE_CHECK(std::isfinite(t.position.x) && std::isfinite(t.position.y) && std::isfinite(t.position.z) && std::isfinite(m.vertical_velocity));
            speed = std::max(speed, std::hypot(m.planar_velocity.x, m.planar_velocity.z));
            height = std::max(height, t.position.y);
        }
    };
    float speed = 0, height = 0;
    p::MotorInput odd;
    odd.x = nan;
    odd.y = 1;
    odd.yaw = 1e30f;
    odd.gait = p::Gait::Sprint;
    odd.speed_bonus = -5;
    odd.jump_bonus = -5;
    odd.jump = true;
    step(odd, 30, speed, height);
    std::printf("NaN stick, endless yaw, bonuses of -5: %.3f m/s, %.3f m high\n", static_cast<double>(speed), static_cast<double>(height));
    JAGE_CHECK(speed < 1e-4f && height < 0.2f);
    p::MotorInput huge;
    huge.y = 1;
    huge.gait = p::Gait::Sprint;
    huge.speed_bonus = 1e30f;
    huge.jump_bonus = nan;
    step(huge, 60, speed, height);
    std::printf("a bonus of 1e30: %.1f m/s at most (sprint 6 times 100)\n", static_cast<double>(speed));
    JAGE_CHECK(speed <= 600.5f);
    p::release(w);
}

// Acceptance (the same values): a 0.4 m step is climbed and a 0.6 m one is not, a 45 degree ramp is walked up and a 60 degree one is not,
// a wall is slid along.
JAGE_TEST(character, steps_slopes_and_walls) {
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {200, 1, 200});
    (void)solid(w, {0, 0.19f, 5}, {4, 0.38f, 4});
    (void)solid(w, {10, 0.3f, 5}, {4, 0.6f, 4});
    (void)solid(w, {20, 0, 6}, {4, 0.2f, 12}, about_x(-45));
    (void)solid(w, {30, 0, 6}, {4, 0.2f, 12}, about_x(-60));
    (void)solid(w, {42, 1, 0}, {0.5f, 2, 20});
    p::sync(w);
    const float dt = 1.0f / 30;
    auto walk = [&](p::Vec3 from, float x, float y, int n) {
        const e::Entity c = character(w, from);
        settle(w, c, dt);
        p::MotorInput in;
        in.x = x;
        in.y = y;
        in.gait = p::Gait::Walk;
        for (int i = 0; i < n; ++i) (void)p::motor_step(w, c, in, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        w.destroy(c);
        return at;
    };
    JAGE_CHECK(walk({0, 0.1f, 0}, 0, 1, 60).y > 0.35f);
    // the refused ones end at the step's face (z 3) and at the ramp's foot (z 5.9), not where they started
    const p::Vec3 step = walk({10, 0.1f, 0}, 0, 1, 60);
    JAGE_CHECK(step.y < 0.1f && step.z > 2.6f && step.z < 3);
    JAGE_CHECK(walk({20, 0.1f, 4}, 0, 1, 150).y > 2.5f);
    const p::Vec3 ramp = walk({30, 0.1f, 4}, 0, 1, 150);
    JAGE_CHECK(ramp.y < 1.0f && ramp.z > 5.4f);
    const p::Vec3 slid = walk({40, 0.1f, 0}, 0.7071f, 0.7071f, 60);
    JAGE_CHECK(slid.x > 41.4f && slid.x < 41.75f && slid.z > 2.5f);
    p::release(w);
}

namespace {
// A 70 degree foot from z = 0 to the wall at y = 0.2. The capsule meets it about 8 mm before the floor.
constexpr p::Vec3 beside_foot{0.4f, 0.025f, -0.137f};
constexpr float foot_radius = 0.2f;

e::Entity wall_foot(e::World& w, bool with_floor) {
    const auto wall = solid(w, {}, {1, 1, 1});
    w.get<p::Collider>(wall)->shape = p::ShapeKind::Mesh;
    constexpr float z = 0.072794f;
    p::ShapeData md;
    md.points = {{-2, 0, 0}, {2, 0, 0}, {-2, 0.2f, z}, {2, 0.2f, z}, {-2, 3, z}, {2, 3, z}};
    md.indices = {0, 2, 1, 1, 2, 3, 2, 4, 3, 3, 4, 5};
    if (with_floor) {
        md.points.insert(md.points.end(), {{-2, 0, -3}, {2, 0, -3}});
        md.indices.insert(md.indices.end(), {6, 0, 7, 7, 0, 1});
    }
    p::set_shape_data(w, wall, md);
    return wall;
}
}  // namespace

JAGE_TEST(character, a_steep_wall_foot_does_not_hide_the_floor_under_the_capsule) {
    for (bool joined : {false, true}) {
        e::World w;
        const auto wall = wall_foot(w, joined);
        const auto floor = joined ? wall : solid(w, {0, -0.5f, -1.5f}, {4, 1, 3});
        (void)solid(w, {0, -0.53f, 0}, {4, 1, 4});
        p::sync(w);
        p::MoveSettings ms;
        ms.radius = foot_radius;
        ms.skin = beside_foot.y;
        ms.ground_snap = 0;
        p::Hit first;
        JAGE_CHECK(p::detail::slide_cast(w, beside_foot, {0, -0.05f, 0}, ms, first));
        JAGE_CHECK(first.body == wall && first.distance > 0 && first.distance < ms.skin && near(first.normal.y, 0.342f, 0.01f));
        p::Vec3 point{}, normal{};
        const bool foot = jage::animation::probe_ground(w, {beside_foot.x, 1, beside_foot.z}, {beside_foot.x, -1, beside_foot.z}, point, normal);
        JAGE_CHECK(foot && near(point.y, 0, 1e-4f) && normal.y > 0.999f);
        const auto stood = p::move(w, beside_foot, {}, ms);
        std::printf("wall foot, %s: first %.5f m up %.4f, foot ray %d, on floor %d at %.5f m\n", joined ? "one mesh" : "two bodies", static_cast<double>(first.distance),
                    static_cast<double>(first.normal.y), foot ? 1 : 0, stood.grounded && stood.ground == floor ? 1 : 0, static_cast<double>(stood.position.y));
        JAGE_CHECK(stood.grounded && stood.ground == floor && stood.ground_normal.y > 0.999f && near(stood.position.y, ms.skin, 1e-4f));
        p::release(w);
    }
}

JAGE_TEST(character, a_motor_can_land_and_jump_beside_a_steep_wall_foot) {
    for (auto where : p::cases::kWorlds) {
        e::World w;
        p::cases::put_origin(w, where);
        (void)wall_foot(w, false);
        const auto floor = solid(w, {0, -0.5f, -1.5f}, {4, 1, 3});
        p::sync(w);
        for (bool jump : {false, true}) {
            const auto c = character(w, beside_foot);
            p::cases::put_character(w, where, c, {});
            w.get<p::CharacterMotor>(c)->radius = foot_radius;
            p::MotorInput in;
            in.jump = jump;
            JAGE_CHECK(p::motor_step(w, c, in, 1.0f / 60));
            const auto& m = *w.get_read<p::CharacterMotor>(c);
            std::printf("wall foot, %s, jump %d: grounded %d, vertical %.4f m/s\n", p::cases::name_of(where), jump ? 1 : 0, m.grounded ? 1 : 0, static_cast<double>(m.vertical_velocity));
            if (jump) JAGE_CHECK(!m.grounded && m.vertical_velocity > 4);
            else JAGE_CHECK(m.grounded && m.ground.id == floor.id() && m.ground_normal.y > 0.999f && m.landings == 1 && m.vertical_velocity == -2);
            w.destroy(c);
        }
        p::release(w);
    }
}

JAGE_TEST(character, a_steep_foot_still_blocks_a_snap_and_slides_without_a_floor_in_reach) {
    e::World w;
    (void)wall_foot(w, false);
    const auto floor = solid(w, {0, -0.58f, 0}, {4, 1, 4});
    p::sync(w);
    p::MoveSettings ms;
    ms.radius = foot_radius;
    ms.skin = beside_foot.y;
    const auto snap = p::move(w, beside_foot, {}, ms);
    ms.ground_snap = 0;
    const auto slide = p::move(w, beside_foot, {0, -0.02f, 0}, ms);
    float depth = 0;
    p::Vec3 normal{};
    std::printf("wall foot, lower floor: in reach %d at %.5f m, short probe %d at y %.5f z %.5f\n", snap.grounded ? 1 : 0, static_cast<double>(snap.position.y),
                slide.grounded ? 1 : 0, static_cast<double>(slide.position.y), static_cast<double>(slide.position.z));
    JAGE_CHECK(snap.grounded && snap.ground == floor && near(snap.position.y, ms.skin - 0.08f, 2e-4f));
    JAGE_CHECK(!p::detail::start_contact(w, snap.position, ms, depth, normal));
    JAGE_CHECK(!slide.grounded && slide.position.y < beside_foot.y - 0.01f && slide.position.z < beside_foot.z - 0.005f);
    const auto c = character(w, beside_foot);
    auto& m = *w.get<p::CharacterMotor>(c);
    m.radius = ms.radius;
    m.air_snap = 0.08f;
    p::MotorInput in;
    in.jump = true;
    JAGE_CHECK(p::motor_step(w, c, in, 1.0f / 60) && !m.grounded && m.vertical_velocity < 0);
    p::release(w);
}

// Acceptance: a stick pushed right, given through stick_x, walks to the right of a follow camera behind the character at any yaw.
JAGE_TEST(character, a_stick_pushed_right_walks_to_the_right_of_a_camera_behind_at_yaw_0_and_90) {
    static_assert(p::stick_x(1) == -1 && p::stick_x(-3) == 1 && p::stick_x(0.5f) == -0.5f);
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {40, 1, 40});
    p::sync(w);
    const float dt = 1.0f / 30;
    for (const float yaw : {0.0f, 90.0f}) {
        const e::Entity c = character(w, {0, 0.1f, 0});
        settle(w, c, dt);
        const p::Vec3 from = w.get_read<Transform>(c)->position;
        const e::Entity camera = w.create<Transform, p::FollowCamera>();
        w.get<p::FollowCamera>(camera)->target = {c.id()};
        w.get<p::FollowCamera>(camera)->yaw = yaw;
        JAGE_CHECK(p::follow_step(w, camera, dt));
        // the camera's rotation applied to +x: its right on the screen
        const p::Quat q = w.get_read<Transform>(camera)->rotation;
        const p::Vec3 right{1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y + q.w * q.z), 2 * (q.x * q.z - q.w * q.y)};
        p::MotorInput in;
        in.x = p::stick_x(1);
        in.yaw = yaw;
        for (int i = 0; i < 30; ++i) (void)p::motor_step(w, c, in, dt);
        const p::Vec3 to = w.get_read<Transform>(c)->position;
        const float along_right = (to.x - from.x) * right.x + (to.z - from.z) * right.z;
        std::printf("yaw %.0f: moved %.4f, %.4f, %.4f m along the camera's right\n", static_cast<double>(yaw), static_cast<double>(to.x - from.x), static_cast<double>(to.z - from.z), static_cast<double>(along_right));
        JAGE_CHECK(along_right > 3 && (yaw == 0 ? to.x < -3 && std::fabs(to.z) < 0.01f : to.z > 3 && std::fabs(to.x) < 0.01f));
        w.destroy(camera);
        w.destroy(c);
    }
    p::release(w);
}

// Acceptance (a boat's deck): a character standing on a moving deck is carried with it and reports the deck's velocity.
JAGE_TEST(character, a_moving_deck_carries_the_character) {
    e::World w;
    const e::Entity deck = solid(w, {0, -0.25f, 0}, {6, 0.5f, 6});
    w.add(deck, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
    p::sync(w);
    const float dt = 1.0f / 30;
    const e::Entity c = character(w, {0, 0.05f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    JAGE_CHECK(w.get_read<p::CharacterMotor>(c)->ground.id == deck.id());
    const float x0 = w.get_read<Transform>(c)->position.x;
    for (int i = 0; i < 30; ++i) {
        w.get<Transform>(deck)->position.x += 1.5f * dt;
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
    }
    JAGE_CHECK(near(w.get_read<Transform>(c)->position.x - x0, 1.5f, 0.06f));
    p::MoveSettings ms;
    const p::MoveResult r = p::move(w, w.get_read<Transform>(c)->position, {0, -0.01f, 0}, ms);
    JAGE_CHECK(r.grounded && r.ground == deck && near(r.ground_velocity.x, 1.5f, 0.05f));
    p::release(w);
}

// Bug: a solid object below a character is a body of its own, and the motor started inside it: a run of 7.5 m ended 67 m behind him.
JAGE_TEST(character, what_hangs_below_a_character_is_not_in_its_way) {
    const float dt = 1.0f / 60;
    enum Part { None, Box, Greybox, Deep, Kinematic, Late };
    const auto walk = [&](Part kind) {
        e::World w;
        (void)solid(w, {0, -0.5f, 0}, {40, 1, 60});
        (void)solid(w, {0, 0.1f, 5}, {40, 0.2f, 2});
        const e::Entity c = character(w, {0, 0.05f, 0});
        const p::Vec3 at{0, 0.9f, 0}, size{0.5f, 1.8f, 0.5f};
        e::Entity part{};
        if (kind == Greybox) {
            part = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
            w.get<Transform>(part)->position = at;
            w.get<jage::csg::CsgCombine>(part)->collider = jage::csg::CsgCollider::Exact;
            w.get<p::Collider>(part)->shape = p::ShapeKind::Csg;
            const e::Entity brush = w.create<Transform, jage::csg::CsgBrush>();
            w.get<jage::csg::CsgBrush>(brush)->size = size;
            JAGE_CHECK(e::set_parent(w, brush, part));
        } else if (kind != None) {
            part = solid(w, kind == Late ? p::Vec3{10, 0.9f, 0} : at, size);
        }
        if (kind == Kinematic) {
            w.add(part, e::type_id<p::RigidBody>());
            w.get<p::RigidBody>(part)->motion = p::MotionType::Kinematic;
        }
        if (kind == Deep) {
            const e::Entity hips = w.create<Transform>(), chest = w.create<Transform>();
            JAGE_CHECK(e::set_parent(w, hips, c) && e::set_parent(w, chest, hips) && e::set_parent(w, part, chest));
        } else if (part.valid() && kind != Late) JAGE_CHECK(e::set_parent(w, part, c));
        if (kind == Greybox) jage::csg::update_combines(w, true);
        p::sync(w);
        p::MotorInput run;
        run.y = 1;
        std::vector<p::Vec3> way;
        for (int i = 0; i < 120; ++i) {
            if (kind == Late && i == 30) {
                JAGE_CHECK(e::set_parent(w, part, c));
                w.get<Transform>(part)->position = at;
            }
            if (kind == Late && i == 90) {
                JAGE_CHECK(e::detach(w, part));
                w.get<Transform>(part)->position = {0, 0.9f, way.back().z + 1.5f};
                p::sync(w);
            }
            (void)p::motor_step(w, c, run, dt);
            p::step(w, dt);
            way.push_back(w.get_read<Transform>(c)->position);
        }
        if (kind != None && kind != Late) {
            const p::BodyState body = p::body_state(w, part);
            JAGE_CHECK(body.exists && near(body.position.z, way.back().z, 0.1f));
        }
        p::release(w);
        return way;
    };
    const auto same = [](p::Vec3 a, p::Vec3 b) { return std::memcmp(&a, &b, sizeof a) == 0; };
    const std::vector<p::Vec3> alone = walk(None);
    std::printf("    alone: %.4f m\n", static_cast<double>(alone.back().z));
    JAGE_CHECK(alone.back().z > 7);
    for (const auto& [kind, name] : {std::pair{Box, "a box"}, {Greybox, "a greybox"}, {Deep, "a box three levels down"}, {Kinematic, "a kinematic body"}, {Late, "a box from tick 30 to 90"}}) {
        const std::vector<p::Vec3> way = walk(kind);
        const std::size_t with = kind == Late ? 90 : way.size();
        std::size_t apart = 0;
        while (apart < with && same(way[apart], alone[apart])) ++apart;
        std::printf("    %s: %.4f m, as alone for %zu ticks of %zu\n", name, static_cast<double>(way.back().z), apart, with);
        JAGE_CHECK(apart == with);
        // taken off and set down in his way it stops him
        if (kind == Late) JAGE_CHECK(way.back().z > way[89].z + 0.5f && way.back().z < way[89].z + 1.25f - 0.28f);
    }
}

// The deck he stands on, hung below him, does not carry him any more: he falls as when it is gone.
JAGE_TEST(character, the_ground_that_is_hung_below_its_character_lets_it_fall) {
    const float dt = 1.0f / 60;
    std::vector<p::Vec3> ways[2];
    for (const bool hung : {false, true}) {
        e::World w;
        (void)solid(w, {0, -0.5f, 0}, {40, 1, 40});
        const e::Entity deck = solid(w, {0, 2.75f, 0}, {8, 0.5f, 8});
        w.add(deck, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
        const e::Entity c = character(w, {0, 3.05f, 0});
        p::sync(w);
        settle(w, c, dt);
        JAGE_CHECK(w.get_read<p::CharacterMotor>(c)->ground.id == deck.id());
        p::MotorInput run;
        run.y = 1;
        for (int i = 0; i < 90; ++i) {
            if (i == 10 && hung) {
                const p::Vec3 at = w.get_read<Transform>(c)->position;
                JAGE_CHECK(e::set_parent(w, deck, c));
                w.get<Transform>(deck)->position = {-at.x, 2.75f - at.y, -at.z};
            } else if (i == 10) w.destroy(deck);
            if (i == 10) p::sync(w);
            (void)p::motor_step(w, c, run, dt);
            p::step(w, dt);
            ways[hung ? 1 : 0].push_back(w.get_read<Transform>(c)->position);
        }
        const auto& m = *w.get_read<p::CharacterMotor>(c);
        JAGE_CHECK(m.ground.id != deck.id() && m.carrier.id == 0);
        p::release(w);
    }
    float apart = 0;
    for (std::size_t i = 0; i < ways[0].size(); ++i) apart = std::max({apart, std::fabs(ways[0][i].y - ways[1][i].y), std::fabs(ways[0][i].z - ways[1][i].z)});
    std::printf("    the deck gone: %.4f m up after %.4f m, hung below him: %.4f m after %.4f m, at most %.6f m apart\n", static_cast<double>(ways[0].back().y), static_cast<double>(ways[0].back().z),
                static_cast<double>(ways[1].back().y), static_cast<double>(ways[1].back().z), static_cast<double>(apart));
    JAGE_CHECK(ways[0].back().y < 0.1f && apart < 1e-4f);
}

// Another character and a game's own query meet what hangs below a character.
JAGE_TEST(character, others_meet_what_hangs_below_a_character) {
    const float dt = 1.0f / 60;
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {40, 1, 40});
    const e::Entity c = character(w, {0, 0.05f, 0}), other = character(w, {0, 0.05f, -4});
    const e::Entity part = solid(w, {0, 0.9f, 0}, {1, 1.8f, 1});
    JAGE_CHECK(e::set_parent(w, part, c));
    p::sync(w);
    p::MotorInput run, idle;
    run.y = 1;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 120; ++i) {
        (void)p::motor_step(w, c, idle, dt);
        (void)p::motor_step(w, other, run, dt);
        p::step(w, dt);
    }
    const float stopped = w.get_read<Transform>(other)->position.z, radius = w.get_read<p::CharacterMotor>(other)->radius;
    std::printf("    the other one stopped at %.4f m\n", static_cast<double>(stopped));
    JAGE_CHECK(std::fabs(w.get_read<Transform>(c)->position.z) < 1e-4f && near(stopped, -0.5f - radius, 0.05f));
    p::Hit h;
    p::QueryFilter f;
    f.ignore = c;
    JAGE_CHECK(p::raycast(w, {0, 1.2f, 3}, {0, 0, -1}, 3, h, f) && h.entity == part);
    f.ignore_below = c;
    JAGE_CHECK(!p::raycast(w, {0, 1.2f, 3}, {0, 0, -1}, 3, h, f));
    p::release(w);
}

// Bug: a ball of 3.5 kg at 8 m/s shoved a standing character 24 cm. One lighter than he is bounces off him, also where a client replays
// the step before physics runs; a 2 t crate pushes him on, and a deck lighter than he is still carries him.
JAGE_TEST(character, a_thrown_ball_bounces_off_and_a_heavy_crate_pushes) {
    constexpr std::uint64_t kBall = 0x3751;
    p::MaterialValues rubber;
    rubber.restitution = 0.5f;
    p::bind_material(kBall, rubber);
    const float dt = 1.0f / 60;
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    struct Way { float at = 0, most = 0, speed = 0; bool stood = true; };
    const auto meet = [&](p::Vec3 from, p::Vec3 size, p::ShapeKind shape, float mass, float speed, int motors, const jage::scene::SceneOrigin* origin = nullptr) {
        e::World w;
        if (origin != nullptr) *w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>()) = *origin;
        (void)solid(w, {0, -0.5f, 0}, {40, 1, 40});
        const e::Entity c = character(w, {0, 0.025f, 0});
        if (origin != nullptr && origin->space == jage::scene::WorldSpace::Flat) {
            w.add(c, e::type_id<jage::scene::WorldPosition>());
            w.get<jage::scene::WorldPosition>(c)->ecef = {origin->ecef.x, origin->ecef.y + 0.025, origin->ecef.z};
        }
        const e::Entity flying = solid(w, from, size);
        w.add(flying, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(flying)->mass = mass;
        w.get<p::RigidBody>(flying)->gravity_scale = 0;
        w.get<p::RigidBody>(flying)->linear_velocity = {0, 0, speed};
        w.get<p::Collider>(flying)->shape = shape;
        w.get<p::Collider>(flying)->material = {kBall};
        Way way;
        for (int i = 0; i < 60; ++i) {
            p::step(w, dt);
            for (int k = 0; k < motors; ++k) (void)p::motor_step(w, c, idle, dt);
            way.at = w.get_read<Transform>(c)->position.z;
            way.most = std::max(way.most, std::fabs(way.at));
            way.stood = way.stood && (i < 2 || w.get_read<p::CharacterMotor>(c)->grounded);
        }
        way.speed = p::body_state(w, flying).linear_velocity.z;
        std::printf("    %.1f kg at %.1f m/s, %d motor steps: he moved %.4f m, it goes on at %.2f m/s\n", static_cast<double>(mass), static_cast<double>(speed), motors, static_cast<double>(way.most),
                    static_cast<double>(way.speed));
        p::release(w);
        return way;
    };
    const Way ball = meet({0, 1.2f, -1.5f}, {0.3f, 0.3f, 0.3f}, p::ShapeKind::Sphere, 3.5f, 8, 1);
    JAGE_CHECK(ball.most > 0 && ball.most <= 0.02f && ball.stood && ball.speed < -3 && ball.speed > -4.5f);
    const Way replayed = meet({0, 1.2f, -1.5f}, {0.3f, 0.3f, 0.3f}, p::ShapeKind::Sphere, 3.5f, 8, 12);
    JAGE_CHECK(near(replayed.at, ball.at, 1e-3f) && near(replayed.speed, ball.speed, 0.1f));
    // in doubles 806 km from a flat world's origin, and on the equator, where the level frame lies on its side
    for (const jage::scene::WorldSpace space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        jage::scene::SceneOrigin origin;
        origin.space = space;
        origin.ecef = space == jage::scene::WorldSpace::Flat ? p::Vec3d{700000.3, 0, 400000.7} : p::Vec3d{6378137.0, 0, 0};
        const Way distant = meet({0, 1.2f, -1.5f}, {0.3f, 0.3f, 0.3f}, p::ShapeKind::Sphere, 3.5f, 8, 1, &origin);
        JAGE_CHECK(distant.stood && near(distant.at, ball.at, 1e-3f) && near(distant.speed, ball.speed, 0.1f));
    }
    const Way crate = meet({0, 0.75f, -1.5f}, {1, 1, 1}, p::ShapeKind::Box, 2000, 2, 1);
    JAGE_CHECK(crate.at > 1.1f && crate.speed > 1.8f);
    p::unbind_material(kBall);

    e::World w;
    const e::Entity deck = solid(w, {0, -0.25f, 0}, {6, 0.5f, 6});
    w.add(deck, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(deck)->mass = 40;
    w.get<p::RigidBody>(deck)->gravity_scale = 0;
    const e::Entity c = character(w, {1, 0.05f, 0});
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    const p::Vec3 on = w.get_read<Transform>(c)->position;
    w.get<p::RigidBody>(deck)->linear_velocity = {1.5f, 0.5f, 0};
    for (int i = 0; i < 60; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    const p::Vec3 at = w.get_read<Transform>(c)->position, under = w.get_read<Transform>(deck)->position;
    std::printf("    a 40 kg deck went %.3f m along and %.3f m up, its rider %.3f m and %.3f m\n", static_cast<double>(under.x), static_cast<double>(under.y + 0.25f), static_cast<double>(at.x - on.x),
                static_cast<double>(at.y - on.y));
    JAGE_CHECK(under.x > 1.4f && near(at.x - on.x, under.x, 0.005f) && near(at.y - on.y, under.y + 0.25f, 0.005f) && w.get_read<p::CharacterMotor>(c)->ground.id == deck.id());
    p::release(w);
}

// A character that leaves a carrier keeps its motion: a jump on a deck that moves level, up or down, with a wall of the deck 2 cm behind
// it, runs and lands on the deck as on one that stands, and reports the same landing.
JAGE_TEST(character, a_jump_on_a_moving_deck_goes_as_on_one_that_stands) {
    struct Flight { std::vector<p::Vec3> on_deck; float land_speed = 0; std::uint32_t landings = 0, in_air = 0; bool clean = false; };
    const float dt = 1.0f / 60;
    const auto fly = [&](p::Vec3 v) {
        e::World w;
        p::link_physics_components();
        const e::Entity deck = w.create<Transform, p::RigidBody>();
        w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
        JAGE_CHECK(e::set_parent(w, solid(w, {0, -0.25f, 0}, {12, 0.5f, 12}), deck));
        JAGE_CHECK(e::set_parent(w, solid(w, {-0.4f, 1.5f, 0}, {0.2f, 3, 12}), deck));
        p::sync(w);
        const e::Entity c = character(w, {0, 0.026f, -4});
        p::MotorInput in;
        in.y = 1;
        in.gait = p::Gait::Idle;
        Flight f;
        p::Vec3 from{};
        for (int i = 0; i < 150; ++i) {
            Transform& tr = *w.get<Transform>(deck);
            tr.position = {tr.position.x + v.x * dt, tr.position.y + v.y * dt, tr.position.z + v.z * dt};
            p::step(w, dt);
            in.jump = i == 30;
            if (i == 30) in.gait = p::Gait::Walk;
            (void)p::motor_step(w, c, in, dt);
            const p::Vec3 at = w.get_read<Transform>(c)->position, d = w.get_read<Transform>(deck)->position;
            const p::Vec3 on{at.x - d.x, at.y - d.y, at.z - d.z};
            if (i == 29) from = on;
            if (i >= 30) f.on_deck.push_back({on.x - from.x, on.y - from.y, on.z - from.z});
            if (i >= 30 && !w.get_read<p::CharacterMotor>(c)->grounded) ++f.in_air;
        }
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        f.land_speed = m.land_speed;
        f.landings = m.landings;
        f.clean = m.grounded && m.ground.id == deck.id() && m.carrier.id == 0 && std::fabs(m.carried_velocity.x) + std::fabs(m.carried_velocity.y) + std::fabs(m.carried_velocity.z) == 0;
        p::release(w);
        return f;
    };
    const Flight still = fly({});
    JAGE_CHECK(still.in_air > 40 && still.clean && still.on_deck.back().z > 3);
    for (const p::Vec3 v : {p::Vec3{5, 0, 0}, p::Vec3{0, 5, 0}, p::Vec3{0, -5, 0}, p::Vec3{8, -2, 3}}) {
        const Flight f = fly(v);
        float off = 0;
        for (std::size_t i = 0; i < f.on_deck.size(); ++i) {
            const p::Vec3 a = f.on_deck[i], b = still.on_deck[i];
            off = std::max(off, std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)));
        }
        std::printf("a deck at %.0f %.0f %.0f m/s: at most %.6f m off the jump on a standing one, %u steps in the air (%u), landing at %.4f m/s (%.4f)\n", static_cast<double>(v.x), static_cast<double>(v.y),
                    static_cast<double>(v.z), static_cast<double>(off), f.in_air, still.in_air, static_cast<double>(f.land_speed), static_cast<double>(still.land_speed));
        JAGE_CHECK(off < 0.005f && f.in_air == still.in_air && f.landings == still.landings && near(f.land_speed, still.land_speed, 0.02f) && f.clean);
    }
}

// Off a lift that rises faster than its own fall limit a character still falls at that limit in the world; off a carrier put elsewhere it keeps nothing.
JAGE_TEST(character, a_fall_off_a_fast_lift_reaches_the_fall_limit_in_the_world) {
    const float dt = 1.0f / 60;
    struct Case { float rise, aside; };
    for (const Case k : {Case{35, 0}, Case{0, 5}}) {
        e::World w;
        const e::Entity lift = solid(w, {0, -0.25f, 0}, {6, 0.5f, 6});
        w.add(lift, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
        p::sync(w);
        const e::Entity c = character(w, {0, 0.026f, 0});
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        p::MotorInput in;
        in.gait = p::Gait::Idle;
        const auto tick = [&](p::Vec3 by) {
            if (Transform* tr = w.alive(lift) ? w.get<Transform>(lift) : nullptr) tr->position = {tr->position.x + by.x, tr->position.y + by.y, tr->position.z + by.z};
            p::step(w, dt);
            (void)p::motor_step(w, c, in, dt);
        };
        for (int i = 0; i < 30; ++i) tick({0, k.rise * dt, 0});
        JAGE_CHECK(m.grounded && m.ground.id == lift.id());
        in.jump = true;
        tick({k.aside, k.rise * dt, 0});
        in.jump = false;
        const float kept = m.carried_velocity.y, sideways = m.carried_velocity.x;
        w.destroy(lift);
        float fastest = 0, speed = 0;
        for (int i = 0; i < 600; ++i) {
            const float y = w.get_read<Transform>(c)->position.y;
            tick({});
            speed = (w.get_read<Transform>(c)->position.y - y) / dt;
            fastest = std::min(fastest, speed);
        }
        std::printf("off a lift at %.0f m/s: keeps %.3f m/s up and %.3f aside, falls at %.3f m/s after 10 s, at most %.3f\n", static_cast<double>(k.rise), static_cast<double>(kept),
                    static_cast<double>(sideways), static_cast<double>(-speed), static_cast<double>(-fastest));
        JAGE_CHECK(near(kept, k.rise, 0.05f) && sideways == 0);
        JAGE_CHECK(near(speed, -m.max_fall_speed, 0.05f) && fastest > -m.max_fall_speed - 0.05f);
        p::release(w);
    }
}

// Speeding up, braking and turning round each run at their own rate, zero at the acceleration; the facing follows the movement or the wish.
JAGE_TEST(queries, a_motor_brakes_and_turns_round_at_rates_of_its_own_and_faces_what_is_asked) {
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {200, 1, 200});
    p::sync(w);
    const float dt = 1.0f / 60;
    struct Case { float braking, reversal, stop, turn; };
    // seconds from 4 m/s to a stand, and to a stand on the way back
    for (const Case& k : {Case{0, 0, 4.0f / 9, 4.0f / 9}, Case{20, 0, 0.2f, 4.0f / 9}, Case{0, 13, 4.0f / 9, 4.0f / 13}, Case{20, 13, 0.2f, 4.0f / 13}})
        for (const bool back : {false, true}) {
            const e::Entity c = character(w, {0, 0.1f, 0});
            settle(w, c, dt);
            const auto motor = [&]() -> p::CharacterMotor& { return *w.get<p::CharacterMotor>(c); };
            motor().acceleration = 9, motor().braking = k.braking, motor().reversal = k.reversal;
            p::MotorInput in;
            in.y = 1;
            for (int i = 0; i < 60; ++i) (void)p::motor_step(w, c, in, dt);
            in.y = back ? -1.0f : 0.0f;
            float seconds = 0, faster = 0;
            for (; motor().planar_velocity.z > 0 && seconds < 2; seconds += dt) (void)p::motor_step(w, c, in, dt);
            const float before = motor().planar_velocity.z;
            (void)p::motor_step(w, c, in, dt);
            faster = before - motor().planar_velocity.z;
            JAGE_CHECK(near(seconds, back ? k.turn : k.stop, 1.01f * dt) && near(faster, back ? 9 * dt : 0, 1e-4f));
            w.destroy(c);
        }
    for (const float turn_speed : {540.0f, 1e6f})
        for (const p::MotorFacing facing : {p::MotorFacing::Velocity, p::MotorFacing::Wish}) {
            const e::Entity c = character(w, {0, 0.1f, 0});
            settle(w, c, dt);
            const auto motor = [&]() -> p::CharacterMotor& { return *w.get<p::CharacterMotor>(c); };
            motor().facing = facing, motor().turn_speed = turn_speed;
            p::MotorInput in;
            in.y = 1;
            for (int i = 0; i < 60; ++i) (void)p::motor_step(w, c, in, dt);
            in.y = -1;
            const bool asked = facing == p::MotorFacing::Wish;
            const float step = asked ? std::min(90.0f, turn_speed * dt) : 0;
            (void)p::motor_step(w, c, in, dt);
            JAGE_CHECK(near(std::fabs(motor().yaw), step, 1e-3f));
            int ticks = 1;
            for (; std::fabs(motor().yaw) < 179.9f && ticks < 120; ++ticks) (void)p::motor_step(w, c, in, dt);
            JAGE_CHECK(asked ? ticks == (turn_speed > 540 ? 2 : 20) : ticks > 15);
            // without a wish it keeps the facing it has
            in.y = 0;
            for (int i = 0; i < 60; ++i) (void)p::motor_step(w, c, in, dt);
            JAGE_CHECK(std::fabs(motor().yaw) > 179.9f);
            w.destroy(c);
        }
    // more than a quarter turn goes round the asked side, less goes the shorter way
    for (const float side : {1.0f, -1.0f})
        for (const float to : {180.0f, 175.0f, -175.0f, 100.0f, -80.0f}) {
            p::CharacterMotor motor;
            motor.facing = p::MotorFacing::Wish;
            const p::Vec3 wish{4 * std::sin(to * 0.01745329252f), 0, 4 * std::cos(to * 0.01745329252f)};
            float yaw = 0, gone = 0;
            for (int i = 0; i < 60; ++i) {
                const float next = p::motor_turn(motor, yaw, {}, wish, dt, side);
                gone += std::remainder(next - yaw, 360.0f), yaw = next;
            }
            JAGE_CHECK(near(gone, std::fabs(to) < 90 || to * side > 0 ? to : to == 180 ? -180.0f : to + 360 * side, 0.01f));
        }
}

// Beside the carrier the motion runs out at the motor's acceleration, walked off or jumped off, without turning the character; a wall stops it.
JAGE_TEST(character, a_character_off_a_moving_deck_slides_out_on_still_ground) {
    const float dt = 1.0f / 60, speed = 5;
    for (const bool jumps : {false, true})
        for (const bool wall : {false, true}) {
            e::World w;
            const e::Entity deck = solid(w, {0, -0.25f, 0}, {12, 0.5f, 6});
            w.add(deck, e::type_id<p::RigidBody>());
            w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
            (void)solid(w, {0, -0.25f, 13}, {100, 0.5f, 20});
            p::sync(w);
            const e::Entity c = character(w, {0, 0.026f, 0});
            p::MotorInput in;
            in.y = 1;
            in.gait = p::Gait::Idle;
            const p::CharacterMotor defaults;
            float landed_x = 0, wall_x = 0, fastest = 0;
            int landed = -1;
            for (int i = 0; i < 240; ++i) {
                const p::Vec3 before = w.get_read<Transform>(c)->position;
                if (i == 20) in.gait = p::Gait::Run;
                if (landed >= 0) in.gait = p::Gait::Idle;
                // before it leaves, a wall is put ahead of it on the still ground
                if (wall && wall_x == 0 && before.z > 2.4f) {
                    wall_x = before.x + 1.2f;
                    (void)solid(w, {wall_x + 0.5f, 1.5f, 13}, {1, 3, 20});
                }
                in.jump = jumps && before.z > 2.5f && landed < 0 && w.get_read<p::CharacterMotor>(c)->grounded && w.get_read<p::CharacterMotor>(c)->ground.id == deck.id();
                w.get<Transform>(deck)->position.x += speed * dt;
                p::step(w, dt);
                (void)p::motor_step(w, c, in, dt);
                const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
                if (landed < 0 && m.grounded && m.ground.id != deck.id()) {
                    landed = i;
                    landed_x = w.get_read<Transform>(c)->position.x;
                }
                if (landed >= 0) fastest = std::max(fastest, std::fabs(m.yaw));
            }
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            const p::Vec3 end = w.get_read<Transform>(c)->position;
            const float slid = end.x - landed_x, expected = speed * speed / (2 * defaults.acceleration);
            std::printf("%s off a deck at 5 m/s%s: %.3f m on after the landing (%.3f of v^2 / 2a), %.3f m before the wall, turned %.2f degrees\n", jumps ? "jumped" : "walked", wall ? " with a wall ahead" : "",
                        static_cast<double>(slid), static_cast<double>(expected), static_cast<double>(wall_x - end.x), static_cast<double>(fastest));
            JAGE_CHECK(landed > 0 && end.z > 3 && m.grounded && fastest < 0.01f && near(end.y, defaults.skin, 5e-3f));
            JAGE_CHECK(m.carrier.id == 0 && m.carried_velocity.x == 0 && m.carried_velocity.y == 0 && m.carried_velocity.z == 0 && m.velocity.x == 0);
            JAGE_CHECK(wall ? near(wall_x - end.x, defaults.radius + defaults.skin, 0.01f) : slid > expected * 0.85f && slid < expected * 1.15f);
            p::release(w);
        }
}

// A Transform the game writes stands: on a floor at rest and on a deck at 6 m/s, with the motor off meanwhile or on.
JAGE_TEST(character, a_character_put_elsewhere_stays_there) {
    for (const p::cases::World where : p::cases::kWorlds) for (const float speed : {0.0f, 6.0f}) for (const bool off : {false, true}) {
        e::World w;
        p::cases::put_origin(w, where);
        const e::Entity deck = solid(w, {0, -0.25f, 0}, {60, 0.5f, 60});
        w.add(deck, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
        p::sync(w);
        const float dt = 1.0f / 30;
        const e::Entity c = character(w, {0, 0.05f, 0});
        p::cases::put_character(w, where, c, {});
        p::MotorInput idle;
        idle.gait = p::Gait::Idle;
        const auto run = [&](int n) {
            for (int i = 0; i < n; ++i) {
                w.get<Transform>(deck)->position.x += speed * dt;
                p::step(w, dt);
                (void)p::motor_step(w, c, idle, dt);
            }
        };
        run(10);
        const float away = speed > 0 ? 9.0f : 1.7f;
        if (off) w.set_component_enabled(c, e::type_id<p::CharacterMotor>(), false);
        const float from = w.get_read<Transform>(c)->position.z;
        p::cases::put_character(w, where, c, {0, 0, away});
        if (off) w.set_component_enabled(c, e::type_id<p::CharacterMotor>(), true);
        run(1);
        const float x = w.get_read<Transform>(c)->position.x;
        run(30);
        const Transform& at = *w.get_read<Transform>(c);
        std::printf("    %s, deck %.0f m/s, motor %s: put %.1f m aside, stands %.3f m aside, carried %.3f m in the next second\n", p::cases::name_of(where), static_cast<double>(speed), off ? "off" : "on", static_cast<double>(away),
                    static_cast<double>(at.position.z - from), static_cast<double>(at.position.x - x));
        JAGE_CHECK(near(at.position.z - from, away, 0.001f) && near(at.position.x - x, speed, 0.01f) && w.get_read<p::CharacterMotor>(c)->ground.id == deck.id());
        p::release(w);
    }
}

// Ground the game puts elsewhere takes its rider along, a dynamic body and a static collider, also where the step before is restored.
JAGE_TEST(character, ground_put_elsewhere_takes_its_rider_along) {
    for (const bool dynamic : {true, false}) for (const bool restored : {false, true}) {
        e::World w;
        const e::Entity deck = solid(w, {0, -0.25f, 0}, {8, 0.5f, 8});
        if (dynamic) {
            w.add(deck, e::type_id<p::RigidBody>());
            w.get<p::RigidBody>(deck)->motion = p::MotionType::Dynamic;
            w.get<p::RigidBody>(deck)->mass = 5000;
            w.get<p::RigidBody>(deck)->gravity_scale = 0;
        }
        p::sync(w);
        const float dt = 1.0f / 30;
        const e::Entity c = character(w, {1, 0.05f, 0});
        p::MotorInput idle;
        idle.gait = p::Gait::Idle;
        for (int i = 0; i < 10; ++i) {
            p::step(w, dt);
            (void)p::motor_step(w, c, idle, dt);
        }
        w.get<Transform>(deck)->position.x += 10;
        p::step(w, dt);
        if (restored) {
            std::vector<std::uint8_t> saved;
            std::string error;
            JAGE_CHECK(e::capture(w, saved, error));
            p::step(w, dt);
            const auto snapshot = e::Snapshot::open(std::move(saved), error);
            JAGE_CHECK(snapshot != nullptr && e::restore(w, *snapshot, error));
        }
        for (int i = 0; i < 10; ++i) {
            (void)p::motor_step(w, c, idle, dt);
            p::step(w, dt);
        }
        const Transform& at = *w.get_read<Transform>(c);
        std::printf("    a %s deck put 10 m aside%s: its rider stands at %.3f m\n", dynamic ? "dynamic" : "static", restored ? ", restored" : "", static_cast<double>(at.position.x));
        JAGE_CHECK(near(at.position.x, 11, 0.01f) && w.get_read<p::CharacterMotor>(c)->grounded);
        p::release(w);
    }
}

// A lift without a kinematic body, its Transform written in every step, carries its rider; put aside by the game, also in a step that is restored, he stays there.
JAGE_TEST(character, a_character_put_off_a_lift_the_game_moves_stays_there) {
    for (const bool restored : {false, true}) {
        e::World w;
        const e::Entity lift = solid(w, {0, -0.25f, 0}, {60, 0.5f, 60});
        p::sync(w);
        const float dt = 1.0f / 30;
        const e::Entity c = character(w, {0, 0.05f, 0});
        p::MotorInput idle;
        idle.gait = p::Gait::Idle;
        const auto run = [&](int n) {
            for (int i = 0; i < n; ++i) {
                w.get<Transform>(lift)->position.y += 0.02f;
                p::step(w, dt);
                if (restored && i == 0) {
                    std::vector<std::uint8_t> saved;
                    std::string error;
                    JAGE_CHECK(e::capture(w, saved, error));
                    p::step(w, dt);
                    const auto snapshot = e::Snapshot::open(std::move(saved), error);
                    JAGE_CHECK(snapshot != nullptr && e::restore(w, *snapshot, error));
                }
                (void)p::motor_step(w, c, idle, dt);
            }
        };
        run(20);
        const auto over = [&] { return w.get_read<Transform>(c)->position.y - w.get_read<Transform>(lift)->position.y - 0.25f; };
        const float ridden = over();
        w.get<Transform>(c)->position.z += 5;
        run(20);
        const Transform& at = *w.get_read<Transform>(c);
        std::printf("    a lift the game moves%s: its rider stands %.3f m over it, put 5 m aside at %.3f m, %.3f m over it\n", restored ? ", restored" : "", static_cast<double>(ridden), static_cast<double>(at.position.z), static_cast<double>(over()));
        JAGE_CHECK(ridden < 0.05f && near(at.position.z, 5, 0.01f) && over() < 0.05f && w.get_read<p::CharacterMotor>(c)->grounded);
        p::release(w);
    }
}

// Acceptance (manual 35, "Characters"): an idle character on a deck rolling 13 degrees and heaving 2 m every 3 s, rising faster than the
// motor's skin a step while it leans one way, keeps its place for 20 s: the carry passes through the deck, not pushed out down its slope.
JAGE_TEST(character, a_rolling_deck_keeps_the_idle_character_in_place) {
    e::World w;
    const e::Entity deck = solid(w, {0, -0.25f, 0}, {3, 0.5f, 6});
    w.add(deck, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = character(w, {0, 0.05f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    float drift = 0, low = 1e9f, high = -1e9f;
    bool carried = true;
    for (int i = 1; i <= 1200; ++i) {
        const float wt = 2 * 3.14159265f * static_cast<float>(i) * dt / 3.0f, half = 13.0f * std::sin(wt) * 3.14159265f / 360.0f;
        Transform& tr = *w.get<Transform>(deck);
        tr.position = {0, -0.25f + 1.0f - std::cos(wt), 0};
        tr.rotation = {0, 0, std::sin(half), std::cos(half)};
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        // the character in the deck's space: rotated back by the deck's roll about z
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const float dx = at.x - tr.position.x, dy = at.y - tr.position.y, ca = std::cos(2 * half), sa = std::sin(2 * half);
        const float lx = ca * dx + sa * dy, ly = -sa * dx + ca * dy;
        drift = std::max(drift, std::sqrt(lx * lx + at.z * at.z));
        low = std::min(low, ly);
        high = std::max(high, ly);
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        carried = carried && m.grounded && m.ground.id == deck.id();
    }
    std::printf("rolling deck: the character at most %.4f m from its place, %.4f to %.4f m over the deck's centre, carried %d\n", static_cast<double>(drift),
                static_cast<double>(low), static_cast<double>(high), carried ? 1 : 0);
    JAGE_CHECK(carried && drift < 0.005f && high - low < 0.02f);
    p::release(w);
}

// Acceptance (manual 35, "Characters"): a wall of the carrier, which the carry passes through, leaning over an idle character 15 cm
// from it: a 10 cm and a 1 cm box push it out and inboard, a one-sided mesh sheet takes the capsule's top and keeps its feet.
JAGE_TEST(character, a_wall_of_the_rolling_carrier) {
    const float height = p::CharacterMotor{}.height, radius = p::CharacterMotor{}.radius, skin = p::CharacterMotor{}.skin;
    const float dt = 1.0f / 60, wall_x = 1.0f, start_x = wall_x - radius - 0.15f;
    for (int kind = 0; kind < 3; ++kind) {
        e::World w;
        p::link_physics_components();
        const e::Entity boat = w.create<Transform, p::RigidBody>();
        w.get<p::RigidBody>(boat)->motion = p::MotionType::Kinematic;
        JAGE_CHECK(e::set_parent(w, solid(w, {0, -0.25f, 0}, {3, 0.5f, 6}), boat));
        const float thick = kind == 0 ? 0.1f : kind == 1 ? 0.01f : 0.0f;
        const e::Entity wall = solid(w, {wall_x + thick / 2, 1.25f, 0}, {std::max(thick, 0.01f), 2.5f, 6});
        if (kind == 2) {
            w.get<Transform>(wall)->position = {0, 0, 0};
            w.get<p::Collider>(wall)->shape = p::ShapeKind::Mesh;
            w.get<p::Collider>(wall)->size = {1, 1, 1};
            p::ShapeData sheet;
            sheet.points = {{wall_x, 0, -3}, {wall_x, 2.5f, -3}, {wall_x, 0, 3}, {wall_x, 2.5f, 3}};
            sheet.indices = {0, 3, 1, 0, 2, 3};
            p::set_shape_data(w, wall, sheet);
        }
        JAGE_CHECK(e::set_parent(w, wall, boat));
        p::sync(w);
        p::Hit facing;
        JAGE_CHECK(p::raycast(w, {0, 1, 0}, {1, 0, 0}, 5, facing) && near(facing.distance, wall_x, 1e-3f));
        if (kind == 2) {
            // a capsule's sweep meets the sheet from its front and passes it from behind
            p::QueryShape body;
            body.kind = p::QueryShapeKind::Capsule;
            body.size = {2 * radius, height, 2 * radius};
            p::Hit swept;
            JAGE_CHECK(p::sweep(w, body, {0, 1.2f, 0}, {1, 0, 0}, 1.9f, swept) && swept.entity == wall && near(swept.distance, wall_x - radius, 1e-3f));
            JAGE_CHECK(!p::sweep(w, body, {2, 1.2f, 0}, {-1, 0, 0}, 1.9f, swept));
        }
        const e::Entity c = character(w, {start_x, 0.05f, 0});
        p::MotorInput idle;
        idle.gait = p::Gait::Idle;
        for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
        float deepest = 0, nearest = -1e9f, end_x = 0;
        bool carried = true;
        for (int i = 1; i <= 1200; ++i) {
            const float wt = 2 * 3.14159265f * static_cast<float>(i) * dt / 3.0f, half = 13.0f * std::sin(wt) * 3.14159265f / 360.0f;
            Transform& tr = *w.get<Transform>(boat);
            tr.position = {0, 1.0f - std::cos(wt), 0};
            tr.rotation = {0, 0, std::sin(half), std::cos(half)};
            p::step(w, dt);
            (void)p::motor_step(w, c, idle, dt);
            // in the deck's space the upright capsule leans by the roll: its farthest point toward the wall
            const p::Vec3 at = w.get_read<Transform>(c)->position;
            const float dx = at.x - tr.position.x, dy = at.y - tr.position.y, ca = std::cos(2 * half), sa = std::sin(2 * half);
            const float lx = ca * dx + sa * dy, lean = sa * (sa > 0 ? height - radius : radius);
            deepest = std::max(deepest, lx + lean + radius - wall_x);
            nearest = std::max(nearest, lx);
            end_x = lx;
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            carried = carried && m.grounded && m.ground.id == boat.id();
        }
        std::printf("%s: the capsule at most %.4f m into the wall's face, its foot from %.4f to at most %.4f, at the end %.4f m, carried %d\n",
                    kind == 0 ? "a 10 cm wall" : kind == 1 ? "a 1 cm wall" : "a mesh sheet", static_cast<double>(deepest),
                    static_cast<double>(start_x), static_cast<double>(nearest), static_cast<double>(end_x), carried ? 1 : 0);
        JAGE_CHECK(carried);
        if (kind < 2) {
            // pushed out of the box every step: nudged inboard to where the capsule clears it at the full roll, less the skin
            const float clear = wall_x - radius - (height - radius) * std::sin(13.0f * 3.14159265f / 180.0f) - skin;
            JAGE_CHECK(deepest < 0.005f && near(end_x, clear, 0.02f));
        } else {
            JAGE_CHECK(nearest < start_x + 0.005f && near(end_x, start_x, 0.005f) && deepest < 0.22f);
        }
        p::release(w);
    }
}

// Acceptance (manual 35, "Characters"): a capsule starting inside a low overhang above it is pushed out: down in the open, aside under
// an overhang's edge while standing on a floor, and not left inside.
JAGE_TEST(character, a_capsule_inside_a_low_overhang_is_pushed_out) {
    e::World w;
    (void)solid(w, {0, 2, 0}, {4, 0.4f, 4});
    p::sync(w);
    p::MoveSettings ms;
    p::QueryShape body;
    body.kind = p::QueryShapeKind::Capsule;
    body.size = {2 * ms.radius, ms.height, 2 * ms.radius};
    // in the open: the capsule's top 0.2 m into the slab's underside
    const p::MoveResult open = p::move(w, {0, 0.2f, 0}, {0, 0, 0}, ms);
    const std::size_t open_inside = p::overlap(w, body, {open.position.x, open.position.y + ms.height / 2, open.position.z}).size();
    std::printf("open: pushed to %.4f, %.4f, %.4f, inside %zu\n", static_cast<double>(open.position.x), static_cast<double>(open.position.y),
                static_cast<double>(open.position.z), open_inside);
    JAGE_CHECK(open_inside == 0 && open.position.y < -0.005f && open.position.y > -0.05f);
    // standing on a floor under a slab's edge 1.5 m up, 0.2 m in from the capsule's axis: the motor steps it aside
    (void)solid(w, {20, -0.5f, 0}, {10, 1, 10});
    (void)solid(w, {22.2f, 1.75f, 0}, {4, 0.5f, 4});
    p::sync(w);
    const e::Entity c = character(w, {20, 0, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 30; ++i) (void)p::motor_step(w, c, idle, 1.0f / 60);
    const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
    p::QueryShape motor_body = body;
    motor_body.size = {2 * m.radius, m.height, 2 * m.radius};
    const p::Vec3 at = w.get_read<Transform>(c)->position;
    const std::size_t edge_inside = p::overlap(w, motor_body, {at.x, at.y + m.height / 2, at.z}).size();
    std::printf("under the edge: stepped to %.4f, %.4f, %.4f, grounded %d, inside %zu\n", static_cast<double>(at.x), static_cast<double>(at.y),
                static_cast<double>(at.z), m.grounded ? 1 : 0, edge_inside);
    JAGE_CHECK(edge_inside == 0 && at.x < 20.0f && m.grounded && near(at.y, m.skin, 0.03f));
    p::release(w);
}

// Acceptance (manual 35, "Characters"): triggers push nothing: a character inside a trigger box, under a trigger overhang and in a
// trigger collider of its carrier stays where it stands; the same boxes solid push the first and the third out and pinch the second.
JAGE_TEST(character, triggers_push_no_character_out) {
    e::World w;
    const e::Entity floor = solid(w, {0, -0.5f, 0}, {40, 1, 10});
    const e::Entity around = solid(w, {0, 1, 0}, {2, 2.5f, 2});
    const e::Entity above = solid(w, {5, 1.8f, 0}, {2, 0.5f, 2});
    const e::Entity boat = w.create<Transform, p::RigidBody>();
    w.get<Transform>(boat)->position = {10, 0, 0};
    w.get<p::RigidBody>(boat)->motion = p::MotionType::Kinematic;
    JAGE_CHECK(e::set_parent(w, solid(w, {0, 0.25f, 0}, {3, 0.5f, 3}), boat));
    const e::Entity seat = solid(w, {0, 1.5f, 0}, {1, 2, 1});
    JAGE_CHECK(e::set_parent(w, seat, boat));
    const float dt = 1.0f / 60;
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    const p::Vec3 from[3] = {{0, 0, 0}, {5, 0, 0}, {10, 0.5f, 0}};
    const e::Entity ground[3] = {floor, floor, boat}, boxes[3] = {around, above, seat};
    p::QueryShape body;
    body.kind = p::QueryShapeKind::Capsule;
    const p::CharacterMotor motor;
    body.size = {2 * motor.radius, motor.height, 2 * motor.radius};
    p::QueryFilter all;
    all.triggers = true;
    for (const bool trigger : {true, false}) {
        for (const e::Entity box : boxes) w.get<p::Collider>(box)->trigger = trigger;
        p::sync(w);
        for (int k = 0; k < 3; ++k) {
            const auto in = p::overlap(w, body, {from[k].x, from[k].y + body.size.y / 2, 0}, all);
            JAGE_CHECK(std::ranges::any_of(in, [&](const p::Hit& h) { return h.entity == boxes[k]; }));
            const e::Entity c = character(w, from[k]);
            for (int i = 0; i < 60; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
            const p::Vec3 at = w.get_read<Transform>(c)->position;
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            std::printf("%s case %d: at %.4f, %.4f, %.4f, grounded %d, pinched %d\n", trigger ? "trigger" : "solid", k, static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z),
                        m.grounded ? 1 : 0, m.pinched ? 1 : 0);
            if (trigger) JAGE_CHECK(near(at.x, from[k].x, 1e-4f) && near(at.z, 0, 1e-4f) && near(at.y, from[k].y + m.skin, 0.01f) && m.grounded && m.ground.id == ground[k].id() && !m.pinched);
            else JAGE_CHECK(k == 1 ? m.pinched : std::hypot(at.x - from[k].x, at.y - from[k].y, at.z) > 0.1f);
            w.destroy(c);
        }
    }
    p::release(w);
}

// Bug: a character placed in exact contact with a floor stood still where Jolt reported the contact's depth as 0; it leaves by the skin and walks.
JAGE_TEST(character, a_motor_placed_in_exact_contact_walks_on_its_next_step) {
    jage::csg::link_csg_components();
    e::World w;
    // a combine of an Exact collider with one Box brush, its top at y 1.05
    const e::Entity combine = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
    w.get<Transform>(combine)->position = {93.7f, 0.3f, -11.3f};
    w.get<jage::csg::CsgCombine>(combine)->collider = jage::csg::CsgCollider::Exact;
    w.get<p::Collider>(combine)->shape = p::ShapeKind::Csg;
    const e::Entity brush = w.create<Transform, jage::csg::CsgBrush>();
    w.get<Transform>(brush)->position = {0, 0.225f, 0};
    w.get<jage::csg::CsgBrush>(brush)->size = {12, 1.05f, 12};
    JAGE_CHECK(e::set_parent(w, brush, combine));
    const e::Entity mesh = solid(w, {20, 0, 0}, {1, 1, 1});
    w.get<p::Collider>(mesh)->shape = p::ShapeKind::Mesh;
    p::ShapeData md;
    md.points = {{-6, 1, -6}, {6, 1, -6}, {-6, 1, 6}, {6, 1, 6}};
    md.indices = {0, 2, 1, 1, 2, 3};
    p::set_shape_data(w, mesh, md);
    (void)solid(w, {60, -0.5f, 0}, {12, 1, 12});
    (void)solid(w, {61, 1, 0}, {1, 2, 12});
    jage::csg::update_combines(w, true);
    p::sync(w);
    const p::CharacterMotor defaults;
    p::MoveSettings ms;
    ms.radius = defaults.radius;
    ms.height = defaults.height;
    ms.skin = defaults.skin;
    int zero = 0;
    // walks 30 steps along +z; `surface` is the floor's height, or the wall's face along x
    auto walks = [&](const char* name, p::Vec3 at, bool wall, float surface) {
        float depth = -1;
        p::Vec3 normal{};
        const bool inside = p::detail::start_contact(w, at, ms, depth, normal);
        if (inside && depth == 0) ++zero;
        const e::Entity c = character(w, at);
        p::MotorInput in;
        in.y = 1;
        (void)p::motor_step(w, c, in, 1.0f / 30);
        const p::Vec3 one = w.get_read<Transform>(c)->position;
        for (int i = 1; i < 30; ++i) (void)p::motor_step(w, c, in, 1.0f / 30);
        const float walked = w.get_read<Transform>(c)->position.z - at.z;
        w.destroy(c);
        const float gap = wall ? surface - (one.x + defaults.radius) : one.y - surface;
        const bool ok = one.z - at.z > 1e-3f && walked > 3 && (!inside || near(gap, defaults.skin, 1e-3f));
        if (!ok || (inside && depth == 0 && zero == 1))
            std::printf("    %s at x %.4f: inside %d, depth %.9g; after one step %.4f m on, %.5f m from the surface; after 30 %.3f m\n", name, static_cast<double>(at.x), inside ? 1 : 0, static_cast<double>(depth),
                        static_cast<double>(one.z - at.z), static_cast<double>(gap), static_cast<double>(walked));
        return ok;
    };
    // the last bits of a place decide between depth 0 and about 1e-7 m: 64 places along the deck, some of each
    int walked = 0;
    for (int i = 0; i < 64; ++i)
        if (walks("a CSG top", {93.7f + static_cast<float>(i - 32) * 0.07f, 1.05f, -15.5f}, false, 1.05f)) ++walked;
    std::printf("    %d of 64 places on the CSG top walk, %d start at depth 0\n", walked, zero);
    JAGE_CHECK(walked == 64 && zero > 0);
    JAGE_CHECK(walks("a mesh top", {20, 1, -4}, false, 1));
    JAGE_CHECK(walks("a wall beside it", {60.5f - defaults.radius, defaults.skin, -4}, true, 60.5f));
    jage::csg::release_combines(w);
    p::release(w);
}

JAGE_TEST(character, a_motor_walks_from_exact_contact_far_from_the_origin) {
    struct Walk {
        std::array<float, 30> distance{};
        std::array<std::uint64_t, 30> state{};
        float first_gap = 0;
    };
    for (bool along_x : {false, true}) {
        const auto along = [along_x](p::Vec3 v) { return along_x ? v.x : v.z; };
        for (float slope : {0.0f, 5.0f}) {
            const auto q = about_x(-slope);
            const p::Quat rotation = along_x ? p::Quat{0, 0, -q.x, q.w} : q;
            const float cosine = 1 - 2 * q.x * q.x;
            const float tangent = -2 * q.x * q.w / cosine;
            const auto walk = [&](p::Vec3 at, float height, bool server) {
                e::World w;
                // The flat box is offset so the capsule can touch at zero depth.
                const p::Vec3 middle = slope == 0 ? p::Vec3{at.x + 23, -0.5f, at.z + 1}
                                                  : p::Vec3{at.x + (along_x ? 0 : 24), -0.5f / cosine, at.z + (along_x ? 24 : 0)};
                const auto floor = solid(w, middle, {180, 1, 138}, rotation);
                const auto c = character(w, at);
                p::sync(w);
                auto& m = *w.get<p::CharacterMotor>(c);
                m.radius = 0.3f;
                m.height = height;
                m.skin = 0.03f;
                m.max_slope = 45;
                m.acceleration = 24;
                p::MotorInput in;
                in.gait = p::Gait::Walk;
                if (along_x) in.x = 1;
                else in.y = 1;
                Walk result;
                float previous = 0;
                bool walking = true;
                for (std::size_t i = 0; i < result.distance.size(); ++i) {
                    m.statics_only = server;
                    JAGE_CHECK(p::motor_step(w, c, in, 1.0f / 60));
                    m.statics_only = false;  // compare all fields with the same filter setting
                    result.state[i] = e::world_hash(w);
                    const auto pos = w.get_read<Transform>(c)->position;
                    const float distance = along(pos) - along(at);
                    walking = walking && m.grounded && m.ground.id == floor.id() && !m.pinched && along(m.velocity) > 0 && distance > previous;
                    if (i == 0) {
                        result.first_gap = pos.y - distance * tangent - m.radius * (1 / cosine - 1);
                        JAGE_CHECK(near(result.first_gap, m.skin, 2e-4f));
                    }
                    result.distance[i] = distance;
                    previous = distance;
                }
                JAGE_CHECK(walking && previous > 0.9f);
                p::release(w);
                return result;
            };
            const auto compare = [&](p::Vec3 at, const Walk* origin, float height = 1.8f) {
                const Walk client = walk(at, height, false), server = walk(at, height, true);
                float error = 0;
                for (std::size_t i = 0; origin && i < client.distance.size(); ++i) {
                    error = std::max(error, std::fabs(client.distance[i] - origin->distance[i]));
                    // Half a float spacing at 8 km per step, plus one cast's tolerance.
                    JAGE_CHECK(error <= 0.00025f * static_cast<float>(i + 1) + 0.0001f);
                }
                std::printf("start (%.0f, %.6f, %.0f), +%c, %.0f degrees, height %.2f m: first gap %.6f m, step 1 %.6f m, step 30 %.6f m, max difference %.6f m, same bits %d\n",
                            static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z), along_x ? 'x' : 'z', static_cast<double>(slope),
                            static_cast<double>(height), static_cast<double>(client.first_gap), static_cast<double>(client.distance.front()),
                            static_cast<double>(client.distance.back()), static_cast<double>(error), client.state == server.state ? 1 : 0);
                JAGE_CHECK(client.state == server.state);
                return client;
            };
            // On a slope test both the foot on the face and the rounded cap just tangent to it.
            for (const float y : {0.0f, 0.3f * (1 / cosine - 1)}) {
                const Walk origin = compare({0, y, 0}, nullptr);
                for (float d : {2000.0f, 8000.0f}) compare(along_x ? p::Vec3{-d, y, 0} : p::Vec3{0, y, d}, &origin);
                if (y == 0) compare({-2000, 0, 9}, &origin);
                if (slope == 0) break;
            }
            if (slope == 0 && along_x) {
                // A motor shorter than its diameter rests on the same floor as its ball.
                const Walk ball = compare({}, nullptr, 0.54f);
                compare({-2000, 0, 9}, &ball, 0.54f);
            }
        }
    }
}

// Bug: a character set down nearer than the skin to a floor without touching it kept that gap for good; its first step takes it to the skin.
JAGE_TEST(character, a_motor_set_down_within_the_skin_of_a_floor_comes_up_to_the_skin) {
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {12, 1, 12});
    p::sync(w);
    const p::CharacterMotor defaults;
    p::MoveSettings ms;
    ms.radius = defaults.radius;
    ms.height = defaults.height;
    ms.skin = defaults.skin;
    const float dt = 1.0f / 30;
    for (const float gap : {1e-7f, 1e-5f, 1e-3f, 0.01f, 0.02f})
        for (const p::Gait gait : {p::Gait::Idle, p::Gait::Run}) {
            const p::Vec3 at{0.3f, gap, -4};
            float depth = -1;
            p::Vec3 normal{};
            const bool touches = p::detail::start_contact(w, at, ms, depth, normal);
            const e::Entity c = character(w, at);
            p::MotorInput in;
            in.y = 1;
            in.gait = gait;
            (void)p::motor_step(w, c, in, dt);
            const p::Vec3 one = w.get_read<Transform>(c)->position;
            for (int i = 1; i < 30; ++i) (void)p::motor_step(w, c, in, dt);
            const p::Vec3 end = w.get_read<Transform>(c)->position;
            std::printf("%s %.0e m over the floor, touching %d: at %.6f m after one step, %.6f after 30, %.3f m on\n", gait == p::Gait::Idle ? "standing" : "running", static_cast<double>(gap), touches ? 1 : 0,
                        static_cast<double>(one.y), static_cast<double>(end.y), static_cast<double>(end.z - at.z));
            JAGE_CHECK(near(one.y, defaults.skin, 2e-4f) && near(end.y, defaults.skin, 2e-4f) && (gap < 5e-4f || !touches));
            JAGE_CHECK(gait == p::Gait::Idle ? near(end.y, one.y, 1e-6f) && end.x == one.x && end.z == one.z : end.z - at.z > 3);
            w.destroy(c);
        }
    p::release(w);
}

namespace {
// One combine of an Exact collider: a Stairs brush of 12 steps (0.175 m by 0.28 m, 1.2 m wide) from z 0, floor, landing, side walls.
void stair_flight(e::World& w) {
    const e::Entity combine = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
    w.get<jage::csg::CsgCombine>(combine)->collider = jage::csg::CsgCollider::Exact;
    w.get<p::Collider>(combine)->shape = p::ShapeKind::Csg;
    auto brush = [&](jage::csg::CsgBrushShape shape, p::Vec3 brush_at, p::Vec3 size, std::uint32_t steps) {
        const e::Entity b = w.create<Transform, jage::csg::CsgBrush>();
        w.get<Transform>(b)->position = brush_at;
        w.get<jage::csg::CsgBrush>(b)->shape = shape;
        w.get<jage::csg::CsgBrush>(b)->size = size;
        w.get<jage::csg::CsgBrush>(b)->steps = steps;
        JAGE_CHECK(e::set_parent(w, b, combine));
    };
    brush(jage::csg::CsgBrushShape::Stairs, {0, 0, 1.68f}, {1.2f, 2.1f, 3.36f}, 12);
    brush(jage::csg::CsgBrushShape::Box, {0, -0.5f, -3}, {6, 1, 8}, 4);
    brush(jage::csg::CsgBrushShape::Box, {0, 1.05f, 4.36f}, {1.2f, 2.1f, 2}, 4);
    brush(jage::csg::CsgBrushShape::Box, {-0.75f, 2.05f, 0}, {0.3f, 4.1f, 12}, 4);
    brush(jage::csg::CsgBrushShape::Box, {0.75f, 2.05f, 0}, {0.3f, 4.1f, 12}, 4);
    jage::csg::update_combines(w, true);
    p::sync(w);
}
}  // namespace

// Bug: a character climbing a CSG flight lost the skin on a tread's edge and stood still with the stick held; a stalled slide is lifted to the skin.
JAGE_TEST(character, a_capsule_within_the_skin_of_a_stair_tread_keeps_walking) {
    jage::csg::link_csg_components();
    e::World w;
    stair_flight(w);
    const p::CharacterMotor defaults;
    p::MoveSettings ms;
    ms.radius = defaults.radius;
    ms.height = defaults.height;
    ms.skin = defaults.skin;
    ms.max_slope = defaults.max_slope;
    const float min_floor = std::cos(defaults.max_slope * 3.14159265f / 180.0f);
    // two places where a climb at 30 Hz stood still: running with the yaw at 30 degrees, walking with it at 60
    struct Placement { const char* name; p::Vec3 at; float yaw; p::Gait gait; };
    const Placement places[2] = {{"running at yaw 30", {0.307501078f, 1.22509837f, 1.66976047f}, 30, p::Gait::Run}, {"walking at yaw 60", {0.298350483f, 1.22510004f, 1.66706371f}, 60, p::Gait::Walk}};
    const float dt = 1.0f / 30;
    for (const Placement& place : places) {
        const std::string name = place.name;
        const float yaw = place.yaw * 3.14159265f / 180.0f;
        const p::Vec3 along{0.05f * std::sin(yaw), 0, 0.05f * std::cos(yaw)};
        float depth = -1;
        p::Vec3 normal{};
        p::Hit ahead, below;
        const bool inside = p::detail::start_contact(w, place.at, ms, depth, normal);
        bool met = p::detail::slide_cast(w, place.at, along, ms, ahead);
        // beside the wall the slide's first cast meets the wall at the skin, its next one runs along it
        if (met && ahead.normal.y < min_floor) {
            const float into = along.x * ahead.normal.x + along.z * ahead.normal.z;
            met = p::detail::slide_cast(w, place.at, {along.x - ahead.normal.x * into, 0, along.z - ahead.normal.z * into}, ms, ahead);
        }
        const bool ground = p::detail::slide_cast(w, place.at, {0, -2 * defaults.skin, 0}, ms, below);
        std::printf("%s: inside %d; the slide along the stick meets %d at %.9g, normal %.6f %.6f %.6f; the ground %d at %.9g\n", place.name, inside ? 1 : 0, met ? 1 : 0, static_cast<double>(ahead.distance),
                    static_cast<double>(ahead.normal.x), static_cast<double>(ahead.normal.y), static_cast<double>(ahead.normal.z), ground ? 1 : 0, static_cast<double>(below.distance));
        jage::test::check(!inside && met && ahead.distance < defaults.skin && ahead.normal.y >= min_floor && ground && below.distance < defaults.skin,
                          name + ": starts outside every collider, the slide along the stick meets a walkable face within the skin, the ground is nearer than the skin");
        const e::Entity c = character(w, place.at);
        p::MotorInput in;
        in.y = 1;
        in.yaw = place.yaw;
        in.gait = place.gait;
        (void)p::motor_step(w, c, in, dt);
        const p::Vec3 one = w.get_read<Transform>(c)->position;
        (void)p::motor_step(w, c, in, dt);
        const p::Vec3 two = w.get_read<Transform>(c)->position;
        p::Hit floor;
        const bool on_floor = p::detail::slide_cast(w, two, {0, -2 * defaults.skin, 0}, ms, floor);
        const bool grounded = w.get_read<p::CharacterMotor>(c)->grounded;
        int steps = 2;
        for (; steps < 120 && !(w.get_read<Transform>(c)->position.y >= 2.1f && w.get_read<p::CharacterMotor>(c)->grounded); ++steps) (void)p::motor_step(w, c, in, dt);
        const p::Vec3 end = w.get_read<Transform>(c)->position;
        std::printf("%s: after one step %.6f m on; after two grounded %d, the ground at %.6f m; at %.3f %.3f %.3f after %d steps\n", place.name,
                    static_cast<double>(std::hypot(one.x - place.at.x, one.z - place.at.z)), grounded ? 1 : 0, static_cast<double>(on_floor ? floor.distance : -1), static_cast<double>(end.x),
                    static_cast<double>(end.y), static_cast<double>(end.z), steps);
        jage::test::check(one.x != place.at.x || one.z != place.at.z, name + ": moved on its first step");
        jage::test::check(grounded && on_floor && near(floor.distance, defaults.skin, 1e-3f), name + ": grounded at the skin after two steps");
        jage::test::check(end.y >= 2.1f && w.get_read<p::CharacterMotor>(c)->grounded, name + ": on the landing within 120 steps");
        w.destroy(c);
    }
    // Acceptance: a climb aimed into a side wall reaches the landing, 20 degrees off the flight's line and more
    int runs = 0, landed = 0;
    for (const float hz : {30.0f, 60.0f})
        for (const float yaw : {20.0f, 30.0f, 60.0f})
            for (const p::Gait gait : {p::Gait::Walk, p::Gait::Run})
                for (const float x : {0.0f, 0.3f}) {
                    const e::Entity c = character(w, {x, defaults.skin, -1});
                    p::MotorInput in;
                    in.y = 1;
                    in.yaw = yaw;
                    in.gait = gait;
                    bool up = false;
                    for (int i = 0; i < static_cast<int>(hz) * 12 && !up; ++i) {
                        (void)p::motor_step(w, c, in, 1 / hz);
                        up = w.get_read<Transform>(c)->position.y >= 2.1f && w.get_read<p::CharacterMotor>(c)->grounded;
                    }
                    const p::Vec3 at = w.get_read<Transform>(c)->position;
                    ++runs;
                    if (up) ++landed;
                    if (!up) std::printf("    %.0f Hz, yaw %.0f, %s from x %.1f: stands at %.4f %.4f %.4f\n", static_cast<double>(hz), static_cast<double>(yaw), gait == p::Gait::Walk ? "walking" : "running",
                                         static_cast<double>(x), static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z));
                    w.destroy(c);
                }
    std::printf("    %d of %d climbs into the side wall reach the landing\n", landed, runs);
    JAGE_CHECK(landed == runs);
    jage::csg::release_combines(w);
    p::release(w);
}

// Bug: on a tread's edge the capsule was pushed back along the edge's slanted normal, a character at 0.4 m/s never got up the first step.
JAGE_TEST(character, a_flight_is_climbed_at_the_speed_asked_for) {
    for (const p::cases::World where : p::cases::kWorlds) for (const float speed : {0.4f, 0.68f, 1.45f})
        for (const float rise : {0.10f, 0.17f, 0.20f}) {
            e::World w;
            p::cases::put_origin(w, where);
            (void)solid(w, {0, -0.5f, 0}, {20, 1, 20});
            for (int k = 0; k < 8; ++k) (void)solid(w, {0, rise * static_cast<float>(k + 1) - 0.5f, 1.165f + 0.33f * static_cast<float>(k)}, {3, 1, 0.33f});
            p::sync(w);
            const e::Entity c = character(w, {0, 0.025f, 0});
            p::cases::put_character(w, where, c, {});
            p::CharacterMotor& m = *w.get<p::CharacterMotor>(c);
            m.radius = 0.28f;
            m.step_height = 0.3f;
            m.walk_speed = speed;
            settle(w, c, 1.0f / 60);
            p::MotorInput in;
            in.y = 1;
            in.gait = p::Gait::Walk;
            float slowest = speed, z = 0;
            for (int i = 0; i < 600 && z < 3; ++i) {
                const float was = z;
                (void)p::motor_step(w, c, in, 1.0f / 60);
                z = w.get_read<Transform>(c)->position.z;
                if (was > 0.5f) slowest = std::min(slowest, (z - was) * 60);
            }
            std::printf("    %s, %.2f m/s up steps of %.2f m: slowest %.3f m/s, at z %.2f\n", p::cases::name_of(where), static_cast<double>(speed), static_cast<double>(rise), static_cast<double>(slowest), static_cast<double>(z));
            JAGE_CHECK(z >= 3 && slowest > 0.9f * speed);
            p::release(w);
        }
}

namespace {
// a body of the engine's base figure on a floor whose top is at 0, `aside` metres before a face at x 0
struct Walker {
    e::World w;
    e::Entity c;
    p::MotorInput in;
    float dt;
    Walker(std::initializer_list<std::array<float, 3>> blocks, float aside, float yaw, p::Gait gait, float hz, bool statics_only = false) : dt(1 / hz) {
        (void)solid(w, {0, -0.5f, 0}, {60, 1, 120});
        for (const auto& [from, to, top] : blocks) (void)solid(w, {(from + to) * 0.5f, top * 0.5f, 0}, {to - from, top, 120});
        c = character(w, {-0.28f - aside, 0.025f, -30});
        w.get<p::CharacterMotor>(c)->height = 1.73f;
        w.get<p::CharacterMotor>(c)->statics_only = statics_only;
        p::sync(w);
        in.y = 1;
        in.yaw = yaw;
        in.gait = gait;
    }
    ~Walker() { p::release(w); }
    Walker(const Walker&) = delete;
    Walker& operator=(const Walker&) = delete;
    p::Vec3 step() {
        (void)p::motor_step(w, c, in, dt);
        in.jump = false;
        return w.get_read<Transform>(c)->position;
    }
};
constexpr p::Gait kGaits[] = {p::Gait::Walk, p::Gait::Run, p::Gait::Sprint};
}  // namespace

// Bug: the round foot hung on an edge up to 0.25 m above step_height, and the next step went on from there: a wall of 0.6 m was climbed.
JAGE_TEST(character, a_wall_is_climbed_up_to_step_height_and_no_higher) {
    std::vector<float> walls{0.405f};
    for (int i = 0; i <= 14; ++i) walls.push_back(0.3f + 0.05f * static_cast<float>(i));
    for (const float wall : walls) {
        int runs = 0, up = 0, unlike = 0;
        float rose = 0;
        for (const float yaw : {90.0f, 60.0f, 30.0f, 10.0f})
            for (const p::Gait gait : kGaits)
                for (const float hz : {60.0f, 30.0f})
                    for (const float aside : {0.1f, 0.13f, 0.16f}) {
                        Walker client({{0, 4, wall}}, aside, yaw, gait, hz), server({{0, 4, wall}}, aside, yaw, gait, hz, true);
                        p::Vec3 at{};
                        float high = 0;
                        for (int i = 0; i < static_cast<int>(4 * hz); ++i) {
                            at = client.step();
                            const p::Vec3 there = server.step();
                            if (std::memcmp(&at, &there, sizeof at) != 0) ++unlike;
                            high = std::max(high, at.y - 0.025f);
                            if (high > wall - 0.001f && at.x > 0) break;
                        }
                        ++runs;
                        if (high > wall - 0.001f) ++up;
                        else rose = std::max(rose, high);
                    }
        std::printf("    a wall of %.3f m: climbed in %d of %d runs, else at most %.4f m up, %d steps unlike the server's\n", static_cast<double>(wall), up, runs, static_cast<double>(rose), unlike);
        JAGE_CHECK(up == (wall < 0.401f ? runs : 0) && rose < 0.001f && unlike == 0);
    }
}

// Bug: a foot rounder than step_height is high rolled over an edge it may not step onto: 0.25 m with a step_height of 0.1 m.
JAGE_TEST(character, a_step_height_below_the_radius_holds_too) {
    for (const float step : {0.1f, 0.2f, 0.3f})
        for (const float over : {-0.05f, 0.0f, 0.005f, 0.05f, 0.1f}) {
            int runs = 0, up = 0;
            float rose = 0;
            for (const float yaw : {90.0f, 50.0f, 10.0f})
                for (const p::Gait gait : kGaits) {
                    Walker walker({{0, 4, step + over}}, 0.1f, yaw, gait, 60);
                    walker.w.get<p::CharacterMotor>(walker.c)->step_height = step;
                    float high = 0;
                    for (int i = 0; i < 300 && high < step + over - 0.001f; ++i) high = std::max(high, walker.step().y - 0.025f);
                    ++runs;
                    if (high >= step + over - 0.001f) ++up;
                    else rose = std::max(rose, high);
                }
            std::printf("    step_height %.1f m, a wall of %.3f m: climbed in %d of %d runs, else at most %.4f m up\n", static_cast<double>(step), static_cast<double>(step + over), up, runs, static_cast<double>(rose));
            JAGE_CHECK(up == (over < 0.001f ? runs : 0) && rose < 0.001f);
        }
}

// Bug: a character on an edge up to 5 cm over the floor beside it fell back to that floor, so a low kerb at a slant was a row of hops.
JAGE_TEST(character, a_low_kerb_at_a_slant_is_climbed_without_a_hop) {
    for (const float kerb : {0.1f, 0.15f, 0.2f, 0.25f, 0.3f, 0.4f}) {
        int runs = 0, up = 0, fell = 0;
        for (const float yaw : {3.0f, 5.0f, 10.0f, 20.0f})
            for (const p::Gait gait : kGaits)
                for (const float aside : {0.03f, 0.05f}) {
                    Walker walker({{0, 4, kerb}}, aside, yaw, gait, 60);
                    float y = 0;
                    for (int i = 0; i < 360 && y < kerb - 0.001f; ++i) {
                        const float now = walker.step().y - 0.025f;
                        if (now < y - 0.001f) ++fell;
                        y = now;
                    }
                    ++runs;
                    if (y >= kerb - 0.001f) ++up;
                }
        std::printf("    a kerb of %.2f m at 3 to 20 degrees: climbed in %d of %d runs, %d falls on the way\n", static_cast<double>(kerb), up, runs, fell);
        JAGE_CHECK(up == runs && fell == 0);
    }
}

// A ledge narrower than one step of a sprint before a wall too high to step onto from the floor: the ledge first, then the wall.
JAGE_TEST(character, a_narrow_ledge_before_a_wall_is_a_step_of_its_own) {
    for (const p::Gait gait : kGaits)
        for (const float wall : {0.6f, 0.8f}) {
            Walker walker({{-0.08f, 0, 0.35f}, {0, 4, wall}}, 0.6f, 90, gait, 60);
            float y = 0;
            for (int i = 0; i < 180; ++i) y = std::max(y, walker.step().y - 0.025f);
            std::printf("    a ledge of 0.35 m before a wall of %.1f m: %.3f m up\n", static_cast<double>(wall), static_cast<double>(y));
            JAGE_CHECK(wall < 0.7f ? std::fabs(y - wall) < 0.001f : y > 0.2f && y < 0.351f);
        }
}

// Bug: the motor's look at the ground began at half its height, its capsule at its radius: one 0.5 m high stood 3 cm over the floor.
JAGE_TEST(character, a_motor_lower_than_its_ball_stands_at_the_skin) {
    for (const float height : {0.1f, 0.3f, 0.5f, 0.56f, 0.8f}) {
        Walker walker({}, 0, 90, p::Gait::Run, 60);
        walker.w.get<p::CharacterMotor>(walker.c)->height = height;
        float off = 0;
        bool grounded = true;
        for (int i = 0; i < 60; ++i) {
            off = std::max(off, std::fabs(walker.step().y - 0.025f));
            grounded = grounded && walker.w.get_read<p::CharacterMotor>(walker.c)->grounded;
        }
        std::printf("    a motor %.2f m high with a radius of 0.28 m: at most %.4f m off the skin\n", static_cast<double>(height), static_cast<double>(off));
        JAGE_CHECK(off < 0.0002f && grounded);
    }
}

// In the air a step counts from the foot: a jump of 1 m reaches 1 m and step_height.
JAGE_TEST(character, a_jump_reaches_its_height_and_a_step) {
    for (const float wall : {1.3f, 1.38f, 1.42f, 1.5f, 1.6f}) {
        int up = 0;
        for (const p::Gait gait : {p::Gait::Run, p::Gait::Sprint})
            for (int jump = 5; jump < 30; ++jump) {
                Walker walker({{0, 4, wall}}, 1.5f, 90, gait, 60);
                float high = 0;
                for (int i = 0; i < 120; ++i) {
                    walker.in.jump = i == jump;
                    const p::Vec3 at = walker.step();
                    if (walker.w.get_read<p::CharacterMotor>(walker.c)->grounded) high = std::max(high, at.y - 0.025f);
                }
                if (high > wall - 0.001f) ++up;
            }
        std::printf("    a jump at a wall of %.2f m: up in %d of 50 runs\n", static_cast<double>(wall), up);
        JAGE_CHECK(wall < 1.4f ? up > 0 : up == 0);
    }
}

namespace {
// the motor's capsule as move settings
// the body of the pinch tests, higher than their ceilings
p::CharacterMotor tall_motor() {
    p::CharacterMotor m;
    m.height = 1.9f;
    return m;
}
e::Entity tall_character(e::World& w, p::Vec3 at) {
    const e::Entity c = character(w, at);
    *w.get<p::CharacterMotor>(c) = tall_motor();
    return c;
}
// its capsule as move settings
p::MoveSettings motor_capsule(std::uint32_t iterations) {
    const p::CharacterMotor m = tall_motor();
    p::MoveSettings ms;
    ms.radius = m.radius;
    ms.height = m.height;
    ms.max_slope = m.max_slope;
    ms.step_height = m.step_height;
    ms.ground_snap = 0;
    ms.skin = m.skin;
    ms.iterations = iterations;
    return ms;
}

// the motor's capsule standing at a point overlaps something
bool overlaps(e::World& w, p::Vec3 feet) {
    const p::CharacterMotor m = tall_motor();
    p::QueryShape body;
    body.kind = p::QueryShapeKind::Capsule;
    body.size = {2 * m.radius, m.height, 2 * m.radius};
    return !p::overlap(w, body, {feet.x, feet.y + m.height / 2, feet.z}).empty();
}

// one run on the job system with `workers`: every physics step goes to it (parallel_bodies 1)
void start_jobs(unsigned workers) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(workers);
}
e::Entity steps_on_jobs(e::World& w) {
    const e::Entity s = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(s)->parallel_bodies = 1;
    return s;
}

// the idle character in a cabin lower than it on a deck rolling 13 degrees and heaving 2 m every 3 s, the cabin's floor and ceiling the deck's own colliders
struct CabinRun {
    std::uint64_t hash = 0;
    float drift = 0, low = 1e9f, high = -1e9f;  // from its place in the deck's space; its feet over the floor
    int pinched = 0;
    bool carried = true;
};
CabinRun run_cabin(unsigned workers) {
    start_jobs(workers);
    CabinRun out;
    e::World w;
    p::link_physics_components();
    (void)steps_on_jobs(w);
    const e::Entity boat = w.create<Transform, p::RigidBody>();
    w.get<p::RigidBody>(boat)->motion = p::MotionType::Kinematic;
    JAGE_CHECK(e::set_parent(w, solid(w, {0, -0.25f, 0}, {4, 0.5f, 6}), boat));
    JAGE_CHECK(e::set_parent(w, solid(w, {0, 1.95f, 0}, {4, 0.3f, 6}), boat));  // the ceiling 1.8 m over the floor
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = tall_character(w, {0, 0.025f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    std::uint64_t h = 0;
    for (int i = 1; i <= 1200; ++i) {
        const float wt = 2 * 3.14159265f * static_cast<float>(i) * dt / 3.0f, half = 13.0f * std::sin(wt) * 3.14159265f / 360.0f;
        Transform& tr = *w.get<Transform>(boat);
        tr.position = {0, 1.0f - std::cos(wt), 0};
        tr.rotation = {0, 0, std::sin(half), std::cos(half)};
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const float dx = at.x - tr.position.x, dy = at.y - tr.position.y, ca = std::cos(2 * half), sa = std::sin(2 * half);
        const float lx = ca * dx + sa * dy, ly = -sa * dx + ca * dy;
        out.drift = std::max(out.drift, std::sqrt(lx * lx + at.z * at.z));
        out.low = std::min(out.low, ly);
        out.high = std::max(out.high, ly);
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        out.carried = out.carried && m.grounded && m.ground.id == boat.id();
        out.pinched += m.pinched ? 1 : 0;
        h = jage::core::xxh64(&at, sizeof at, h);
    }
    out.hash = jage::core::xxh64(&h, sizeof h, p::state_hash(w));
    p::release(w);
    jage::jobs::stop();
    return out;
}
}  // namespace

// Acceptance (manual 35, "Pinch"): between a floor and a lower ceiling the capsule is pinched on the floor for any iteration count, in a rolling cabin too
JAGE_TEST(character, a_capsule_between_a_floor_and_a_lower_ceiling_is_pinched_on_the_floor_whatever_the_iteration_count) {
    e::World w;
    (void)solid(w, {0, -0.5f, 0}, {40, 1, 40});
    (void)solid(w, {0, 2.05f, 0}, {4, 0.5f, 4});  // its underside 1.8 m up, from x -2 to 2
    p::sync(w);
    const float skin = tall_motor().skin;
    // feet 0.1 m into the floor with the top barely in the ceiling, both 5 cm in, the feet on the floor with the top 0.11 m in
    bool same = true, on_floor = true;
    for (const float y : {-0.1f, -0.05f, 0.0f}) {
        p::Vec3 first{};
        for (std::uint32_t n = 1; n <= 8; ++n) {
            const p::MoveResult r = p::move(w, {0, y, 0}, {0, 0, 0}, motor_capsule(n));
            std::printf("start %.2f, %u iterations: at %.6f %.6f %.6f, pinched %d, grounded %d\n", static_cast<double>(y), n, static_cast<double>(r.position.x),
                        static_cast<double>(r.position.y), static_cast<double>(r.position.z), r.pinched ? 1 : 0, r.grounded ? 1 : 0);
            if (n == 1) first = r.position;
            same = same && r.position.x == first.x && r.position.y == first.y && r.position.z == first.z;
            on_floor = on_floor && r.pinched && r.grounded && r.position.y >= 0 && r.position.y <= skin + 1e-4f && r.position.x == 0 && r.position.z == 0;
        }
    }
    JAGE_CHECK(same && on_floor);
    // under a ceiling sloping up 30 degrees, its underside 1.88 m over the feet: squeezed out along the floor to the higher side with any iteration count
    {
        const float half = 15.0f * 3.14159265f / 180.0f;
        (void)solid(w, {10 - 0.25f * 0.5f, 1.88f + 0.25f * 0.8660254f, 0}, {4, 0.5f, 4}, {0, 0, std::sin(half), std::cos(half)});
        p::sync(w);
        bool squeezed = true;
        p::Vec3 first{};
        for (std::uint32_t n = 1; n <= 8; ++n) {
            const p::MoveResult r = p::move(w, {10, skin, 0}, {0, 0, 0}, motor_capsule(n));
            std::printf("sloping ceiling, %u iterations: at %.6f %.6f %.6f, pinched %d, overlapping %d\n", n, static_cast<double>(r.position.x), static_cast<double>(r.position.y),
                        static_cast<double>(r.position.z), r.pinched ? 1 : 0, overlaps(w, r.position) ? 1 : 0);
            if (n == 1) first = r.position;
            squeezed = squeezed && !r.pinched && r.grounded && !overlaps(w, r.position) && r.position.x == first.x && r.position.y == first.y && r.position.x > 10.1f &&
                       r.position.x < 10.28f && r.position.y >= 0 && r.position.y <= skin + 1e-4f;
        }
        JAGE_CHECK(squeezed);
    }
    // the motor idle under it: in place every step, pinched, grounded
    const e::Entity c = tall_character(w, {0, skin, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    float low = 1e9f, high = -1e9f, off = 0;
    bool held = true;
    for (int i = 0; i < 120; ++i) {
        (void)p::motor_step(w, c, idle, 1.0f / 60);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        low = std::min(low, at.y);
        high = std::max(high, at.y);
        off = std::max(off, std::sqrt(at.x * at.x + at.z * at.z));
        held = held && m.pinched && m.grounded;
    }
    std::printf("idle under the ceiling: feet from %.6f to %.6f m, %.6f m off its place, pinched and grounded every step %d\n", static_cast<double>(low),
                static_cast<double>(high), static_cast<double>(off), held ? 1 : 0);
    JAGE_CHECK(held && high - low <= 1e-6f && off <= 1e-6f && low >= 0 && high <= skin + 1e-4f);
    // a jump while pinched goes no deeper into the ceiling
    p::MotorInput jump = idle;
    jump.jump = true;
    float top = 0;
    for (int i = 0; i < 30; ++i) {
        (void)p::motor_step(w, c, i == 0 ? jump : idle, 1.0f / 60);
        top = std::max(top, w.get_read<Transform>(c)->position.y);
    }
    std::printf("a jump while pinched: the feet at most %.6f m up, pinched %d\n", static_cast<double>(top), w.get_read<p::CharacterMotor>(c)->pinched ? 1 : 0);
    JAGE_CHECK(top <= skin + 1e-4f && w.get_read<p::CharacterMotor>(c)->pinched);
    // walking out along +x: the head moves along the ceiling it overlaps, the feet on the floor, until it is clear of it
    p::MotorInput walk;
    walk.y = 1;
    walk.yaw = 90;
    walk.gait = p::Gait::Walk;
    bool along = true;
    int steps = 0;
    while (steps < 120 && w.get_read<p::CharacterMotor>(c)->pinched) {
        (void)p::motor_step(w, c, walk, 1.0f / 60);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        along = along && at.y >= 0 && at.y <= skin + 1e-4f && std::fabs(at.z) <= 1e-4f && w.get_read<p::CharacterMotor>(c)->grounded;
        ++steps;
    }
    for (int i = 0; i < 10; ++i) (void)p::motor_step(w, c, walk, 1.0f / 60);
    const p::Vec3 out = w.get_read<Transform>(c)->position;
    std::printf("walked out in %d steps to x %.4f, on the floor every step %d, pinched %d, overlapping %d\n", steps, static_cast<double>(out.x), along ? 1 : 0,
                w.get_read<p::CharacterMotor>(c)->pinched ? 1 : 0, overlaps(w, out) ? 1 : 0);
    JAGE_CHECK(along && steps < 120 && out.x > 2.28f && !w.get_read<p::CharacterMotor>(c)->pinched && !overlaps(w, out));
    p::release(w);
    // a cabin of a rolling deck, lower than the character: on its floor, carried, pinched every step; one hash with one and four workers
    const CabinRun one = run_cabin(1), four = run_cabin(4);
    for (const CabinRun& r : {one, four})
        std::printf("cabin: hash %016llx, at most %.4f m from its place, feet %.4f to %.4f m over the floor, pinched %d of 1200 steps, carried %d\n",
                    static_cast<unsigned long long>(r.hash), static_cast<double>(r.drift), static_cast<double>(r.low), static_cast<double>(r.high), r.pinched, r.carried ? 1 : 0);
    JAGE_CHECK(one.carried && one.pinched == 1200 && one.drift < 0.005f && one.low >= -0.002f && one.high <= skin + 0.01f);
    JAGE_CHECK(one.hash == four.hash);
}

namespace {
// a lift: a 3 x 3 m kinematic platform `thick` m thick under a ceiling 3 m over its start, up at 1 m/s for 1.5 s, held 1 s, down for 1.5 s, 0.5 s at rest
struct LiftRun {
    std::uint64_t hash = 0;
    float low = 1e9f, high = -1e9f, drift = 0, deepest = 0;  // the feet over the lift's top; the farthest off its place; the head into the ceiling
    int pinched = 0, wrong = 0;                              // steps pinched; steps whose pinch disagrees with the gap
    int named = 0;                                           // pinched steps naming the ceiling and the lift
    float depth_off = 0;                                     // the pinch's depth against the head's height in the ceiling, at most
    bool carried = true;
};
LiftRun run_lift(unsigned workers, float thick) {
    start_jobs(workers);
    LiftRun out;
    e::World w;
    (void)steps_on_jobs(w);
    const e::Entity lift = solid(w, {0, -thick / 2, 0}, {3, thick, 3});
    w.add(lift, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
    const e::Entity ceiling = solid(w, {0, 3.25f, 0}, {6, 0.5f, 6});
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = tall_character(w, {0, 0.05f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    const float height = tall_motor().height;
    std::uint64_t h = 0;
    for (int i = 1; i <= 270; ++i) {
        const float t = static_cast<float>(i) * dt, top = t < 1.5f ? t : t < 2.5f ? 1.5f : t < 4.0f ? 4.0f - t : 0.0f;
        w.get<Transform>(lift)->position.y = top - thick / 2;
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        const float feet = at.y - top, gap = 3.0f - top;
        out.low = std::min(out.low, feet);
        out.high = std::max(out.high, feet);
        out.drift = std::max(out.drift, std::sqrt(at.x * at.x + at.z * at.z));
        out.deepest = std::max(out.deepest, at.y + height - 3.0f);
        out.carried = out.carried && m.grounded && m.ground.id == lift.id();
        out.pinched += m.pinched ? 1 : 0;
        if ((gap < height - 0.01f && !m.pinched) || (gap > height + 0.1f && m.pinched)) ++out.wrong;
        if (m.pinched) {
            out.named += m.pinch_body.id == ceiling.id() && m.pinch_floor.id == lift.id() ? 1 : 0;
            out.depth_off = std::max(out.depth_off, std::fabs(m.pinch_depth - (at.y + height - 3.0f)));
        }
        h = jage::core::xxh64(&at, sizeof at, h);
    }
    out.hash = jage::core::xxh64(&h, sizeof h, p::state_hash(w));
    p::release(w);
    jage::jobs::stop();
    return out;
}
}  // namespace

// Acceptance (manual 35, "Pinch"): lifts of 30 and 2 cm rising into a lower ceiling carry the character into it, pinched while the gap is under its height
JAGE_TEST(character, a_carrier_carries_the_pinched_character_into_a_ceiling_on_its_deck) {
    const float skin = tall_motor().skin;
    // a platform moving 1 m along +x in 1 s under a ceiling sloping down 5 degrees that way, its underside 1.85 m over the platform at the start
    {
        e::World w;
        const e::Entity deck = solid(w, {0, -0.15f, 0}, {6, 0.3f, 3});
        w.add(deck, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
        const float half = -2.5f * 3.14159265f / 180.0f;
        (void)solid(w, {-0.25f * std::sin(2 * half), 1.85f + 0.25f * std::cos(2 * half), 0}, {12, 0.5f, 6}, {0, 0, std::sin(half), std::cos(half)});
        p::sync(w);
        const float dt = 1.0f / 60;
        const e::Entity c = tall_character(w, {0, 0.05f, 0});
        p::MotorInput idle;
        idle.gait = p::Gait::Idle;
        for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
        const float start = w.get_read<Transform>(c)->position.x;
        float slip = 0, low = 1e9f, high = -1e9f;
        bool held = true;
        for (int i = 1; i <= 60; ++i) {
            w.get<Transform>(deck)->position.x = static_cast<float>(i) / 60.0f;
            p::step(w, dt);
            (void)p::motor_step(w, c, idle, dt);
            const p::Vec3 at = w.get_read<Transform>(c)->position;
            const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
            slip = std::max(slip, std::fabs(at.x - static_cast<float>(i) / 60.0f - start));
            low = std::min(low, at.y);
            high = std::max(high, at.y);
            held = held && m.pinched && m.grounded && m.ground.id == deck.id();
        }
        std::printf("platform under a sloping ceiling: %.6f m off its place on the deck, feet %.4f to %.4f m over it, pinched and carried every step %d\n", static_cast<double>(slip),
                    static_cast<double>(low), static_cast<double>(high), held ? 1 : 0);
        JAGE_CHECK(held && slip <= 1e-4f && low >= -0.001f && high <= skin + 0.01f);
        p::release(w);
    }
    for (const float thick : {0.3f, 0.02f}) {
        const LiftRun one = run_lift(1, thick), four = run_lift(4, thick);
        for (const LiftRun& r : {one, four})
            std::printf("lift %.2f m thick: hash %016llx, feet %.4f to %.4f m over its top, %.6f m off its place, the head %.4f m into the ceiling, pinched %d steps, %d against the gap, carried %d, "
                        "%d naming the ceiling and the lift, depth within %.6f m\n", static_cast<double>(thick), static_cast<unsigned long long>(r.hash), static_cast<double>(r.low),
                        static_cast<double>(r.high), static_cast<double>(r.drift), static_cast<double>(r.deepest), r.pinched, r.wrong, r.carried ? 1 : 0, r.named, static_cast<double>(r.depth_off));
        JAGE_CHECK(one.carried && one.low >= -0.001f && one.high <= skin + 0.01f && one.drift <= 1e-4f && one.wrong == 0 && one.pinched > 90 && one.deepest > 0.4f);
        JAGE_CHECK(one.named == one.pinched && one.depth_off <= 0.002f);
        JAGE_CHECK(one.hash == four.hash);
    }
}

namespace {
// a lift rising 1 m/s for 1.5 s under a ceiling sloping `slope` degrees up towards +x, beside a shaft wall `thick` m thick whose near face is `face` m from the axis
struct ShaftRun {
    std::uint64_t hash = 0;
    float most = -1e9f;  // the axis's x past the wall's near face, at most
    int pinched = 0;
    bool carried = true;
};
ShaftRun run_shaft(unsigned workers, float slope, float face, float thick) {
    start_jobs(workers);
    ShaftRun out;
    e::World w;
    p::link_physics_components();
    (void)steps_on_jobs(w);
    const e::Entity lift = solid(w, {0, -0.15f, 0}, {3, 0.3f, 3});
    w.add(lift, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
    (void)solid(w, {face + thick / 2, 1.5f, 0}, {thick, 5, 6});
    const float half = slope * 3.14159265f / 360.0f;
    (void)solid(w, {-0.25f * std::sin(2 * half), 2.2f + 0.25f * std::cos(2 * half), 0}, {12, 0.5f, 6}, {0, 0, std::sin(half), std::cos(half)});
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = tall_character(w, {0, 0.05f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    std::uint64_t h = 0;
    for (int i = 1; i <= 90; ++i) {
        w.get<Transform>(lift)->position.y = std::min(1.0f, static_cast<float>(i) * dt) - 0.15f;
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        out.most = std::max(out.most, at.x - face);
        out.pinched += m.pinched ? 1 : 0;
        out.carried = out.carried && m.grounded && m.ground.id == lift.id();
        h = jage::core::xxh64(&at, sizeof at, h);
    }
    out.hash = jage::core::xxh64(&h, sizeof h, p::state_hash(w));
    p::release(w);
    jage::jobs::stop();
    return out;
}

// a deck rolling 13 degrees and heaving 2 m every 3 s under a flat ceiling 2.9 m over its lowest, with a wall of the deck `thick` m thick 0.31 m to -x of the axis
struct BoatRun {
    std::uint64_t hash = 0;
    float into = -1e9f;     // the head's sphere past the wall's near face in the deck's space, at most
    float through = -1e9f;  // the head's centre past the wall's far face, at most
    int pinched = 0;
    bool carried = true;
};
BoatRun run_boat(unsigned workers, float thick) {
    start_jobs(workers);
    BoatRun out;
    e::World w;
    p::link_physics_components();
    (void)steps_on_jobs(w);
    const e::Entity boat = w.create<Transform, p::RigidBody>();
    w.get<p::RigidBody>(boat)->motion = p::MotionType::Kinematic;
    const float face = 0.31f;
    JAGE_CHECK(e::set_parent(w, solid(w, {0, -0.25f, 0}, {4, 0.5f, 6}), boat));
    JAGE_CHECK(e::set_parent(w, solid(w, {-(face + thick / 2), 1.0f, 0}, {thick, 2, 6}), boat));
    (void)solid(w, {0, 2.9f + 0.25f, 0}, {20, 0.5f, 20});
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = tall_character(w, {0, 0.025f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    const p::CharacterMotor shape;
    std::uint64_t h = 0;
    for (int i = 1; i <= 360; ++i) {
        const float wt = 2 * 3.14159265f * static_cast<float>(i) * dt / 3.0f, half = 13.0f * std::cos(wt) * 3.14159265f / 360.0f;
        Transform& tr = *w.get<Transform>(boat);
        tr.position = {0, 1.0f - std::cos(wt), 0};
        tr.rotation = {0, 0, std::sin(half), std::cos(half)};
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const float dx = at.x - tr.position.x, dy = at.y - tr.position.y, hx = std::cos(2 * half) * dx + std::sin(2 * half) * (dy + shape.height - shape.radius);
        out.into = std::max(out.into, -hx - face + shape.radius);
        out.through = std::max(out.through, -hx - face - thick);
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        out.pinched += m.pinched ? 1 : 0;
        out.carried = out.carried && m.grounded && m.ground.id == boat.id();
        h = jage::core::xxh64(&at, sizeof at, h);
    }
    out.hash = jage::core::xxh64(&h, sizeof h, p::state_hash(w));
    p::release(w);
    jage::jobs::stop();
    return out;
}

// a lift rising 1 m/s to `rise` under a static body of `size` 2.2 m over the floor; per step: pinched, the head's depth, the axis's distance from its place, the feet's height
struct RiseStep { bool pinched = false, on_lift = false, on_top = false; float depth = 0, off = 0, feet = 0; };
std::vector<RiseStep> rise_into(p::Vec3 size, float rise) {
    e::World w;
    const e::Entity lift = solid(w, {0, -0.15f, 0}, {3, 0.3f, 3});
    w.add(lift, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
    const e::Entity above = solid(w, {0, 2.2f + size.y / 2, 0}, size);
    p::sync(w);
    const float dt = 1.0f / 60;
    const e::Entity c = tall_character(w, {0, 0.05f, 0});
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 10; ++i) { p::step(w, dt); (void)p::motor_step(w, c, idle, dt); }
    std::vector<RiseStep> out;
    const float height = tall_motor().height;
    for (int i = 1; i <= static_cast<int>(rise * 60) + 30; ++i) {
        w.get<Transform>(lift)->position.y = std::min(rise, static_cast<float>(i) * dt) - 0.15f;
        p::step(w, dt);
        (void)p::motor_step(w, c, idle, dt);
        const p::Vec3 at = w.get_read<Transform>(c)->position;
        const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(c);
        out.push_back({m.pinched, m.grounded && m.ground.id == lift.id(), m.grounded && m.ground.id == above.id(), at.y + height - 2.2f,
                       std::sqrt(at.x * at.x + at.z * at.z), at.y});
    }
    p::release(w);
    return out;
}
}  // namespace

// Acceptance (manual 35, "Pinch"): a squeeze crosses no wall: a lift under a ceiling sloping 10, 30 and 40 degrees, and a rolling boat under a static ceiling
JAGE_TEST(character, a_squeeze_crosses_no_wall) {
    const float radius = tall_motor().radius;
    for (const float slope : {10.0f, 30.0f, 40.0f})
        for (const float face : {0.31f, 0.40f})
            for (const float thick : {0.02f, 0.1f}) {
                const ShaftRun r = run_shaft(1, slope, face, thick);
                std::printf("shaft, ceiling %.0f degrees, a %.2f m wall %.2f m from the axis: the capsule at most %.4f m into it, pinched %d steps, carried %d\n", static_cast<double>(slope),
                            static_cast<double>(thick), static_cast<double>(face), static_cast<double>(r.most + radius), r.pinched, r.carried ? 1 : 0);
                JAGE_CHECK(r.most + radius <= 0.001f && r.pinched > 60 && r.carried);
            }
    const ShaftRun one = run_shaft(1, 30, 0.31f, 0.02f), four = run_shaft(4, 30, 0.31f, 0.02f);
    std::printf("shaft hash %016llx and %016llx\n", static_cast<unsigned long long>(one.hash), static_cast<unsigned long long>(four.hash));
    JAGE_CHECK(one.hash == four.hash);
    for (const float thick : {0.02f, 0.1f}) {
        const BoatRun b = run_boat(1, thick), b4 = run_boat(4, thick);
        std::printf("boat under a ceiling, a %.2f m wall: the head at most %.4f m into it, its centre %.4f m past the far face, pinched %d steps, carried %d, hash %016llx and %016llx\n",
                    static_cast<double>(thick), static_cast<double>(b.into), static_cast<double>(b.through), b.pinched, b.carried ? 1 : 0, static_cast<unsigned long long>(b.hash),
                    static_cast<unsigned long long>(b4.hash));
        JAGE_CHECK(b.into <= 0.001f && b.pinched > 100 && b.carried && b.hash == b4.hash);
    }
}

// Acceptance (manual 35, "Pinch"): the pinch names the floor, the body it overlaps deepest and the depth; opposing walls leave it in place, the floor holds it
JAGE_TEST(character, the_pinch_names_its_bodies_and_depth) {
    e::World w;
    const e::Entity floor = solid(w, {0, -0.5f, 0}, {40, 1, 40});
    const float skin = tall_motor().skin;
    // a wall at the capsule's skin on -x, another character's capsule body 5 cm into it from +x
    const e::Entity wall = solid(w, {-0.305f - 0.1f, 1, 0}, {0.2f, 2, 4});
    const e::Entity other = solid(w, {0.28f + 0.28f - 0.05f, 0.95f, 0}, {0.56f, 1.9f, 0.56f});
    w.get<p::Collider>(other)->shape = p::ShapeKind::Capsule;
    w.add(other, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(other)->motion = p::MotionType::Kinematic;
    p::sync(w);
    const p::MoveResult crowd = p::move(w, {0, skin, 0}, {0, 0, 0}, motor_capsule(4));
    std::printf("pressed against a wall: pinched %d at %.4f %.4f, floor %d, body the other character %d (the wall %d), depth %.4f\n", crowd.pinched ? 1 : 0, static_cast<double>(crowd.position.x),
                static_cast<double>(crowd.position.y), crowd.pinch_floor.id() == floor.id() ? 1 : 0, crowd.pinch_body.id() == other.id() ? 1 : 0, crowd.pinch_body.id() == wall.id() ? 1 : 0,
                static_cast<double>(crowd.pinch_depth));
    JAGE_CHECK(crowd.pinched && crowd.pinch_floor.id() == floor.id() && crowd.pinch_body.id() == other.id() && near(crowd.pinch_depth, 0.05f, 0.002f) && near(crowd.position.x, 0, 1e-4f));
    w.destroy(other);
    w.destroy(wall);
    // a corner of two walls 3 and 2 cm into the capsule: one iteration leaves the deeper and stops inside the other, which opposes nothing: no pinch
    (void)solid(w, {10.25f + 0.1f, 1, 0}, {0.2f, 2, 4});
    (void)solid(w, {10, 1, 0.26f + 0.1f}, {4, 2, 0.2f});
    p::sync(w);
    const p::MoveResult once = p::move(w, {10, skin, 0}, {0, 0, 0}, motor_capsule(1)), twice = p::move(w, {10, skin, 0}, {0, 0, 0}, motor_capsule(2));
    std::printf("a corner: one iteration at %.4f %.4f pinched %d, two at %.4f %.4f pinched %d\n", static_cast<double>(once.position.x), static_cast<double>(once.position.z), once.pinched ? 1 : 0,
                static_cast<double>(twice.position.x), static_cast<double>(twice.position.z), twice.pinched ? 1 : 0);
    JAGE_CHECK(!once.pinched && !twice.pinched && near(once.position.x, 10 - 0.055f, 0.002f) && near(twice.position.z, -0.045f, 0.002f) && !overlaps(w, twice.position));
    // a corridor 0.4 m wide, 16 cm narrower than the capsule, and the capsule 5 cm into the floor: the walls oppose, so it stays where it stands, and the floor holds it
    (void)solid(w, {-12, 1, -0.3f}, {4, 2, 0.2f});
    (void)solid(w, {-12, 1, 0.3f}, {4, 2, 0.2f});
    p::sync(w);
    const p::MoveResult jam = p::move(w, {-12, -0.05f, 0}, {0, 0, 0}, motor_capsule(4));
    std::printf("a corridor and the floor: pinched %d at %.4f %.4f %.4f, depth %.4f\n", jam.pinched ? 1 : 0, static_cast<double>(jam.position.x), static_cast<double>(jam.position.y),
                static_cast<double>(jam.position.z), static_cast<double>(jam.pinch_depth));
    JAGE_CHECK(jam.pinched && near(jam.position.x, -12, 1e-4f) && near(jam.position.z, 0, 1e-4f) && near(jam.position.y, skin, 1e-3f) && near(jam.pinch_depth, 0.08f, 0.002f));
    p::release(w);
}

// Acceptance (manual 35, "Pinch"): a lift risen into a slab past its middle ends the pinch on the slab, a narrow beam shoves the head aside
JAGE_TEST(character, a_slab_risen_into_past_its_middle_and_a_narrow_beam_end_the_pinch) {
    const float height = tall_motor().height, radius = tall_motor().radius, skin = tall_motor().skin;
    const std::vector<RiseStep> slab = rise_into({6, 0.5f, 6}, 2.4f);
    std::size_t first = slab.size(), popped = slab.size();
    for (std::size_t i = 0; i < slab.size(); ++i) {
        if (first == slab.size() && slab[i].pinched) first = i;
        if (popped == slab.size() && slab[i].on_top) popped = i;
    }
    bool held = first < popped && popped < slab.size();
    for (std::size_t i = first; held && i < popped; ++i) held = slab[i].pinched && slab[i].on_lift;
    for (std::size_t i = popped; held && i < slab.size(); ++i) held = slab[i].on_top && !slab[i].pinched && near(slab[i].feet, 2.7f + skin, 0.002f);
    const float bound = (0.5f + height) / 2, last = popped > 0 ? slab[popped - 1].depth : 0;
    std::printf("a slab: pinched from step %zu, on its top from step %zu after the head was %.4f m in (the bound %.4f), held then %d\n", first, popped, static_cast<double>(last), static_cast<double>(bound), held ? 1 : 0);
    JAGE_CHECK(held && last <= bound + 0.001f && last > bound - 0.02f);
    const std::vector<RiseStep> beam = rise_into({0.2f, 0.3f, 3}, 1.0f);
    std::size_t shoved = beam.size();
    for (std::size_t i = 0; i < beam.size() && shoved == beam.size(); ++i)
        if (beam[i].off > 0.1f) shoved = i;
    bool pinched_before = shoved < beam.size();
    for (std::size_t i = 0; pinched_before && i < shoved; ++i) pinched_before = beam[i].depth <= 0 || beam[i].pinched;
    bool clear_after = shoved < beam.size();
    for (std::size_t i = shoved; clear_after && i < beam.size(); ++i) clear_after = !beam[i].pinched && beam[i].on_lift && beam[i].off > 0.1f + radius;
    const float at = shoved > 0 && shoved < beam.size() ? beam[shoved - 1].depth : 0;
    std::printf("a 0.2 m beam: shoved %.4f m aside at step %zu after the head was %.4f m in (0.1 + radius %.4f), pinched until then %d, clear and on the lift after %d\n",
                static_cast<double>(shoved < beam.size() ? beam[shoved].off : 0), shoved, static_cast<double>(at), static_cast<double>(0.1f + radius), pinched_before ? 1 : 0, clear_after ? 1 : 0);
    JAGE_CHECK(pinched_before && clear_after && at <= 0.1f + radius + 0.02f && at > 0.1f + radius - 0.03f);
}

// Acceptance (D16 area 7): a rewound pose and rewound queries follow a body whose centre of mass is off its origin and a rotated compound.
JAGE_TEST(history, rewound_poses_and_queries_follow_the_centre_of_mass_and_compound_shapes) {
    e::World w;
    const e::Entity s = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(s)->gravity = {0, 0, 0};
    // a 2 x 1 x 1 plank turned a quarter about z with its centre of mass 0.5 m below its origin: it covers x +-0.5, y +-1, z +-0.5
    const e::Entity plank = solid(w, {0, 0, 0}, {2, 1, 1}, {0, 0, 0.70710678f, 0.70710678f});
    w.add(plank, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(plank)->center_of_mass = {0, -0.5f, 0};
    w.get<p::RigidBody>(plank)->linear_velocity = {6, 0, 0};
    w.get<p::RigidBody>(plank)->linear_damping = 0;
    // a raft turned a quarter about y with two 1 m crates 4 m apart: they stand at z 32 and 28
    const e::Entity raft = w.create<Transform, p::RigidBody>();
    w.get<Transform>(raft)->position = {0, 0, 30};
    w.get<Transform>(raft)->rotation = {0, 0.70710678f, 0, 0.70710678f};
    w.get<p::RigidBody>(raft)->linear_velocity = {6, 0, 0};
    w.get<p::RigidBody>(raft)->linear_damping = 0;
    const e::Entity crate_a = solid(w, {-2, 0, 0}, {1, 1, 1}), crate_b = solid(w, {2, 0, 0}, {1, 1, 1});
    JAGE_CHECK(e::set_parent(w, crate_a, raft) && e::set_parent(w, crate_b, raft));
    jage::sim::Simulation sim(w, 30);
    Transform plank_then, raft_then;
    for (int step = 1; step <= 30; ++step) {
        (void)sim.run(1);
        if (step == 20) { plank_then = *w.get_read<Transform>(plank); raft_then = *w.get_read<Transform>(raft); }
    }
    JAGE_CHECK(near(plank_then.position.x, 4, 1e-3f) && near(raft_then.position.x, 4, 1e-3f));
    p::Vec3 at;
    p::Quat q;
    JAGE_CHECK(p::history_pose(w, 20, plank, at, q) && near(at.x, plank_then.position.x, 1e-4f) && near(at.y, plank_then.position.y, 1e-4f) && near(at.z, plank_then.position.z, 1e-4f));
    JAGE_CHECK(near(q.z, plank_then.rotation.z, 1e-4f) && near(q.w, plank_then.rotation.w, 1e-4f));
    JAGE_CHECK(p::history_pose(w, 20, raft, at, q) && near(at.x, raft_then.position.x, 1e-4f) && near(at.z, 30, 1e-4f) && near(q.y, raft_then.rotation.y, 1e-4f));
    p::Hit h;
    // the plank's top is at y 1 over x 3.5 to 4.5; a frame at its origin instead of its centre of mass moves that by half a metre
    JAGE_CHECK(p::rewind_raycast(w, 20, {4.4f, 5, 0}, {0, -1, 0}, 10, h) && h.body == plank && near(h.distance, 4, 1e-3f) && near(h.normal.y, 1, 1e-3f));
    JAGE_CHECK(p::rewind_raycast(w, 20, {3.6f, 5, 0}, {0, -1, 0}, 10, h) && h.body == plank && near(h.distance, 4, 1e-3f));
    JAGE_CHECK(!p::rewind_raycast(w, 20, {4.6f, 5, 0}, {0, -1, 0}, 10, h) && !p::rewind_raycast(w, 20, {3.4f, 5, 0}, {0, -1, 0}, 10, h));
    p::QueryShape probe;
    probe.size = {0.2f, 0.2f, 0.2f};
    JAGE_CHECK(p::rewind_overlap(w, 20, probe, {4.3f, 0.9f, 0}).size() == 1 && p::rewind_overlap(w, 20, probe, {4.7f, 0.9f, 0}).empty() && p::rewind_overlap(w, 20, probe, {3.7f, 0.9f, 0}).size() == 1);
    // the crates sit at z 32 and 28 whatever order they were made in, and nothing stands between them
    JAGE_CHECK(p::rewind_raycast(w, 20, {4, 5, 32}, {0, -1, 0}, 10, h) && h.entity == crate_a && h.body == raft && near(h.distance, 4.5f, 1e-3f));
    JAGE_CHECK(p::rewind_raycast(w, 20, {4, 5, 28}, {0, -1, 0}, 10, h) && h.entity == crate_b && h.body == raft);
    JAGE_CHECK(!p::rewind_raycast(w, 20, {4, 5, 30}, {0, -1, 0}, 10, h));
    JAGE_CHECK(p::rewind_overlap(w, 20, probe, {4, 0, 32}).size() == 1 && p::rewind_overlap(w, 20, probe, {4, 0, 30}).empty());
}

// Acceptance (D16 area 7): a one-second ring of body poses at the simulation's rate; rewound queries see bodies where they stood.
JAGE_TEST(history, rewound_queries_see_bodies_where_they_stood) {
    e::World w;
    const e::Entity s = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(s)->gravity = {0, 0, 0};
    const e::Entity ball = solid(w, {0, 0, 0}, {1, 1, 1});
    w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
    w.add(ball, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(ball)->linear_velocity = {6, 0, 0};
    w.get<p::RigidBody>(ball)->linear_damping = 0;
    {
        jage::sim::Simulation sim(w, 30);
        (void)sim.run(45);
        JAGE_CHECK(p::history_newest(w) == 45 && p::history_oldest(w) == 16);
        p::Vec3 at;
        p::Quat q;
        JAGE_CHECK(p::history_pose(w, 20, ball, at, q) && near(at.x, 4, 1e-3f));
        p::Hit h;
        JAGE_CHECK(p::rewind_raycast(w, 20, {4, 5, 0}, {0, -1, 0}, 10, h) && h.body == ball && near(h.distance, 4.5f, 1e-3f));
        JAGE_CHECK(!p::raycast(w, {4, 5, 0}, {0, -1, 0}, 10, h));
        p::QueryShape probe;
        probe.size = {0.5f, 0.5f, 0.5f};
        JAGE_CHECK(p::rewind_overlap(w, 20, probe, {4, 0, 0}).size() == 1 && p::overlap(w, probe, {4, 0, 0}).empty());
        JAGE_CHECK(!p::rewind_raycast(w, 10, {2, 5, 0}, {0, -1, 0}, 10, h));
    }
}

namespace {

// rays, sweeps and rewound rays from `far` past a 0.5 m ball, overlaps beside it: the hits, the worst errors, a hash of every hit
struct FarRun {
    int rays = 0, sweeps = 0, rewound = 0, all = 0, touching = 0, apart = 0;
    bool order = false;  // a twin ball and a wall behind: the lower id first, the wall last
    double ray_error = 0, sweep_error = 0, rewound_error = 0;
    std::uint64_t hash = 0;
};
FarRun far_run(unsigned workers, p::Vec3 c, double far) {
    start_jobs(workers);
    FarRun out;
    {
        e::World w;
        w.get<p::PhysicsSettings>(steps_on_jobs(w))->gravity = {0, 0, 0};
        const e::Entity ball = solid(w, c, {1, 1, 1});
        w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
        w.add(ball, e::type_id<p::RigidBody>());
        jage::sim::Simulation sim(w, 30);
        (void)sim.run(3);
        p::QueryShape probe;
        probe.size = {0.2f, 0.2f, 0.2f};
        const double cx = static_cast<double>(c.x), cz = static_cast<double>(c.z);
        for (int k = 0; k < 64; ++k) {
            const double a = static_cast<double>(k) * 0.09817477042468103, dx = std::cos(a), dz = std::sin(a);
            const p::Vec3 from{static_cast<float>(cx - dx * far - dz * 0.35), c.y, static_cast<float>(cz - dz * far + dx * 0.35)};
            const p::Vec3 dir{static_cast<float>(dx), 0, static_cast<float>(dz)};
            // the distance to a ball of `r` about c along the ray as given, in double
            const auto due = [&](double r) {
                const double ex = static_cast<double>(dir.x), ez = static_cast<double>(dir.z), n = std::sqrt(ex * ex + ez * ez), ux = ex / n, uz = ez / n;
                const double mx = cx - static_cast<double>(from.x), mz = cz - static_cast<double>(from.z), t = mx * ux + mz * uz, q = mx * mx + mz * mz - t * t;
                return t - std::sqrt(r * r - q);
            };
            const float reach = static_cast<float>(far + 100);
            p::Hit h;
            const auto count = [&](bool met, double r, int& n, double& error) {
                if (!met || h.entity != ball) return;
                ++n;
                error = std::max(error, std::fabs(static_cast<double>(h.distance) - due(r)));
                out.hash = jage::core::xxh64(&h.distance, sizeof h.distance, jage::core::xxh64(&h.point, sizeof h.point, out.hash));
            };
            count(p::raycast(w, from, dir, reach, h), 0.5, out.rays, out.ray_error);
            const std::vector<p::Hit> every = p::raycast_all(w, from, dir, reach);
            out.all += every.size() == 1 && every[0].entity == ball ? 1 : 0;
            count(p::sweep(w, probe, from, dir, reach, h), 0.6, out.sweeps, out.sweep_error);
            count(p::rewind_raycast(w, 2, from, dir, reach, h), 0.5, out.rewound, out.rewound_error);
            const p::Vec3 in{static_cast<float>(cx + dx * 0.59), c.y, static_cast<float>(cz + dz * 0.59)}, off{static_cast<float>(cx + dx * 0.61), c.y, static_cast<float>(cz + dz * 0.61)};
            out.touching += p::overlap(w, probe, in).size() == 1 && p::rewind_overlap(w, 2, probe, in).size() == 1 ? 1 : 0;
            out.apart += p::overlap(w, probe, off).empty() && p::rewind_overlap(w, 2, probe, off).empty() ? 1 : 0;
        }
        const e::Entity twin = solid(w, c, {1, 1, 1}), wall = solid(w, {c.x + 2.5f, c.y, c.z}, {1, 4, 4});
        w.get<p::Collider>(twin)->shape = p::ShapeKind::Sphere;
        p::sync(w);
        const p::Vec3 from{static_cast<float>(cx - far), c.y, static_cast<float>(cz + 0.35)};
        p::Hit h, s;
        const std::vector<p::Hit> every = p::raycast_all(w, from, {1, 0, 0}, static_cast<float>(far + 100));
        out.order = p::raycast(w, from, {1, 0, 0}, static_cast<float>(far + 100), h) && h.entity == ball && p::sweep(w, probe, from, {1, 0, 0}, static_cast<float>(far + 100), s) &&
                    s.entity == ball && every.size() == 3 && every[0].entity == ball && every[1].entity == twin && every[2].entity == wall && every[0].distance == every[1].distance;
        for (const p::Hit& x : every) out.hash = jage::core::xxh64(&x.distance, sizeof x.distance, jage::core::xxh64(&x.point, sizeof x.point, out.hash));
    }
    jage::jobs::stop();
    return out;
}

}  // namespace

namespace {
// A bumpy 6 x 6 m mesh sheet of 1 m cells, the cells' diagonals alternating; its points in the sheet's frame.
struct Sheet {
    std::vector<p::Vec3> points;
    std::vector<std::uint32_t> indices;
};
float sheet_height(int i, int k) { return 0.25f * static_cast<float>((i * k + i) % 3); }
Sheet sheet() {
    Sheet s;
    for (int k = 0; k <= 6; ++k)
        for (int i = 0; i <= 6; ++i) s.points.push_back({static_cast<float>(i), sheet_height(i, k), static_cast<float>(k)});
    const auto at = [](int i, int k) { return static_cast<std::uint32_t>(k * 7 + i); };
    for (int k = 0; k < 6; ++k)
        for (int i = 0; i < 6; ++i) {
            const std::uint32_t a = at(i, k), b = at(i + 1, k), c = at(i + 1, k + 1), d = at(i, k + 1);
            if ((i + k) % 2 == 0) s.indices.insert(s.indices.end(), {a, c, b, a, d, c});
            else s.indices.insert(s.indices.end(), {a, d, b, b, d, c});
        }
    return s;
}
// Points of the sheet's frame exactly on its inner vertices and on its inner edges, at a quarter, half and three quarters.
std::vector<p::Vec3> edge_points() {
    std::vector<p::Vec3> out;
    const auto on = [&](int i0, int k0, int i1, int k1, float f) {
        const float h0 = sheet_height(i0, k0), h1 = sheet_height(i1, k1);
        out.push_back({static_cast<float>(i0) + f * static_cast<float>(i1 - i0), h0 + f * (h1 - h0), static_cast<float>(k0) + f * static_cast<float>(k1 - k0)});
    };
    for (int k = 0; k < 6; ++k)
        for (int i = 0; i < 6; ++i) {
            if (i > 0 && k > 0) on(i, k, i, k, 0);
            for (const float f : {0.25f, 0.5f, 0.75f}) {
                if (k > 0) on(i, k, i + 1, k, f);
                if (i > 0) on(i, k, i, k + 1, f);
                if ((i + k) % 2 == 0) on(i, k, i + 1, k + 1, f);
                else on(i + 1, k, i, k + 1, f);
            }
        }
    return out;
}
}  // namespace

// Acceptance: rays exactly through the shared edges and vertices of a mesh and of a height field, straight down and slanted, at the
// origin and 5 km out, hit it exactly once, and a short ray from 0.9 m over the hit down 1.8 m hits it where the long ray did.
JAGE_TEST(queries, rays_through_shared_edges_and_vertices_of_a_mesh_and_a_height_field_hit_once) {
    const Sheet s = sheet();
    std::vector<float> heights;
    for (int k = 0; k < 8; ++k)
        for (int i = 0; i < 8; ++i) heights.push_back(sheet_height(i, k));
    for (const p::ShapeKind kind : {p::ShapeKind::Mesh, p::ShapeKind::Heightfield})
        for (const p::Vec3 place : {p::Vec3{0, 0, 0}, p::Vec3{5000, 80, -12000}})
            for (const float turn : {0.0f, 30.0f}) {
                e::World w;
                p::link_physics_components();
                const double c = std::cos(static_cast<double>(turn) * 3.141592653589793 / 180), sn = std::sin(static_cast<double>(turn) * 3.141592653589793 / 180);
                const e::Entity m = w.create<Transform, p::Collider>();
                // a height field is centred on its entity: 8 x 8 samples 1 m apart put its corner 3.5 m back
                const double half = kind == p::ShapeKind::Heightfield ? 3.5 : 0.0;
                w.get<Transform>(m)->position = {static_cast<float>(static_cast<double>(place.x) + half * (c + sn)), place.y, static_cast<float>(static_cast<double>(place.z) + half * (c - sn))};
                w.get<Transform>(m)->rotation = {0, std::sin(turn * 3.14159265f / 360.0f), 0, std::cos(turn * 3.14159265f / 360.0f)};
                w.get<p::Collider>(m)->shape = kind;
                w.get<p::Collider>(m)->size = {1, 1, 1};
                if (kind == p::ShapeKind::Mesh) p::set_shape_data(w, m, {s.points, s.indices, {}, 0, 1});
                else p::set_shape_data(w, m, {{}, {}, heights, 8, 1});
                p::sync(w);
                int rays = 0, missed = 0, twice = 0, short_missed = 0;
                for (const p::Vec3 l : edge_points())
                    for (const p::Vec3 dir : {p::Vec3{0, -1, 0}, p::Vec3{0.25f, -1, 0.125f}}) {
                        const double lx = static_cast<double>(l.x), lz = static_cast<double>(l.z);
                        const p::Vec3 on{static_cast<float>(static_cast<double>(place.x) + lx * c + lz * sn), place.y + l.y, static_cast<float>(static_cast<double>(place.z) - lx * sn + lz * c)};
                        const float up = 400 - on.y;
                        const p::Vec3 from{on.x - dir.x * up, 400, on.z - dir.z * up};
                        ++rays;
                        const std::vector<p::Hit> all = p::raycast_all(w, from, dir, 800);
                        p::Hit first, again;
                        if (all.empty() || !p::raycast(w, from, dir, 800, first)) {
                            if (missed++ < 4) std::printf("  missed (%.5f, %.5f) dir (%.3f, %.3f, %.3f) through (%.5f, %.5f, %.5f)\n", lx, lz, static_cast<double>(dir.x), static_cast<double>(dir.y), static_cast<double>(dir.z), static_cast<double>(on.x), static_cast<double>(on.y), static_cast<double>(on.z));
                            continue;
                        }
                        if (all.size() != 1 && twice++ < 4) std::printf("  %zu hits at (%.5f, %.5f) dir (%.3f, %.3f, %.3f)\n", all.size(), lx, lz, static_cast<double>(dir.x), static_cast<double>(dir.y), static_cast<double>(dir.z));
                        const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
                        const p::Vec3 o{first.point.x - 0.9f * dir.x / len, first.point.y - 0.9f * dir.y / len, first.point.z - 0.9f * dir.z / len};
                        const bool hit_again = p::raycast(w, o, dir, 1.8f, again);
                        if ((!hit_again || !near(again.point.y, first.point.y, 1e-3f)) && short_missed++ < 4)
                            std::printf("  short ray at (%.5f, %.5f) dir (%.3f, %.3f, %.3f): long hit (%.5f, %.5f, %.5f), short %d (%.5f, %.5f, %.5f)\n", lx, lz, static_cast<double>(dir.x), static_cast<double>(dir.y), static_cast<double>(dir.z),
                                        static_cast<double>(first.point.x), static_cast<double>(first.point.y), static_cast<double>(first.point.z), hit_again ? 1 : 0, static_cast<double>(again.point.x), static_cast<double>(again.point.y), static_cast<double>(again.point.z));
                    }
                std::printf("%s at (%.0f, %.0f) turned %.0f degrees: %d rays, %d missed, %d hit twice, %d short rays missed\n", kind == p::ShapeKind::Mesh ? "mesh" : "height field",
                            static_cast<double>(place.x), static_cast<double>(place.z), static_cast<double>(turn), rays, missed, twice, short_missed);
                JAGE_CHECK(missed == 0 && twice == 0 && short_missed == 0);
            }
}

// Acceptance: in a body 300 m wide, as a block's statics are, a ray down from 400 m and one from 0.9 m over its hit down 1.8 m agree
// within 1 mm at a tilted capsule's rim, and the short one never misses there.
JAGE_TEST(queries, a_long_and_a_short_ray_agree_at_a_capsules_rim_in_a_wide_compound) {
    e::World w;
    p::link_physics_components();
    const p::Vec3 place{5000, 80, -12000};
    const p::Quat tilt{-0.026003f, 0.105013f, 0.003f, 0.994126f};
    const float radius = 0.9265f, height = 15.13f;
    const e::Entity body = w.create<Transform, p::RigidBody>();
    w.get<Transform>(body)->position = place;
    w.get<p::RigidBody>(body)->motion = p::MotionType::Static;
    const e::Entity tree = solid(w, {0, 0, 0}, {2 * radius, height, 2 * radius}, tilt);
    w.get<p::Collider>(tree)->shape = p::ShapeKind::Capsule;
    JAGE_CHECK(e::set_parent(w, tree, body));
    JAGE_CHECK(e::set_parent(w, solid(w, {-300, 100, 0}, {2, 400, 2}), body));
    p::sync(w);
    // the capsule's axis in world space, in double: q (0, 1, 0) q*
    const double qx = static_cast<double>(tilt.x), qy = static_cast<double>(tilt.y), qz = static_cast<double>(tilt.z), qw = static_cast<double>(tilt.w);
    const double n = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    const double ax = 2 * (qx * qy - qw * qz) / (n * n), az = 2 * (qy * qz + qw * qx) / (n * n), half = static_cast<double>(height) / 2 - static_cast<double>(radius);
    // how far a vertical line passes outside the capsule (negative: through it)
    const auto gap = [&](double x, double z) {
        const double dx = x - static_cast<double>(place.x), dz = z - static_cast<double>(place.z);
        const double s = std::clamp((dx * ax + dz * az) / (ax * ax + az * az), -half, half);
        return std::hypot(dx - s * ax, dz - s * az) - static_cast<double>(radius);
    };
    int rays = 0, missed = 0, off = 0;
    double widest = 0, worst = 0;
    for (int i = -300; i <= 300; ++i)
        for (int k = -300; k <= 300; ++k) {
            const float x = place.x + 0.005f * static_cast<float>(i), z = place.z + 0.005f * static_cast<float>(k);
            p::Hit far, short_hit;
            if (!p::raycast(w, {x, 400, z}, {0, -1, 0}, 800, far)) continue;
            ++rays;
            const bool hit = p::raycast(w, {x, far.point.y + 0.9f, z}, {0, -1, 0}, 1.8f, short_hit);
            if (hit) {
                const double dy = std::fabs(static_cast<double>(short_hit.point.y) - static_cast<double>(far.point.y));
                worst = std::max(worst, dy);
                if (dy > 1e-3) ++off;
                continue;
            }
            ++missed;
            widest = std::max(widest, std::fabs(gap(static_cast<double>(x), static_cast<double>(z))));
        }
    std::printf("capsule rim: %d rays hit; %d short rays missed, all within %.4f mm of the rim; %d hit more than 1 mm off, worst %.3f mm\n", rays, missed, widest * 1e3, off, worst * 1e3);
    JAGE_CHECK(rays > 50000 && missed == 0 && off == 0);
}

// Acceptance: long rays, sweeps and rewound rays meet a small ball within 1 cm at the origin and the corner, alike on 1 and 4 workers.
JAGE_TEST(queries, long_shots_meet_a_small_ball_at_the_origin_and_at_the_corner) {
    for (const p::Vec3 c : {p::Vec3{12.345f, 1.5f, -23.456f}, p::Vec3{8012.345f, 1.5f, -8023.456f}})
        for (const double far : {100.0, 3000.0, 16000.0}) {
            const FarRun one = far_run(1, c, far), four = far_run(4, c, far);
            std::printf("ball at (%.0f, %.0f) from %.0f m: rays %d, all %d, sweeps %d, rewound %d of 64; worst error %.3f / %.3f / %.3f mm; overlaps %d in, %d off; order %d\n",
                        static_cast<double>(c.x), static_cast<double>(c.z), far, one.rays, one.all, one.sweeps, one.rewound, one.ray_error * 1e3, one.sweep_error * 1e3,
                        one.rewound_error * 1e3, one.touching, one.apart, one.order ? 1 : 0);
            JAGE_CHECK(one.rays == 64 && one.all == 64 && one.sweeps == 64 && one.rewound == 64);
            JAGE_CHECK(one.ray_error < 0.01 && one.sweep_error < 0.01 && one.rewound_error < 0.01);
            JAGE_CHECK(one.touching == 64 && one.apart == 64 && one.order);
            JAGE_CHECK(one.hash == four.hash);
        }
}

JAGE_TEST(history, a_falling_positioned_root_keeps_its_motion_across_a_rebase) {
    namespace g = jage::core::geo;
    using jage::geo::WorldPosition;
    const auto run = [](bool move) {
        e::World w;
        const auto ball = solid(w, {}, {1, 1, 1});
        w.add(ball, e::type_id<p::RigidBody>());
        w.add(ball, e::type_id<WorldPosition>());
        const jage::core::Vec3d start{6378137, 0, 0};
        const auto frame = g::enu_frame_at(start);
        w.get<WorldPosition>(ball)->ecef = g::from_local(frame, {0, 40, 0});
        jage::sim::Simulation sim(w, 60);
        jage::geo::FloatingOrigin origin(sim, start, 1000);
        origin.sync_transforms();
        (void)sim.run(30);
        const auto height = [&] { return g::to_local(frame, w.get_read<WorldPosition>(ball)->ecef).y; };
        JAGE_CHECK(height() < 39 && height() > 38);
        if (move) origin.request(g::from_local(frame, {128, 0, 0}));
        (void)sim.run(30);
        const double fallen = height();
        JAGE_CHECK(fallen < 36 && fallen > 34);
        w.get<WorldPosition>(ball)->ecef = g::from_local(frame, {0, 80, 0});
        (void)sim.run(1);
        JAGE_CHECK(height() > 79 && height() < 80);
        return fallen;
    };
    JAGE_CHECK(std::abs(run(true) - run(false)) < 0.001);
}

// Acceptance: a floating origin's move is no motion: a ball on a kinematic deck driven at 2 m/s moves as in the run without the move, and a
// rewound ray from before the move hits the ball where it lay, in the new frame.
JAGE_TEST(history, a_floating_origin_move_maps_bodies_velocities_and_the_history) {
    struct Run { float carried = 0, hit = 0; bool rewound = false; };
    const auto run = [](bool move) {
        e::World w;
        const e::Entity origin = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        jage::scene::OriginWatch watch(w);
        (void)watch.moved();
        const e::Entity deck = solid(w, {999, 0, 0}, {40, 1, 4});
        w.add(deck, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(deck)->motion = p::MotionType::Kinematic;
        const e::Entity ball = solid(w, {999, 1, 0}, {1, 1, 1});
        w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
        w.add(ball, e::type_id<p::RigidBody>());
        jage::sim::Simulation sim(w, 30);
        p::Vec3 along{1, 0, 0};
        const auto step = [&] {
            jage::scene::Transform& t = *w.get<jage::scene::Transform>(deck);
            t.position = {t.position.x + along.x * (2.0f / 30.0f), t.position.y + along.y * (2.0f / 30.0f), t.position.z + along.z * (2.0f / 30.0f)};
            (void)sim.run(1);
        };
        for (int i = 0; i < 60; ++i) step();
        p::Vec3d hist_before{};
        p::Quat hist_rot_before{};
        JAGE_CHECK(p::history_pose_world(w, 59, ball, hist_before, hist_rot_before));
        p::Vec3 lay = w.get_read<jage::scene::Transform>(ball)->position, above{lay.x, lay.y + 4, lay.z}, down{0, -1, 0};
        if (move) {
            // the origin 1 km east and every root in the new frame, as geo-origin writes them; the drive turns with the frame
            w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
            (void)watch.moved();
            above = watch.map(above);
            down = watch.map_direction(down);
            along = watch.map_direction(along);
            lay = watch.map(lay);
            for (const e::Entity x : {deck, ball}) {
                jage::scene::Transform& t = *w.get<jage::scene::Transform>(x);
                t.position = watch.map(t.position);
                t.rotation = watch.map_rotation(t.rotation);
            }
        }
        step();
        p::Vec3d hist_after{};
        p::Quat hist_rot_after{};
        JAGE_CHECK(p::history_pose_world(w, 59, ball, hist_after, hist_rot_after));
        JAGE_CHECK(hist_after.x == hist_before.x && hist_after.y == hist_before.y && hist_after.z == hist_before.z);
        Run out;
        p::Hit h;
        out.rewound = p::rewind_raycast(w, 59, above, down, 10, h) && h.body == ball;
        out.hit = h.distance;
        for (int i = 0; i < 9; ++i) step();
        const p::Vec3 now = w.get_read<jage::scene::Transform>(ball)->position;
        out.carried = (now.x - lay.x) * along.x + (now.y - lay.y) * along.y + (now.z - lay.z) * along.z;
        return out;
    };
    const Run still = run(false), moved = run(true);
    std::printf("origin move: the ball on a deck at 2 m/s carried %.4f m over 10 steps, %.4f m without the move; a rewound ray from before %s it at %.4f m\n",
                static_cast<double>(moved.carried), static_cast<double>(still.carried), moved.rewound ? "hits" : "misses", static_cast<double>(moved.hit));
    JAGE_CHECK(std::fabs(moved.carried - still.carried) < 2e-3f && moved.rewound && near(moved.hit, still.hit, 5e-3f) && still.rewound);
}

// Acceptance (manual 35, "Ground heights"): a height field gives its surface at each cell's centre and hides what stands on it, a box
// where no height field lies gives its top, no ground gives NaN, the range clamps; triggers and moving bodies are no ground
JAGE_TEST(queries, static_ground_heights_read_the_height_field_then_the_other_static_bodies) {
    e::World w;
    p::link_physics_components();
    const e::Entity field = w.create<Transform, p::Collider>();
    w.get<Transform>(field)->position = {8, 1, 8};
    w.get<p::Collider>(field)->shape = p::ShapeKind::Heightfield;
    std::vector<float> heights;
    for (int k = 0; k < 17; ++k) for (int i = 0; i < 17; ++i) heights.push_back(0.25f * static_cast<float>(i));
    p::set_shape_data(w, field, {{}, {}, heights, 17, 1});
    const auto block = [&](p::Vec3 at, p::Vec3 size) {
        const e::Entity b = w.create<Transform, p::Collider>();
        w.get<Transform>(b)->position = at;
        w.get<p::Collider>(b)->shape = p::ShapeKind::Box;
        w.get<p::Collider>(b)->size = size;
        return b;
    };
    (void)block({4, 6, 4}, {4, 1, 4});
    const e::Entity pier = block({24, 2, 8}, {8, 1, 4});
    w.get<p::Collider>(block({24, 5, 2}, {8, 1, 4}))->trigger = true;
    const e::Entity crate = w.create<Transform, p::Collider, p::RigidBody>();
    w.get<Transform>(crate)->position = {24, 5, 14};
    w.get<p::Collider>(crate)->shape = p::ShapeKind::Box;
    w.get<p::Collider>(crate)->size = {8, 1, 2};
    p::sync(w);
    std::vector<p::GroundBox> boxes;
    const std::uint64_t seen = p::static_ground_changes(w, 0, boxes);
    JAGE_CHECK(seen > 0 && !boxes.empty() && p::static_ground_changes(w, seen, boxes) == seen && boxes.empty());
    std::vector<float> out(64 * 64);
    p::static_ground_heights(w, 0, 0, 0.5f, 64, -1, 10, out);
    int wrong = 0, open = 0;
    for (int k = 0; k < 64; ++k)
        for (int i = 0; i < 64; ++i) {
            const float x = 0.5f * static_cast<float>(i) + 0.25f, z = 0.5f * static_cast<float>(k) + 0.25f, y = out[static_cast<std::size_t>(k * 64 + i)];
            const bool on_field = x < 16 && z < 16, on_pier = x > 20 && x < 28 && z > 6 && z < 10;
            if (on_field) wrong += near(y, 1 + 0.25f * x, 1e-3f) ? 0 : 1;
            else if (on_pier) wrong += near(y, 2.5f, 1e-3f) ? 0 : 1;
            else { wrong += std::isnan(y) ? 0 : 1; ++open; }
        }
    std::printf("ground heights: %d of 4096 cells wrong, %d without ground\n", wrong, open);
    JAGE_CHECK(wrong == 0 && open > 2000);
    p::static_ground_heights(w, 0, 0, 0.5f, 64, 2, 3, out);
    JAGE_CHECK(out[0] == 2 && out[31] == 3);
    // a body that moves names where it was and where it is, one that goes where it was
    w.get<Transform>(pier)->position = {24, 2, 40};
    p::sync(w);
    std::uint64_t now = p::static_ground_changes(w, seen, boxes);
    const auto covers = [&](float x, float z) { return std::any_of(boxes.begin(), boxes.end(), [&](const p::GroundBox& b) { return b.lo.x <= x && b.hi.x >= x && b.lo.z <= z && b.hi.z >= z; }); };
    JAGE_CHECK(now > seen && covers(24, 8) && covers(24, 40) && !covers(4, 4));
    w.destroy(pier);
    p::sync(w);
    now = p::static_ground_changes(w, now, boxes);
    JAGE_CHECK(covers(24, 40) && !covers(4, 4) && p::has_static_ground(w));
    // physics made anew never counts on to a number of the world's last physics
    p::release(w);
    JAGE_CHECK(!p::has_static_ground(w));
    p::sync(w);
    JAGE_CHECK(p::static_ground_changes(w, now, boxes) != now && covers(1e6f, 1e6f));
    p::release(w);
}

// Acceptance (manual 35, "Character motor"): a motor of the first version that names no height keeps 1.9063746 m to the bit, in a prefab, a scene,
// an override (onto a prefab without a motor too), a save and a stored world edit; what is made new stands as high as the base figure.
JAGE_TEST(character, files_of_older_versions_keep_the_height_and_the_picture_they_were_made_with) {
    namespace sc = jage::scene;
    namespace json = jage::core::json;
    jage::test::TempDir dir("motor-version-1");
    const auto object = [](const char* id, const char* stable, const std::string& body) {
        return std::string(R"({"id": ")") + id + R"(", "stable": ")" + stable + R"(", "name": ")" + id + "\", " + body + R"(, "children": []})";
    };
    const std::string prefab = dir.child("prefabs/figure"), bare = dir.child("prefabs/bare"), main = dir.child("scenes/main");
    JAGE_CHECK(jage::platform::create_directories(prefab + "/objects") && jage::platform::create_directories(bare + "/objects") && jage::platform::create_directories(main + "/objects"));
    JAGE_CHECK(jage::platform::write_text(prefab + "/scene.json", R"({"format": "jage-scene", "version": 4, "name": "figure", "kind": "prefab", "objects": ["aaaaab"], "next_id": 2})"));
    JAGE_CHECK(jage::platform::write_text(prefab + "/objects/aaaaab.json", object("aaaaab", "a0d10000000000b1", R"("components": {"Transform": {}, "CharacterMotor": {"yaw": 90}})")));
    JAGE_CHECK(jage::platform::write_text(bare + "/scene.json", R"({"format": "jage-scene", "version": 4, "name": "bare", "kind": "prefab", "objects": ["aaaaab"], "next_id": 2})"));
    JAGE_CHECK(jage::platform::write_text(bare + "/objects/aaaaab.json", object("aaaaab", "a0d10000000000b2", R"("components": {"Transform": {}})")));
    JAGE_CHECK(jage::platform::write_text(main + "/scene.json", R"({"format": "jage-scene", "version": 4, "name": "main", "kind": "scene", "objects": ["aaaaab", "aaaaac", "aaaaad", "aaaaae", "aaaaaf", "aaaaag", "aaaaah"], "next_id": 8})"));
    const std::string instance = R"("prefab": {"path": "prefabs/figure", "overrides": {)", placed = R"(}}, "components": {"Transform": {}})";
    const std::pair<const char*, std::string> bodies[] = {
        {"aaaaab", instance + placed},
        {"aaaaac", instance + R"("CharacterMotor/run_speed": 5)" + placed},
        {"aaaaad", R"("components": {"Transform": {}, "CharacterMotor": {"$v": 1, "run_speed": 5}})"},
        {"aaaaae", R"("components": {"Transform": {}, "CharacterMotor": {"height": 1.5}})"},
        {"aaaaaf", R"("components": {"Transform": {}, "CharacterMotor": {"$v": 2, "run_speed": 5}})"},
        {"aaaaag", R"("prefab": {"path": "prefabs/bare", "overrides": {"CharacterMotor/run_speed": 5)" + placed},
        {"aaaaah", R"("components": {"Transform": {}, "CharacterMotor": {"$v": 3, "run_speed": 5}})"}};
    const char* stables[] = {"a0d10000000000c1", "a0d10000000000c2", "a0d10000000000c3", "a0d10000000000c4", "a0d10000000000c5", "a0d10000000000c6", "a0d10000000000c7"};
    for (std::size_t i = 0; i < 7; ++i) JAGE_CHECK(jage::platform::write_text(main + "/objects/" + bodies[i].first + ".json", object(bodies[i].first, stables[i], bodies[i].second)));
    sc::Document figure, plain, scene;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(figure.load(prefab, issues) && plain.load(bare, issues) && scene.load(main, issues));
    const auto heights = [&](const sc::Document& doc, const char* when) {
        sc::Document flat;
        JAGE_CHECK(sc::expand_prefabs(doc, [&](std::string_view path) { return path == "prefabs/figure" ? &figure : path == "prefabs/bare" ? &plain : nullptr; }, flat, issues));
        e::World w;
        p::link_physics_components();
        const sc::Instantiated made = sc::instantiate(flat, w);
        const float want[] = {1.9063746f, 1.9063746f, 1.9063746f, 1.5f, p::kFigureHeight, 1.9063746f, p::kFigureHeight}, run[] = {4, 5, 5, 4, 5, 5, 5};
        for (std::size_t i = 0; i < 7; ++i) {
            const auto it = made.entities.find(sc::LocalId::parse(bodies[i].first));
            const p::CharacterMotor* m = it != made.entities.end() ? w.get_read<p::CharacterMotor>(it->second) : nullptr;
            JAGE_CHECK(m != nullptr);
            if (m == nullptr) continue;
            std::printf("%s %s: height %.7f, wanted %.7f\n", when, bodies[i].first, static_cast<double>(m->height), static_cast<double>(want[i]));
            JAGE_CHECK(std::bit_cast<std::uint32_t>(m->height) == std::bit_cast<std::uint32_t>(want[i]) && m->run_speed == run[i] && m->yaw == (i < 2 ? 90.0f : 0.0f));
            JAGE_CHECK(m->drawn_on_ground == (i == 6));  // a file up to version 2 keeps its picture
        }
    };
    heights(scene, "read");
    // an edit of another field and a save bring the text to today's version, the height in it
    JAGE_CHECK(sc::apply(scene, sc::cmd_set_property(sc::LocalId::parse("aaaaad"), "CharacterMotor", "walk_speed", json::Value(1.5))).ok);
    JAGE_CHECK(scene.save(dir.child("scenes/saved"), issues, false));
    sc::Document again;
    JAGE_CHECK(again.load(dir.child("scenes/saved"), issues) && issues.empty());
    heights(again, "saved");
    jage::persist::EntityRecord record;
    record.components.push_back({"CharacterMotor", 1, json::Value(json::Object{{"yaw", json::Value(90.0)}}), true});
    jage::persist::MigrationReport report;
    e::World w;
    const e::Entity body = w.create();
    JAGE_CHECK(jage::persist::apply_record(w, body, record, report) && report.migrated == 1 && report.issues.empty());
    const p::CharacterMotor* m = w.get_read<p::CharacterMotor>(body);
    std::printf("save: height %.7f\n", m != nullptr ? static_cast<double>(m->height) : 0.0);
    JAGE_CHECK(m != nullptr && std::bit_cast<std::uint32_t>(m->height) == std::bit_cast<std::uint32_t>(1.9063746f) && !m->drawn_on_ground);
    // a stored world edit: an older build's names no version, this build's does
    jage::persist::KvStore store;
    std::string error;
    JAGE_CHECK(store.open(dir.child("world"), error));
    jage::persist::Edit spawn;
    spawn.chunk = "main";
    spawn.kind = jage::persist::EditKind::Spawn;
    spawn.value = json::Value(json::Object{{"components", json::Value(json::Object{{"CharacterMotor", json::Value(json::Object{{"yaw", json::Value(90.0)}})}})}});
    spawn.stable = 0xe1;
    spawn.sequence = 1;
    JAGE_CHECK(store.put("journal/main/0000000000000001", jage::persist::encode_edit(spawn), error));
    jage::persist::Journal journal(store);
    spawn.stable = 0xe2;
    jage::persist::stamp_edit(spawn);
    JAGE_CHECK(journal.append(spawn, error) && spawn.sequence == 2);
    for (const jage::persist::Edit& edit : journal.edits("main")) {
        JAGE_CHECK(jage::persist::apply_edit(w, edit, error));
        const p::CharacterMotor* spawned = w.get_read<p::CharacterMotor>(e::find_stable(w, edit.stable));
        const float want = edit.sequence == 1 ? 1.9063746f : p::kFigureHeight;
        std::printf("stored edit %d: height %.7f, wanted %.7f\n", static_cast<int>(edit.sequence), spawned != nullptr ? static_cast<double>(spawned->height) : 0.0, static_cast<double>(want));
        JAGE_CHECK(spawned != nullptr && std::bit_cast<std::uint32_t>(spawned->height) == std::bit_cast<std::uint32_t>(want) && spawned->drawn_on_ground == (edit.sequence == 2));
    }
    JAGE_CHECK(p::CharacterMotor{}.height == 1.73f && p::CharacterMotor{}.drawn_on_ground);
}
