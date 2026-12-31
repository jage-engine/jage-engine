#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "jage/character/first_person.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/character.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
using namespace character;
using replication::CharacterCommand;
using replication::FirstPersonInput;
using replication::StarterDeviceInput;
using scene::Transform;

bool available() {
    const bool ready = schema::find_type("FirstPerson") && schema::find_type("FirstPersonInput") &&
                       schema::find_type("UseTarget") && schema::find_type("CharacterUse");
    JAGE_CHECK(ready);
    return ready;
}

struct Course {
    ecs::World world;
    sim::Simulation sim{world, 60};
    ecs::Entity body = world.create<Transform, physics::CharacterMotor, CharacterCommand, FirstPerson, FirstPersonInput>();
    ecs::Entity floor = box({0, -0.5f, 0}, {100, 1, 100});

    ecs::Entity box(schema::Vec3 at, schema::Vec3 size) {
        const auto e = world.create<Transform, physics::Collider>();
        world.get<Transform>(e)->position = at;
        world.get<physics::Collider>(e)->size = size;
        return e;
    }
    void run(std::uint64_t steps) { (void)sim.run(steps); }
    template<class T> T& get() { return *world.get<T>(body); }
    schema::Vec3 position() { return get<Transform>().position; }
    void start() {
        get<physics::CharacterMotor>().statics_only = false;
        physics::sync(world);
        run(4);
        JAGE_CHECK(get<physics::CharacterMotor>().grounded);
    }
};

JAGE_TEST(first_person, repeated_inputs_produce_identical_motion_look_and_use) {
    if (!available()) return;
    Course a, b;
    for (Course* c : {&a, &b}) {
        const auto t = c->box({0, 1.5f, 2.0f}, {0.6f, 0.6f, 0.6f});
        c->world.add(t, ecs::type_id<UseTarget>());
        c->start();
    }
    const auto begin = platform::thread_cpu_ns();
    for (int tick = 0; tick < 300; ++tick) {
        for (Course* c : {&a, &b}) {
            auto& cmd = c->get<CharacterCommand>();
            auto& fp_in = c->get<FirstPersonInput>();
            cmd.y = tick < 60 ? 0.5f : 0.0f;
            cmd.x = tick >= 60 && tick < 120 ? 0.5f : 0.0f;
            fp_in.yaw = (tick >= 10 && tick < 150) ? 15.0f : 0.0f;
            fp_in.pitch = tick >= 20 ? 10.0f : 0.0f;
            fp_in.view_distance = (tick >= 180 && tick < 210) ? 2.0f : 0.0f;
            fp_in.use.count = (tick == 240) ? 1u : 0u;
            c->run(1);
        }
        const auto pa = a.position(), pb = b.position();
        const auto& fa = a.get<FirstPerson>();
        const auto& fb = b.get<FirstPerson>();
        JAGE_CHECK(pa.x == pb.x && pa.y == pb.y && pa.z == pb.z);
        JAGE_CHECK(fa.yaw == fb.yaw && fa.pitch == fb.pitch && fa.view_distance == fb.view_distance &&
                   fa.use_count == fb.use_count && fa.first_person == fb.first_person);
    }
    const auto elapsed = platform::thread_cpu_ns() - begin;
    std::printf("    600 fixed first-person ticks in two worlds, %.2f us CPU per tick\n",
                static_cast<double>(elapsed) / 600000.0);
    JAGE_CHECK(std::abs(a.position().z) > 0.1f);
}

JAGE_TEST(first_person, absolute_look_moves_relative_to_heading_and_never_drifts_when_repeated) {
    if (!available()) return;
    Course c;
    c.start();
    c.get<FirstPersonInput>().yaw = 90.0f;
    c.get<FirstPersonInput>().pitch = 150.0f;
    c.get<FirstPersonInput>().view_distance = 2.5f;
    // Repeating the same absolute input across 5 ticks simulates a hitch with zero spin or drift.
    c.run(5);
    JAGE_CHECK(std::abs(c.get<FirstPerson>().yaw - 90.0f) < 1e-4f);
    JAGE_CHECK(std::abs(c.get<FirstPerson>().pitch - c.get<FirstPerson>().pitch_limit) < 1e-4f);
    JAGE_CHECK(std::abs(c.get<FirstPerson>().view_distance - 2.5f) < 1e-4f);
    // Moving forward at yaw 90 advances along +X.
    c.get<CharacterCommand>().y = 1.0f;
    c.run(30);
    JAGE_CHECK(c.position().x > 1.0f && std::abs(c.position().z) < 0.05f);
    // Non-finite look and distance inputs never corrupt state.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    c.get<FirstPersonInput>().yaw = qnan;
    c.get<FirstPersonInput>().pitch = qnan;
    c.get<FirstPersonInput>().view_distance = qnan;
    c.run(1);
    JAGE_CHECK(std::isfinite(c.get<FirstPerson>().yaw) && std::isfinite(c.get<FirstPerson>().pitch) &&
               std::isfinite(c.get<FirstPerson>().view_distance));
}

// Bug: the look went into the Transform alone, and a character with a WorldPosition stood turned towards its walk.
JAGE_TEST(first_person, a_strafing_character_with_a_world_position_faces_its_look) {
    if (!available()) return;
    Course c;
    scene::set_world_space(c.world, scene::WorldSpace::Flat);
    c.world.add(c.body, ecs::type_id<scene::WorldPosition>());
    c.start();
    c.get<FirstPersonInput>().yaw = 0;
    c.get<CharacterCommand>().x = 1;
    double beside = 0;
    for (int i = 0; i < 60; ++i) {
        c.run(1);
        const auto r = c.world.get_read<scene::WorldPosition>(c.body)->rotation;
        beside = std::max(beside, std::fabs(2 * std::atan2(r.y, r.w)) * 57.29577951308232);
    }
    std::printf("    a strafe of %.2f m, at most %.4f degrees beside the look\n", static_cast<double>(std::fabs(c.position().x)), beside);
    JAGE_CHECK(std::fabs(c.position().x) > 1 && beside < 0.01);
}

JAGE_TEST(first_person, crouch_lowers_eye_and_waits_for_headroom_under_overhang) {
    if (!available()) return;
    Course c;
    (void)c.box({0, 2.0f, 0}, {4.0f, 1.0f, 4.0f});  // underside at y = 1.5 m
    c.start();
    const float stand_eye = eye_position(c.get<Transform>(), c.get<physics::CharacterMotor>(), c.get<FirstPerson>()).y;
    c.get<FirstPersonInput>().crouch = true;
    c.run(4);
    const float crouch_eye = eye_position(c.get<Transform>(), c.get<physics::CharacterMotor>(), c.get<FirstPerson>()).y;
    JAGE_CHECK(c.get<FirstPerson>().crouched && crouch_eye < stand_eye - 0.3f);
    // Releasing crouch under the 1.5 m overhang keeps the capsule crouched until clear.
    c.get<FirstPersonInput>().crouch = false;
    c.run(4);
    JAGE_CHECK(c.get<FirstPerson>().crouched);
    // Moving clear of the overhang allows standing again.
    c.get<Transform>().position = {10.0f, 0.0f, 0.0f};
    physics::sync(c.world);
    c.run(4);
    JAGE_CHECK(!c.get<FirstPerson>().crouched);
}

// A solid object around the head that hangs below him is no ceiling and does not hide what he uses.
JAGE_TEST(first_person, a_solid_part_of_the_character_lets_it_stand_up_and_use) {
    if (!available()) return;
    Course c;
    const auto part = c.box({0, 1.5f, 0}, {0.6f, 0.6f, 0.6f});
    JAGE_CHECK(ecs::set_parent(c.world, part, c.body));
    const auto target = c.box({0, 1.6f, 2.0f}, {0.6f, 0.6f, 0.6f});
    c.world.add(target, ecs::type_id<UseTarget>());
    c.start();
    c.get<FirstPersonInput>().crouch = true;
    c.run(4);
    JAGE_CHECK(c.get<FirstPerson>().crouched);
    c.get<FirstPersonInput>().crouch = false;
    c.run(4);
    JAGE_CHECK(!c.get<FirstPerson>().crouched);
    bool blocked = false;
    const auto hit = find_use_target(c.world, c.body, {0, 1.6f, 0}, {0, 0, 1}, 4.0f, physics::kAllLayers, &blocked);
    JAGE_CHECK(hit.entity == target && !blocked);
}

JAGE_TEST(first_person, moving_and_rotating_platform_carries_position_and_heading) {
    if (!available()) return;
    Course c;
    const auto plat = c.world.create<Transform, physics::Collider, physics::RigidBody>();
    c.world.get<Transform>(plat)->position = {0, 0.25f, 0};
    c.world.get<physics::Collider>(plat)->size = {6, 0.5f, 6};
    c.world.get<physics::RigidBody>(plat)->motion = physics::MotionType::Kinematic;
    c.get<Transform>().position = {0, 0.5f, 0};
    c.start();

    const float start_x = c.position().x;
    const float start_yaw = c.get<FirstPerson>().yaw;
    for (int i = 0; i < 10; ++i) {
        c.world.get<Transform>(plat)->position.x += 0.1f;
        const float angle_rad = static_cast<float>(i + 1) * 0.0523598776f;  // +3 deg per tick
        c.world.get<Transform>(plat)->rotation = {0, std::sin(angle_rad * 0.5f), 0, std::cos(angle_rad * 0.5f)};
        physics::sync(c.world);
        c.run(1);
    }
    JAGE_CHECK((c.position().x - start_x) > 0.85f);
    JAGE_CHECK(std::abs(c.get<FirstPerson>().yaw - (start_yaw + 30.0f)) < 1.0f);
}

JAGE_TEST(first_person, use_events_emit_live_suppress_resim_and_respect_authority) {
    if (!available()) return;
    Course c;
    const auto clear_t = c.box({0, 1.5f, 2.0f}, {0.6f, 0.6f, 0.6f});
    c.world.add(clear_t, ecs::type_id<UseTarget>());
    const auto locked_t = c.box({2.0f, 1.5f, 0}, {0.6f, 0.6f, 0.6f});
    c.world.add(locked_t, ecs::type_id<UseTarget>());
    c.world.get<UseTarget>(locked_t)->locked = true;
    (void)c.box({0, 1.5f, -1.0f}, {4.0f, 3.0f, 0.4f});
    const auto blocked_t = c.box({0, 1.5f, -2.0f}, {0.6f, 0.6f, 0.6f});
    c.world.add(blocked_t, ecs::type_id<UseTarget>());
    const auto far_t = c.box({-6.0f, 1.5f, 0}, {0.6f, 0.6f, 0.6f});
    c.world.add(far_t, ecs::type_id<UseTarget>());
    c.world.get<UseTarget>(far_t)->range = 10.0f;
    c.start();
    (void)replication::take_character_use_events(c.world);

    // Clear target activates on press tick and emits a CharacterUse event through the simulation.
    JAGE_CHECK(c.get<FirstPerson>().focus_target.id == clear_t.id());
    c.get<FirstPersonInput>().use.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().use.count = 0;
    c.run(2);
    const auto live_events = replication::take_character_use_events(c.world);
    JAGE_CHECK(live_events.size() == 1 && live_events[0].actor.id == c.body.id() &&
               live_events[0].target.id == clear_t.id() && live_events[0].outcome == UseOutcome::Activated);
    JAGE_CHECK(c.world.get_read<UseTarget>(clear_t)->uses == 1 && c.get<FirstPerson>().use_count == 1 &&
               c.get<FirstPerson>().last_outcome == UseOutcome::Activated &&
               c.world.get_read<UseTarget>(clear_t)->last_actor.id == c.body.id());

    // Resimulating via NetTime suppresses CharacterUse emission.
    const auto nt_e = c.world.create<replication::NetTime>();
    c.world.get<replication::NetTime>(nt_e)->resimulating = 1;
    c.get<FirstPersonInput>().use.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().use.count = 0;
    c.world.get<replication::NetTime>(nt_e)->resimulating = 0;
    JAGE_CHECK(replication::take_character_use_events(c.world).empty());

    // Non-authoritative step updates owner prediction without mutating UseTarget on another entity.
    const std::uint32_t uses_before = c.world.get_read<UseTarget>(clear_t)->uses;
    FirstPersonControl pred_in{};
    pred_in.use = true;
    CharacterUse pred_ev{};
    step_first_person(c.world, c.body, c.get<Transform>(), c.get<physics::CharacterMotor>(),
                      c.get<FirstPerson>(), &pred_in, {}, 1.0f / 60.0f, &pred_ev, false);
    JAGE_CHECK(pred_ev.outcome == UseOutcome::Activated);
    JAGE_CHECK(c.world.get_read<UseTarget>(clear_t)->uses == uses_before);

    // Locked target refuses activation with Locked.
    c.get<FirstPersonInput>().yaw = 90.0f;
    c.get<FirstPersonInput>().use.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(locked_t)->uses == 0 &&
               c.get<FirstPerson>().last_outcome == UseOutcome::Locked);

    // Target behind wall is blocked.
    c.get<FirstPersonInput>().yaw = 180.0f;
    c.get<FirstPersonInput>().use.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(blocked_t)->uses == 0 &&
               c.get<FirstPerson>().last_outcome == UseOutcome::Blocked);

    // Out-of-range target reports OutOfRange.
    c.get<FirstPersonInput>().yaw = 270.0f;
    c.get<FirstPersonInput>().use.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(far_t)->uses == 0 &&
               c.get<FirstPerson>().last_outcome == UseOutcome::OutOfRange);

    // Deterministic tie-break selects the smaller entity id under reversed insertion.
    ecs::World w1, w2;
    const auto a1 = w1.create<Transform, UseTarget>();
    const auto b1 = w1.create<Transform, UseTarget>();
    w1.get<Transform>(a1)->position = {0, 1.6f, 2.0f};
    w1.get<Transform>(b1)->position = {0, 1.6f, 2.0f};
    const auto hit1 = find_use_target(w1, {}, {0, 1.6f, 0}, {0, 0, 1}, 4.0f);
    const auto b2 = w2.create<Transform, UseTarget>();
    const auto a2 = w2.create<Transform, UseTarget>();
    w2.get<Transform>(b2)->position = {0, 1.6f, 2.0f};
    w2.get<Transform>(a2)->position = {0, 1.6f, 2.0f};
    const auto hit2 = find_use_target(w2, {}, {0, 1.6f, 0}, {0, 0, 1}, 4.0f);
    JAGE_CHECK(hit1.entity == a1 && hit2.entity == b2 && hit1.entity.id() < b1.id() && hit2.entity.id() < a2.id());
}

JAGE_TEST(first_person, hybrid_zoom_and_toggle_cross_between_first_person_and_follow) {
    if (!available()) return;
    Course c;
    c.get<FirstPerson>().view_distance = 0.0f;
    c.get<FirstPerson>().follow_distance = 4.0f;
    c.get<FirstPerson>().crossover_distance = 0.6f;
    c.start();
    JAGE_CHECK(c.get<FirstPerson>().first_person);

    // Toggle switches from first-person to remembered follow distance once per press.
    c.get<FirstPersonInput>().view_distance = -1.0f;
    c.get<FirstPersonInput>().toggle_view.count = 1;
    c.run(1);
    c.get<FirstPersonInput>().toggle_view.count = 0;
    c.run(2);
    JAGE_CHECK(!c.get<FirstPerson>().first_person && std::abs(c.get<FirstPerson>().view_distance - 4.0f) < 1e-4f);

    // Zoom in steps across crossover into first-person via apply_first_person_input.
    StarterDeviceInput zoom_in{};
    zoom_in.zoom = 7.0f;
    replication::apply_first_person_input(zoom_in, c.get<FirstPerson>(),
                                          c.get<CharacterCommand>(), c.get<FirstPersonInput>());
    c.run(1);
    JAGE_CHECK(c.get<FirstPerson>().first_person && c.get<FirstPerson>().view_distance <= 0.6f);
    // Zoom back out restores follow view.
    StarterDeviceInput zoom_out{};
    zoom_out.zoom = -4.0f;
    replication::apply_first_person_input(zoom_out, c.get<FirstPerson>(),
                                          c.get<CharacterCommand>(), c.get<FirstPersonInput>());
    c.run(1);
    JAGE_CHECK(!c.get<FirstPerson>().first_person && c.get<FirstPerson>().view_distance > 0.6f);
}

JAGE_TEST(first_person, playable_native_fixture_moves_and_maps_all_input_devices) {
    if (!available()) return;
    ecs::World world;
    const auto fx = make_first_person_fixture(world);
    JAGE_CHECK(world.has<CharacterCommand>(fx.character) && world.has<FirstPersonInput>(fx.character));
    sim::Simulation sim{world, 60};
    physics::sync(world);
    (void)sim.run(4);

    // Apply device inputs covering keyboard/mouse, gamepad and touch motion, look, zoom, toggle and use.
    StarterDeviceInput dev{};
    dev.move_y = 1.0f;
    dev.look_dx = 12.0f;
    dev.look_dy = 8.0f;
    dev.crouch = true;
    dev.use = true;
    replication::apply_first_person_input(dev, *world.get_read<FirstPerson>(fx.character),
                                          *world.get<CharacterCommand>(fx.character),
                                          *world.get<FirstPersonInput>(fx.character));
    (void)sim.run(1);
    const auto events = replication::take_character_use_events(world);
    JAGE_CHECK(!events.empty() && events[0].outcome == UseOutcome::Activated);
    JAGE_CHECK(world.get_read<UseTarget>(fx.target)->uses == 1);

    dev.use = false;
    dev.crouch = false;
    dev.look_dx = 0.0f;
    dev.look_dy = 0.0f;
    for (int i = 0; i < 20; ++i) {
        replication::apply_first_person_input(dev, *world.get_read<FirstPerson>(fx.character),
                                              *world.get<CharacterCommand>(fx.character),
                                              *world.get<FirstPersonInput>(fx.character));
        (void)sim.run(1);
    }
    const auto pos = world.get_read<Transform>(fx.character)->position;
    JAGE_CHECK(pos.z > 0.3f && pos.x > 0.05f);

    // Headless platform device sampler returns clean finite defaults with no window.
    replication::TouchTracker touch{};
    const StarterDeviceInput sampled = replication::sample_starter_devices(0, 1.0f / 60.0f, touch);
    JAGE_CHECK(std::isfinite(sampled.move_x) && std::isfinite(sampled.move_y) &&
               std::isfinite(sampled.look_dx) && std::isfinite(sampled.look_dy));
    physics::release(world);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
