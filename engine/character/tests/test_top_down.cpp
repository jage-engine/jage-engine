#include <cmath>
#include <cstdio>

#include "jage/character/top_down.hpp"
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
using replication::StarterDeviceInput;
using replication::TopDownInput;
using scene::Transform;

bool available() {
    const bool ready = schema::find_type("TopDown") && schema::find_type("TopDownInput") &&
                       schema::find_type("UseTarget") && schema::find_type("CharacterUse");
    JAGE_CHECK(ready);
    return ready;
}

struct Course {
    ecs::World world;
    sim::Simulation sim{world, 60};
    ecs::Entity body = world.create<Transform, physics::CharacterMotor, CharacterCommand, TopDown, TopDownInput>();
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

JAGE_TEST(top_down, repeated_inputs_produce_identical_motion_and_use) {
    if (!available()) return;
    Course a, b;
    for (Course* c : {&a, &b}) {
        const auto t = c->box({0, 0.8f, 2.0f}, {0.8f, 1.6f, 0.8f});
        c->world.add(t, ecs::type_id<UseTarget>());
        c->start();
    }
    const auto begin = platform::thread_cpu_ns();
    for (int tick = 0; tick < 240; ++tick) {
        for (Course* c : {&a, &b}) {
            auto& cmd = c->get<CharacterCommand>();
            auto& in = c->get<TopDownInput>();
            in.camera_yaw = tick < 60 ? 0.0f : 45.0f;
            in.camera_distance = tick >= 90 ? 10.0f : -1.0f;
            cmd.y = tick < 40 ? 0.8f : 0.0f;
            in.move_to.count = (tick == 60) ? 1u : 0u;
            in.target_point = {2, 0, 2.5};
            in.use.count = (tick == 160) ? 1u : 0u;
            c->run(1);
        }
        const auto pa = a.position(), pb = b.position();
        const auto& ta = a.get<TopDown>();
        const auto& tb = b.get<TopDown>();
        JAGE_CHECK(pa.x == pb.x && pa.y == pb.y && pa.z == pb.z);
        JAGE_CHECK(ta.camera_distance == tb.camera_distance && ta.use_count == tb.use_count);
    }
    const auto elapsed = platform::thread_cpu_ns() - begin;
    std::printf("    480 fixed top-down ticks in two worlds, %.2f us CPU per tick\n",
                static_cast<double>(elapsed) / 480000.0);
    JAGE_CHECK(std::abs(a.position().x) > 0.5f && std::abs(a.position().z) > 0.5f);
}

JAGE_TEST(top_down, ground_relative_input_follows_camera_yaw_and_collides_with_obstacles) {
    if (!available()) return;
    Course c;
    c.box({2.0f, 1.0f, 0.0f}, {1.0f, 2.0f, 2.0f});
    c.start();
    // Camera azimuth 90 degrees turns stick forward (+y) along +X directly into the obstacle at x = 1.5.
    c.get<TopDownInput>().camera_yaw = 90.0f;
    c.get<CharacterCommand>().y = 1.0f;
    c.run(60);
    const float limit = 1.5f - c.get<physics::CharacterMotor>().radius;
    JAGE_CHECK(c.position().x > 0.8f && c.position().x <= limit + 0.02f);
    JAGE_CHECK(std::abs(c.position().z) < 0.05f);
}

JAGE_TEST(top_down, click_to_move_brakes_without_overshoot_at_run_and_sprint_and_yields_to_stick) {
    if (!available()) return;
    for (const std::uint8_t gait : {std::uint8_t{2}, std::uint8_t{3}}) {
        Course c;
        c.start();
        c.get<CharacterCommand>().gait = gait;
        c.get<TopDownInput>().move_to.count = 1;
        c.get<TopDownInput>().target_point = {3, 0, 3};
        c.run(1);
        c.get<TopDownInput>().move_to.count = 0;
        JAGE_CHECK(c.get<TopDown>().has_destination);
        c.run(150);
        JAGE_CHECK(!c.get<TopDown>().has_destination);
        const float err = std::hypot(c.position().x - 3.0f, c.position().z - 3.0f);
        // Braking envelope stops inside arrival_radius (0.15 m) at both run (4 m/s) and sprint (6 m/s).
        JAGE_CHECK(err <= 0.15f);
    }

    Course c;
    c.start();
    c.get<TopDownInput>().move_to.count = 1;
    c.get<TopDownInput>().target_point = {-6, 0, -6};
    c.run(1);
    c.get<TopDownInput>().move_to.count = 0;
    JAGE_CHECK(c.get<TopDown>().has_destination);
    c.get<CharacterCommand>().y = 1.0f;
    c.run(1);
    JAGE_CHECK(!c.get<TopDown>().has_destination);
}

JAGE_TEST(top_down, moving_support_carries_standing_and_click_to_move_character) {
    if (!available()) return;
    Course c;
    c.world.add(c.floor, ecs::type_id<physics::RigidBody>());
    c.world.get<physics::RigidBody>(c.floor)->motion = physics::MotionType::Kinematic;
    c.start();
    c.world.get<Transform>(c.floor)->position.x += 0.75f;
    c.run(3);
    JAGE_CHECK(std::abs(c.position().x - 0.75f) < 0.02f);

    // Click-to-move goal translates with the moving deck rather than stalling early.
    const float start_z = c.position().z;
    c.get<TopDownInput>().move_to.count = 1;
    c.get<TopDownInput>().target_point = scene::to_world(c.world, {c.position().x, 0.0f, start_z + 2.5f});
    c.run(1);
    c.get<TopDownInput>().move_to.count = 0;
    for (int i = 0; i < 60; ++i) {
        c.world.get<Transform>(c.floor)->position.x += 0.05f;
        physics::sync(c.world);
        c.run(1);
    }
    JAGE_CHECK(std::abs(c.position().z - (start_z + 2.5f)) <= 0.18f);
}

JAGE_TEST(top_down, use_events_authority_explicit_target_and_outcomes) {
    if (!available()) return;
    Course c;
    const auto clear_t = c.box({0, 0.8f, 2.0f}, {0.8f, 1.6f, 0.8f});
    c.world.add(clear_t, ecs::type_id<UseTarget>());
    const auto locked_t = c.box({-2.0f, 0.8f, 0}, {0.8f, 1.6f, 0.8f});
    c.world.add(locked_t, ecs::type_id<UseTarget>());
    c.world.get<UseTarget>(locked_t)->locked = true;
    c.box({0, 1.5f, -1.0f}, {6.0f, 3.0f, 0.4f});
    const auto blocked_t = c.box({0, 0.8f, -2.0f}, {0.8f, 1.6f, 0.8f});
    c.world.add(blocked_t, ecs::type_id<UseTarget>());
    const auto far_t = c.box({4.8f, 0.8f, 0.0f}, {0.8f, 1.6f, 0.8f});
    c.world.add(far_t, ecs::type_id<UseTarget>());
    c.world.get<UseTarget>(far_t)->range = 3.0f;
    c.start();
    (void)replication::take_character_use_events(c.world);

    // Clear target activates once and emits live CharacterUse event.
    c.get<TopDownInput>().selected_target = {clear_t.id()};
    c.get<TopDownInput>().target_requested = true;
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    c.run(2);
    const auto live_events = replication::take_character_use_events(c.world);
    JAGE_CHECK(live_events.size() == 1 && live_events[0].actor.id == c.body.id() &&
               live_events[0].target.id == clear_t.id() && live_events[0].outcome == UseOutcome::Activated);
    JAGE_CHECK(c.world.get_read<UseTarget>(clear_t)->uses == 1 && c.get<TopDown>().use_count == 1 &&
               c.get<TopDown>().last_outcome == UseOutcome::Activated);

    // Resimulation suppresses CharacterUse events.
    const auto nt = c.world.create<replication::NetTime>();
    c.world.get<replication::NetTime>(nt)->resimulating = 1;
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    c.world.get<replication::NetTime>(nt)->resimulating = 0;
    JAGE_CHECK(replication::take_character_use_events(c.world).empty());

    // Non-authoritative step does not mutate UseTarget::uses.
    const std::uint32_t uses_before = c.world.get_read<UseTarget>(clear_t)->uses;
    TopDownControl pred_in{};
    pred_in.use = true;
    pred_in.target_requested = true;
    pred_in.selected_target = {clear_t.id()};
    CharacterUse pred_ev{};
    step_top_down(c.world, c.body, c.get<Transform>(), c.get<physics::CharacterMotor>(),
                  c.get<TopDown>(), &pred_in, {}, 1.0f / 60.0f, &pred_ev, false);
    JAGE_CHECK(pred_ev.outcome == UseOutcome::Activated &&
               c.world.get_read<UseTarget>(clear_t)->uses == uses_before);

    // Explicitly requested target that arrived empty never falls back to nearest UseTarget.
    c.get<TopDownInput>().selected_target = {};
    c.get<TopDownInput>().target_requested = true;
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(clear_t)->uses == uses_before &&
               c.get<TopDown>().last_outcome == UseOutcome::None);

    // Blocked target is refused with Blocked.
    c.get<TopDownInput>().selected_target = {blocked_t.id()};
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(blocked_t)->uses == 0 &&
               c.get<TopDown>().last_outcome == UseOutcome::Blocked);

    // Locked target is refused with Locked.
    c.get<TopDownInput>().selected_target = {locked_t.id()};
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(locked_t)->uses == 0 &&
               c.get<TopDown>().last_outcome == UseOutcome::Locked);

    // Out-of-range target reports OutOfRange when approach_on_use is off.
    c.get<TopDownInput>().selected_target = {far_t.id()};
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    JAGE_CHECK(c.world.get_read<UseTarget>(far_t)->uses == 0 &&
               c.get<TopDown>().last_outcome == UseOutcome::OutOfRange);

    // With approach_on_use enabled, selecting far_t walks into range and activates it.
    c.get<TopDown>().approach_on_use = true;
    c.get<TopDownInput>().selected_target = {far_t.id()};
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    c.get<TopDownInput>().use.count = 0;
    c.run(90);
    JAGE_CHECK(c.world.get_read<UseTarget>(far_t)->uses == 1 &&
               c.get<TopDown>().last_used.id == far_t.id());

    // Deterministic tie-break selects smaller entity id under reversed insertion.
    ecs::World w1, w2;
    const auto a1 = w1.create<Transform, UseTarget>();
    const auto b1 = w1.create<Transform, UseTarget>();
    w1.get<Transform>(a1)->position = {0, 0.8f, 2.0f};
    w1.get<Transform>(b1)->position = {0, 0.8f, 2.0f};
    const auto hit1 = find_top_down_target(w1, {}, {0, 0.8f, 0}, 4.0f);
    const auto b2 = w2.create<Transform, UseTarget>();
    const auto a2 = w2.create<Transform, UseTarget>();
    w2.get<Transform>(b2)->position = {0, 0.8f, 2.0f};
    w2.get<Transform>(a2)->position = {0, 0.8f, 2.0f};
    const auto hit2 = find_top_down_target(w2, {}, {0, 0.8f, 0}, 4.0f);
    JAGE_CHECK(hit1.entity == a1 && hit2.entity == b2 && hit1.entity.id() < b1.id() && hit2.entity.id() < a2.id());
}

// A solid object below the character around the point it looks from does not hide what it uses.
JAGE_TEST(top_down, a_solid_part_of_the_character_does_not_hide_a_target) {
    if (!available()) return;
    Course c;
    const auto target = c.box({0, 0.8f, 2.0f}, {0.8f, 1.6f, 0.8f});
    c.world.add(target, ecs::type_id<UseTarget>());
    const auto part = c.box({0, 0.8f, 0}, {0.6f, 1.6f, 0.6f});
    physics::sync(c.world);
    bool blocked = false;
    JAGE_CHECK(!find_top_down_target(c.world, c.body, {0, 0.8f, 0}, 4.0f, physics::kAllLayers, {}, &blocked).entity.valid() && blocked);
    JAGE_CHECK(ecs::set_parent(c.world, part, c.body));
    physics::sync(c.world);
    JAGE_CHECK(find_top_down_target(c.world, c.body, {0, 0.8f, 0}, 4.0f, physics::kAllLayers, {}, &blocked).entity == target && !blocked);
}

// Bug: the turn towards a used target went into the Transform alone, and the next step took it back from the WorldPosition.
JAGE_TEST(top_down, a_character_with_a_world_position_turns_to_the_target_it_uses) {
    if (!available()) return;
    Course c;
    scene::set_world_space(c.world, scene::WorldSpace::Flat);
    c.world.add(c.body, ecs::type_id<scene::WorldPosition>());
    const auto t = c.box({2.0f, 0.8f, 0}, {0.8f, 1.6f, 0.8f});
    c.world.add(t, ecs::type_id<UseTarget>());
    c.start();
    c.get<TopDownInput>().selected_target = {t.id()};
    c.get<TopDownInput>().target_requested = true;
    c.get<TopDownInput>().use.count = 1;
    c.run(1);
    const auto r = c.world.get_read<scene::WorldPosition>(c.body)->rotation;
    const double yaw = 2 * std::atan2(r.y, r.w) * 57.29577951308232;
    std::printf("    the target stands at 90 degrees, the character faces %.3f\n", yaw);
    JAGE_CHECK(c.get<TopDown>().use_count == 1 && std::fabs(yaw - 90) < 0.1);
}

JAGE_TEST(top_down, playable_native_fixture_connects_click_pick_and_stick_input) {
    if (!available()) return;
    ecs::World world;
    const auto fx = make_top_down_fixture(world);
    JAGE_CHECK(world.has<CharacterCommand>(fx.character) && world.has<TopDownInput>(fx.character));
    sim::Simulation sim{world, 60};
    physics::sync(world);
    (void)sim.run(4);

    // Primary click on a picked UseTarget wires directly into TopDownInput and activates it.
    StarterDeviceInput click_target{};
    click_target.pointer_primary = true;
    TopDownPick target_pick{fx.target, {0, 0.8f, 2.0f}, true};
    replication::apply_top_down_input(click_target, *world.get_read<TopDown>(fx.character),
                                      *world.get<CharacterCommand>(fx.character),
                                      *world.get<TopDownInput>(fx.character), &target_pick);
    (void)sim.run(1);
    const auto events = replication::take_character_use_events(world);
    JAGE_CHECK(!events.empty() && events[0].outcome == UseOutcome::Activated);
    JAGE_CHECK(world.get_read<UseTarget>(fx.target)->uses == 1);

    // Primary click on picked ground starts click-to-move and stops inside arrival radius.
    StarterDeviceInput click_ground{};
    click_ground.pointer_primary = true;
    TopDownPick ground_pick{{}, {-2.0f, 0.0f, 1.5f}, true, {-2, 0, 1.5}};
    replication::apply_top_down_input(click_ground, *world.get_read<TopDown>(fx.character),
                                      *world.get<CharacterCommand>(fx.character),
                                      *world.get<TopDownInput>(fx.character), &ground_pick);
    (void)sim.run(1);
    StarterDeviceInput idle{};
    replication::apply_top_down_input(idle, *world.get_read<TopDown>(fx.character),
                                      *world.get<CharacterCommand>(fx.character),
                                      *world.get<TopDownInput>(fx.character));
    (void)sim.run(90);
    const auto pos = world.get_read<Transform>(fx.character)->position;
    JAGE_CHECK(std::hypot(pos.x - (-2.0f), pos.z - 1.5f) <= 0.15f);
    physics::release(world);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
