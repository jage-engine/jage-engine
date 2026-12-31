// Joints (manual 35, "Joints"): one test per acceptance line.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr float kRad = 57.29577951f;

e::Entity body(e::World& w, p::Vec3 at, p::Vec3 size) {
    p::link_physics_components();
    const e::Entity b = w.create<Transform, p::Collider, p::RigidBody>();
    w.get<Transform>(b)->position = at;
    w.get<p::Collider>(b)->size = size;
    w.get<p::RigidBody>(b)->allow_sleep = false;
    return b;
}

p::Joint& joint_on(e::World& w, e::Entity on, p::JointKind kind) {
    w.add(on, e::type_id<p::Joint>());
    p::Joint& j = *w.get<p::Joint>(on);
    j.kind = kind;
    return j;
}

void steps(e::World& w, int n, float dt = 1.0f / 60) { for (int i = 0; i < n; ++i) p::step(w, dt); }

float distance(p::Vec3 a, p::Vec3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }

p::Vec3 rotate(jage::schema::Quat q, p::Vec3 v) {
    const p::Vec3 u{q.x, q.y, q.z};
    const auto cross = [](p::Vec3 a, p::Vec3 b) { return p::Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const p::Vec3 t = cross(u, v);
    const p::Vec3 t2{2 * t.x, 2 * t.y, 2 * t.z};
    const p::Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

// where an anchor in the entity's space stands in the world
p::Vec3 anchor_in_world(e::World& w, e::Entity on, p::Vec3 anchor) {
    const Transform& t = *w.get_read<Transform>(on);
    const p::Vec3 r = rotate(t.rotation, {anchor.x * t.scale.x, anchor.y * t.scale.y, anchor.z * t.scale.z});
    return {t.position.x + r.x, t.position.y + r.y, t.position.z + r.z};
}

struct Lines { std::mutex mutex; std::vector<std::string> lines; };
void collect(const jage::core::Diagnostic& d, void* user) {
    Lines& l = *static_cast<Lines*>(user);
    const std::lock_guard<std::mutex> lock(l.mutex);
    l.lines.emplace_back(d.message);
}

// the angle of a body's rotation about +y, degrees
float yaw(const Transform& t) { return 2 * std::atan2(t.rotation.y, t.rotation.w) * kRad; }

}  // namespace

// Acceptance: a pendulum keeps its length, a fixed body its pose, a hinge and a swing-twist stop at their limits.
JAGE_TEST(joints, each_kind_holds_its_frames_and_limits) {
    e::World w;
    const e::Entity bob = body(w, {1, 5, 0}, {0.2f, 0.2f, 0.2f});
    p::Joint& pendulum = joint_on(w, bob, p::JointKind::Point);
    pendulum.anchor_a = {-1, 0, 0};
    pendulum.anchor_b = {0, 5, 0};
    const e::Entity fixed = body(w, {4, 5, 0}, {0.5f, 0.5f, 0.5f});
    p::Joint& f = joint_on(w, fixed, p::JointKind::Fixed);
    f.anchor_a = {-1, 0, 0};
    f.anchor_b = {3, 5, 0};
    const e::Entity door = body(w, {10.5f, 1, 0}, {1, 2, 0.1f});
    p::Joint& h = joint_on(w, door, p::JointKind::Hinge);
    h.anchor_a = {-0.5f, 0, 0};
    h.anchor_b = {10, 1, 0};
    h.rotation_a = h.rotation_b = {0, 0, 0.70710678f, 0.70710678f};  // +x onto +y: the hinge stands upright
    h.limit_min = -30;
    h.limit_max = 60;
    const e::Entity rod = body(w, {20, 4.5f, 0}, {0.1f, 1, 0.1f});
    p::Joint& s = joint_on(w, rod, p::JointKind::SwingTwist);
    s.anchor_a = {0, 0.5f, 0};
    s.anchor_b = {20, 5, 0};
    s.rotation_a = s.rotation_b = {0, 0, -0.70710678f, 0.70710678f};  // +x down the rod
    s.swing_limit = 30;
    float max_stretch = 0, max_drift = 0, max_open = 0, max_swing = 0, swing = 0;
    for (int i = 0; i < 240; ++i) {
        p::add_torque(w, door, {0, 40, 0});
        p::add_force_at(w, rod, {30, 0, 0}, {w.get_read<Transform>(rod)->position.x, 3.5f, 0});
        p::step(w, 1.0f / 60);
        max_stretch = std::max(max_stretch, std::fabs(distance(w.get_read<Transform>(bob)->position, {0, 5, 0}) - 1));
        max_drift = std::max(max_drift, distance(w.get_read<Transform>(fixed)->position, {4, 5, 0}));
        max_open = std::max(max_open, yaw(*w.get_read<Transform>(door)));
        const jage::schema::Quat q = w.get_read<Transform>(rod)->rotation;
        const float down_y = 1 - 2 * (q.x * q.x + q.z * q.z);  // the rod's +y axis in world space, its y component
        swing = std::acos(std::clamp(down_y, -1.0f, 1.0f)) * kRad;
        max_swing = std::max(max_swing, swing);
    }
    const float closed_from = yaw(*w.get_read<Transform>(door));
    float min_open = closed_from;
    for (int i = 0; i < 240; ++i) {
        p::add_torque(w, door, {0, -40, 0});
        p::step(w, 1.0f / 60);
        min_open = std::min(min_open, yaw(*w.get_read<Transform>(door)));
    }
    std::printf("    pendulum stretch %.5f m, fixed drift %.5f m, hinge %.2f to %.2f deg, swing %.2f deg at rest, %.2f at most\n", static_cast<double>(max_stretch),
                static_cast<double>(max_drift), static_cast<double>(min_open), static_cast<double>(max_open), static_cast<double>(swing), static_cast<double>(max_swing));
    JAGE_CHECK(max_stretch < 0.005f);
    JAGE_CHECK(max_drift < 0.01f);
    JAGE_CHECK(max_open > 58 && max_open < 61.5f);
    JAGE_CHECK(min_open < -28 && min_open > -31.5f);
    JAGE_CHECK(swing > 29 && swing < 31 && max_swing < 32.5f);
    JAGE_CHECK(p::joint_stats(w).joints == 4 && p::joint_stats(w).waiting == 0);
    p::release(w);
}

// A 10 kg rod hangs from a hinge or a cone and swings at 3 rad/s: 10 N m of friction stop it, without them it goes on.
JAGE_TEST(joints, friction_brings_what_hangs_on_a_joint_to_rest) {
    for (const p::JointKind kind : {p::JointKind::Hinge, p::JointKind::SwingTwist}) {
        float late[2] = {};
        for (const bool rough : {false, true}) {
            e::World w;
            const e::Entity rod = body(w, {0, 4.5f, 0}, {0.1f, 1, 0.1f});
            w.get<p::RigidBody>(rod)->allow_sleep = false;
            w.get<p::RigidBody>(rod)->angular_velocity = {0, 0, 3};
            w.get<p::RigidBody>(rod)->linear_velocity = {1.5f, 0, 0};
            p::Joint& j = joint_on(w, rod, kind);
            j.anchor_a = {0, 0.5f, 0};
            j.anchor_b = {0, 5, 0};
            if (kind == p::JointKind::Hinge) j.rotation_a = j.rotation_b = {0, -0.70710678f, 0, 0.70710678f};
            else j.rotation_a = j.rotation_b = {0, 0, -0.70710678f, 0.70710678f};
            j.friction = rough ? 10.0f : 0.0f;
            for (int i = 0; i < 240; ++i) {
                p::step(w, 1.0f / 60);
                const auto v = w.get_read<p::RigidBody>(rod)->angular_velocity;
                if (i >= 180) late[rough ? 1 : 0] = std::max(late[rough ? 1 : 0], std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z));
            }
            p::release(w);
        }
        std::printf("    %s: %.3f rad/s in the fourth second, %.3f with friction\n", kind == p::JointKind::Hinge ? "hinge" : "cone", static_cast<double>(late[0]), static_cast<double>(late[1]));
        JAGE_CHECK(late[0] > 1 && late[1] < 0.01f);
    }
}

// Acceptance: a joint lives with its component, its entity's enable bit and both bodies; a joint naming one body twice is refused once.
JAGE_TEST(joints, go_with_their_component_enable_bit_and_bodies) {
    e::World w;
    const e::Entity anchor = body(w, {0, 5, 0}, {0.2f, 0.2f, 0.2f});
    w.get<p::RigidBody>(anchor)->motion = p::MotionType::Static;
    const e::Entity bob = body(w, {1, 5, 0}, {0.2f, 0.2f, 0.2f});
    p::Joint& j = joint_on(w, bob, p::JointKind::Point);
    j.body_b = jage::schema::EntityRef{anchor.id()};
    j.anchor_a = {-1, 0, 0};
    steps(w, 30);
    JAGE_CHECK(p::joint_active(w, bob) && p::joint_stats(w).joints == 1);
    const float held = w.get_read<Transform>(bob)->position.y;
    const e::Entity other = w.create<p::Joint>();
    w.get<p::Joint>(other)->body_a = jage::schema::EntityRef{anchor.id()};
    w.get<p::Joint>(other)->body_b = jage::schema::EntityRef{anchor.id()};
    steps(w, 2);
    JAGE_CHECK(!p::joint_active(w, other) && p::joint_stats(w).joints == 1);
    w.destroy(other);
    w.remove(bob, e::type_id<p::Joint>());
    steps(w, 30);
    JAGE_CHECK(!p::joint_active(w, bob) && p::joint_stats(w).joints == 0);
    JAGE_CHECK(w.get_read<Transform>(bob)->position.y < held - 1);
    w.add(bob, e::type_id<p::Joint>());
    w.get<p::Joint>(bob)->body_b = jage::schema::EntityRef{anchor.id()};
    w.get<p::Joint>(bob)->anchor_a = {-1, 0, 0};
    w.get<Transform>(bob)->position = {1, 5, 0};
    steps(w, 1);
    JAGE_CHECK(p::joint_active(w, bob));
    const e::Entity hanger = w.create<p::Joint>();
    w.get<p::Joint>(hanger)->body_a = jage::schema::EntityRef{bob.id()};
    w.get<p::Joint>(hanger)->body_b = jage::schema::EntityRef{anchor.id()};
    w.set_enabled(hanger, false);
    steps(w, 1);
    JAGE_CHECK(!p::joint_active(w, hanger) && p::joint_stats(w).joints == 1);
    w.set_enabled(hanger, true);
    steps(w, 1);
    JAGE_CHECK(p::joint_active(w, hanger) && p::joint_stats(w).joints == 2);
    w.destroy(anchor);
    steps(w, 1);
    JAGE_CHECK(!p::joint_active(w, bob) && !p::joint_active(w, hanger) && p::joint_stats(w).waiting == 2);
    const float loose = w.get_read<Transform>(bob)->position.y;
    steps(w, 30);
    JAGE_CHECK(w.get_read<Transform>(bob)->position.y < loose - 1);
    p::release(w);
}

// Acceptance: two jointed bodies that overlap do not push each other apart unless collide_connected says they collide.
JAGE_TEST(joints, collide_connected_decides_whether_the_two_bodies_touch) {
    for (const bool collide : {false, true}) {
        e::World w;
        const e::Entity settings = w.create<p::PhysicsSettings>();
        w.get<p::PhysicsSettings>(settings)->gravity = {0, 0, 0};
        const e::Entity a = body(w, {0, 5, 0}, {1, 1, 1});
        const e::Entity b = body(w, {0.6f, 5, 0}, {1, 1, 1});
        p::Joint& j = joint_on(w, b, p::JointKind::Point);
        j.body_b = jage::schema::EntityRef{a.id()};
        j.anchor_b = {0.6f, 0, 0};
        j.collide_connected = collide;
        steps(w, 30);
        bool touched = false;
        for (const p::ContactEvent& ev : p::take_events(w)) touched = touched || ev.kind == p::ContactEvent::Kind::CollisionEnter;
        const float gap = distance(w.get_read<Transform>(a)->position, w.get_read<Transform>(b)->position);
        std::printf("    collide_connected %d: touched %d, centres %.4f m apart\n", collide ? 1 : 0, touched ? 1 : 0, static_cast<double>(gap));
        JAGE_CHECK(touched == collide);
        if (!collide) JAGE_CHECK(std::fabs(gap - 0.6f) < 1e-3f);
        p::release(w);
    }
}

// Acceptance: other make and remove orders, four workers and one give the bits of the pinned hash.
JAGE_TEST(joints, the_solve_order_is_the_scenes_and_the_hash_is_the_same_everywhere) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(4);
    const p::JointBenchReport all = p::run_joint_bench(100, 120, true, 0xFFFFFFFFu);
    const p::JointBenchReport staged = p::run_joint_bench(100, 120, true, 0xFFFFFFFFu, true);
    const p::JointBenchReport jobs = p::run_joint_bench(100, 120, true, 1);
    jage::jobs::stop();
    jage::jobs::start(1);
    const p::JointBenchReport one = p::run_joint_bench(100, 120, true, 1, true);
    jage::jobs::stop();
    std::printf("    joint bench hash %016llx, staged %016llx, job system %016llx (%llu job steps), one worker %016llx\n", static_cast<unsigned long long>(all.hash),
                static_cast<unsigned long long>(staged.hash), static_cast<unsigned long long>(jobs.hash), static_cast<unsigned long long>(jobs.job_steps), static_cast<unsigned long long>(one.hash));
    JAGE_CHECK(all.joints == 90 && jobs.job_steps == 120);
    JAGE_CHECK(staged.hash == all.hash && jobs.hash == all.hash && one.hash == all.hash);
    JAGE_CHECK(all.hash == 0x6798b8fe113739baull);
}

// Acceptance: an anchor scales with its entity and holds wherever collider and centre of mass sit, also when a resize remakes it.
JAGE_TEST(joints, an_anchor_scales_with_its_entity_and_holds_with_a_moved_centre_of_mass) {
    e::World w;
    const e::Entity bob = body(w, {1, 5, 0}, {0.2f, 0.2f, 0.2f});
    w.get<Transform>(bob)->scale = {2, 2, 2};
    w.get<p::Collider>(bob)->center = {0.1f, 0, 0};
    w.get<p::RigidBody>(bob)->center_of_mass = {0, 0.05f, 0};
    p::Joint& j = joint_on(w, bob, p::JointKind::Point);
    j.anchor_a = {-0.5f, 0, 0};
    j.anchor_b = {0, 5, 0};
    float before = 0, after = 0;
    for (int i = 0; i < 240; ++i) {
        p::step(w, 1.0f / 60);
        before = std::max(before, distance(anchor_in_world(w, bob, {-0.5f, 0, 0}), {0, 5, 0}));
    }
    const std::uint64_t made = p::joint_stats(w).made;
    w.get<p::Collider>(bob)->size = {0.3f, 0.3f, 0.3f};
    for (int i = 0; i < 120; ++i) {
        p::step(w, 1.0f / 60);
        after = std::max(after, distance(anchor_in_world(w, bob, {-0.5f, 0, 0}), {0, 5, 0}));
    }
    std::printf("    scaled anchor off its point by %.4f m, %.4f m after the resize (joints made %llu, then %llu)\n", static_cast<double>(before), static_cast<double>(after),
                static_cast<unsigned long long>(made), static_cast<unsigned long long>(p::joint_stats(w).made));
    JAGE_CHECK(before < 0.01f && after < 0.01f);
    JAGE_CHECK(p::joint_stats(w).made == made + 1 && p::joint_active(w, bob));
    p::release(w);
}

// Acceptance: a joint with a non-finite field is refused, a limit range without 0 is clamped, each named once; neither stops the rest.
JAGE_TEST(joints, a_non_finite_joint_is_refused_and_a_clamped_range_is_named_once) {
    e::World w;
    const e::Entity bad = body(w, {0, 5, 0}, {0.2f, 0.2f, 0.2f});
    joint_on(w, bad, p::JointKind::Point).anchor_a.x = std::numeric_limits<float>::quiet_NaN();
    const e::Entity door = body(w, {3, 5, 0}, {0.2f, 0.2f, 0.2f});
    p::Joint& h = joint_on(w, door, p::JointKind::Hinge);
    h.anchor_b = {3, 5, 0};
    h.limit_min = 10;
    h.limit_max = 90;
    const e::Entity huge = body(w, {6, 5, 0}, {0.2f, 0.2f, 0.2f});
    w.get<Transform>(huge)->scale = {2, 1, 1};
    joint_on(w, huge, p::JointKind::Point).anchor_a.x = 3e38f;
    const e::Entity far = body(w, {9, 5, 0}, {0.2f, 0.2f, 0.2f});
    joint_on(w, far, p::JointKind::Point).anchor_a.x = 1e20f;
    Lines got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    steps(w, 3);
    jage::core::set_diagnostic_sink(previous, previous_user);
    for (const std::string& l : got.lines) std::printf("    %s\n", l.c_str());
    const auto count = [&](const char* text) { return std::count_if(got.lines.begin(), got.lines.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; }); };
    JAGE_CHECK(count("rotation or limit is not finite") == 1 && count("lies more than 1e6 m from its body") == 2 && count("clamped") == 1);
    JAGE_CHECK(!p::joint_active(w, bad) && !p::joint_active(w, huge) && !p::joint_active(w, far) && p::joint_active(w, door) && p::joint_stats(w).joints == 1);
    p::release(w);
}

// Acceptance: a slider keeps to its axis and travel, its motor lifts at its speed, pulls to its target and gives way at its force bound.
JAGE_TEST(joints, a_slider_motor_lifts_a_platform_holds_it_and_sinks_when_too_weak) {
    e::World w;
    const e::Entity lift = body(w, {0, 1, 0}, {1, 0.2f, 1});  // 200 kg
    p::Joint& j = joint_on(w, lift, p::JointKind::Slider);
    j.anchor_b = {0, 1, 0};
    j.rotation_a = j.rotation_b = {0, 0, 0.70710678f, 0.70710678f};  // +x onto +y: the way goes up
    j.travel_min = 0;
    j.travel_max = 2;
    j.motor = p::JointMotorMode::Velocity;
    j.motor_speed = 0.5f;
    float aside = 0;
    const auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            p::add_force_at(w, lift, {100, 0, 0}, {0.5f, w.get_read<Transform>(lift)->position.y, 0.5f});
            p::step(w, 1.0f / 60);
            const Transform& t = *w.get_read<Transform>(lift);
            aside = std::max({aside, std::fabs(t.position.x), std::fabs(t.position.z), std::fabs(yaw(t)) / kRad});
        }
        return p::joint_state(w, lift).position;
    };
    const float after_a_second = run(60), at_the_top = run(240);
    const float top_y = w.get_read<Transform>(lift)->position.y;
    w.get<p::Joint>(lift)->motor = p::JointMotorMode::Position;
    w.get<p::Joint>(lift)->motor_target = 0.5f;
    const float held = run(240);
    w.get<p::Joint>(lift)->motor_force = 1000;  // under its weight of 1962 N
    const float sunk = run(240);
    std::printf("    lift %.4f m after a second at 0.5 m/s, %.4f m at its end, %.4f m held at 0.5, %.4f m with a weak motor; %.5f aside, made %llu\n", static_cast<double>(after_a_second),
                static_cast<double>(at_the_top), static_cast<double>(held), static_cast<double>(sunk), static_cast<double>(aside), static_cast<unsigned long long>(p::joint_stats(w).made));
    JAGE_CHECK(std::fabs(after_a_second - 0.5f) < 0.02f);
    JAGE_CHECK(std::fabs(at_the_top - 2) < 0.02f && std::fabs(top_y - 3) < 0.02f);
    JAGE_CHECK(std::fabs(held - (0.5f - 9.81f / (4 * 9.8696f * 4))) < 0.01f);  // a 2 Hz spring under the weight: g / (2 pi f)^2 lower
    JAGE_CHECK(std::fabs(sunk) < 0.02f && aside < 0.02f);
    JAGE_CHECK(p::joint_stats(w).made == 1);
    p::release(w);
}

// Acceptance: a hinge motor turns at its speed, and a new target wakes sleeping bodies without making the joint again.
JAGE_TEST(joints, a_hinge_motor_turns_at_its_speed_and_a_new_target_wakes_a_sleeping_lift) {
    e::World w;
    const e::Entity door = body(w, {10.5f, 1, 0}, {1, 2, 0.1f});
    p::Joint& h = joint_on(w, door, p::JointKind::Hinge);
    h.anchor_a = {-0.5f, 0, 0};
    h.anchor_b = {10, 1, 0};
    h.rotation_a = h.rotation_b = {0, 0, 0.70710678f, 0.70710678f};
    h.motor = p::JointMotorMode::Velocity;
    h.motor_speed = 45;
    const e::Entity lift = body(w, {0, 1, 0}, {1, 0.2f, 1});
    w.get<p::RigidBody>(lift)->allow_sleep = true;
    p::Joint& j = joint_on(w, lift, p::JointKind::Slider);
    j.anchor_b = {0, 1, 0};
    j.rotation_a = j.rotation_b = {0, 0, 0.70710678f, 0.70710678f};
    j.travel_max = 2;
    j.motor = p::JointMotorMode::Position;
    j.motor_target = 0.5f;
    j.motor_frequency = 5;
    steps(w, 60);
    const float turned = p::joint_state(w, door).position;
    steps(w, 300);
    const bool slept = w.get_read<p::RigidBody>(lift)->sleeping;
    const std::uint64_t made = p::joint_stats(w).made;
    w.get<p::Joint>(lift)->motor_target = 1.5f;
    steps(w, 180);
    const float at = p::joint_state(w, lift).position;
    std::printf("    the door at %.2f degrees after a second, %.2f by its yaw rate; the lift slept %d, then at %.4f m\n", static_cast<double>(turned),
                static_cast<double>(w.get_read<p::RigidBody>(door)->angular_velocity.y * kRad), slept ? 1 : 0, static_cast<double>(at));
    JAGE_CHECK(std::fabs(turned - 45) < 1.5f);
    JAGE_CHECK(slept && std::fabs(at - 1.49f) < 0.01f && p::joint_stats(w).made == made && made == 2);
    p::release(w);
}

// Acceptance: a distance is a rope that catches and winds in, and of one length with a frequency a spring, as is a slider from 0 to 0.
JAGE_TEST(joints, a_distance_is_a_rope_or_a_spring_and_a_slider_without_travel_springs_too) {
    e::World w;
    const e::Entity roped = body(w, {0, 5, 0}, {0.2f, 0.2f, 0.2f});  // 8 kg
    p::Joint& rope = joint_on(w, roped, p::JointKind::Distance);
    rope.anchor_b = {0, 6, 0};
    rope.travel_max = 2;
    const e::Entity sprung = body(w, {3, 5, 0}, {0.2f, 0.2f, 0.2f});
    p::Joint& spring = joint_on(w, sprung, p::JointKind::Distance);
    spring.anchor_b = {3, 6, 0};
    spring.travel_min = spring.travel_max = 1;
    spring.spring_frequency = 1;
    const e::Entity strut = body(w, {6, 5, 0}, {0.2f, 0.2f, 0.2f});
    p::Joint& s = joint_on(w, strut, p::JointKind::Slider);
    s.anchor_b = {6, 5, 0};
    s.rotation_a = s.rotation_b = {0, 0, 0.70710678f, 0.70710678f};
    s.travel_min = s.travel_max = 0;
    s.spring_frequency = 1;
    steps(w, 10);
    const float falling = w.get_read<Transform>(roped)->position.y;
    steps(w, 470);
    const float caught = w.get_read<Transform>(roped)->position.y;
    const p::JointState pull = p::joint_state(w, roped);
    const float hangs = w.get_read<Transform>(sprung)->position.y, sags = p::joint_state(w, strut).position;
    for (int i = 0; i < 60; ++i) {
        w.get<p::Joint>(roped)->travel_max -= 1.0f / 60;
        p::step(w, 1.0f / 60);
    }
    steps(w, 30);
    const float wound = w.get_read<Transform>(roped)->position.y;
    std::printf("    rope: %.4f falling, %.4f caught with %.2f N, %.4f wound in; spring %.4f, strut %.4f\n", static_cast<double>(falling), static_cast<double>(caught),
                static_cast<double>(pull.force), static_cast<double>(wound), static_cast<double>(hangs), static_cast<double>(sags));
    constexpr float kSag = 9.81f / (4 * 9.8696f);  // g / (2 pi f)^2 at 1 Hz
    JAGE_CHECK(falling < 4.95f && std::fabs(caught - 4) < 0.01f);
    JAGE_CHECK(pull.active && std::fabs(pull.position - 2) < 0.01f && std::fabs(pull.force - 8 * 9.81f) < 1.0f);
    JAGE_CHECK(std::fabs(wound - 5) < 0.03f);
    JAGE_CHECK(std::fabs(hangs - (5 - kSag)) < 0.005f && std::fabs(sags + kSag) < 0.005f);
    JAGE_CHECK(p::joint_stats(w).made == 3);
    p::release(w);
}

// Acceptance: a joint holds under its breaking load, breaks over it with one event, stays out and holds again when broken is cleared.
JAGE_TEST(joints, a_joint_breaks_over_its_load_once_and_holds_again_when_cleared) {
    e::World w;
    const e::Entity hung = body(w, {0, 5, 0}, {0.2f, 0.2f, 0.2f});  // 78.5 N
    p::Joint& j = joint_on(w, hung, p::JointKind::Fixed);
    j.anchor_b = {0, 5, 0};
    j.break_force = 120;
    const e::Entity weak = body(w, {4, 5, 0}, {1, 0.2f, 0.2f}), strong = body(w, {8, 5, 0}, {1, 0.2f, 0.2f});  // 40 kg
    for (const e::Entity arm : {weak, strong}) {
        p::Joint& a = joint_on(w, arm, p::JointKind::Fixed);  // 392 N m at the end of a metre
        a.anchor_a = {-1, 0, 0};
        a.anchor_b = {arm == weak ? 3.0f : 7.0f, 5, 0};
        a.break_torque = arm == weak ? 200.0f : 1000.0f;
    }
    steps(w, 60);
    std::vector<p::ContactEvent> breaks;
    const auto collect_breaks = [&] {
        for (const p::ContactEvent& ev : p::take_events(w))
            if (ev.kind == p::ContactEvent::Kind::JointBreak) breaks.push_back(ev);
    };
    collect_breaks();
    JAGE_CHECK(breaks.size() == 1 && breaks[0].a == weak && !breaks[0].b.valid());
    JAGE_CHECK(p::joint_active(w, strong) && p::joint_active(w, hung) && w.get_read<p::Joint>(weak)->broken);
    const p::JointState calm = p::joint_state(w, hung);
    breaks.clear();
    for (int i = 0; i < 30; ++i) { p::add_force(w, hung, {0, -30, 0}); p::step(w, 1.0f / 60); }
    const bool held = p::joint_active(w, hung) && std::fabs(w.get_read<Transform>(hung)->position.y - 5) < 0.01f;
    for (int i = 0; i < 30; ++i) { p::add_force(w, hung, {0, -60, 0}); p::step(w, 1.0f / 60); }
    collect_breaks();
    const float fell = w.get_read<Transform>(hung)->position.y;
    std::printf("    %.2f N at rest, held %d under 30 N more, broke at %.2f N, then at y %.3f\n", static_cast<double>(calm.force), held ? 1 : 0,
                breaks.empty() ? 0.0 : static_cast<double>(breaks[0].speed), static_cast<double>(fell));
    JAGE_CHECK(std::fabs(calm.force - 8 * 9.81f) < 1.0f && held);
    JAGE_CHECK(breaks.size() == 1 && breaks[0].a == hung && breaks[0].speed > 120 && breaks[0].speed < 160 && std::fabs(breaks[0].point.y - 5) < 0.01f);
    JAGE_CHECK(w.get_read<p::Joint>(hung)->broken && !p::joint_active(w, hung) && !p::joint_state(w, hung).active && fell < 4.5f && p::joint_stats(w).waiting == 0);
    w.get<p::Joint>(hung)->broken = false;
    w.get<Transform>(hung)->position = {0, 5, 0};
    w.get<p::RigidBody>(hung)->linear_velocity = {0, 0, 0};
    steps(w, 60);
    collect_breaks();
    JAGE_CHECK(p::joint_active(w, hung) && breaks.size() == 1 && std::fabs(w.get_read<Transform>(hung)->position.y - 5) < 0.01f);
    p::release(w);
}

// Acceptance: a body-to-body joint goes through a save slot and comes back between the same two bodies of a fresh world.
JAGE_TEST(joints, a_saved_joint_between_two_bodies_loads_into_a_fresh_world) {
    namespace ps = jage::persist;
    const auto stable = [](e::World& w, e::Entity x, std::uint64_t id) {
        w.add(x, e::type_id<jage::ecs::StableId>());
        w.get<jage::ecs::StableId>(x)->value = id;
    };
    e::World before;
    const e::Entity anchor = body(before, {0, 5, 0}, {0.2f, 0.2f, 0.2f});
    before.get<p::RigidBody>(anchor)->motion = p::MotionType::Static;
    const e::Entity bob = body(before, {1, 5, 0}, {0.2f, 0.2f, 0.2f});
    stable(before, anchor, 0x5ab1e01);
    stable(before, bob, 0x5ab1e02);
    p::Joint& j = joint_on(before, bob, p::JointKind::Point);
    j.body_b = jage::schema::EntityRef{anchor.id()};
    j.anchor_a = {-1, 0, 0};
    ps::SavePayload payload;
    std::string error;
    for (const e::Entity x : {bob, anchor}) {
        ps::EntityRecord r;
        JAGE_CHECK(ps::capture_entity(before, x, r, error));
        payload.entities.push_back(std::move(r));
    }
    const jage::test::TempDir dir_tmp_1("joint-save", false);
    const std::string& dir = dir_tmp_1.path();
    (void)jage::platform::create_directories(dir);
    ps::KvStore store;
    JAGE_CHECK(store.open(dir, error));
    ps::SaveSystem saves(store, ps::SaveOptions{});
    JAGE_CHECK(saves.save(ps::SlotId{ps::SlotKind::Manual, 0}, payload, 1000, error) == ps::SaveResult::Saved);
    ps::SavePayload loaded;
    ps::SlotInfo info;
    ps::MigrationReport report;
    const bool read = saves.load(ps::SlotId{ps::SlotKind::Manual, 0}, loaded, info, report, error);
    std::printf("    the slot %s%s\n", read ? "loads" : "does not load: ", read ? "" : error.c_str());
    JAGE_CHECK(read && loaded.entities.size() == 2);
    e::World after;
    p::link_physics_components();
    std::vector<e::Entity> made;
    for (const ps::EntityRecord& r : loaded.entities) {
        made.push_back(after.create<Transform>());
        stable(after, made.back(), r.stable);
    }
    for (std::size_t i = 0; read && i < loaded.entities.size(); ++i) JAGE_CHECK(ps::apply_record(after, made[i], loaded.entities[i], report));
    const p::Joint* back = read ? after.get_read<p::Joint>(made[0]) : nullptr;
    JAGE_CHECK(back != nullptr && made.size() == 2 && back->body_b.id == made[1].id());
    steps(after, 60);
    JAGE_CHECK(p::joint_active(after, made[0]) && std::fabs(distance(after.get_read<Transform>(made[0])->position, {0, 5, 0}) - 1) < 0.01f);
    e::World alone;
    const e::Entity lone = alone.create<Transform>();
    Lines got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    const bool applied = read && ps::apply_record(alone, lone, loaded.entities[0], report);
    jage::core::set_diagnostic_sink(previous, previous_user);
    const p::Joint* stray = alone.get_read<p::Joint>(lone);
    JAGE_CHECK(applied && stray != nullptr && stray->body_b.id == 0 && got.lines.size() == 1 && got.lines[0].find("stable id 95100417") != std::string::npos);
    p::release(after);
    p::release(before);
    store.close();
    (void)jage::platform::remove_directory(dir);
}

// A joint to the world named its place in the origin's frame alone: after a shift, built again, it held the body a whole shift away
JAGE_TEST(joints, a_joint_to_the_world_keeps_its_place_over_an_origin_shift_and_built_again_after_it) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        e::World w;
        const e::Entity origin = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(origin)->space = space;
        w.get<jage::scene::SceneOrigin>(origin)->ecef = space == jage::scene::WorldSpace::Flat ? jage::schema::Vec3d{700000.3, 0, 400000.7} : jage::schema::Vec3d{6378137.0, 0, 0};
        const e::Entity bob = body(w, {2.3f, 4, -1.1f}, {0.4f, 0.4f, 0.4f});
        p::Joint& hung = joint_on(w, bob, p::JointKind::Point);
        hung.anchor_a = {0, 1, 0};
        hung.anchor_b = {2.3f, 5, -1.1f};
        steps(w, 60);
        const p::Vec3d before = p::body_state_world(w, bob).position;
        const std::uint64_t made = p::joint_stats(w).made;
        jage::scene::OriginWatch watch(w);
        (void)watch.moved();
        jage::schema::Vec3d& at = w.get<jage::scene::SceneOrigin>(origin)->ecef;
        (space == jage::scene::WorldSpace::Flat ? at.x : at.y) += 777.77;
        JAGE_CHECK(watch.moved());
        Transform& t = *w.get<Transform>(bob);
        t.position = watch.map(t.position);
        t.rotation = watch.map_rotation(t.rotation);
        steps(w, 5);
        const std::uint64_t kept = p::joint_stats(w).made;
        w.get<p::Joint>(bob)->swing_limit += 1;  // no tuning, so the joint is made again, from its new numbers
        steps(w, 60);
        const p::Vec3d after = p::body_state_world(w, bob).position;
        const double off = std::sqrt((after.x - before.x) * (after.x - before.x) + (after.y - before.y) * (after.y - before.y) + (after.z - before.z) * (after.z - before.z));
        std::printf("    %s: made %llu, %llu after the shift, %llu after the change; the bob %.6f m from its place\n", std::string(jage::scene::world_space_name(space)).c_str(), static_cast<unsigned long long>(made),
                    static_cast<unsigned long long>(kept), static_cast<unsigned long long>(p::joint_stats(w).made), off);
        JAGE_CHECK(kept == made && p::joint_stats(w).made == made + 1 && p::joint_active(w, bob));
        JAGE_CHECK(off < 0.01);
        p::release(w);
    }
}

// Bug: an origin's move mapped the world anchor of a template too, whose Transform stays as authored.
JAGE_TEST(joints, an_origins_move_leaves_a_templates_world_anchor_as_authored) {
    namespace sc = jage::scene;
    e::World w;
    const e::Entity origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    const auto hung = [&](p::Vec3 at) {
        const e::Entity b = body(w, at, {0.4f, 0.4f, 0.4f});
        joint_on(w, b, p::JointKind::Point).anchor_b = {at.x, 5, 0};
        return b;
    };
    const e::Entity stands = hung({1, 4, 0}), authored = hung({3, 4, 0});
    w.add(authored, e::type_id<sc::PrefabTemplate>());
    w.set_enabled(authored, false);
    p::step(w, 1.0f / 60);
    w.get<sc::SceneOrigin>(origin)->ecef = {100, 0, 0};
    w.get<Transform>(stands)->position.x -= 100;
    p::step(w, 1.0f / 60);
    JAGE_CHECK(w.get_read<p::Joint>(stands)->anchor_b.x == -99 && w.get_read<p::Joint>(authored)->anchor_b.x == 3);
    p::release(w);
}

// Bug: the world's half stood on a float's grid of the world's numbers, 6 cm wide 700 km out and half a metre on the globe, and kicked the body from step to step
JAGE_TEST(joints, a_joint_to_the_world_swings_within_a_millimetre_far_from_the_worlds_zero) {
    namespace sc = jage::scene;
    for (const auto space : {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic})
        for (const auto kind : {p::JointKind::Point, p::JointKind::Hinge, p::JointKind::SwingTwist, p::JointKind::Distance}) {
            e::World w;
            const e::Entity origin = w.create<sc::SceneOrigin>();
            w.get<sc::SceneOrigin>(origin)->space = space;
            w.get<sc::SceneOrigin>(origin)->ecef = space == sc::WorldSpace::Flat ? p::Vec3d{700000.3, 0, 400000.7} : jage::core::geo::to_ecef({51.2562, 7.1508, 163.4});
            constexpr float kLean = 0.2f;  // radians off the plumb line, slow enough for a step to stay on the circle
            const p::Vec3 pin{2.3f, 5, -1.1f};
            const e::Entity bob = body(w, {pin.x + std::sin(kLean), pin.y - std::cos(kLean), pin.z}, {0.4f, 0.4f, 0.4f});
            p::Joint& hung = joint_on(w, bob, kind);
            const bool rope = kind == p::JointKind::Distance;
            const p::Vec3 at = rope ? p::Vec3{} : p::Vec3{-std::sin(kLean), std::cos(kLean), 0};
            hung.anchor_a = at;
            hung.anchor_b = pin;
            hung.travel_min = hung.travel_max = 1;
            if (kind == p::JointKind::Hinge) hung.rotation_a = hung.rotation_b = {0, -0.70710678f, 0, 0.70710678f};  // about the scene's z
            const p::Vec3d to = sc::to_world(w, pin), start = sc::to_world(w, w.get_read<Transform>(bob)->position);  // the first step makes the body
            double off = 0, way = 0;
            for (int i = 0; i < 120; ++i) {
                p::step(w, 1.0f / 60);
                const p::BodyStateWorld s = p::body_state_world(w, bob);
                const p::Vec3 arm = rotate(s.rotation, at);
                off = std::max(off, std::fabs(std::hypot(s.position.x + static_cast<double>(arm.x) - to.x, s.position.y + static_cast<double>(arm.y) - to.y, s.position.z + static_cast<double>(arm.z) - to.z) - (rope ? 1 : 0)));
                way = std::max(way, std::hypot(s.position.x - start.x, s.position.y - start.y, s.position.z - start.z));
            }
            std::printf("    %s, kind %d: at most %.6f m off its anchor on a way of %.3f m\n", std::string(sc::world_space_name(space)).c_str(), static_cast<int>(kind), off, way);
            JAGE_CHECK(p::joint_active(w, bob) && off < 1e-3 && way > 0.3 && way < 0.5);
            p::release(w);
        }
}
