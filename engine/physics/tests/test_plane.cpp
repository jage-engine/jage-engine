#include <algorithm>
#include <cmath>
#include <cstdio>

#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/plane.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"

namespace {
namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;
constexpr float tick_2d = 1.0f / 60;

e::Entity planar_box(e::World& w, p::Vec3 at) {
    const e::TypeId types[] = {e::type_id<Transform>(), e::type_id<p::Collider>(), e::type_id<p::Body2D>()};
    const auto box = w.create(types);
    w.get<Transform>(box)->position = at;
    return box;
}

JAGE_TEST(plane, character_lands_drops_and_climbs_with_the_same_hash) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const auto start = jage::platform::monotonic_ns();
    const auto a = p::run_platform_scene(0xFFFFFFFFu);
    const auto single = jage::platform::monotonic_ns() - start;
    jage::jobs::stop();
    jage::jobs::start(4);
    const auto b = p::run_platform_scene(1);
    std::printf("    300 ticks, single %lld us, hashes %016llx %016llx, job steps %llu, peak %.4f, climb %.4f, ledge %d drop %d slope %d tile %d plane %d\n",
                static_cast<long long>(single / 1000), static_cast<unsigned long long>(a.hash), static_cast<unsigned long long>(b.hash),
                static_cast<unsigned long long>(b.job_steps), static_cast<double>(a.peak), static_cast<double>(a.climb),
                a.landed, a.dropped, a.slope, a.tile, a.constrained);
    JAGE_CHECK(a.passed() && b.passed());
    JAGE_CHECK(a.peak > 2.3f && a.peak < 2.5f && a.climb > 0.95f);
    JAGE_CHECK(a.hash == 0x4f2b37f30d6f42a6ull);
    JAGE_CHECK(a.hash == b.hash && a.job_steps == 0 && b.job_steps == 300);
    jage::jobs::stop();
}

JAGE_TEST(plane, planar_queries_and_history_are_isolated_from_3d) {
    e::World w;
    const auto disk = planar_box(w, {0, 0, 8});
    w.add(disk, e::type_id<p::RigidBody>());
    *w.get<p::Collider>(disk) = p::collider_2d(p::Shape2D::Circle, {2, 2});
    w.get<p::RigidBody>(disk)->gravity_scale = 0;
    w.get<p::RigidBody>(disk)->mass = 2;
    w.get<p::RigidBody>(disk)->angular_velocity = {1, 2, 3};
    const auto solid = planar_box(w, {0, 2, 0});
    w.remove(solid, e::type_id<p::Body2D>());
    p::step(w, tick_2d);
    p::Hit hit;
    JAGE_CHECK(p::raycast(w, {0, 4, 0}, {0, -1, 0}, 6, hit) && hit.body == solid);
    JAGE_CHECK(p::raycast_2d(w, {0, 4}, {0, -1}, 6, hit) && hit.body == disk && std::fabs(hit.distance - 3) < 0.001f);
    JAGE_CHECK(p::sweep_2d(w, p::Shape2D::Capsule, {1, 2}, {0, 4}, {0, -1}, 6, hit) && hit.body == disk);
    JAGE_CHECK(p::overlap_2d(w, p::Shape2D::Box, {2, 6}, {0, 1}).size() == 1);
    const auto key = p::history_newest(w);
    w.get<Transform>(disk)->position.x = 5;
    p::add_force(w, disk, {0, 0, 8}, p::ForceMode::Impulse);
    p::step(w, tick_2d);
    const auto state = p::body_state(w, disk);
    JAGE_CHECK(state.position.z == 0 && state.linear_velocity.z == 0 && w.get_read<Transform>(disk)->position.z == 8);
    JAGE_CHECK(state.angular_velocity.x == 0 && state.angular_velocity.y == 0 && state.angular_velocity.z > 2);
    JAGE_CHECK(!p::raycast_2d(w, {0, 4}, {0, -1}, 6, hit));
    p::QueryFilter filter;
    filter.plane_2d = true;
    JAGE_CHECK(p::rewind_raycast(w, key, {0, 4, 0}, {0, -1, 0}, 6, hit, filter) && hit.body == disk);
    JAGE_CHECK(!p::rewind_raycast(w, key, {0, 1.25f, 0}, {0, -1, 0}, 3, hit));
    w.remove(disk, e::type_id<p::Body2D>());
    p::sync(w);
    JAGE_CHECK(!p::raycast_2d(w, {5, 4}, {0, -1}, 6, hit));
    JAGE_CHECK(p::raycast(w, {5, 4, 8}, {0, -1, 0}, 6, hit) && hit.body == disk);
    p::release(w);
}

JAGE_TEST(plane, a_dynamic_circle_passes_up_and_lands_on_a_one_way_platform) {
    e::World w;
    const auto ledge = planar_box(w, {0, 0, 3});
    w.get<p::Body2D>(ledge)->one_way = true;
    w.get<p::Collider>(ledge)->size = {4, 0.2f, 1};
    const auto ball = planar_box(w, {0, -1, 0});
    w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
    w.add(ball, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(ball)->linear_velocity.y = 7;
    for (int i = 0; i < 40; ++i) p::step(w, tick_2d);
    JAGE_CHECK(p::body_state(w, ball).position.y > 1);
    for (int i = 0; i < 140; ++i) p::step(w, tick_2d);
    JAGE_CHECK(std::fabs(p::body_state(w, ball).position.y - 0.6f) < 0.04f);
    p::release(w);
}

e::Entity ledge_2d(e::World& w) {
    const auto ledge = planar_box(w, {0, 0, 0});
    w.get<p::Body2D>(ledge)->one_way = true;
    w.get<p::Collider>(ledge)->size = {8, 0.2f, 1};
    return ledge;
}

e::Entity crate_2d(e::World& w, p::Vec3 at) {
    const auto crate = planar_box(w, at);
    w.add(crate, e::type_id<p::RigidBody>());
    return crate;
}

// Bug: a body a fast landing drove deep into a one-way platform fell through it in the following step.
JAGE_TEST(plane, a_body_stays_on_the_one_way_platform_it_landed_on_from_any_height_and_phase) {
    int fell = 0, drops = 0;
    for (const float height : {1.0f, 2.0f, 2.5f, 5.0f, 9.0f})
        for (int phase = 0; phase < 8; ++phase)
            for (const bool round : {false, true}) {
                e::World w;
                (void)ledge_2d(w);
                const auto body = crate_2d(w, {0, 0.6f + height + 0.02f * static_cast<float>(phase), 0});
                if (round) w.get<p::Collider>(body)->shape = p::ShapeKind::Sphere;
                for (int i = 0; i < 180; ++i) p::step(w, tick_2d);
                ++drops;
                if (std::fabs(p::body_state(w, body).position.y - 0.6f) > 0.05f) ++fell;
                p::release(w);
            }
    std::printf("    %d of %d drops fell through\n", fell, drops);
    JAGE_CHECK(fell == 0);
}

JAGE_TEST(plane, a_stack_rests_on_a_one_way_platform_and_a_snapshot_keeps_a_deep_landing) {
    e::World w;
    (void)ledge_2d(w);
    e::Entity stack[3];
    for (int i = 0; i < 3; ++i) stack[i] = crate_2d(w, {0, 0.6f + 1.01f * static_cast<float>(i), 0});
    const auto faller = crate_2d(w, {2, 3.1f, 0});
    const auto feet = [&] { return p::body_state(w, faller).position.y - 0.5f; };
    for (int i = 0; i < 90 && feet() > 0.07f; ++i) p::step(w, tick_2d);
    std::printf("    the faller stands %.4f m deep\n", static_cast<double>(0.1f - feet()));
    JAGE_CHECK(feet() < 0.07f);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    const auto snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (!snap) return;
    const auto run = [&] {
        for (int i = 0; i < 300; ++i) p::step(w, tick_2d);
        return p::state_hash(w);
    };
    const auto expected = run();
    for (int i = 0; i < 3; ++i) JAGE_CHECK(std::fabs(p::body_state(w, stack[i]).position.y - 0.6f - static_cast<float>(i)) < 0.08f);
    JAGE_CHECK(std::fabs(p::body_state(w, faller).position.y - 0.6f) < 0.05f);
    p::release(w);
    JAGE_CHECK(e::restore(w, *snap, error));
    JAGE_CHECK(run() == expected);
    p::release(w);
}

// Bug: a one-way lift that moves let its rider through, on the way down as on the way up and after a jump on it.
JAGE_TEST(plane, a_one_way_lift_holds_its_rider_down_up_and_after_a_jump) {
    for (const float speed : {-6.0f, 5.0f}) {
        e::World w;
        const auto lift = ledge_2d(w);
        w.add(lift, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
        const e::TypeId types[] = {e::type_id<Transform>(), e::type_id<p::CharacterMotor>(), e::type_id<p::Body2D>()};
        const auto hero = w.create(types);
        w.get<Transform>(hero)->position = {0, 0.125f, 3};
        p::sync(w);
        const auto above = [&] { return w.get_read<Transform>(hero)->position.y - w.get_read<Transform>(lift)->position.y - 0.1f; };
        float lowest = 1, highest = 0;
        for (int i = 0; i < 150; ++i) {
            if (i >= 10) w.get<Transform>(lift)->position.y += speed * tick_2d;
            p::MotorInput input;
            input.jump = i == 60;
            JAGE_CHECK(p::motor_step(w, hero, input, tick_2d));
            p::step(w, tick_2d);
            lowest = std::min(lowest, above());
            highest = std::max(highest, above());
        }
        std::printf("    lift %.0f m/s: the feet stay within %.3f to %.3f m of its top\n", static_cast<double>(speed), static_cast<double>(lowest), static_cast<double>(highest));
        JAGE_CHECK(lowest > -0.15f && highest > 0.5f);
        JAGE_CHECK(w.get_read<p::CharacterMotor>(hero)->grounded && w.get_read<p::CharacterMotor>(hero)->ground.id == lift.id());
        p::release(w);
    }
}

JAGE_TEST(plane, a_trigger_reports_a_one_way_platform_it_passes) {
    e::World w;
    const auto ledge = ledge_2d(w);
    const auto body = crate_2d(w, {0, -2, 0});
    w.get<p::Collider>(body)->trigger = true;
    w.get<p::RigidBody>(body)->linear_velocity.y = 9;
    bool seen = false;
    for (int i = 0; i < 30; ++i) {
        p::step(w, tick_2d);
        for (const auto& event : p::take_events(w)) seen = seen || (event.kind == p::ContactEvent::Kind::TriggerEnter && (event.a == ledge || event.b == ledge));
    }
    JAGE_CHECK(seen);
    p::release(w);
}

JAGE_TEST(plane, a_snapshot_restores_motion_limits_and_planar_history) {
    e::World w;
    const auto body = planar_box(w, {0, 3, 5});
    w.add(body, e::type_id<p::RigidBody>());
    w.get<p::RigidBody>(body)->linear_velocity = {1, 0, 5};
    const auto gone = planar_box(w, {6, 3, 0});
    w.add(gone, e::type_id<p::RigidBody>());
    for (int i = 0; i < 9; ++i) p::step(w, tick_2d);
    const auto before = p::history_newest(w);
    w.destroy(gone);
    p::step(w, tick_2d);
    std::vector<std::uint8_t> bytes;
    std::string error;
    const bool captured = e::capture(w, bytes, error);
    JAGE_CHECK(captured);
    if (!captured) return;
    const auto snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (!snap) return;
    const auto key = p::history_newest(w);
    p::step(w, tick_2d);
    const auto expected = p::state_hash(w);
    p::release(w);
    const bool restored = e::restore(w, *snap, error);
    if (!restored) std::printf("    restore failed: %s\n", error.c_str());
    JAGE_CHECK(restored);
    if (!restored) return;
    p::QueryFilter filter;
    filter.plane_2d = true;
    p::Hit hit;
    JAGE_CHECK(p::rewind_raycast(w, key, {0, 5, 0}, {0, -1, 0}, 6, hit, filter) && hit.body == body);
    // the pose of a body that went before the capture stays in the plane too
    JAGE_CHECK(p::rewind_raycast(w, before, {6, 5, 0}, {0, -1, 0}, 6, hit, filter) && hit.body == gone);
    JAGE_CHECK(!p::rewind_raycast(w, before, {6, 5, 0}, {0, -1, 0}, 6, hit, p::QueryFilter{}));
    p::step(w, tick_2d);
    JAGE_CHECK(p::state_hash(w) == expected && w.get_read<Transform>(body)->position.z == 5);
    p::release(w);
}

JAGE_TEST(plane, a_hinge_keeps_the_anchor_and_only_turns_about_z) {
    e::World w;
    const auto bob = planar_box(w, {1, 0, 6});
    w.add(bob, e::type_id<p::RigidBody>());
    w.add(bob, e::type_id<p::Joint>());
    auto& hinge = *w.get<p::Joint>(bob);
    hinge.kind = p::JointKind::Hinge;
    hinge.anchor_a = {-1, 0, 0};
    for (int i = 0; i < 30; ++i) p::step(w, tick_2d);
    const auto state = p::body_state(w, bob);
    JAGE_CHECK(p::joint_active(w, bob) && state.position.y < -0.5f);
    JAGE_CHECK(state.position.z == 0 && state.rotation.x == 0 && state.rotation.y == 0);
    JAGE_CHECK(std::fabs(state.position.x * state.position.x + state.position.y * state.position.y - 1) < 0.02f);
    p::release(w);
}

// The plane is the scene's: beside an origin a body falls along the scene's -Y, and floor, sleeper, joint to the world and history go along with a move.
JAGE_TEST(plane, xy_bodies_follow_a_moved_origin_in_flat_and_geodetic_worlds) {
    namespace sc = jage::scene;
    for (const sc::WorldSpace space : {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic}) {
        e::World w;
        const auto origin = w.create<sc::SceneOrigin>();
        const p::Vec3d from = space == sc::WorldSpace::Flat ? p::Vec3d{700000.3, 0, 400000.7} : p::Vec3d{6378137.0, 0, 0};
        w.get<sc::SceneOrigin>(origin)->space = space;
        w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = from;
        const auto floor = planar_box(w, {0, -0.5f, 3});
        w.get<p::Collider>(floor)->size = {40, 1, 1};
        const auto ball = planar_box(w, {4, 3, 2});
        w.add(ball, e::type_id<p::RigidBody>());
        *w.get<p::Collider>(ball) = p::collider_2d(p::Shape2D::Circle, {1, 1});
        const auto bob = planar_box(w, {-8, 6, 5});
        w.add(bob, e::type_id<p::RigidBody>());
        w.add(bob, e::type_id<p::Joint>());
        p::Joint& pin = *w.get<p::Joint>(bob);
        pin.anchor_a = {0, 2, 0};
        pin.anchor_b = {-8, 8, 0};
        for (int i = 0; i < 30; ++i) p::step(w, tick_2d);
        JAGE_CHECK(std::fabs(w.get_read<Transform>(ball)->position.x - 4) < 1e-3f && w.get_read<Transform>(ball)->position.y < 2);
        for (int i = 0; i < 270; ++i) p::step(w, tick_2d);
        const auto key = p::history_newest(w);
        const p::Vec3d stood = p::body_state_world(w, ball).position;
        const auto rests = [&](float far) {
            const Transform at = *w.get_read<Transform>(ball);
            const Transform hung = *w.get_read<Transform>(bob);
            const p::Vec3 to = w.get_read<p::Joint>(bob)->anchor_b;
            p::Hit hit;
            const bool on = p::raycast_2d(w, {at.position.x, at.position.y}, {0, -1}, 2, hit, p::QueryFilter{.ignore = ball}) && hit.body == floor && std::fabs(hit.distance - 0.48f) < 0.005f;  // 0.02 m: the solver's penetration slop
            const float hangs = std::hypot(hung.position.x - to.x, hung.position.y - to.y);
            std::printf("    %s, origin %.0f m on: ball %.3f %.3f %.3f, %.3f over the floor; bob %.4f m from its pin, %llu joints made\n", space == sc::WorldSpace::Flat ? "flat" : "geodetic", static_cast<double>(far),
                        static_cast<double>(at.position.x), static_cast<double>(at.position.y), static_cast<double>(at.position.z), static_cast<double>(hit.distance), static_cast<double>(hangs),
                        static_cast<unsigned long long>(p::joint_stats(w).made));
            return on && std::fabs(hangs - 2) < 0.01f && std::fabs(at.position.x - (4 - far)) < 0.01f;
        };
        JAGE_CHECK(rests(0));
        // the origin moves as geo-origin moves it: every root in the new frame before the step
        constexpr float kFar = 1500.25f;
        sc::OriginWatch watch(w);
        (void)watch.moved();
        if (space == sc::WorldSpace::Flat) w.get<sc::SceneOrigin>(origin)->ecef.x += static_cast<double>(kFar);
        else w.get<sc::SceneOrigin>(origin)->ecef.y += static_cast<double>(kFar);
        JAGE_CHECK(watch.moved());
        for (const auto root : {floor, ball, bob}) {
            Transform& t = *w.get<Transform>(root);
            t.position = watch.map(t.position);
            t.rotation = watch.map_rotation(t.rotation);
        }
        const float depth = w.get_read<Transform>(ball)->position.z;
        p::step(w, tick_2d);
        p::Vec3 then{};
        p::Quat turn{};
        JAGE_CHECK(p::history_pose(w, key, ball, then, turn) && std::fabs(then.x - w.get_read<Transform>(ball)->position.x) < 0.01f && std::fabs(then.y - w.get_read<Transform>(ball)->position.y) < 0.01f);
        const p::Vec3d now = p::body_state_world(w, ball).position;
        JAGE_CHECK(std::hypot(now.x - stood.x, now.y - stood.y, now.z - stood.z) < 0.01);
        for (int i = 0; i < 120; ++i) p::step(w, tick_2d);
        JAGE_CHECK(rests(kFar) && w.get_read<Transform>(ball)->position.z == depth);
        p::release(w);
    }
}

// Bug: without an origin the motor turned the sprite by the globe's frames, and a dynamic body's WorldPosition stayed at the start
JAGE_TEST(plane, a_world_position_follows_its_planar_body_in_a_servers_flat_world) {
    namespace sc = jage::scene;
    e::World w;
    sc::set_world_space(w, sc::WorldSpace::Flat);
    const auto floor = planar_box(w, {300, -0.5f, 0});
    w.get<p::Collider>(floor)->size = {40, 1, 1};
    const e::TypeId walks[] = {e::type_id<Transform>(), e::type_id<p::CharacterMotor>(), e::type_id<p::Body2D>()};
    const auto hero = w.create(walks), ball = planar_box(w, {304, 3, 2});
    w.get<Transform>(hero)->position = {296, 0.2f, 1};
    w.get<Transform>(hero)->rotation = {0, 0, 0.09983342f, 0.99500417f};
    w.add(ball, e::type_id<p::RigidBody>());
    *w.get<p::Collider>(ball) = p::collider_2d(p::Shape2D::Circle, {1, 1});
    for (const auto x : {hero, ball}) {
        w.add(x, e::type_id<sc::WorldPosition>());
        const Transform at = *w.get_read<Transform>(x);
        JAGE_CHECK(sc::place_root_local(w, x, at.position, at.rotation));
    }
    p::MotorInput right;
    right.x = 1;
    for (int i = 0; i < 60; ++i) {
        JAGE_CHECK(p::motor_step(w, hero, right, tick_2d));
        p::step(w, tick_2d);
        sc::sync_world_transforms(w);
    }
    const auto follows = [&](e::Entity x) {
        const Transform t = *w.get_read<Transform>(x);
        const sc::WorldPosition at = *w.get_read<sc::WorldPosition>(x);
        const double off = std::hypot(at.ecef.x - static_cast<double>(t.position.x), at.ecef.y - static_cast<double>(t.position.y), at.ecef.z - static_cast<double>(t.position.z));
        const double turned = std::hypot(std::hypot(at.rotation.x - static_cast<double>(t.rotation.x), at.rotation.y - static_cast<double>(t.rotation.y)),
                                         std::hypot(at.rotation.z - static_cast<double>(t.rotation.z), at.rotation.w - static_cast<double>(t.rotation.w)));
        std::printf("    %s at %.3f %.3f: its WorldPosition %.6f m and %.6f of a rotation off\n", x == hero ? "hero" : "ball", static_cast<double>(t.position.x), static_cast<double>(t.position.y), off, turned);
        return off == 0 && turned < 1e-6;
    };
    JAGE_CHECK(follows(hero) && follows(ball));
    JAGE_CHECK(w.get_read<Transform>(hero)->position.x > 297 && w.get_read<Transform>(ball)->position.y < 1 && std::fabs(w.get_read<Transform>(hero)->rotation.z - 0.09983342f) < 1e-5f);
    p::release(w);
}
}  // namespace
