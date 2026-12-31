// The follow camera (manual 35, "Follow camera"): one test per acceptance line.
#include <cmath>
#include <cstdio>
#include <limits>

#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr float kPi = 3.14159265f;

jage::schema::Quat yaw_pitch_roll(float yaw, float pitch, float roll) {
    const float y = yaw * kPi / 360, x = pitch * kPi / 360, z = roll * kPi / 360;
    const float cy = std::cos(y), sy = std::sin(y), cx = std::cos(x), sx = std::sin(x), cz = std::cos(z), sz = std::sin(z);
    const jage::schema::Quat qy{0, sy, 0, cy}, qx{sx, 0, 0, cx}, qz{0, 0, sz, cz};
    auto mul = [](jage::schema::Quat a, jage::schema::Quat b) {
        return jage::schema::Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                                  a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    };
    return mul(mul(qy, qx), qz);
}

p::Vec3 rotate(jage::schema::Quat q, p::Vec3 v) {
    const p::Vec3 u{q.x, q.y, q.z};
    const float s = q.w;
    const p::Vec3 c1{u.y * v.z - u.z * v.y + s * v.x, u.z * v.x - u.x * v.z + s * v.y, u.x * v.y - u.y * v.x + s * v.z};
    const p::Vec3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return {v.x + 2 * c2.x, v.y + 2 * c2.y, v.z + 2 * c2.z};
}

struct Rig {
    e::World w;
    e::Entity target, camera;
    explicit Rig(jage::schema::Quat pose = {}) {
        p::link_physics_components();
        target = w.create<Transform>();
        w.get<Transform>(target)->position = {10, 0, -4};
        w.get<Transform>(target)->rotation = pose;
        camera = w.create<Transform, p::FollowCamera>();
        p::FollowCamera& f = *w.get<p::FollowCamera>(camera);
        f.target = {target.id()};
        f.radius = 0;
    }
    void run(int steps, float dt = 1.0f / 60) { for (int i = 0; i < steps; ++i) (void)p::follow_step(w, camera, dt); }
    const Transform& cam() const { return *w.get_read<Transform>(camera); }
    p::FollowCamera& follow() { return *w.get<p::FollowCamera>(camera); }
};

float length(p::Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

}  // namespace

JAGE_TEST(follow, it_settles_behind_the_target_at_its_distance_and_height_and_aims_at_the_look_point) {
    Rig r(yaw_pitch_roll(30, 0, 0));
    r.run(240);
    const p::FollowCamera& f = r.follow();
    const float h = 30 * kPi / 180;
    const p::Vec3 want{10 - std::sin(h) * f.distance, f.height, -4 - std::cos(h) * f.distance};
    JAGE_CHECK(length({r.cam().position.x - want.x, r.cam().position.y - want.y, r.cam().position.z - want.z}) < 1e-3f);
    const p::Vec3 view = rotate(r.cam().rotation, {0, 0, -1});
    const p::Vec3 to{10 - r.cam().position.x, f.look_height - r.cam().position.y, -4 - r.cam().position.z};
    const float n = length(to);
    JAGE_CHECK(std::fabs(view.x - to.x / n) < 1e-3f && std::fabs(view.y - to.y / n) < 1e-3f && std::fabs(view.z - to.z / n) < 1e-3f);
}

// A solid pack on the back of a character is no wall between him and his camera.
JAGE_TEST(follow, a_solid_part_of_a_character_does_not_pull_its_camera_in) {
    p::Vec3 at[2]{};
    for (const bool pack : {false, true}) {
        Rig r;
        r.follow().radius = 0.3f;
        r.w.add(r.target, e::type_id<p::CharacterMotor>());
        const auto part = r.w.create<Transform, p::Collider>();
        r.w.get<Transform>(part)->position = {0, 1.2f, pack ? -1.0f : -200.0f};
        r.w.get<p::Collider>(part)->size = {1, 2, 0.4f};
        JAGE_CHECK(e::set_parent(r.w, part, r.target));
        p::sync(r.w);
        r.run(240);
        at[pack ? 1 : 0] = r.cam().position;
        p::release(r.w);
    }
    std::printf("    %.4f m behind him, %.4f m with a pack\n", static_cast<double>(-4 - at[0].z), static_cast<double>(-4 - at[1].z));
    JAGE_CHECK(length({at[0].x - at[1].x, at[0].y - at[1].y, at[0].z - at[1].z}) < 1e-5f);
}

JAGE_TEST(follow, a_turn_of_the_target_is_followed_with_the_heading_lag) {
    Rig r;
    r.run(60);
    r.w.get<Transform>(r.target)->rotation = yaw_pitch_roll(90, 0, 0);
    const float lag = r.follow().heading_lag;
    r.run(static_cast<int>(std::lround(lag * 60)));
    // one time constant covers 1 - 1/e of the turn (the polynomial approximates e^-x within 2 percent)
    JAGE_CHECK(std::fabs(r.follow().heading - 90 * (1 - std::exp(-1.0f))) < 2.0f);
    r.run(static_cast<int>(std::lround(lag * 60 * 6)));
    JAGE_CHECK(std::fabs(r.follow().heading - 90) < 0.5f);
}

JAGE_TEST(follow, the_targets_roll_and_pitch_never_reach_the_camera) {
    Rig level(yaw_pitch_roll(40, 0, 0)), rolled(yaw_pitch_roll(40, 12, 25));
    level.run(90);
    rolled.run(90);
    const Transform& a = level.cam();
    const Transform& b = rolled.cam();
    JAGE_CHECK(length({a.position.x - b.position.x, a.position.y - b.position.y, a.position.z - b.position.z}) < 1e-4f);
    JAGE_CHECK(std::fabs(a.rotation.x - b.rotation.x) < 1e-5f && std::fabs(a.rotation.y - b.rotation.y) < 1e-5f && std::fabs(a.rotation.z - b.rotation.z) < 1e-5f && std::fabs(a.rotation.w - b.rotation.w) < 1e-5f);
    const p::Vec3 right = rotate(rolled.cam().rotation, {1, 0, 0});
    JAGE_CHECK(std::fabs(right.y) < 1e-6f);
}

JAGE_TEST(follow, a_wall_between_the_aim_and_the_camera_pulls_the_camera_in_front_of_it) {
    Rig r;
    // a static wall 4 m behind the target, across the camera's line
    const e::Entity wall = r.w.create<Transform, p::Collider>();
    r.w.get<Transform>(wall)->position = {10, 2, -8};
    r.w.get<p::Collider>(wall)->size = {12, 6, 0.4f};
    p::sync(r.w);
    r.follow().radius = 0.3f;
    r.run(120);
    const float behind = -4 - r.cam().position.z;
    // the wall's near face is 3.8 m behind the target, the sphere's centre stops a radius before it
    JAGE_CHECK(behind > 3.4f && behind < 3.55f);
    p::release(r.w);
}

JAGE_TEST(follow, the_camera_stays_above_its_min_height) {
    Rig r;
    r.follow().height = -6;
    r.follow().pitch = -40;
    r.follow().min_height = 1.5f;
    r.run(120);
    JAGE_CHECK(r.cam().position.y >= 1.5f);
    JAGE_CHECK(std::fabs(r.cam().position.y - 1.5f) < 1e-6f);
}

JAGE_TEST(follow, every_simulation_moves_its_follow_cameras_after_the_physics_step) {
    Rig r(yaw_pitch_roll(-60, 0, 0));
    {
        jage::sim::Simulation sim(r.w, 30);
        (void)sim.run(90);
    }
    JAGE_CHECK(r.follow().settled);
    JAGE_CHECK(std::fabs(r.follow().heading + 60) < 0.01f);
    JAGE_CHECK(std::fabs(r.cam().position.y - r.follow().height) < 1e-3f);
}

JAGE_TEST(follow, the_position_spring_closes_a_jump_of_the_target_without_passing_it) {
    Rig r;
    r.run(60);
    r.w.get<Transform>(r.target)->position.x += 5;
    const float goal = 15, lag = r.follow().position_lag;
    const int steps = static_cast<int>(std::lround(3 * lag * 60));
    bool passed = false;
    for (int i = 0; i < steps; ++i) {
        r.run(1);
        passed = passed || r.cam().position.x > goal;
    }
    JAGE_CHECK(!passed);
    // after three time constants the smooth damp leaves e^-6 (1 + 6) of the jump, 1.7 percent
    JAGE_CHECK(goal - r.cam().position.x < 0.05f * 5);
    JAGE_CHECK(goal - r.cam().position.x > 0);
}

JAGE_TEST(follow, the_aim_leads_by_look_ahead_seconds_of_the_target_bodys_velocity) {
    p::link_physics_components();
    e::World w;
    const e::Entity boat = w.create<Transform, p::RigidBody, p::Collider>();
    w.get<p::RigidBody>(boat)->gravity_scale = 0;
    w.get<p::RigidBody>(boat)->linear_velocity = {4, 0, 0};
    const e::Entity cam = w.create<Transform, p::FollowCamera>();
    p::FollowCamera& f = *w.get<p::FollowCamera>(cam);
    f.target = {boat.id()};
    f.radius = 0;
    f.look_ahead = 0.5f;
    p::sync(w);
    JAGE_CHECK(p::follow_step(w, cam, 1.0f / 60));
    const Transform& t = *w.get_read<Transform>(cam);
    // behind the heading (+z) at 9 m and 3.5 m up, aimed 2 m ahead along the velocity and 1 m up
    const p::Vec3 to{2 - t.position.x, f.look_height - t.position.y, 0 - t.position.z};
    const float n = length(to);
    const p::Vec3 view = rotate(t.rotation, {0, 0, -1});
    JAGE_CHECK(std::fabs(t.position.x) < 1e-5f && std::fabs(t.position.z + f.distance) < 1e-5f);
    JAGE_CHECK(std::fabs(view.x - to.x / n) < 1e-5f && std::fabs(view.y - to.y / n) < 1e-5f && std::fabs(view.z - to.z / n) < 1e-5f);
    JAGE_CHECK(view.x > 0.2f);
    p::release(w);
}

JAGE_TEST(follow, yaw_and_pitch_orbit_the_camera_and_the_elevation_stays_within_minus_10_and_85_degrees) {
    auto place = [](float yaw, float pitch) {
        Rig r;
        r.follow().position_lag = 0;
        r.follow().heading_lag = 0;
        r.follow().yaw = yaw;
        r.follow().pitch = pitch;
        r.run(1);
        return r.cam().position;
    };
    const double reach = std::sqrt(9.0 * 9.0 + 3.5 * 3.5), base = std::atan2(3.5, 9.0), deg = 3.14159265358979323846 / 180;
    auto expect = [&](float yaw, double elevation) {
        const double back = reach * std::cos(elevation), up = reach * std::sin(elevation);
        const double y = static_cast<double>(yaw) * deg;
        return p::Vec3{static_cast<float>(10 - std::sin(y) * back), static_cast<float>(up), static_cast<float>(-4 - std::cos(y) * back)};
    };
    auto near = [](p::Vec3 a, p::Vec3 b) { return length({a.x - b.x, a.y - b.y, a.z - b.z}) < 1e-4f; };
    JAGE_CHECK(near(place(90, 10), expect(90, base + 10 * deg)));
    JAGE_CHECK(near(place(-45, 80), expect(-45, 85 * deg)));
    JAGE_CHECK(near(place(0, -60), expect(0, -10 * deg)));
}

JAGE_TEST(follow, collides_with_picks_the_layers_whose_walls_pull_the_camera_in) {
    auto behind = [](std::uint16_t mask) {
        Rig r;
        const e::Entity wall = r.w.create<Transform, p::Collider>();
        r.w.get<Transform>(wall)->position = {10, 2, -8};
        r.w.get<p::Collider>(wall)->size = {12, 6, 0.4f};
        r.w.get<p::Collider>(wall)->layer = 3;
        p::sync(r.w);
        r.follow().radius = 0.3f;
        r.follow().position_lag = 0;
        r.follow().collides_with = mask;
        r.run(1);
        const float d = -4 - r.cam().position.z;
        p::release(r.w);
        return d;
    };
    const float through = behind(static_cast<std::uint16_t>(p::kAllLayers & ~(1u << 3))), stopped = behind(1u << 3);
    JAGE_CHECK(std::fabs(through - 9) < 1e-4f);
    JAGE_CHECK(stopped > 3.4f && stopped < 3.55f);
}

JAGE_TEST(follow, an_aim_inside_a_static_collider_does_not_pull_the_camera_onto_it) {
    Rig r;
    // a 1 m box around the aim point (1 m above the target): the sweep starts inside it
    const e::Entity box = r.w.create<Transform, p::Collider>();
    r.w.get<Transform>(box)->position = {10, 1, -4};
    p::sync(r.w);
    r.follow().radius = 0.3f;
    r.follow().position_lag = 0;
    r.run(1);
    JAGE_CHECK(std::fabs(-4 - r.cam().position.z - 9) < 1e-4f);
    p::release(r.w);
}

JAGE_TEST(follow, a_step_of_no_time_keeps_the_camera_and_its_spring) {
    Rig r;
    r.run(60);
    r.w.get<Transform>(r.target)->position.x += 5;
    r.run(5);
    const p::Vec3 at = r.cam().position, v = r.follow().velocity;
    JAGE_CHECK(v.x > 0);
    JAGE_CHECK(p::follow_step(r.w, r.camera, 0));
    JAGE_CHECK(r.cam().position.x == at.x && r.cam().position.y == at.y && r.cam().position.z == at.z);
    JAGE_CHECK(r.follow().velocity.x == v.x && r.follow().velocity.y == v.y && r.follow().velocity.z == v.z);
}

JAGE_TEST(follow, a_non_finite_yaw_neither_hangs_the_step_nor_reaches_the_heading) {
    Rig r;
    r.follow().yaw = std::numeric_limits<float>::infinity();
    JAGE_CHECK(p::follow_step(r.w, r.camera, 1.0f / 60));
    JAGE_CHECK(std::isfinite(r.follow().heading));
    JAGE_CHECK(std::isfinite(r.cam().position.x) && std::isfinite(r.cam().position.z));
}

JAGE_TEST(follow, the_step_refuses_no_target_a_dead_target_itself_and_a_parented_camera) {
    {
        Rig r;
        r.follow().target = {};
        JAGE_CHECK(!p::follow_step(r.w, r.camera, 1.0f / 60));
    }
    {
        Rig r;
        r.w.destroy(r.target);
        JAGE_CHECK(!p::follow_step(r.w, r.camera, 1.0f / 60));
    }
    {
        Rig r;
        r.follow().target = {r.camera.id()};
        JAGE_CHECK(!p::follow_step(r.w, r.camera, 1.0f / 60));
    }
    {
        Rig r;
        const e::Entity rig = r.w.create<Transform>();
        JAGE_CHECK(e::set_parent(r.w, r.camera, rig));
        JAGE_CHECK(!p::follow_step(r.w, r.camera, 1.0f / 60));
        JAGE_CHECK(r.cam().position.x == 0 && r.cam().position.y == 0 && r.cam().position.z == 0 && !r.follow().settled);
    }
}
