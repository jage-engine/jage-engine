#include "jage/physics/plane.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"

namespace jage::physics {
namespace {
Vec3 xy(schema::Vec2 point) { return {point.x, point.y, 0}; }

QueryShape shape_2d(Shape2D kind, schema::Vec2 size) {
    const auto type = kind == Shape2D::Box ? QueryShapeKind::Box : kind == Shape2D::Circle ? QueryShapeKind::Sphere : QueryShapeKind::Capsule;
    return {type, {size.x, kind == Shape2D::Circle ? size.x : size.y, 1}, {}};
}
}  // namespace

Collider collider_2d(Shape2D kind, schema::Vec2 size, schema::Vec2 center) {
    Collider c;
    c.shape = kind == Shape2D::Box ? ShapeKind::Box : kind == Shape2D::Circle ? ShapeKind::Sphere : ShapeKind::Capsule;
    c.size = shape_2d(kind, size).size;
    c.center = xy(center);
    return c;
}

bool raycast_2d(ecs::World& world, schema::Vec2 origin, schema::Vec2 direction, float distance, Hit& hit, QueryFilter filter) {
    filter.plane_2d = true;
    return raycast(world, xy(origin), xy(direction), distance, hit, filter);
}

bool sweep_2d(ecs::World& world, Shape2D kind, schema::Vec2 size, schema::Vec2 origin, schema::Vec2 direction, float distance, Hit& hit, QueryFilter filter) {
    filter.plane_2d = true;
    return sweep(world, shape_2d(kind, size), xy(origin), xy(direction), distance, hit, filter);
}

std::vector<Hit> overlap_2d(ecs::World& world, Shape2D kind, schema::Vec2 size, schema::Vec2 center, QueryFilter filter) {
    filter.plane_2d = true;
    return overlap(world, shape_2d(kind, size), xy(center), filter);
}

PlatformReport run_platform_scene(std::uint32_t parallel_bodies) {
    JAGE_PROFILE_ZONE("physics.platform-2d", "physics");
    link_physics_components();
    ecs::World w;
    using scene::Transform;
    const ecs::TypeId settings[] = {ecs::type_id<PhysicsSettings>()};
    w.get<PhysicsSettings>(w.create(settings))->parallel_bodies = parallel_bodies;
    const auto box = [&](Vec3 at, schema::Vec2 size) {
        const ecs::TypeId types[] = {ecs::type_id<Transform>(), ecs::type_id<Collider>(), ecs::type_id<Body2D>()};
        const auto e = w.create(types);
        w.get<Transform>(e)->position = at;
        *w.get<Collider>(e) = collider_2d(Shape2D::Box, size);
        return e;
    };
    const auto floor = box({0, -0.5f, 0}, {6, 1});
    const auto ledge = box({0, 1.4f, -2}, {2, 0.2f});
    w.get<Body2D>(ledge)->one_way = true;
    const auto ramp = box({4.5f, 0, 0}, {3.5f, 1});
    w.get<Transform>(ramp)->rotation = {0, 0, 0.16018224f, 0.98708746f};
    const ecs::TypeId root[] = {ecs::type_id<Transform>(), ecs::type_id<RigidBody>(), ecs::type_id<Body2D>()};
    const auto tiles = w.create(root);
    w.get<RigidBody>(tiles)->motion = MotionType::Static;
    for (int i = 0; i < 6; ++i) {
        const auto tile = box({6.5f + static_cast<float>(i), 0.5f, 0}, {1, 1});
        if (!ecs::set_parent(w, tile, tiles)) return {};
    }
    const auto ball = box({-2, 4, 3}, {1, 1});
    w.add(ball, ecs::type_id<RigidBody>());
    w.get<Collider>(ball)->shape = ShapeKind::Sphere;
    w.get<RigidBody>(ball)->allow_sleep = false;
    w.get<RigidBody>(ball)->linear_velocity.z = 5;
    const ecs::TypeId hero_types[] = {ecs::type_id<Transform>(), ecs::type_id<CharacterMotor>(), ecs::type_id<Body2D>()};
    const auto hero = w.create(hero_types);
    w.get<Transform>(hero)->position = {0, 0.025f, 7};
    w.get<CharacterMotor>(hero)->jump_height = 2.4f;
    PlatformReport report;
    sync(w);
    constexpr float dt = 1.0f / 60;
    for (int tick = 0; tick < 300; ++tick) {
        MotorInput input;
        input.x = tick >= 145 && tick < 287 ? 1.0f : 0.0f;
        input.jump = tick == 4;
        w.get<Body2D>(hero)->drop_through = tick >= 90 && tick < 110;
        if (!motor_step(w, hero, input, dt)) { release(w); return {}; }
        step(w, dt);
        const auto& motor = *w.get_read<CharacterMotor>(hero);
        const auto pos = w.get_read<Transform>(hero)->position;
        if (tick < 90) report.peak = std::max(report.peak, pos.y);
        if (tick >= 145) report.climb = std::max(report.climb, pos.y);
        if (motor.grounded) {
            if (tick > 4 && tick < 90 && motor.ground.id == ledge.id()) report.landed = true;
            if (tick > 90 && tick < 145 && motor.ground.id == floor.id()) report.dropped = true;
            if (motor.ground.id == ramp.id() && motor.ground_normal.x < -0.2f) report.slope = true;
            if (tick == 299 && motor.ground.id == tiles.id()) report.tile = true;
        }
        report.constrained &= pos.z == 7 && motor.velocity.z == 0 && body_state(w, ball).position.z == 0;
        for (const float v : {pos.x, pos.y, motor.vertical_velocity, motor.ground_normal.x})
            report.hash = (report.hash ^ std::bit_cast<std::uint32_t>(v)) * 1099511628211ull;
        report.hash = (report.hash ^ state_hash(w)) * 1099511628211ull;
    }
    report.job_steps = stats(w).job_steps;
    release(w);
    return report;
}

namespace {
bool probe_platform_2d() {
    const auto scene = run_platform_scene(1);
    if (!scene.passed()) core::emit(core::Severity::Error, "physics", "2D jump, drop, slope or tile traversal failed");
    return scene.passed();
}
}  // namespace
}  // namespace jage::physics

JAGE_TEST_SCENE_PROBE("platform-2d", "physics", &jage::physics::probe_platform_2d);
