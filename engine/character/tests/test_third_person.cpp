#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/animation/distance.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/animation/system.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/animation/pose.hpp"
#include "jage/character/third_person.hpp"
#include "jage/core/json.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/character.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "matching_rig.hpp"

namespace {
using namespace jage;
using namespace character;
using replication::CharacterCommand;
using scene::Transform;

bool available() {
    const bool ready = schema::find_type("ThirdPerson") && schema::find_type("ThirdPersonInput");
    JAGE_CHECK(ready);
    return ready;
}

struct Course {
    explicit Course(std::uint32_t hz = 60) : sim{world, hz} {}
    ecs::World world;
    sim::Simulation sim;
    ecs::Entity body = world.create<Transform, physics::CharacterMotor, CharacterCommand, ThirdPerson, ThirdPersonInput>();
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
        physics::sync(world);
        run(4);
        JAGE_CHECK(get<physics::CharacterMotor>().grounded);
    }
};

JAGE_TEST(third_person, repeated_inputs_produce_identical_motion) {
    if (!available()) return;
    Course a, b;
    a.start();
    b.start();
    const auto begin = platform::thread_cpu_ns();
    for (int tick = 0; tick < 600; ++tick) {
        for (auto* c : {&a, &b}) {
            auto& in = c->get<CharacterCommand>();
            in.yaw = static_cast<float>(tick);
            in.y = 1;
            in.jump.count = tick % 100 == 40 ? 1 : 0;
            c->run(1);
        }
        const auto x = a.position(), y = b.position();
        JAGE_CHECK(x.x == y.x && x.y == y.y && x.z == y.z && a.get<ThirdPerson>().air == b.get<ThirdPerson>().air);
    }
    const auto elapsed = platform::thread_cpu_ns() - begin;
    std::printf("    1200 fixed character ticks in two worlds, %.2f us CPU per tick\n", static_cast<double>(elapsed) / 1200000);
    JAGE_CHECK(std::abs(a.position().z) > 0.1f);
}

JAGE_TEST(third_person, capsule_snaps_steps_rides_jumps_falls_and_lands) {
    if (!available()) return;
    Course c;
    c.world.add(c.floor, ecs::type_id<physics::RigidBody>());
    c.world.get<physics::RigidBody>(c.floor)->motion = physics::MotionType::Kinematic;
    c.start();
    c.world.get<Transform>(c.floor)->position.x += 0.2f;
    c.run(3);
    JAGE_CHECK(std::abs(c.position().x - 0.2f) < 0.01f);
    const auto landings = c.get<ThirdPerson>().landings;
    c.get<CharacterCommand>().jump.count = 1;
    c.run(1);
    c.get<CharacterCommand>().jump.count = 0;
    JAGE_CHECK(c.get<ThirdPerson>().air == AirPhase::Jump);
    bool fell = false, landed = false;
    for (int i = 0; i < 75; ++i) {
        c.run(1);
        fell |= c.get<ThirdPerson>().air == AirPhase::Fall;
        landed |= fell && c.get<ThirdPerson>().air == AirPhase::Land;
    }
    JAGE_CHECK(landed && c.get<ThirdPerson>().air == AirPhase::Ground && c.get<ThirdPerson>().landings == landings + 1);
    c.box({0, 0.12f, 1.5f}, {3, 0.24f, 1.5f});
    c.get<CharacterCommand>().y = 1;
    c.run(28);
    JAGE_CHECK(c.position().y > 0.22f);
    c.run(28);
    JAGE_CHECK(c.position().y < 0.06f && c.get<physics::CharacterMotor>().grounded);
    const auto ramp = c.box({0, 0.36f, 5}, {3, 0.1f, 3});
    c.world.get<Transform>(ramp)->rotation = {-0.13f, 0, 0, 0.99151397f};
    c.run(29);
    JAGE_CHECK(c.position().y > 0.25f && c.get<physics::CharacterMotor>().ground_normal.z < -0.15f);
}

JAGE_TEST(third_person, gait_and_stance_drive_a_local_trajectory_and_respect_headroom) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<animation::Animator>());
    c.get<animation::Animator>().apply_root_motion = true;
    c.world.add(c.body, ecs::type_id<animation::MotionMatcher>());
    c.world.add(c.body, ecs::type_id<animation::CapsuleMotion>());
    c.start();
    c.get<CharacterCommand>().y = 1;
    JAGE_CHECK(c.get<animation::Animator>().root_motion_mode == animation::RootMotionMode::Expose);
    for (std::uint8_t gait = 1; gait <= 3; ++gait) {
        c.get<CharacterCommand>().gait = gait;
        c.run(30);
        JAGE_CHECK(c.get<ThirdPerson>().gait == gait);
        JAGE_CHECK(std::abs(c.get<animation::CapsuleMotion>().velocity.z - 2.0f * gait) < 0.02f);
    }
    c.get<ThirdPersonInput>() = {true, true};
    c.get<CharacterCommand>().x = 1;
    c.get<CharacterCommand>().y = 0;
    c.run(36);
    JAGE_CHECK(c.get<ThirdPerson>().armed && c.get<ThirdPerson>().crouched && c.get<physics::CharacterMotor>().yaw == 0);
    const auto& path = c.get<animation::MotionMatcher>().trajectory;
    JAGE_CHECK(path.size() >= 2 && std::abs(path[1].position.x - path[1].time * 1.5f) < 0.01f);
    const auto pos = c.position();
    const auto ceiling = c.box({pos.x, 1.6f, pos.z}, {2, 0.2f, 2});
    c.run(2);
    c.get<ThirdPersonInput>().crouch = false;
    c.run(3);
    JAGE_CHECK(c.get<ThirdPerson>().crouched);
    c.world.destroy(ceiling);
    c.run(3);
    JAGE_CHECK(!c.get<ThirdPerson>().crouched);
}

// A solid hat that hangs below him is no ceiling.
JAGE_TEST(third_person, a_solid_part_of_the_character_does_not_keep_it_crouched) {
    if (!available()) return;
    Course c;
    const auto hat = c.box({0, 1.5f, 0}, {0.6f, 0.4f, 0.6f});
    JAGE_CHECK(ecs::set_parent(c.world, hat, c.body));
    c.start();
    c.get<ThirdPersonInput>().crouch = true;
    c.run(30);
    JAGE_CHECK(c.get<ThirdPerson>().crouched);
    c.get<ThirdPersonInput>().crouch = false;
    c.run(5);
    JAGE_CHECK(!c.get<ThirdPerson>().crouched);
}

// A walker whose matcher chooses from the loops and the takes between them.
struct Matched : Course {
    explicit Matched(std::uint32_t hz = 60) : Course(hz) {
        for (const auto t : {ecs::type_id<animation::Animator>(), ecs::type_id<animation::MotionMatcher>(), ecs::type_id<animation::MotionMatchState>()}) world.add(body, t);
        get<animation::MotionMatcher>().database.id = matching_rig::kDatabase;
        auto& s = get<ThirdPerson>();
        s.movement_tags = matching_rig::kGround;
        s.air_tags = matching_rig::kAir;
        start();
    }
    void push(float x, float y) { get<CharacterCommand>().x = x, get<CharacterCommand>().y = y; }
    void press(bool jump) { get<CharacterCommand>().jump.count = jump ? 1 : 0; }
    float facing() { return get<physics::CharacterMotor>().yaw; }
    std::int32_t take() { return get<animation::MotionMatchState>().clip_index; }
};

JAGE_TEST(third_person, the_path_leads_where_the_motor_takes_the_body) {
    if (!available()) return;
    matching_rig::register_assets();
    struct Case { const char* name; float x, y, then_x, then_y; bool jump, armed, crouch; float view, ramp; bool wall, paced = false; };
    const Case cases[] = {
        {"start", 0, 0, 0, 1, false, false, false, 0, 0, false},         {"start to the back", 0, 0, 0.5f, -1, false, false, false, 0, 0, false},
        {"stop", 0, 1, 0, 0, false, false, false, 0, 0, false},          {"reversal", 0, 1, 0, -1, false, false, false, 0, 0, false},
        {"corner", 0, 1, 1, 0, false, false, false, 0, 0, false},        {"jump and let go", 0, 1, 0, 0, true, false, false, 0, 0, false},
        {"crouched stop", 0, 1, 0, 0, false, false, true, 0, 0, false},  {"armed reversal", 0, 1, 0, -1, false, true, false, 0, 0, false},
        {"turn in place", 0, 0, 0, 0, false, true, false, 120, 0, false}, {"armed run in a turn", 0, 1, 0, 1, false, true, false, 90, 0, false},
        {"stop uphill", 0, 1, 0, 0, false, false, false, 0, 15, false},  {"stop along a wall", 0.8f, 0.6f, 0, 0, false, false, false, 0, 0, true},
        {"stop at its own rate", 0, 1, 0, 0, false, false, false, 0, 0, false, true}, {"paced reversal", 0, 1, 0.3f, -0.9f, false, false, false, 0, 0, false, true},
    };
    for (const std::uint32_t hz : {60u, 30u})
        for (const Case& k : cases) {
            Matched c(hz);
            c.get<ThirdPersonInput>() = {k.crouch, k.armed};
            if (k.paced) c.get<physics::CharacterMotor>().acceleration = 9, c.get<physics::CharacterMotor>().braking = 20, c.get<physics::CharacterMotor>().reversal = 13;
            if (k.ramp > 0) {
                const auto ramp = c.box({0, 1.5f, 6.8f}, {8, 0.1f, 12});
                c.world.get<Transform>(ramp)->rotation = animation::qaxis_angle({1, 0, 0}, -k.ramp * 0.01745329252f);
            }
            if (k.wall) c.box({0, 1, 2}, {40, 2, 1});
            const auto look = [&] { c.get<CharacterCommand>().yaw += k.view / static_cast<float>(hz); };
            const auto& path = c.get<animation::MotionMatcher>().trajectory;
            c.push(k.x, k.y);
            for (std::uint32_t i = 0; i < hz; ++i) look(), c.run(1);
            if (k.view == 0) {
                const auto v = animation::qrotate(animation::qconj(c.get<Transform>().rotation), c.get<ThirdPerson>().velocity);
                for (std::size_t i = 0; i < path.size(); ++i)
                    JAGE_CHECK(path[i].time == matching_rig::kHorizons[i] && path[i].position.x == v.x * path[i].time && path[i].position.y == v.z * path[i].time && path[i].facing_deg == 0);
            }
            c.push(k.then_x, k.then_y);
            c.press(k.jump);
            look();
            c.run(1);
            c.press(false);
            const auto promised = path;
            const auto from = c.position();
            const auto back = animation::qconj(c.get<Transform>().rotation);
            const float faced = c.facing();
            float off = 0, askew = 0;
            int ticks = 0;
            for (const auto& p : promised) {
                for (; ticks < static_cast<int>(std::lround(p.time * static_cast<float>(hz))); ++ticks) look(), c.run(1);
                const auto went = animation::qrotate(back, animation::sub(c.position(), from));
                off = std::max(off, std::hypot(went.x - p.position.x, went.z - p.position.y));
                askew = std::max(askew, std::abs(std::remainder(c.facing() - faced - p.facing_deg, 360.0f)));
            }
            std::printf("    %-20s %u Hz: %.4f m and %.2f degrees off within %.1f s\n", k.name, hz, static_cast<double>(off), static_cast<double>(askew), static_cast<double>(promised.back().time));
            JAGE_CHECK(promised.size() == 3 && off < 0.03f && askew < 1.0f);
        }
    Matched c;
    GraphParameters cache;
    const auto cost = [&] {
        const auto begin = platform::thread_cpu_ns();
        for (int i = 0; i < 20000; ++i) drive_animation(c.world, c.body, c.get<ThirdPerson>(), 1.0f / 60, cache);
        return static_cast<double>(platform::thread_cpu_ns() - begin) / 20000000;
    };
    const double standing = cost();
    c.push(0.5f, -1);
    c.run(1);
    std::printf("    the animation inputs of a tick: %.2f us standing, %.2f us in a start to the back\n", standing, cost());
}

// Bug: the motor's gap to the ground showed in the picture: a figure without FootPlacement, and every mesh on a character, hung 25 mm above it.
JAGE_TEST(third_person, a_figure_stands_on_the_floor_with_and_without_foot_placement) {
    if (!available()) return;
    matching_rig::register_assets();
    const animation::Skeleton rig = matching_rig::biped();
    const auto foot = static_cast<std::size_t>(rig.find("LeftFoot"));
    enum class Feet { None, Placed, Resting };
    for (const bool on_ground : {true, false})
        for (const Feet feet : {Feet::Placed, Feet::Resting, Feet::None}) {
            Matched c;
            c.get<physics::CharacterMotor>().drawn_on_ground = on_ground;
            if (feet != Feet::None) {
                c.world.add(c.body, ecs::type_id<animation::FootPlacement>());
                c.get<animation::FootPlacement>().foot_height = 0;
            }
            animation::set_viewer({0, 0, feet == Feet::Resting ? 200.0f : 0.0f});  // a far figure gets no solvers
            for (int i = 0; i < 90; ++i) {
                c.run(1);
                animation::present_world(c.world, 1, 1.0f / 60);
            }
            animation::set_viewer({});
            animation::Pose model;
            rig.to_model(animation::last_pose(c.world, c.body), model);
            JAGE_CHECK(model.size() == rig.size());
            if (model.size() != rig.size()) return;
            const float above = animation::drawn_world(c.world, c.body).transform_point(model[foot].t).y;  // the floor is at 0, the rig's foot has no height of its own
            std::printf("    drawn_on_ground %d, foot placement %s: the foot is drawn %.1f mm above the floor, the motor's skin is %.1f mm\n", on_ground, feet == Feet::None ? "absent" : feet == Feet::Placed ? "at work" : "at rest",
                        static_cast<double>(above) * 1000, static_cast<double>(c.get<physics::CharacterMotor>().skin) * 1000);
            JAGE_CHECK(on_ground || feet == Feet::Placed ? std::abs(above) < 0.001f : std::abs(above - 0.025f) < 0.001f);
        }
}

JAGE_TEST(third_person, a_modifiers_pace_makes_the_matcher_choose_the_slower_takes) {
    if (!available()) return;
    matching_rig::register_assets();
    constexpr std::uint64_t kTired = 0x7d50;
    core::json::Value text;
    core::json::ParseError broken;
    animation::MoveModifier tired;
    std::vector<std::string> issues;
    JAGE_CHECK(core::json::parse(R"({"format":"jage-move-modifier","version":1,"name":"tired","in":0.25,"out":0.25,"parts":[{"kind":"pace","run":[1,0.5],"not_possible":["sprint"]}]})", text, broken) && animation::modifier_from_json(text, tired, issues) && issues.empty());
    animation::register_modifier(kTired, tired);
    Matched c;
    c.push(0, 1);
    c.run(90);
    // the way ahead in a second; the first modifier moves the figure's components
    const auto ahead = [&] { return c.get<animation::MotionMatcher>().trajectory[2].position.y; };
    const float own = c.get<physics::CharacterMotor>().run_speed;
    JAGE_CHECK(c.take() == matching_rig::Run && std::abs(ahead() - 4) < 0.05f);
    // asks for a sprint, which the modifier does not allow
    const auto asked = c.get<CharacterCommand>().gait;
    c.get<CharacterCommand>().gait = 3;
    JAGE_CHECK(animation::put_modifier(c.world, c.body, kTired));
    int slower = 0;
    while (slower < 90 && c.take() != matching_rig::Walk) c.run(1), ++slower;
    c.run(60);
    std::printf("    the walk is chosen %d ticks after the modifier, the path ahead is %.2f m in a second\n", slower, static_cast<double>(ahead()));
    JAGE_CHECK(slower < 45 && c.take() == matching_rig::Walk && std::abs(ahead() - 2) < 0.05f && c.get<physics::CharacterMotor>().run_speed == own);
    c.get<CharacterCommand>().gait = asked;
    JAGE_CHECK(animation::take_modifier(c.world, c.body, kTired));
    c.run(120);
    JAGE_CHECK(c.take() == matching_rig::Run && std::abs(ahead() - 4) < 0.05f);
}

JAGE_TEST(third_person, a_start_a_stop_a_reversal_a_turn_and_a_jump_choose_their_own_take) {
    if (!available()) return;
    matching_rig::register_assets();
    struct Case { const char* name; float before, after; bool jump; float view; std::int32_t from, take; };
    const Case cases[] = {{"start", 0, 1, false, 0, matching_rig::Idle, matching_rig::Start},
                          {"stop", 1, 0, false, 0, matching_rig::Run, matching_rig::Stop},
                          {"reversal", 1, -1, false, 0, matching_rig::Run, matching_rig::Reversal},
                          {"turn in place", 0, 0, false, 180, matching_rig::Idle, matching_rig::Turn},
                          {"jump", 1, 1, true, 0, matching_rig::Run, matching_rig::Jump}};
    for (const Case& k : cases) {
        Matched c;
        c.get<ThirdPersonInput>().armed = k.view != 0;
        // a standing body matches the standing takes, so a view that starts to turn never shows a tail of the reversal
        c.get<ThirdPerson>().movement_tags = matching_rig::kStand;
        c.get<ThirdPerson>().run_tags = matching_rig::kGround;
        c.push(0, k.before);
        c.run(90);
        const auto from = c.take();
        c.push(0, k.after);
        c.press(k.jump);
        std::int32_t wrong = 0, ticks = 0;
        for (; ticks < 30 && c.take() != k.take; ++ticks) {
            c.get<CharacterCommand>().yaw += k.view / 60;
            c.run(1);
            c.press(false);
            if (c.take() != from && c.take() != k.take) wrong = c.take();
        }
        std::printf("    %-13s from take %d to %d after %d ticks\n", k.name, from, c.take(), ticks);
        JAGE_CHECK(from == k.from && c.take() == k.take && wrong == 0 && ticks <= (k.view != 0 ? 15 : 4));
        if (!k.jump) continue;
        bool kept = true;
        while (c.get<ThirdPerson>().air != AirPhase::Ground) {
            kept = kept && c.take() == matching_rig::Jump;
            c.run(1);
        }
        // the tail of the start runs as the loop does, so a landing may take it before the loop goes on
        c.run(62);
        JAGE_CHECK(kept && c.take() == matching_rig::Run);
    }
}

JAGE_TEST(third_person, tags_follow_the_air_the_stance_and_the_gait) {
    if (!available()) return;
    Matched c;
    auto& s = c.get<ThirdPerson>();
    const auto tags = [&](std::uint8_t gait) {
        c.push(0, 1);
        c.get<CharacterCommand>().gait = gait;
        c.run(2);
        return c.get<animation::MotionMatcher>().tag_mask;
    };
    JAGE_CHECK(tags(1) == 1 && tags(2) == 1 && tags(3) == 1);
    s.walk_tags = 4, s.run_tags = 8, s.sprint_tags = 16;
    JAGE_CHECK(tags(1) == 4 && tags(2) == 8 && tags(3) == 16);
    s.armed_tags = 32, s.crouch_tags = 64;
    c.get<ThirdPersonInput>().armed = true;
    JAGE_CHECK(tags(2) == 32);
    c.press(true);
    JAGE_CHECK(tags(2) == matching_rig::kAir);
    c.press(false);
    while (s.air != AirPhase::Land) c.run(1);
    JAGE_CHECK(c.get<animation::MotionMatcher>().tag_mask == matching_rig::kAir && tags(2) == 32);
    c.get<ThirdPersonInput>().crouch = true;
    JAGE_CHECK(tags(2) == 64);
    s.movement_tags = 0;
    c.get<animation::MotionMatcher>().tag_mask = 128;
    JAGE_CHECK(tags(1) == 128);
}

JAGE_TEST(third_person, a_start_and_a_turn_add_their_tags_until_their_take_is_through) {
    if (!available()) return;
    Matched c;
    auto& s = c.get<ThirdPerson>();
    s.run_tags = 8, s.start_tags = 32, s.turn_tags = 64;
    const auto tags = [&] { return c.get<animation::MotionMatcher>().tag_mask; };
    const auto playing = [&] { return c.get<animation::MotionMatcher>().playing_tags; };
    // how many ticks a search is offered the added tags, and how many a take that plays goes on by them
    struct Ticks { int offered = 0, kept = 0; };
    const auto until_gait = [&](std::uint32_t added) {
        Ticks t;
        const std::uint32_t by = added == s.turn_tags ? added | s.run_tags | s.movement_tags : added;  // a turn goes on in every gait
        for (int i = 0; i < 60; ++i) {
            c.run(1);
            if (tags() == 8 && playing() == 0) break;
            JAGE_CHECK((tags() == 8 || tags() == (8u | added)) && playing() == by && (tags() == 8 || t.kept == t.offered));
            t.offered += tags() != 8, ++t.kept;
        }
        std::printf("    tag %u offered for %d ticks, kept for %d\n", added, t.offered, t.kept);
        return t;
    };
    JAGE_CHECK(s.move == MovePhase::Stand && tags() == matching_rig::kGround);
    c.push(0, 1);
    // 1 m/s at 16 m/s2 are 4 ticks, the pace 15
    const Ticks started = until_gait(32);
    JAGE_CHECK(started.offered == 3 && started.kept == 14 && s.move == MovePhase::Go);
    // 30 degrees are steering, 90 are a turn
    c.push(0.5f, 0.8660254f);
    c.run(1);
    JAGE_CHECK(s.move == MovePhase::Go);
    c.run(30);
    // and so is a keyboard's diagonal, out of every direction the view can have
    for (const float view : {0.0f, 17.0f, 90.0f, 211.0f}) {
        c.get<CharacterCommand>().yaw = view;
        for (const float side : {0.0f, 1.0f, 0.0f, -1.0f}) {
            c.push(side, 1);
            for (int i = 0; i < 30; ++i) c.run(1), JAGE_CHECK(side == 0 || s.move == MovePhase::Go);
        }
    }
    c.get<CharacterCommand>().yaw = 0;
    c.push(0.5f, 0.8660254f);
    c.run(60);
    c.push(-0.8660254f, 0.5f);
    JAGE_CHECK(until_gait(64).offered > 3);
    // through the standstill in the middle of a reversal it goes on turning and never starts
    c.run(30);
    c.push(0.8660254f, -0.5f);
    JAGE_CHECK(until_gait(64).offered >= 14 && s.move == MovePhase::Go);
    c.run(30);
    c.push(0, 0);
    c.run(1);
    JAGE_CHECK(s.move == MovePhase::Stop && tags() == 8);
    c.run(30);
    JAGE_CHECK(s.move == MovePhase::Stand);
    s.start_speed = 0;
    c.push(0, 1);
    JAGE_CHECK(until_gait(32).offered == 14);
    // let go and pushed again in the run is no start
    c.push(0, 0);
    c.run(2);
    c.push(0, 1);
    c.run(1);
    JAGE_CHECK(s.move == MovePhase::Go && tags() == 8);
    c.get<ThirdPersonInput>().armed = true;
    c.push(0, 0);
    c.run(30);
    c.push(1, 0);
    // a view that turns takes the direction round with it: that is no other start
    float from = 0;
    for (int i = 0; i < 14; ++i) {
        c.get<CharacterCommand>().yaw += 4;
        c.run(1);
        if (i == 0) from = s.taken_for;
        JAGE_CHECK(s.move == MovePhase::Start && tags() == (8u | 32u) && std::abs(s.taken_for - from) < 0.1f);
    }
    // no tick of a strafe that turns back stands either
    c.run(30);
    c.push(-1, 0);
    for (int i = 0; i < 40; ++i) {
        c.run(1);
        JAGE_CHECK(s.gait == 2 && (tags() & 8u));
    }
}

// Without a key the gait's loops are out of the search at once, not when the capsule stands.
JAGE_TEST(third_person, a_stop_answers_in_the_first_search_after_the_key) {
    if (!available()) return;
    constexpr std::uint32_t kStops = 128;
    matching_rig::register_assets();
    auto db = matching_rig::database();
    db.clip_infos[matching_rig::Stop].tag_mask = kStops;
    for (auto& block : db.blocks)
        if (db.frames[block.first_frame].clip_index == matching_rig::Stop) block.tag_mask_union = kStops;
    animation::register_pose_database(matching_rig::kDatabase, db);
    struct Case { std::uint32_t stops; std::uint8_t gait; };  // the gait of a command without a stick
    for (const auto [stops, idle] : {Case{kStops, 2}, Case{kStops, 0}, Case{0, 2}}) {
        Matched c;
        auto& s = c.get<ThirdPerson>();
        s.run_tags = matching_rig::kGround, s.stop_tags = stops;
        c.push(0, 1);
        c.run(90);
        JAGE_CHECK(c.get<animation::MotionMatchState>().clip_index == matching_rig::Run);
        const auto runs = c.get<animation::MotionMatchState>().jump_serial;
        c.push(0, 0);
        c.get<CharacterCommand>().gait = idle;
        int first = -1, moved = 0;
        for (int tick = 1; tick <= 90; ++tick) {
            c.run(1);
            if (first < 0 && c.get<animation::MotionMatchState>().clip_index == matching_rig::Stop) first = tick;
            if (animation::length({s.velocity.x, 0, s.velocity.z}) > 0.04f) moved = tick, JAGE_CHECK(c.get<animation::MotionMatcher>().tag_mask == ((s.taken || !(animation::length({s.planar.x, 0, s.planar.z}) > 0.5f) ? 0 : stops) | s.run_tags));
        }
        const auto cuts = c.get<animation::MotionMatchState>().jump_serial - runs;
        std::printf("    stop_tags %3u, gait %u: the stop plays after %d ticks, the body moves for %d, %u cuts\n", stops, unsigned{idle}, first, moved, cuts);
        // the key's tick sets the tags, the next one searches by them
        JAGE_CHECK(stops ? first == 2 && cuts == 2 : first < 0);
        JAGE_CHECK(c.get<animation::MotionMatchState>().clip_index == matching_rig::Idle && s.move == MovePhase::Stand);
    }
    matching_rig::register_assets();
}

// A run that goes on, brakes and turns round to run back, by the time from the brake, on feet that stand while they are planted.
struct Pace {
    std::uint8_t gait;
    float speed;
    float turning = 0.75f, faster = kFaster, stop = 0.3f;  // seconds it turns in, m/s2, seconds it brakes in
    static constexpr float kStride = 0.5f, kFaster = 9, kHips = 0.75f;
    [[nodiscard]] float reversal() const { return speed / stop; }
    [[nodiscard]] float yaw(float t) const {
        const float u = std::clamp(t / turning, 0.0f, 1.0f);
        return 180 * u * u * (3 - 2 * u);
    }
    [[nodiscard]] float planted() const { return std::min(0.25f, 0.7f / speed); }  // seconds a foot stands, within the leg's reach
};

animation::Clip paced(const animation::Skeleton& rig, const char* name, const Pace& p, float lead = -1, float angle = 180) {
    namespace an = animation;
    const bool turns = lead >= 0;
    const float duration = turns ? 3.0f : 1.0f;
    const int frames = static_cast<int>(duration * 60 + 0.5f);
    physics::CharacterMotor motor;
    motor.acceleration = p.faster, motor.reversal = p.reversal();
    const an::Vec3 wish{p.speed * std::sin(angle * 0.01745329252f), 0, p.speed * std::cos(angle * 0.01745329252f)};
    const auto place = [&](float t) {
        if (!turns) return an::Vec3{0, 0, p.speed * t};
        an::Vec3 at{0, 0, std::min(t, 0.0f) * p.speed}, goes{0, 0, p.speed};
        for (float u = 0; u < t; u += 1.0f / 960) {
            if (u >= lead) goes = physics::motor_steer(motor, goes, wish, 1.0f / 960);
            at = an::add(at, an::mul(goes, 1.0f / 960));
        }
        return at;
    };
    const auto root = [&](float t) { return an::Bone{place(t), an::qaxis_angle({0, 1, 0}, (turns ? p.yaw(t - lead) / 180 * angle : 0) * 0.01745329252f), {1, 1, 1}}; };
    an::ClipSource src;
    src.name = name;
    src.duration = duration;
    src.sample_rate = 60;
    src.root_bone = "root";
    src.settings.loop = !turns;
    const char* bones[] = {"root", "Hips", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    for (const char* bone : bones) {
        an::BoneCurves curves;
        curves.bone = bone;
        curves.has_t = curves.bone == "root" || curves.bone == "Hips";
        curves.has_r = curves.bone != "Hips";
        src.bones.push_back(curves);
    }
    for (int k = 0; k <= frames; ++k) {
        const float t = static_cast<float>(k) / 60;
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.local[0] = root(t);
        ps.local[1].t.y = Pace::kHips;
        ps.build();
        for (int side = 0; side < 2; ++side) {
            // plants in the middle of every stride, the right foot half a stride later
            const float at = t / Pace::kStride - 0.5f * static_cast<float>(side), half = 0.5f * p.planted() / Pace::kStride;
            const float nearest = std::round(at);
            const auto print = [&](float stride) {
                const an::Bone r = root((stride + 0.5f * static_cast<float>(side)) * Pace::kStride);
                return an::Bone{an::add(r.t, an::qrotate(r.r, {side == 0 ? 0.1f : -0.1f, 0, 0})), r.r, {1, 1, 1}};
            };
            an::Bone foot = print(nearest);
            if (std::abs(at - nearest) > half) {
                const float from = std::floor(at), u = std::clamp((at - from - half) / (1 - 2 * half), 0.0f, 1.0f), eased = u * u * (3 - 2 * u);
                const an::Bone a = print(from), b = print(from + 1);
                foot = {an::add(an::lerp(a.t, b.t, eased), {0, 0.08f * std::sin(3.14159265f * u), 0}), an::qnlerp(a.r, b.r, eased), {1, 1, 1}};
            }
            const int tip = rig.find(side == 0 ? "LeftFoot" : "RightFoot");
            const an::Vec3 ahead = an::qrotate(ps.local[0].r, {0, 0, 1});
            an::two_bone_ik(ps, tip, foot.t, &foot.r, ahead, 1);
        }
        for (an::BoneCurves& curves : src.bones) {
            const an::Bone& b = ps.local[static_cast<std::size_t>(rig.find(curves.bone))];
            const float move[] = {b.t.x, b.t.y, b.t.z}, turn[] = {b.r.x, b.r.y, b.r.z, b.r.w};
            if (curves.has_t) for (std::size_t c = 0; c < 3; ++c) curves.t[c].keys.push_back({t, move[c], 0, 0, false});
            if (curves.has_r) for (std::size_t c = 0; c < 4; ++c) curves.r[c].keys.push_back({t, turn[c], 0, 0, false});
        }
    }
    for (an::BoneCurves& curves : src.bones) {
        const auto slopes = [](an::Curve& c) {
            for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) c.keys[k].out_slope = c.keys[k + 1].in_slope = (c.keys[k + 1].value - c.keys[k].value) * 60;
        };
        for (auto& c : curves.t) slopes(c);
        for (auto& c : curves.r) slopes(c);
    }
    return an::compress(src, an::Compression{}, nullptr);
}

constexpr std::uint64_t kPaces = 0x7e01, kPaced = 0x7e02;

void register_paces(const animation::Skeleton& rig, const std::vector<animation::Clip>& clips, const animation::PoseDbDocument& doc) {
    animation::reset_system();
    animation::link_animation_components();
    animation::PoseDatabase db;
    std::vector<const animation::Clip*> all;
    for (const auto& clip : clips) all.push_back(&clip);
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(animation::build_pose_database(doc, rig, nullptr, all, db, warnings, error));
    animation::register_pose_database(kPaces, db);
    animation::Avatar avatar;
    avatar.name = "biped";
    avatar.skeleton = rig;
    animation::register_avatar(kPaced, avatar);
}

void pace(Course& c, bool starts = true) {
    for (const auto t : {ecs::type_id<animation::Animator>(), ecs::type_id<animation::MotionMatcher>(), ecs::type_id<animation::MotionMatchState>(), ecs::type_id<animation::CapsuleMotion>()}) c.world.add(c.body, t);
    c.get<animation::Animator>().avatar.id = kPaced;
    c.get<animation::Animator>().apply_root_motion = true;
    c.get<animation::MotionMatcher>().database.id = kPaces;
    if (starts) c.start();
}

// What the take does is what is drawn: the body turns as it brakes, on feet that stand, whatever the capsule's facing does meanwhile.
JAGE_TEST(third_person, the_drawn_body_turns_as_its_take_does) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kTurn = 64;
    constexpr std::int32_t kLeads = 4, kTurns = 2 * kLeads;  // takes that brake at every eighth of a second of the stride, to the left and to the right
    const auto lead_of = [](std::int32_t i) { return 0.5f + 0.125f * static_cast<float>(i % kLeads); };
    const auto hand_of = [](std::int32_t i) { return i < kLeads ? 1.0f : -1.0f; };
    const auto rig = matching_rig::biped();
    const Pace paces[] = {{1, 2}, {2, 4}, {3, 6}};
    std::vector<an::Clip> clips;
    an::PoseDbDocument doc;
    doc.sample_rate = 60;
    for (const Pace& p : paces)
        for (std::int32_t i = -1; i < kTurns; ++i) {
            const bool turns = i >= 0;
            clips.push_back(turns ? paced(rig, "turn", p, lead_of(i), 180 * hand_of(i)) : paced(rig, "loop", p));
            doc.clips.push_back({"0000000000000001", (turns ? kTurn : 1u) << p.gait, !turns, 0, 0, turns ? 0.7f : 0, turns, turns ? 10.0f : -1.0f});
        }
    register_paces(rig, clips, doc);
    for (const Pace& p : paces)
        for (const float turn_speed : {540.0f, 100000.0f})
            for (const int phase : {0, 11, 22}) {
                Course c;
                pace(c);
                auto& s = c.get<ThirdPerson>();
                s.movement_tags = 2, s.walk_tags = 2, s.run_tags = 4, s.sprint_tags = 8, s.turn_tags = kTurn << p.gait, s.turn_limit = 180;
                auto& motor = c.get<physics::CharacterMotor>();
                motor.acceleration = Pace::kFaster, motor.reversal = p.reversal(), motor.facing = physics::MotorFacing::Wish, motor.turn_speed = turn_speed;
                c.get<CharacterCommand>().gait = p.gait;
                c.get<CharacterCommand>().y = 1;
                c.run(static_cast<std::uint64_t>(120 + phase));
                const std::int32_t loop = (kTurns + 1) * (p.gait - 1);
                JAGE_CHECK(c.get<an::MotionMatchState>().clip_index == loop && s.body_turn == 0);
                c.get<CharacterCommand>().y = -1;
                float off = 0, slid = 0, spun = 0, first = 0, lead = 0, hand = 1, drawn = 0, step = 0;
                std::array<an::Bone, 2> print{};
                std::array<bool, 2> stood{};
                int began = -1, cuts = 0, others = 0;
                std::int32_t row = -1;
                for (int tick = 0; tick < 90; ++tick) {
                    const auto serial = c.get<an::MotionMatchState>().jump_serial;
                    c.run(1);
                    cuts += c.get<an::MotionMatchState>().jump_serial != serial;
                    const auto& played = c.get<an::MotionMatchState>();
                    const float now = std::remainder(motor.yaw + s.body_turn, 360.0f);
                    step = std::max(step, std::abs(std::remainder(now - drawn, 360.0f)));
                    drawn = now;
                    const bool turns = played.clip_index > loop && played.clip_index <= loop + kTurns;
                    if (turns && began < 0) row = played.clip_index, lead = lead_of(row - loop - 1), hand = hand_of(row - loop - 1);
                    others += turns && played.clip_index != row;
                    const float at = static_cast<float>(core::local_time(played.clip_time)) * 3 - lead;  // from the brake
                    if (turns) {
                        if (began < 0) began = tick, first = at;
                        off = std::max(off, std::abs(std::remainder(drawn - hand * (p.yaw(at) - p.yaw(first)), 360.0f)));
                    }
                    // a frame half way between two ticks, once the cut has faded
                    for (const float alpha : {0.5f, 1.0f}) {
                        an::present_world(c.world, alpha, 1.0f / 120);
                        if (!turns || tick < began + 6) continue;
                        an::Pose model;
                        rig.to_model(an::last_pose(c.world, c.body), model);
                        const float shown = at + lead - (1 - alpha) / 60;
                        const an::Bone body{an::sub(c.position(), an::mul(c.get<ThirdPerson>().velocity, (1 - alpha) / 60)), c.get<Transform>().rotation, {1, 1, 1}};
                        for (std::size_t side = 0; side < 2; ++side) {
                            const float u = shown / Pace::kStride - 0.5f * static_cast<float>(side), away = std::abs(u - std::round(u)) * Pace::kStride;
                            const bool stands = away < 0.5f * p.planted() - 1.0f / 60;
                            if (alpha == 1.0f) {
                                const an::Bone foot = an::compose(body, model[static_cast<std::size_t>(rig.find(side == 0 ? "LeftFoot" : "RightFoot"))]);
                                if (stands && stood[side]) {
                                    slid = std::max(slid, an::length(an::sub(foot.t, print[side].t)));
                                    spun = std::max(spun, an::qangle(an::qmul(foot.r, an::qconj(print[side].r))) * 57.29578f);
                                }
                                if (stands && !stood[side]) print[side] = foot;
                                stood[side] = stands;
                            }
                        }
                    }
                }
                std::printf("    %.0f m/s, capsule at %.0f degrees/s, phase %2d: turn from %.2f s after its brake, %d ticks after the key, %d cuts, %.2f degrees off the take, planted feet within %.3f m and %.1f degrees, most %.1f degrees a tick\n",
                            static_cast<double>(p.speed), static_cast<double>(turn_speed), phase, static_cast<double>(first), began, cuts, static_cast<double>(off), static_cast<double>(slid), static_cast<double>(spun), static_cast<double>(step));
                JAGE_CHECK(began >= 0 && began <= 4 && cuts == 2 && others == 0 && off < 5 && step < 9);
                JAGE_CHECK(slid < an::FootLock{}.max_distance && spun < an::FootLock{}.step_turn);
                JAGE_CHECK(std::abs(std::remainder(drawn - 180, 360.0f)) < 1 && std::abs(s.body_turn) < 1);
            }
}

// Straight back costs the same to the left and to the right: the capsule and the take go round one side, whichever takes there are.
JAGE_TEST(third_person, a_turn_straight_back_goes_round_one_side) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kTurn = 64;
    const auto rig = matching_rig::biped();
    const Pace paces[] = {{1, 2}, {2, 4}, {3, 6}};
    enum Hands { Both, Left, Right };
    int against = 0, turns_seen = 0;
    float off[2][3]{}, slip[2][3]{};  // the hips off the facing and the way of the planted feet, by turn_limit and gait
    for (const Hands hands : {Both, Left, Right}) {
        std::vector<an::Clip> clips;
        std::vector<float> sides;
        an::PoseDbDocument doc;
        doc.sample_rate = 60;
        for (const Pace& p : paces) {
            clips.push_back(paced(rig, "loop", p)), sides.push_back(0);
            doc.clips.push_back({"0000000000000001", 1u << p.gait, true});
            for (const float hand : {1.0f, -1.0f}) for (const float lead : {0.5f, 0.625f, 0.75f, 0.875f}) {
                if (hands == (hand > 0 ? Right : Left)) continue;
                clips.push_back(paced(rig, "turn", p, lead, 180 * hand)), sides.push_back(hand);
                doc.clips.push_back({"0000000000000001", kTurn << p.gait, false, 0, 0, 0.7f, true, 10.0f});
            }
        }
        register_paces(rig, clips, doc);
        for (const Pace& p : paces) for (const std::uint32_t hz : {60u, 30u}) for (const float limit : {0.0f, 180.0f}) for (const auto facing : {physics::MotorFacing::Wish, physics::MotorFacing::Velocity}) for (const float to : {180.0f, 175.0f, -175.0f}) for (const std::uint32_t phase : {0u, 11u, 22u}) {
            Course c(hz);
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = 2, s.walk_tags = 2, s.run_tags = 4, s.sprint_tags = 8, s.turn_tags = kTurn << p.gait, s.turn_limit = limit;
            auto& motor = c.get<physics::CharacterMotor>();
            motor.acceleration = Pace::kFaster, motor.reversal = p.reversal(), motor.facing = facing;
            auto& command = c.get<CharacterCommand>();
            command.gait = p.gait, command.y = 1;
            c.run(2 * hz + phase * hz / 60);
            command.x = to == 180 ? 0 : std::sin(to * 0.01745329252f), command.y = to == 180 ? -1 : std::cos(to * 0.01745329252f);
            float capsule = 0, drawn = 0, gap = 0, take = 0, hips = 0, slid = 0, was = motor.yaw, stood_at = motor.yaw + s.body_turn;
            std::array<an::Vec3, 2> print{};
            std::array<bool, 2> stood{};
            int began = -1;
            for (int tick = 0; tick < static_cast<int>(hz * 3 / 2); ++tick) {
                c.run(1);
                capsule += std::remainder(motor.yaw - was, 360.0f), was = motor.yaw;
                drawn += std::remainder(motor.yaw + s.body_turn - stood_at, 360.0f), stood_at = motor.yaw + s.body_turn;
                gap = std::max(gap, std::abs(capsule - drawn));
                const auto& played = c.get<an::MotionMatchState>();
                const auto row = static_cast<std::size_t>(played.clip_index);
                const bool turns = sides[row] != 0;
                an::present_world(c.world, 1, 1.0f / static_cast<float>(hz));
                if (!turns) { stood = {}; continue; }
                if (began < 0) began = tick, ++turns_seen;
                const float at = static_cast<float>(core::local_time(played.clip_time)) * 3;
                take = sides[row];
                an::Pose model;
                rig.to_model(an::last_pose(c.world, c.body), model);
                const an::Vec3 front = an::qrotate(model[1].r, {0, 0, 1});
                hips = std::max(hips, std::abs(std::atan2(front.x, front.z) * 57.29578f));
                const an::Bone body{c.position(), c.get<Transform>().rotation, {1, 1, 1}};
                for (std::size_t side = 0; side < 2; ++side) {
                    const float u = at / Pace::kStride - 0.5f * static_cast<float>(side), away = std::abs(u - std::round(u)) * Pace::kStride;
                    const bool stands = tick >= began + static_cast<int>(hz / 10) && away < 0.5f * p.planted() - 1.0f / static_cast<float>(hz);
                    const an::Vec3 foot = an::compose(body, model[static_cast<std::size_t>(rig.find(side == 0 ? "LeftFoot" : "RightFoot"))]).t;
                    if (stands && stood[side]) slid = std::max(slid, an::length(an::sub(foot, print[side])));
                    if (stands && !stood[side]) print[side] = foot;
                    stood[side] = stands;
                }
            }
            const bool apart = began < 0 || take * capsule <= 0 || drawn * capsule <= 0 || gap > 180;
            against += apart;
            const std::size_t drawn_as_the_take = limit > 0 ? 1 : 0;
            off[drawn_as_the_take][p.gait - 1] = std::max(off[drawn_as_the_take][p.gait - 1], hips);
            slip[drawn_as_the_take][p.gait - 1] = std::max(slip[drawn_as_the_take][p.gait - 1], slid);
            if (apart)
                std::printf("    %s takes, %.0f m/s, %u Hz, turn_limit %3.0f, %s, to %4.0f, phase %2u: from tick %d the take goes %s, the capsule %4.0f and the body %4.0f, %3.0f apart; hips up to %3.0f off, planted feet within %.2f m\n", hands == Both ? "both" : hands == Left ? "left" : "right", static_cast<double>(p.speed), hz,
                            static_cast<double>(limit), facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(to), phase, began, take > 0 ? "+" : take < 0 ? "-" : "0", static_cast<double>(capsule), static_cast<double>(drawn), static_cast<double>(gap), static_cast<double>(hips), static_cast<double>(slid));
        }
    }
    std::printf("    %d of %d turns go round two sides\n", against, turns_seen);
    JAGE_CHECK(against == 0);
    for (std::size_t limited : {0u, 1u}) for (const Pace& p : paces) {
        const auto gait = static_cast<std::size_t>(p.gait) - 1;
        std::printf("    %.0f m/s, turn_limit %d: hips up to %3.0f degrees off the facing, planted feet within %.2f m\n", static_cast<double>(p.speed), limited ? 180 : 0, static_cast<double>(off[limited][gait]), static_cast<double>(slip[limited][gait]));
        JAGE_CHECK(off[limited][gait] < 170 && slip[limited][gait] < (limited ? 0.25f : 0.5f));
    }
}

// Every gait has its loop, start, turn and stop; those of the other gait cost less, so one shared tag chooses them.
namespace gaits {
constexpr std::uint32_t kStand = 1, kStarts = 32, kTurns = 64, kStops = 128, kNever = 1u << 20;
enum Row : std::int32_t { Idle, Loop, Start, Turn, Stop, PerGait = 4 };
constexpr std::uint32_t bit(std::uint8_t gait, Row row) { return 1u << (row == Idle ? 0 : PerGait * (gait - 1) + row); }

struct Case {
    std::uint8_t gait, on_release;
    bool own, stops;  // the rows of a kind carry the gait's tag too; the gait has a stop
};

void set_up(Course& c, const Case& k) {
    namespace an = animation;
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto ahead = [](float) { return 0.0f; };
    std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, [](float) { return V{0, 0}; }, ahead)};
    an::PoseDbDocument doc;
    doc.clips.push_back({"0000000000000001", kStand, true});
    for (const std::uint8_t gait : {std::uint8_t{1}, std::uint8_t{2}}) {
        const bool asked = gait == k.gait;
        const float v = 2.0f * static_cast<float>(gait), cost = asked ? 0.0f : -100.0f;
        const std::uint32_t loop = 1u << gait;
        clips.push_back(matching_rig::take(&rig, "loop", 1, true, [=](float) { return V{0, v}; }, ahead));
        clips.push_back(matching_rig::take(&rig, "start", 1, false, [=](float t) { return V{0, std::min(v, 16 * t)}; }, ahead));
        clips.push_back(matching_rig::take(&rig, "turn", 1, false, [=](float t) { return V{0, std::max(-v, v - 16 * t)}; }, [](float t) { return std::clamp(540 * (t - 0.25f), 0.0f, 180.0f); }));
        clips.push_back(matching_rig::take(&rig, "stop", 1, false, [=](float t) { return V{0, std::max(0.0f, v - 16 * t)}; }, ahead));
        doc.clips.push_back({"0000000000000001", loop, true, cost});
        for (const std::uint32_t kind : {kStarts, kTurns, kStops}) {
            const bool there = (k.own || asked) && (kind != kStops || !asked || k.stops);
            doc.clips.push_back({"0000000000000001", !there ? kNever : k.own ? kind | loop : kind, false, cost, 0, 0.3f});
        }
    }
    register_paces(rig, clips, doc);
    pace(c);
    auto& s = c.get<ThirdPerson>();
    s.movement_tags = kStand, s.walk_tags = 2, s.run_tags = 4, s.start_tags = kStarts, s.turn_tags = kTurns, s.stop_tags = kStops;
}

// The takes that play in `ticks` after a stick, a bit each; the key's tick sets the tags and the next one searches.
std::uint32_t played(Course& c, float y, std::uint8_t gait, int ticks) {
    c.get<CharacterCommand>().y = y, c.get<CharacterCommand>().gait = gait;
    std::uint32_t seen = 0;
    for (int i = 0; i < ticks; ++i) c.run(1), seen |= i > 1 ? 1u << c.get<animation::MotionMatchState>().clip_index : 0;
    return seen;
}
}  // namespace gaits

JAGE_TEST(third_person, a_gait_starts_turns_and_stops_by_its_own_takes) {
    using namespace gaits;
    if (!available()) return;
    for (const Case& k : {Case{1, 1, true, true}, Case{2, 2, true, true}, Case{2, 0, true, true}, Case{2, 0, false, true}, Case{2, 2, true, false}}) {
        Course c;
        set_up(c, k);
        const std::uint32_t started = played(c, 1, k.gait, 90), turned = played(c, -1, k.gait, 90), stopped = played(c, 0, k.on_release, 120);
        std::printf("    gait %u, %u on release: the start plays takes %03x, the turn %03x, the stop %03x\n", unsigned{k.gait}, unsigned{k.on_release}, started, turned, stopped);
        JAGE_CHECK(started == (bit(k.gait, Start) | bit(k.gait, Loop)) && turned == (bit(k.gait, Turn) | bit(k.gait, Loop)));
        JAGE_CHECK(stopped == (bit(k.gait, k.stops ? Stop : Loop) | bit(k.gait, Idle)));
    }
}

// Armed, the body faces the view and the path decides between the takes ahead, to the side and backwards.
JAGE_TEST(third_person, an_armed_character_starts_and_stops_by_its_own_takes) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRuns = 4, kAims = 8, kStarts = 32, kStops = 128;
    enum { Idle, Ahead, Back, Right, StartAhead, StartRight, StopAhead, StopBack };
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto level = [](float) { return 0.0f; };
    for (const std::uint32_t aims : {0u, kAims}) {
        std::vector<an::Clip> clips;
        an::PoseDbDocument doc;
        const auto row = [&](const char* name, std::uint32_t tags, float x, float z, auto pace) {
            const bool loop = (tags & (kStarts | kStops)) == 0;
            clips.push_back(matching_rig::take(&rig, name, 1, loop, [=](float t) { return V{x * pace(t), z * pace(t)}; }, level));
            doc.clips.push_back({"0000000000000001", tags, loop, 0, 0, loop ? 0 : 0.3f});
        };
        const std::uint32_t own = aims ? aims : kRuns;
        const auto steady = [](float) { return 1.0f; };
        const auto rises = [](float t) { return std::min(1.0f, 4 * t); };
        const auto falls = [](float t) { return std::max(0.0f, 1 - 4 * t); };
        row("idle", kStand | kAims, 0, 0, steady);
        row("ahead", own, 0, 4, steady), row("back", own, 0, -4, steady), row("right", own, 4, 0, steady);
        row("start ahead", own | kStarts, 0, 4, rises), row("start right", own | kStarts, 4, 0, rises);
        row("stop ahead", own | kStops, 0, 4, falls), row("stop back", own | kStops, 0, -4, falls);
        register_paces(rig, clips, doc);
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = kStand, s.run_tags = kRuns, s.armed_tags = aims, s.start_tags = kStarts, s.stop_tags = kStops;
        c.get<ThirdPersonInput>().armed = true;
        c.run(10);
        const auto played = [&](float x, float y, int ticks) {
            c.get<CharacterCommand>().x = x, c.get<CharacterCommand>().y = y;
            std::uint32_t seen = 0;
            for (int i = 0; i < ticks; ++i) c.run(1), seen |= i > 1 ? 1u << c.get<an::MotionMatchState>().clip_index : 0;
            return seen;
        };
        const std::uint32_t right = played(1, 0, 90), side_stop = played(0, 0, 90), back = played(0, -1, 90), stop = played(0, 0, 90);
        std::printf("    armed_tags %u: to the right takes %02x, let go %02x, back %02x, let go %02x\n", aims, right, side_stop, back, stop);
        JAGE_CHECK(right == (1u << StartRight | 1u << Right) && stop == (1u << StopBack | 1u << Idle) && (back & (1u << Back)));
        // without a stop to the side the loop goes on until the body stands: the stop ahead would slide
        JAGE_CHECK(side_stop == (1u << Right | 1u << Idle));
    }
}

// The view turns on while the body stands: each take plays until the next one is needed, and the body ends where the view looks.
JAGE_TEST(third_person, a_turn_on_the_spot_plays_on_while_the_view_turns) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kTurns = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })};
    an::PoseDbDocument doc;
    doc.clips.push_back({"0000000000000001", kStand, true});
    float fastest = 0;
    for (const float angle : {45.0f, 90.0f, 135.0f, 180.0f, -45.0f, -90.0f, -135.0f, -180.0f}) {
        const float over = 0.4f + std::abs(angle) / 300;
        clips.push_back(matching_rig::take(&rig, "turn", over + 0.4f, false, still, [=](float t) {
            const float u = std::clamp(t / over, 0.0f, 1.0f);
            return angle * u * u * (3 - 2 * u);
        }));
        doc.clips.push_back({"0000000000000001", kTurns, false, 0, 0, 0.2f});
        fastest = std::max(fastest, 1.5f * std::abs(angle) / over / 60);
    }
    register_paces(rig, clips, doc);
    struct Case { float rate; int ticks; bool named; };  // degrees a second of the view, for how long; the kind has its own tags
    for (const Case& k : {Case{120, 90, false}, Case{120, 90, true}, Case{-120, 90, true}, Case{300, 36, true}, Case{20, 60, true}, Case{1200, 18, true}}) {
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = k.named ? kStand : kStand | kTurns, s.turn_in_place_tags = k.named ? kTurns : 0, s.turn_limit = 180;
        c.get<ThirdPersonInput>().armed = true;
        c.run(10);
        const auto& played = c.get<an::MotionMatchState>();
        const auto drawn = [&] { return c.get<physics::CharacterMotor>().yaw + s.body_turn; };
        int takes = 0;
        float step = 0, off = 0, way = 0, last = drawn();
        for (int i = 0; i < k.ticks + 120; ++i) {
            const auto serial = played.jump_serial;
            if (i < k.ticks) c.get<CharacterCommand>().yaw += k.rate / 60;
            c.run(1);
            takes += played.jump_serial != serial && played.clip_index > 0;
            step = std::max(step, std::abs(std::remainder(drawn() - last, 360.0f)));
            way += std::remainder(drawn() - last, 360.0f);
            off = std::max(off, std::abs(s.body_turn));
            last = drawn();
        }
        std::printf("    %4.0f degrees/s for %2d ticks, %s: %d takes, the body goes %.0f degrees, at most %.1f in a tick, and stands up to %.0f off the view\n", static_cast<double>(k.rate), k.ticks,
                    k.named ? "turn_in_place_tags" : "movement_tags", takes, static_cast<double>(way), static_cast<double>(step), static_cast<double>(off));
        if (!k.named) continue;
        const bool once_round = k.rate == 1200;  // the view is back where it was, and does not take the body along
        JAGE_CHECK(once_round ? std::abs(way) < 1 : k.rate == 20 ? takes == 0 && off == 0 : takes >= 1 && takes <= 3 && off < 120);
        JAGE_CHECK(std::abs(s.body_turn) < 1 && s.move == MovePhase::Stand && played.clip_index == 0 && step < std::max(fastest, std::abs(k.rate) / 60) + 1);
    }
}

// Quick takes with a long rest, as recorded ones are: a held turn plays them one after the other, none cut by itself, and the same to both sides.
JAGE_TEST(third_person, a_turn_on_the_spot_is_not_cut_by_itself) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kTurns = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })};
    an::PoseDbDocument doc;
    doc.clips.push_back({"0000000000000001", kStand, true});
    for (const float side : {1.0f, -1.0f}) for (const auto [angle, over] : {std::array{45.0f, 0.33f}, std::array{90.0f, 0.47f}, std::array{135.0f, 0.65f}, std::array{180.0f, 0.8f}}) {
        clips.push_back(matching_rig::take(&rig, "turn", 1.6f, false, still, [side, angle, over](float t) {
            const float u = std::clamp(t / over, 0.0f, 1.0f);
            return side * angle * u * u * (3 - 2 * u);
        }));
        doc.clips.push_back({"0000000000000001", kTurns, false});
    }
    register_paces(rig, clips, doc);
    for (const int ticks : {45, 67, 90}) {
        std::array<std::vector<int>, 2> takes;
        for (const int side : {0, 1}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.turn_in_place_tags = kTurns, s.turn_limit = 180;
            c.get<ThirdPersonInput>().armed = true;
            c.run(10);
            const auto& played = c.get<an::MotionMatchState>();
            float off = 0;
            for (int i = 0; i < 420; ++i) {
                const auto serial = played.jump_serial;
                const std::int32_t was = played.clip_index;
                const double at = core::local_time(played.clip_time) + static_cast<double>(played.clip_time.loops);
                if (i < ticks) c.get<CharacterCommand>().yaw += side ? -2.0f : 2.0f;
                c.run(1);
                off = std::max(off, std::abs(s.body_turn));
                if (played.jump_serial == serial || played.clip_index == 0) continue;
                JAGE_CHECK(played.clip_index != was || at > 0.97);
                takes[static_cast<std::size_t>(side)].push_back(played.clip_index - 4 * side);
            }
            std::printf("    %3d degrees to the %s: takes", 2 * ticks, side ? "left " : "right");
            for (const int take : takes[static_cast<std::size_t>(side)]) std::printf(" %d", 45 * take);
            std::printf(", at most %.0f degrees off, %.2f at the end\n", static_cast<double>(off), static_cast<double>(s.body_turn));
            JAGE_CHECK(std::abs(s.body_turn) < 1 && s.move == MovePhase::Stand && played.clip_index == 0 && off < 90);
        }
        JAGE_CHECK(!takes[0].empty() && takes[0].size() <= 2 && takes[0] == takes[1] && (ticks > 45 || takes[0] == std::vector{2}));
    }
}

// Takes with a short rest may be over before the body lags by 45 degrees again: a body that lags enough steps on at once, and none turns between two takes without a step.
JAGE_TEST(third_person, a_turn_on_the_spot_follows_the_one_before_it_at_once) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kTurns = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    for (const float rest : {0.3f, 0.35f, 0.4f}) {
        std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })};
        an::PoseDbDocument doc;
        doc.clips.push_back({"0000000000000001", kStand, true});
        for (const float side : {1.0f, -1.0f}) for (const auto [angle, over] : {std::array{45.0f, 0.33f}, std::array{90.0f, 0.47f}, std::array{135.0f, 0.65f}, std::array{180.0f, 0.8f}}) {
            clips.push_back(matching_rig::take(&rig, "turn", over + rest, false, still, [side, angle, over](float t) {
                const float u = std::clamp(t / over, 0.0f, 1.0f);
                return side * angle * u * u * (3 - 2 * u);
            }));
            doc.clips.push_back({"0000000000000001", kTurns, false});
        }
        register_paces(rig, clips, doc);
        for (const float rate : {90.0f, 105.0f, 120.0f, -120.0f}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.turn_in_place_tags = kTurns, s.turn_limit = 180;
            c.get<ThirdPersonInput>().armed = true;
            c.run(10);
            const auto& played = c.get<an::MotionMatchState>();
            int takes = 0, late = 0, since = 0;   // the ticks a stand plays between two takes under a body that lags enough, and since the last one
            float bare = 0, turned = 0, off = 0;  // degrees the body turned between them
            for (int i = 0; i < 360; ++i) {
                const auto serial = played.jump_serial;
                const float was = c.get<physics::CharacterMotor>().yaw + s.body_turn;
                if (i < 240) c.get<CharacterCommand>().yaw += rate / 60;
                c.run(1);
                off = std::max(off, std::abs(s.body_turn));
                if (played.clip_index == 0) {
                    if (takes > 0) since += std::abs(s.body_turn) >= 22.5f, turned += std::abs(std::remainder(c.get<physics::CharacterMotor>().yaw + s.body_turn - was, 360.0f));
                    continue;
                }
                late = std::max(late, since), bare += turned;
                since = 0, turned = 0;
                takes += played.jump_serial != serial;
            }
            std::printf("    a rest of %.2f s, %4.0f degrees/s: %d takes, a stand under a body that lags for up to %d ticks, %.1f degrees without a step, at most %.0f off, %.2f at the end\n", static_cast<double>(rest), static_cast<double>(rate), takes, late,
                        static_cast<double>(bare), static_cast<double>(off), static_cast<double>(s.body_turn));
            JAGE_CHECK(takes >= 2 && late <= 1 && bare < 0.1f && off < 90 && std::abs(s.body_turn) < 1 && played.clip_index == 0);
        }
    }
}

// Takes that do not turn the root, or turn it the other way alone, bring the body no nearer to the view: it goes round with the view as without them.
JAGE_TEST(third_person, a_turn_on_the_spot_needs_a_take_that_turns_the_bodys_way) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kTurns = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    for (const bool in_place : {true, false}) {
        std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })};
        an::PoseDbDocument doc;
        doc.clips.push_back({"0000000000000001", kStand, true});
        for (const float angle : {45.0f, 90.0f, 135.0f, 180.0f}) {
            clips.push_back(matching_rig::take(&rig, "turn", 1.2f, false, still, [=](float t) { return in_place ? 0.0f : angle * std::clamp(t / 0.6f, 0.0f, 1.0f); }, 0.2f));
            doc.clips.push_back({"0000000000000001", kTurns, false, 0, 0, 0.2f});
        }
        register_paces(rig, clips, doc);
        for (const int ticks : {30, 90}) for (const float rate : {-120.0f, 120.0f}) {
            if (!in_place && rate > 0) continue;
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.turn_in_place_tags = kTurns, s.turn_limit = 180;
            c.get<ThirdPersonInput>().armed = true;
            c.run(10);
            const auto& played = c.get<an::MotionMatchState>();
            const auto drawn = [&] { return c.get<physics::CharacterMotor>().yaw + s.body_turn; };
            const float way = rate > 0 ? 1.0f : -1.0f;
            float off = 0, wrong = 0, least = 360, most = 0, last = drawn();
            int takes = 0;
            for (int i = 0; i < ticks + 120; ++i) {
                if (i < ticks) c.get<CharacterCommand>().yaw += rate / 60;
                c.run(1);
                const float went = std::remainder(drawn() - last, 360.0f) * way;
                off = std::max(off, std::abs(s.body_turn)), wrong = std::max(wrong, -went), most = std::max(most, went), takes += played.clip_index != 0;
                if (i > 40 && i < ticks) least = std::min(least, went);
                last = drawn();
            }
            std::printf("    %s takes, %4.0f degrees/s for %d ticks: at most %.0f degrees off, %.2f at the end, %d ticks in a take, %.2f to %.2f degrees a tick, %.2f the other way\n", in_place ? "in place" : "right   ", static_cast<double>(rate), ticks,
                        static_cast<double>(off), static_cast<double>(s.body_turn), takes, ticks > 40 ? static_cast<double>(least) : 0.0, static_cast<double>(most), static_cast<double>(wrong));
            JAGE_CHECK(std::abs(s.body_turn) < 1 && s.move == MovePhase::Stand && played.clip_index == 0 && takes == 0);
            JAGE_CHECK(off < 30 && wrong < 0.01f && (ticks < 40 || least > 1.5f));
        }
    }
}

// A take that has turned the body and played to its end does not hold it where the view went on to an angle no take turns by: the idle follows and the body goes round to the view.
JAGE_TEST(third_person, a_turn_on_the_spot_that_is_over_lets_go_of_the_body) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kTurns = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    struct Case { const char* name; bool both; float then; };  // the hands of the takes, degrees the view goes on after a rest
    for (const Case& k : {Case{"both hands, a little on", true, 30}, Case{"both hands, a little back", true, -30}, Case{"one hand, back", false, -90}})
        for (const float excluded : {0.0f, 0.2f}) for (const float hand : {1.0f, -1.0f}) for (const std::uint32_t rest : {15u, 30u, 75u}) {
            std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })};
            an::PoseDbDocument doc;
            doc.clips.push_back({"0000000000000001", kStand, true});
            for (const float angle : {90.0f, 180.0f, -90.0f, -180.0f}) {
                if (!k.both && angle * hand < 0) continue;
                clips.push_back(matching_rig::take(&rig, "turn", 1.2f, false, still, [=](float t) { return angle * std::clamp(t / 0.6f, 0.0f, 1.0f); }, 0.2f));
                doc.clips.push_back({"0000000000000001", kTurns, false, 0, 0, excluded});
            }
            register_paces(rig, clips, doc);
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.turn_in_place_tags = kTurns, s.turn_limit = 180;
            c.get<ThirdPersonInput>().armed = true;
            c.run(10);
            const auto& played = c.get<an::MotionMatchState>();
            const auto turn = [&](float degrees) { for (float gone = 0; gone < std::abs(degrees); gone += 3) c.get<CharacterCommand>().yaw += std::copysign(3.0f, degrees), c.run(1); };
            turn(90 * hand);
            const bool turned = played.clip_index != 0;
            c.run(rest);
            turn(k.then * hand);
            c.run(180);
            std::printf("    %-26s %s, exclude_end %.1f, %u ticks of rest: %.1f degrees off after 3 s, take %d\n", k.name, hand > 0 ? "left " : "right", static_cast<double>(excluded), rest, static_cast<double>(s.body_turn), played.clip_index);
            JAGE_CHECK(turned && std::abs(s.body_turn) < 1 && s.move == MovePhase::Stand && played.clip_index == 0);
        }
}

// The rules that choose a turn hold for sets of other steps than 45 degrees, for a slow, heavy figure and for a stick that sweeps or shakes.
JAGE_TEST(third_person, turns_are_chosen_from_sets_of_other_steps) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRun = 4, kTurn = 64;
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    struct Figure { const char* name; Pace pace; float spot, turn_speed; };  // seconds of a turn on the spot, degrees a second of the capsule
    const Figure figures[] = {{"quick", {2, 4}, 0.6f, 540}, {"heavy", {2, 2, 1.6f, 3, 1.0f}, 1.5f, 200}};
    const std::vector<float> sets[] = {{45, 90, 135, 180}, {90, 180}, {30, 60, 120}};
    const auto wrapped = [](float degrees) { return std::remainder(degrees, 360.0f); };
    const auto moves_as = [](physics::CharacterMotor& motor, const Figure& figure) {
        motor.run_speed = figure.pace.speed, motor.acceleration = figure.pace.faster, motor.reversal = figure.pace.reversal(), motor.turn_speed = figure.turn_speed;
    };
    for (const Figure& figure : figures) for (const auto& set : sets) {
        std::vector<an::Clip> clips{paced(rig, "loop", figure.pace)};
        std::vector<float> turns{0};
        an::PoseDbDocument doc;
        doc.sample_rate = 60;
        doc.clips.push_back({"0000000000000001", kRun, true});
        for (const float angle : set) for (const float hand : {1.0f, -1.0f}) for (const float lead : {0.5f, 0.75f}) {
            clips.push_back(paced(rig, "turn", figure.pace, lead, angle * hand)), turns.push_back(angle * hand);
            doc.clips.push_back({"0000000000000001", kTurn, false, 0, 0, 0.7f, true, 10.0f});
        }
        register_paces(rig, clips, doc);
        int takes = 0;
        float longest = 0;
        for (const bool stick : {false, true}) for (const float to : {30.0f, 60.0f, 90.0f, 120.0f, 180.0f}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = 2, s.walk_tags = 2, s.run_tags = kRun, s.turn_tags = kTurn, s.turn_limit = 180;
            auto& motor = c.get<physics::CharacterMotor>();
            moves_as(motor, figure), motor.facing = physics::MotorFacing::Wish;
            auto& command = c.get<CharacterCommand>();
            command.gait = 2, command.y = 1;
            c.run(131);
            const auto& played = c.get<an::MotionMatchState>();
            std::string seen;
            int entered = 0, last = -1, ended = 0;
            for (int i = 0; i < 180; ++i) {
                const float at = stick ? std::min(to, 20.0f * static_cast<float>(i + 1)) : to;  // a stick swept round at 1200 degrees a second
                command.x = std::sin(at * 0.01745329252f), command.y = std::cos(at * 0.01745329252f);
                c.run(1);
                const std::int32_t row = played.clip_index;
                if (turns[static_cast<std::size_t>(row)] != 0 && row != last) ++entered, seen += " " + std::to_string(static_cast<int>(turns[static_cast<std::size_t>(row)]));
                last = row;
                if (std::abs(wrapped(motor.yaw + s.body_turn - to)) > 2) ended = i;
            }
            const float off = wrapped(motor.yaw + s.body_turn - to), seconds = static_cast<float>(ended) / 60;
            takes += entered, longest = std::max(longest, seconds);
            // under 45 degrees the run steers, whatever the set holds
            const bool good = std::abs(off) < 1 && played.clip_index == 0 && (to < 45 ? entered == 0 : entered >= 1 && entered <= (stick ? 1 + static_cast<int>((to - 45) / 45) : 1)) && seconds < figure.pace.turning + 0.2f;
            if (!good) std::printf("    %s, %zu steps from %.0f, out of a run, %s to %.0f:%s, round after %.2f s, %.1f off\n", figure.name, set.size(), static_cast<double>(set[0]), stick ? "stick" : "key", static_cast<double>(to), seen.c_str(), static_cast<double>(seconds), static_cast<double>(off));
            JAGE_CHECK(good);
        }
        std::printf("    %s, %zu steps from %.0f: out of a run %d takes in 10 turns, round after %.2f s at most\n", figure.name, set.size(), static_cast<double>(set[0]), takes, static_cast<double>(longest));
        clips = {matching_rig::take(&rig, "idle", 1, true, still, [](float) { return 0.0f; })}, turns = {0}, doc = {};
        doc.clips.push_back({"0000000000000001", kStand, true});
        for (const float angle : set) for (const float hand : {1.0f, -1.0f}) {
            clips.push_back(matching_rig::take(&rig, "turn", figure.spot + 0.2f, false, still, [=, &figure](float t) { return angle * hand * std::clamp(t / figure.spot, 0.0f, 1.0f); }, 0.2f)), turns.push_back(angle * hand);
            doc.clips.push_back({"0000000000000001", kTurn, false});
        }
        register_paces(rig, clips, doc);
        takes = 0, longest = 0;
        float behind = 0;
        for (const float rate : {30.0f, 90.0f, 240.0f}) for (const float to : {20.0f, 32.0f, 60.0f, 92.0f, 180.0f}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.turn_in_place_tags = kTurn, s.turn_limit = 180;
            auto& motor = c.get<physics::CharacterMotor>();
            moves_as(motor, figure);
            c.get<ThirdPersonInput>().armed = true;
            c.run(10);
            const auto& played = c.get<an::MotionMatchState>();
            std::string seen;
            int entered = 0, last = 0, ended = 0;
            float gone = 0, was = motor.yaw + s.body_turn, lag = 0, turned = 0;
            const int looks = static_cast<int>(std::lround(to / rate * 60));
            for (int i = 0; i < looks + 180; ++i) {
                if (i < looks) c.get<CharacterCommand>().yaw += rate / 60, turned += rate / 60;
                c.run(1);
                gone += wrapped(motor.yaw + s.body_turn - was), was = motor.yaw + s.body_turn;
                lag = std::max(lag, std::abs(s.body_turn));
                const std::int32_t row = played.clip_index;
                if (row != 0 && row != last) ++entered, seen += " " + std::to_string(static_cast<int>(turns[static_cast<std::size_t>(row)]));
                last = row;
                if (std::abs(gone - turned) > 2 || row != 0) ended = i - looks;
            }
            const float seconds = static_cast<float>(ended) / 60;
            takes += entered, longest = std::max(longest, seconds), behind = std::max(behind, lag);
            const bool good = std::abs(gone - turned) < 1 && played.clip_index == 0 && (rate < 45 || to < 22.5f ? entered == 0 : entered >= 1 && entered <= 3) && seconds < 1.5f * (figure.spot + 0.2f);
            if (!good) std::printf("    %s, %zu steps from %.0f, on the spot at %.0f degrees/s to %.0f:%s, %.0f behind at most, stands %.2f s after the view, %.1f round, take %d\n", figure.name, set.size(), static_cast<double>(set[0]), static_cast<double>(rate), static_cast<double>(turned),
                                   seen.c_str(), static_cast<double>(lag), static_cast<double>(seconds), static_cast<double>(gone), played.clip_index);
            JAGE_CHECK(good);
        }
        std::printf("    %s, %zu steps from %.0f: on the spot %d takes in 15 turns, %.0f degrees behind at most, stands %.2f s after the view at most\n", figure.name, set.size(), static_cast<double>(set[0]), takes, static_cast<double>(behind), static_cast<double>(longest));
    }
    // a run in a circle by the view or by the stick itself, whose angle shakes: the path goes round with it
    for (const Figure& figure : figures) for (const bool stick : {false, true}) for (const float shake : {0.0f, 1.5f}) for (const float rate : {15.0f, 40.0f, -90.0f}) {
        if (!stick && shake != 0) continue;
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = kStand;
        auto& motor = c.get<physics::CharacterMotor>();
        moves_as(motor, figure);
        auto& command = c.get<CharacterCommand>();
        command.gait = 2, command.y = 1;
        c.run(60);
        struct Tick { an::Vec3 at; float yaw; an::TrajectoryPoint ahead; };
        std::vector<Tick> ticks;
        for (int i = 0; i < 300; ++i) {
            const float at = rate / 60 * static_cast<float>(i + 1) + shake * static_cast<float>(i * 7 % 3 - 1);
            if (stick) command.x = std::round(127 * std::sin(at * 0.01745329252f)) / 127, command.y = std::round(127 * std::cos(at * 0.01745329252f)) / 127;  // eight bits an axis
            else command.yaw = at;
            c.run(1);
            ticks.push_back({c.position(), motor.yaw, c.get<an::MotionMatcher>().trajectory.back()});
        }
        float off = 0, straight = 0;
        const int later = static_cast<int>(std::lround(ticks[0].ahead.time * 60));
        for (std::size_t i = 120; i < 240; ++i) {
            const an::Vec3 went = an::qrotate(an::qaxis_angle({0, 1, 0}, -ticks[i].yaw * 0.01745329252f), an::sub(ticks[i + static_cast<std::size_t>(later)].at, ticks[i].at));
            off = std::max(off, std::hypot(went.x - ticks[i].ahead.position.x, went.z - ticks[i].ahead.position.y));
            straight = std::max(straight, std::hypot(went.x, went.z - figure.pace.speed * ticks[i].ahead.time));
        }
        std::printf("    %s, a circle by the %s at %.0f degrees/s, shaking by %.1f: the path is %.3f m off %d ticks ahead, a straight one %.3f\n", figure.name, stick ? "stick" : "view", static_cast<double>(rate), static_cast<double>(shake), static_cast<double>(off), later, static_cast<double>(straight));
        // a stick that shakes by more than it turns gets the straight path, plus what the shake itself turns it
        JAGE_CHECK(off < (shake > 0 ? straight + figure.pace.speed * static_cast<float>(later) / 60 * shake * 0.01745329252f : 0.05f));
    }
}

// Placed on the floor or a hand's breadth over it a character stands from its first tick, also where the floor is there a tick later; from 1 m it falls and lands.
JAGE_TEST(third_person, a_character_that_is_placed_stands_and_does_not_land) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kAir = 16, kLands = 256;
    enum { Idle, Falls, Lands };
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    const auto level = [](float) { return 0.0f; };
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, level), matching_rig::take(&rig, "fall", 1, true, still, level), matching_rig::take(&rig, "land", 0.6f, false, still, level)};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kAir, true}, {"0000000000000001", kStand | kLands, false}};
    register_paces(rig, clips, doc);
    for (const bool late : {false, true}) for (const float height : {0.0f, 0.025f, 0.04f, 0.05f, 1.0f}) {
        Course c;
        pace(c, false);
        auto& tags = c.get<ThirdPerson>();
        tags.movement_tags = kStand, tags.air_tags = kAir, tags.land_tags = kLands;
        c.get<Transform>().position.y = height;
        if (!late) physics::sync(c.world);
        std::uint32_t seen = 0, asked = 0;
        int flies = 0;
        for (int i = 0; i < 90; ++i) {
            c.run(1);
            if (late && i == 0) physics::sync(c.world);
            seen |= 1u << c.get<an::MotionMatchState>().clip_index, asked |= c.get<an::MotionMatcher>().tag_mask;
            flies += c.get<ThirdPerson>().air != AirPhase::Ground;
        }
        const unsigned landings = c.get<ThirdPerson>().landings;
        std::printf("    placed at %.3f m%s: takes %02x, tags %03x, %d ticks off the ground, %u landings\n", static_cast<double>(height), late ? ", floor a tick late" : "", seen, asked, flies, landings);
        const bool falls = height > 0.5f;
        JAGE_CHECK(c.get<physics::CharacterMotor>().grounded && landings == (falls ? 1u : 0u) && (flies > 10) == falls && (falls || flies == 0));
        JAGE_CHECK(seen == (falls ? 1u << Idle | 1u << Falls | 1u << Lands : 1u << Idle) && asked == (falls ? kStand | kAir | kLands : kStand));
    }
}

// The ground contact asks for a landing, that of a stand or of the gait it lands in, and the take plays to its end unless the stick changes.
JAGE_TEST(third_person, a_landing_plays_its_own_take_to_its_end) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRuns = 4, kAir = 16, kStarts = 32, kLands = 256;
    enum { Idle, Run, Falls, Begins, LandsStill, LandsRunning };
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto level = [](float) { return 0.0f; };
    const auto still = [](float) { return V{0, 0}; };
    const auto runs = [](float) { return V{0, 4}; };
    // the landings' legs swing, so a loop's pose fits the falling one better
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, level), matching_rig::take(&rig, "run", 1, true, runs, level), matching_rig::take(&rig, "fall", 1, true, still, level),
                                      matching_rig::take(&rig, "start", 1, false, [](float t) { return V{0, std::min(4.0f, 16 * t)}; }, level),
                                      matching_rig::take(&rig, "land", 0.6f, false, still, level, 0.7f), matching_rig::take(&rig, "land running", 0.6f, false, runs, level, 0.7f)};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kRuns, true}, {"0000000000000001", kAir, true}, {"0000000000000001", kRuns | kStarts, false, 0, 0, 0.3f},
                 {"0000000000000001", kStand | kLands, false}, {"0000000000000001", kRuns | kLands, false}};
    register_paces(rig, clips, doc);
    struct Case { const char* name; float before, after; std::uint32_t takes; int least; };
    for (const Case& k : {Case{"on the spot", 0, 0, 1u << LandsStill | 1u << Idle, 25}, Case{"out of a run", 1, 1, 1u << LandsRunning | 1u << Run, 25}, Case{"and off at once", 0, 1, 1u << LandsStill | 1u << Begins | 1u << Run, 5}, Case{"let go in it", 1, 0, 1u << LandsRunning | 1u << Run | 1u << Idle, 5}}) {
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = kStand, s.run_tags = kRuns, s.air_tags = kAir, s.start_tags = kStarts, s.land_tags = kLands;
        auto& command = c.get<CharacterCommand>();
        command.y = k.before;
        c.run(90);
        command.jump.count = 1;
        c.run(1);
        command.jump.count = 0;
        int flown = 0;
        while (s.air != AirPhase::Land && flown < 200) c.run(1), ++flown;
        std::uint32_t seen = 0;
        int landing = 0;
        for (int i = 0; i < 120; ++i) {
            if (i == 5) command.y = k.after;
            c.run(1);
            const auto take = c.get<an::MotionMatchState>().clip_index;
            seen |= 1u << take, landing += take == LandsStill || take == LandsRunning;
        }
        std::printf("    %-15s: %d ticks in the air, then takes %02x, the landing for %d ticks\n", k.name, flown, seen, landing);
        JAGE_CHECK(seen == k.takes && landing >= k.least && landing <= (k.before == k.after ? 40 : 8));
    }
}

// A drop as deep as a step lands with the light take, one of 4 m with the hard one, and with the speed at 0 both land alike.
JAGE_TEST(third_person, a_fall_from_high_up_lands_hard) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kAir = 16, kLands = 256, kHard = 512;
    enum { Idle, Falls, Light, Hard };
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    const auto level = [](float) { return 0.0f; };
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, level), matching_rig::take(&rig, "fall", 1, true, still, level),
                                      matching_rig::take(&rig, "light", 0.6f, false, still, level), matching_rig::take(&rig, "hard", 0.6f, false, still, level, 0.7f)};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kAir, true}, {"0000000000000001", kStand | kLands, false}, {"0000000000000001", kHard, false}};
    register_paces(rig, clips, doc);
    struct Case { float height, from; int take; };
    for (const Case& k : {Case{0.8f, 6, Light}, Case{4, 6, Hard}, Case{4, 0, Light}}) {
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = kStand, s.air_tags = kAir, s.land_tags = kLands, s.heavy_land_tags = kHard, s.heavy_land_speed = k.from;
        c.run(10);
        c.get<Transform>().position.y += k.height;
        c.run(5);
        int flown = 0, landing = 0;
        while (s.air != AirPhase::Land && flown < 200) c.run(1), ++flown;
        std::uint32_t seen = 0;
        for (int i = 0; i < 90; ++i) {
            c.run(1);
            const auto take = c.get<an::MotionMatchState>().clip_index;
            seen |= 1u << take, landing += take == k.take;
        }
        std::printf("    %.1f m, hard from %.0f m/s: lands at %.2f m/s, takes %02x, the landing for %d ticks\n", static_cast<double>(k.height), static_cast<double>(k.from),
                    static_cast<double>(c.get<physics::CharacterMotor>().land_speed), seen, landing);
        JAGE_CHECK(seen == (1u << k.take | 1u << Idle) && landing >= 30 && landing <= 40);
    }
}

// A jump's start plays once, and the tick after the body begins to fall the loop does.
JAGE_TEST(third_person, a_jump_goes_over_into_its_fall_once) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kAir = 16, kFalls = 32;
    enum { Idle, Jumps, Falls };
    const auto rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    const auto level = [](float) { return 0.0f; };
    // the jump's take is shorter than the way up and down, and it fits the falling pose better than the loop does
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, level), matching_rig::take(&rig, "jump", 0.6f, false, still, level), matching_rig::take(&rig, "fall", 1, true, still, level, 0.7f)};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kAir, false}, {"0000000000000001", kAir | kFalls, true}};
    register_paces(rig, clips, doc);
    Course c;
    pace(c);
    auto& s = c.get<ThirdPerson>();
    s.movement_tags = kStand, s.air_tags = kAir, s.fall_tags = kFalls;
    c.run(30);
    c.get<CharacterCommand>().jump.count = 1;
    int starts = 0, late = 0, falling = 0;
    std::int32_t last = Idle;
    for (int i = 0; i < 200 && s.air != AirPhase::Land; ++i) {
        c.run(1);
        c.get<CharacterCommand>().jump.count = 0;
        const auto take = c.get<an::MotionMatchState>().clip_index;
        starts += take == Jumps && last != Jumps;
        if (s.air == AirPhase::Fall) ++falling, late += take != Falls;
        last = take;
    }
    std::printf("    the jump's take starts %d times, %d of %d falling ticks without the loop\n", starts, late, falling);
    JAGE_CHECK(starts == 1 && falling > 10 && late <= 1);
}

// The stick goes from a walk to a run while the walk's start plays: the run's takes over.
JAGE_TEST(third_person, a_start_gives_way_when_the_gait_changes) {
    using namespace gaits;
    if (!available()) return;
    Course c;
    set_up(c, {2, 2, true, true});
    c.get<ThirdPerson>().start_speed = 0;
    c.get<physics::CharacterMotor>().acceleration = 4;
    const std::uint32_t walk = played(c, 1, 1, 8), run = played(c, 1, 2, 90);
    std::printf("    the walk's start plays takes %03x, the run's after it %03x\n", walk, run);
    JAGE_CHECK(walk == bit(1, Start) && run == (bit(2, Start) | bit(2, Loop)));
}

// The body brakes faster than its turn does and the turn's pose is far from the run's: a loop costs less at the key and half way.
JAGE_TEST(third_person, a_turn_begins_at_once_and_is_not_cut_by_a_loop) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRuns = 4, kTurns = 64;
    enum { Idle, Fast, Slow, SlowBack, Turn, Quarter };
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto ahead = [](float) { return 0.0f; };
    const auto steady = [](float v) { return [=](float) { return V{0, v}; }; };
    const auto brakes = [](float t) { return V{0, std::max(-6.0f, 6 - 6 * t)}; };
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, steady(0), ahead), matching_rig::take(&rig, "fast", 1, true, steady(6), ahead),
                                      matching_rig::take(&rig, "slow", 1, true, steady(2), ahead), matching_rig::take(&rig, "slow back", 1, true, steady(-2), ahead),
                                      matching_rig::take(&rig, "turn", 2.2f, false, brakes, [](float t) { return std::clamp(100 * (t - 0.1f), 0.0f, 180.0f); }, 0.7f),
                                      matching_rig::take(&rig, "quarter", 2.2f, false, brakes, [](float t) { return std::clamp(100 * (t - 0.1f), 0.0f, 90.0f); })};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kRuns, true}, {"0000000000000001", kRuns, true}, {"0000000000000001", kRuns, true},
                 {"0000000000000001", kRuns | kTurns, false, 0, 0, 0.3f}, {"0000000000000001", kRuns | kTurns, false, 0, 0, 0.3f}};
    register_paces(rig, clips, doc);
    Course c;
    pace(c);
    auto& s = c.get<ThirdPerson>();
    s.movement_tags = kStand, s.run_tags = kRuns, s.turn_tags = kTurns, s.turn_limit = 180;
    auto& motor = c.get<physics::CharacterMotor>();
    motor.run_speed = 6, motor.acceleration = 12, motor.facing = physics::MotorFacing::Wish;
    c.get<CharacterCommand>().y = 1;
    c.run(90);
    c.get<CharacterCommand>().y = -1;
    int begins = 0, entered = 0, cut = 0;
    std::uint32_t seen = 0;
    std::int32_t last = c.get<an::MotionMatchState>().clip_index;
    for (int i = 1; i <= 150; ++i) {
        c.run(1);
        const auto take = c.get<an::MotionMatchState>().clip_index;
        if (take == Turn && last != Turn) ++entered, begins = begins ? begins : i;
        cut += last == Turn && take != Turn && s.move == MovePhase::Turn;
        seen |= 1u << take, last = take;
    }
    std::printf("    the turn begins %d ticks after the key, is entered %d times and cut %d times, takes %02x\n", begins, entered, cut, seen);
    JAGE_CHECK(begins >= 1 && begins <= 2 && entered == 1 && cut == 0 && !(seen & (1u << Quarter)));
}

// The takes of a run at `speed` m/s: an idle, the loop, a start ahead whose root ends `aside` degrees to one side, none where that is 0, and turns to `turns` that brake in `stops` seconds and are round in 0.75 s.
void set_of_turns(float aside, const std::vector<float>& turns, float speed = 4, float stops = 0.3f) {
    namespace an = animation;
    using V = std::array<float, 2>;
    const auto rig = matching_rig::biped();
    const auto ahead = [](float) { return 0.0f; };
    std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, [](float) { return V{0, 0}; }, ahead), matching_rig::take(&rig, "run", 1, true, [=](float) { return V{0, speed}; }, ahead)};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", 1, true}, {"0000000000000001", 4, true}};
    if (aside != 0) {
        clips.push_back(matching_rig::take(&rig, "start", 1, false, [=](float t) { return V{0, speed * std::min(1.0f, t / 0.35f)}; }, [=](float t) { return aside * std::min(1.0f, t / 0.9f); }));
        doc.clips.push_back({"0000000000000001", 4 | 32, false, 0, 0, 0.1f});
    }
    for (const float full : turns) {
        clips.push_back(matching_rig::take(&rig, "turn", 1.4f, false, [=](float t) {
            const float on = std::clamp(t / stops, 0.0f, 2.0f), way = full * 0.01745329252f, gone = speed * std::max(0.0f, on - 1);
            return V{gone * std::sin(way), speed * std::max(0.0f, 1 - on) + gone * std::cos(way)};
        }, [=](float t) {
            const float u = std::clamp(t / 0.75f, 0.0f, 1.0f);
            return full * u * u * (3 - 2 * u);
        }));
        doc.clips.push_back({"0000000000000001", 4 | 64, false, 0, 0, 0.4f, true, 10.0f});
    }
    register_paces(rig, clips, doc);
}

void runs_by_them(Course& c, float limit, physics::MotorFacing facing) {
    pace(c);
    auto& s = c.get<ThirdPerson>();
    s.movement_tags = 1, s.run_tags = 4, s.start_tags = 32, s.turn_tags = 64, s.turn_limit = limit;
    auto& motor = c.get<physics::CharacterMotor>();
    motor.run_speed = 4, motor.acceleration = 9, motor.reversal = 13.3f, motor.facing = facing;
}

void wishes_for(Course& c, float to) {
    auto& command = c.get<CharacterCommand>();
    command.gait = 2, command.x = to == 180 ? 0 : std::sin(to * 0.01745329252f), command.y = to == 180 ? -1 : std::cos(to * 0.01745329252f);
}

// Degrees the capsule and the drawn body go in so many ticks, a turn to the right counts below 0.
struct Went { float capsule = 0, drawn = 0; };
Went went_in(Course& c, int ticks) {
    const auto& motor = c.get<physics::CharacterMotor>();
    const auto& s = c.get<ThirdPerson>();
    Went w;
    float capsule = motor.yaw, drawn = motor.yaw + s.body_turn;
    for (int i = 0; i < ticks; ++i) {
        c.run(1);
        w.capsule += std::remainder(motor.yaw - capsule, 360.0f), capsule = motor.yaw;
        w.drawn += std::remainder(motor.yaw + s.body_turn - drawn, 360.0f), drawn = motor.yaw + s.body_turn;
    }
    return w;
}
constexpr physics::MotorFacing kFacings[] = {physics::MotorFacing::Wish, physics::MotorFacing::Velocity};

// The rest of a take that does not bring the body to the wish is no side: a start ahead that ends a little aside, and a turn whose key was let go.
JAGE_TEST(third_person, a_take_that_goes_elsewhere_does_not_send_the_capsule_round) {
    if (!available()) return;
    int starts = 0, round = 0, backs = 0, circles = 0;
    for (const float aside : {1.0f, 2.0f, 5.0f}) {
        set_of_turns(aside, {180, -180});
        for (const auto facing : kFacings) for (const float limit : {0.0f, 180.0f}) for (const float to : {-100.0f, -120.0f, -135.0f, -160.0f}) {
            Course c;
            runs_by_them(c, limit, facing);
            c.run(10);
            wishes_for(c, to);
            const Went w = went_in(c, 100);
            const bool far = std::abs(w.capsule - to) > 10 || std::abs(w.drawn - to) > 10;
            ++starts, round += far;
            if (far) std::printf("    a start that ends %.0f aside, facing %s, turn_limit %.0f, to %.0f: the capsule goes %.0f, the body %.0f\n", static_cast<double>(aside), facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(limit), static_cast<double>(to), static_cast<double>(w.capsule), static_cast<double>(w.drawn));
        }
    }
    set_of_turns(0, {180, -180});
    for (const float limit : {0.0f, 180.0f}) for (const float to : {180.0f, 175.0f, -175.0f}) for (int back = 9; back <= 19; ++back) {
        Course c;
        runs_by_them(c, limit, physics::MotorFacing::Wish);
        wishes_for(c, 0);
        c.run(60);
        wishes_for(c, to);
        const Went there = went_in(c, back);
        wishes_for(c, 0);
        const Went w = went_in(c, 120);
        const bool circle = std::abs(there.capsule + w.capsule) > 10 || std::abs(there.drawn + w.drawn) > 10;
        ++backs, circles += circle;
        if (circle) std::printf("    a key to %.0f let go after %d ticks, turn_limit %.0f: the capsule goes %.0f and %.0f, the body %.0f and %.0f\n", static_cast<double>(to), back, static_cast<double>(limit), static_cast<double>(there.capsule), static_cast<double>(w.capsule), static_cast<double>(there.drawn), static_cast<double>(w.drawn));
    }
    std::printf("    the long way: %d of %d starts, %d of %d turns let go\n", round, starts, circles, backs);
    JAGE_CHECK(round == 0 && circles == 0);
}

// Quarter turns alone, for both hands or for the left one: more than 135 degrees are none of them, and the one that is taken goes the asked way round.
JAGE_TEST(third_person, a_set_of_quarter_turns_goes_the_asked_way_round) {
    if (!available()) return;
    int runs = 0, wrong = 0;
    for (const bool both : {true, false}) {
        both ? set_of_turns(0, {90, -90}) : set_of_turns(0, {90});
        for (const auto facing : kFacings) for (const float limit : {0.0f, 180.0f}) for (const float to : {140.0f, 150.0f, 160.0f, 170.0f, -140.0f, -150.0f, -160.0f, -170.0f}) for (const int phase : {0, 11, 22}) {
            Course c;
            runs_by_them(c, limit, facing);
            wishes_for(c, 0);
            c.run(static_cast<std::uint64_t>(60 + phase));
            wishes_for(c, to);
            std::string takes;
            Went w;
            bool other = false;
            for (int i = 0; i < 120; ++i) {
                const auto serial = c.get<animation::MotionMatchState>().jump_serial;
                const float asked = c.get<animation::MotionMatcher>().asked_turn;
                const Went one = went_in(c, 1);
                w.capsule += one.capsule, w.drawn += one.drawn;
                const int clip = c.get<animation::MotionMatchState>().clip_index;
                if (c.get<animation::MotionMatchState>().jump_serial == serial || clip < 2) continue;
                takes += clip == 2 ? " left" : " right", other = other || (clip == 2 ? asked < 0 : asked > 0);
            }
            const bool far = std::abs(w.capsule - to) > 10 || std::abs(w.drawn - to) > 10 || other;
            ++runs, wrong += far;
            if (far) std::printf("    %s, facing %s, turn_limit %.0f, to %.0f, phase %d:%s, the capsule goes %.0f, the body %.0f\n", both ? "both hands" : "left alone", facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(limit), static_cast<double>(to), phase, takes.c_str(), static_cast<double>(w.capsule), static_cast<double>(w.drawn));
        }
    }
    std::printf("    the wrong way: %d of %d turns\n", wrong, runs);
    JAGE_CHECK(wrong == 0);
}

// Turns of 45 degrees alone leave 45 less over for every wide wish: the one round the asked side plays.
JAGE_TEST(third_person, a_set_of_small_turns_plays_for_a_wide_wish) {
    if (!available()) return;
    int turns = 0, wrong = 0;
    set_of_turns(0, {45, -45});
    for (const auto facing : kFacings) for (const float limit : {0.0f, 180.0f}) for (const float to : {90.0f, 100.0f, 110.0f, 120.0f, 135.0f, 150.0f, 180.0f, -90.0f, -100.0f, -110.0f, -120.0f, -135.0f, -150.0f}) for (const int phase : {0, 11, 22}) {
        Course c;
        runs_by_them(c, limit, facing);
        wishes_for(c, 0);
        c.run(static_cast<std::uint64_t>(60 + phase));
        wishes_for(c, to);
        int first = 0;
        std::string takes;
        Went w;
        for (int i = 1; i <= 120; ++i) {
            const auto serial = c.get<animation::MotionMatchState>().jump_serial;
            const Went one = went_in(c, 1);
            w.capsule += one.capsule, w.drawn += one.drawn;
            const int clip = c.get<animation::MotionMatchState>().clip_index;
            if (c.get<animation::MotionMatchState>().jump_serial == serial) continue;
            first = first == 0 && i < 10 ? clip : first, takes += clip == 2 ? " left" : clip == 3 ? " right" : " run", takes += "@" + std::to_string(i);
        }
        const bool far = to == 180 ? first < 2 : first != (to > 0 ? 2 : 3);
        ++turns, wrong += far;
        if (far || phase == 0) std::printf("    %s facing %s, turn_limit %.0f, to %.0f, phase %d:%s, the capsule goes %.0f, the body %.0f\n", far ? "NONE" : "ok", facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(limit), static_cast<double>(to), phase, takes.c_str(), static_cast<double>(w.capsule), static_cast<double>(w.drawn));
    }
    std::printf("    no turn: %d of %d wishes\n", wrong, turns);
    JAGE_CHECK(wrong == 0);
}

// A second key, a view that turns under the key and an aim that turns on do not part the capsule from the body, with takes for both hands, for one and without any, whichever way the velocity comes round.
JAGE_TEST(third_person, the_capsule_and_the_body_go_round_one_side) {
    if (!available()) return;
    enum How { Key, View, Aim };
    constexpr const char* kHows[] = {"a second key", "the view", "the aim"};
    struct Wish { float to, more; How how; };
    constexpr Wish kWishes[] = {{180, 45, Key}, {180, -45, Key}, {-110, -90, Key}, {110, 90, Key}, {170, 90, Key}, {-170, -90, Key}, {160, 30, View}, {-160, -30, View}, {180, -30, Aim}, {-170, -90, Aim}, {170, 90, Aim}};
    int turns = 0, apart = 0;
    for (const std::vector<float>& takes : {std::vector<float>{180, -180}, {180}, {-180}, {90, -90}, {}}) for (const float brake : {16.0f, 9.0f}) {
        set_of_turns(0, takes, 6, 6 / brake);
        for (const auto facing : kFacings) for (const Wish& k : kWishes) for (const int then : {1, 4, 8, 12, 16, 24}) {
            Course c;
            runs_by_them(c, 180, facing);
            auto& motor = c.get<physics::CharacterMotor>();
            motor.run_speed = 6, motor.acceleration = brake, motor.reversal = 0;
            if (takes.empty()) c.get<ThirdPerson>().turn_tags = 0;
            auto& view = c.get<CharacterCommand>().yaw;
            wishes_for(c, 0);
            c.get<ThirdPersonInput>().armed = k.how == Aim;
            c.run(60);
            k.how == Aim ? void(view = k.to) : wishes_for(c, k.to);
            Went w = went_in(c, then);
            if (k.how == Key) wishes_for(c, k.to + k.more);
            for (int i = 0; i < 120; ++i) {
                if (k.how != Key && i < 8) view += k.more / 8;
                const Went one = went_in(c, 1);
                w.capsule += one.capsule, w.drawn += one.drawn;
            }
            const bool off = std::abs(w.capsule - w.drawn) > 10 || std::abs(std::remainder(w.capsule - k.to - k.more, 360.0f)) > 10;
            ++turns, apart += off;
            if (off) std::printf("    %zu takes, first to %.0f, %.0f m/s2, facing %s, to %.0f, %s %.0f on after %d ticks: the capsule goes %.0f, the body %.0f\n", takes.size(), takes.empty() ? 0.0 : static_cast<double>(takes[0]), static_cast<double>(brake), facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(k.to), kHows[k.how], static_cast<double>(k.more), then, static_cast<double>(w.capsule), static_cast<double>(w.drawn));
        }
    }
    std::printf("    round different sides: %d of %d turns\n", apart, turns);
    JAGE_CHECK(apart == 0);
}

// The set has turns for one hand alone: the body does not swing on beyond the wish to meet a velocity that comes round the other way.
JAGE_TEST(third_person, a_turn_does_not_go_on_beyond_the_wish) {
    if (!available()) return;
    for (const float hand : {180.0f, -180.0f}) for (const float brake : {16.0f, 9.0f}) for (const float limit : {0.0f, 180.0f}) for (const float aside : {10.0f, 20.0f, 25.0f}) {
        set_of_turns(0, {hand}, 6, 6 / brake);
        Course c;
        runs_by_them(c, limit, physics::MotorFacing::Velocity);
        auto& motor = c.get<physics::CharacterMotor>();
        motor.run_speed = 6, motor.acceleration = brake, motor.reversal = 0;
        wishes_for(c, 0);
        c.run(60);
        const float side = hand > 0 ? 1.0f : -1.0f;
        wishes_for(c, hand + side * aside);
        Went w;
        float farthest = 0;
        for (int i = 0; i < 120; ++i) {
            const Went one = went_in(c, 1);
            w.capsule += one.capsule, w.drawn += one.drawn;
            farthest = std::max(farthest, side * w.drawn);
        }
        std::printf("    by the turn to %.0f, %.0f m/s2, turn_limit %.0f, %.0f degrees round: the capsule goes %.0f, the body %.0f, %.0f at the farthest\n", static_cast<double>(hand), static_cast<double>(brake), static_cast<double>(limit), static_cast<double>(180 + aside), static_cast<double>(w.capsule), static_cast<double>(w.drawn), static_cast<double>(farthest));
        JAGE_CHECK(std::abs(side * w.capsule - 180 - aside) < 5 && std::abs(side * w.drawn - 180 - aside) < 5 && farthest < 180 + aside + 5);
    }
}

// Under a stick that trembles or goes slowly on round, the capsule and the drawn body turn back at most once more than under one held still.
JAGE_TEST(third_person, a_trembling_stick_does_not_shake_the_capsule) {
    if (!available()) return;
    struct Stick { float to, trembles, goes_on; };  // degrees, and degrees a second
    constexpr Stick kSticks[] = {{180, 1.5f, 0}, {180, 0.3f, 0}, {200, 0.15f, 0}, {200, 1.5f, 0}, {225, 1.5f, 0}, {170, 1.5f, 0}, {180, 1.5f, 20}, {180, 1.5f, -20}, {180, 1.5f, 40}, {180, 1.5f, -40}};
    // counts the changes of direction after which it goes back by more than 5 degrees
    struct Path {
        float at = 0, edge = 0, side = 0;
        int back = 0;
        void go(float d) {
            at += d;
            if (side == 0 && std::abs(at) > 5) side = at > 0 ? 1.0f : -1.0f, edge = at;
            if ((at - edge) * side > 0) edge = at;
            if ((edge - at) * side > 5) ++back, side = -side, edge = at;
        }
    };
    int runs = 0, shaken = 0;
    for (const std::vector<float>& takes : {std::vector<float>{180, -180}, {180}}) for (const float brake : {9.0f, 3.0f}) {
        set_of_turns(0, takes, 6, 6 / brake);
        for (const auto facing : kFacings) for (const float limit : {0.0f, 180.0f}) for (const Stick& k : kSticks) {
            const auto path = [&](float trembles, int every) {
                Course c;
                runs_by_them(c, limit, facing);
                auto& motor = c.get<physics::CharacterMotor>();
                motor.run_speed = 6, motor.acceleration = brake, motor.reversal = 0;
                wishes_for(c, 0);
                c.run(60 + static_cast<std::uint64_t>(360 / brake));
                std::array<Path, 2> of;  // the capsule's and the drawn body's
                for (int i = 0; i < 150; ++i) {
                    wishes_for(c, k.to + (i / every % 2 == 0 ? trembles : -trembles) + k.goes_on * static_cast<float>(i) / 60);
                    const Went one = went_in(c, 1);
                    of[0].go(one.capsule), of[1].go(one.drawn);
                }
                return of;
            };
            const auto still = path(0, 1);
            for (const int every : {1, 3}) {
                const auto shakes = path(k.trembles, every);
                const bool off = shakes[0].back > still[0].back + 1 || shakes[1].back > still[1].back + 1;
                ++runs, shaken += off;
                if (off) std::printf("    %zu takes, first to %.0f, %.0f m/s2, facing %s, turn_limit %.0f, to %.0f, trembles by %.2f every %d, goes on by %.0f: turns back: capsule %d body %d, held still %d and %d; at the end %.0f and %.0f, held still %.0f and %.0f\n", takes.size(), static_cast<double>(takes[0]), static_cast<double>(brake), facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(limit), static_cast<double>(k.to), static_cast<double>(k.trembles), every, static_cast<double>(k.goes_on), shakes[0].back, shakes[1].back, still[0].back, still[1].back, static_cast<double>(shakes[0].at), static_cast<double>(shakes[1].at), static_cast<double>(still[0].at), static_cast<double>(still[1].at));
            }
        }
    }
    std::printf("    shaken: %d of %d runs\n", shaken, runs);
    JAGE_CHECK(shaken == 0);
}

// Bug: a body whose take had brought it round swung back to the velocity or to the capsule, which came round behind it.
JAGE_TEST(third_person, a_body_that_is_round_waits_for_what_comes_round_behind_it) {
    if (!available()) return;
    struct Turn { physics::MotorFacing facing; float brake, to, trembles; };
    for (const Turn& k : {Turn{physics::MotorFacing::Velocity, 3, 180, 0}, Turn{physics::MotorFacing::Velocity, 3, 180, 0.3f}, Turn{physics::MotorFacing::Wish, 9, 200, 0}, Turn{physics::MotorFacing::Wish, 9, 200, 1.5f}}) {
        set_of_turns(0, {180}, 6, 6 / k.brake);
        Course c;
        runs_by_them(c, 180, k.facing);
        auto& motor = c.get<physics::CharacterMotor>();
        motor.run_speed = 6, motor.acceleration = k.brake, motor.reversal = 0;
        wishes_for(c, 0);
        c.run(180);
        float at = 0, farthest = 0, back = 0;
        for (int i = 0; i < 200; ++i) {
            wishes_for(c, k.to + (i % 2 == 0 ? k.trembles : -k.trembles));
            at += went_in(c, 1).drawn, farthest = std::max(farthest, at), back = std::max(back, farthest - at);
        }
        std::printf("    facing %s, %.0f m/s2, to %.0f, trembles by %.1f: the body goes %.1f, %.1f at the farthest, back by %.1f\n", k.facing == physics::MotorFacing::Wish ? "wish" : "velocity", static_cast<double>(k.brake), static_cast<double>(k.to), static_cast<double>(k.trembles),
                    static_cast<double>(at), static_cast<double>(farthest), static_cast<double>(back));
        JAGE_CHECK(back < 2 + 2 * k.trembles);
        JAGE_CHECK(std::abs(at - k.to) < 2 + 2 * k.trembles && farthest < k.to + 2 + 2 * k.trembles);
    }
}

// The key back is let go for the one ahead while the body turns, before and after the velocity has come round: the run goes on at once and the body goes straight back, by the take of the other hand only where that fits.
JAGE_TEST(third_person, a_turn_that_is_called_off_gives_way_to_the_run) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRuns = 4, kTurns = 64;
    enum { Idle, Fast, Turn, Other };
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto ahead = [](float) { return 0.0f; };
    int ahead_still = 0, back_already = 0;
    for (const bool both : {false, true}) for (const float brake : {16.0f, 9.0f}) for (const float whole : {180.0f, 183.0f}) {
        std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, [](float) { return V{0, 0}; }, ahead), matching_rig::take(&rig, "fast", 1, true, [](float) { return V{0, 6}; }, ahead)};
        for (const float side : {1.0f, -1.0f}) if (side > 0 || both) clips.push_back(matching_rig::take(&rig, "turn", 1.6f, false, [=](float t) { return V{0, std::max(-6.0f, 6 - brake * t)}; }, [=](float t) { return side * std::clamp(300 * (t - 0.05f), 0.0f, whole); }));
        an::PoseDbDocument doc;
        doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kRuns, true}, {"0000000000000001", kRuns | kTurns, false, 0, 0, 0.3f}};
        if (both) doc.clips.push_back(doc.clips.back());
        register_paces(rig, clips, doc);
        for (const int back : {8, 12, 13, 16, 18, 20, 22, 24, 26, 28, 32}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = kStand, s.run_tags = kRuns, s.turn_tags = kTurns, s.turn_limit = 180;
            auto& motor = c.get<physics::CharacterMotor>();
            motor.run_speed = 6, motor.acceleration = brake, motor.facing = physics::MotorFacing::Wish;
            c.get<CharacterCommand>().y = 1;
            c.run(90);
            c.get<CharacterCommand>().y = -1;
            c.run(static_cast<std::uint64_t>(back));
            const auto& played = c.get<an::MotionMatchState>();
            const float round = std::abs(std::remainder(motor.yaw + s.body_turn, 360.0f)), speed = s.planar.z;
            const bool turned = played.clip_index >= Turn;
            c.get<CharacterCommand>().y = 1;
            const auto drawn = [&] { return motor.yaw + s.body_turn; };
            int goes = 0, runs = 0, turns = 0, others = 0;  // the ticks until the velocity points ahead and until the run plays, those of the turn
            float way = 0, first = 0, last = drawn();  // degrees the drawn body goes until it looks ahead, and in the tick after the key
            for (int i = 1; i <= 90; ++i) {
                c.run(1);
                way += std::abs(std::remainder(drawn() - last, 360.0f)), last = drawn();
                first = i == 1 ? way : first;
                goes = goes == 0 && s.planar.z > 0 ? i : goes, runs = runs == 0 && played.clip_index == Fast ? i : runs, turns += played.clip_index >= Turn, others += played.clip_index == Other;
            }
            std::printf("    %s of %.0f that brakes at %.0f m/s2, back for %d ticks: %3.0f degrees round at %4.1f m/s, ahead after %d ticks, the run plays after %d, the turn for %d and %d of them the other, the body goes %.0f degrees, %.1f in the first tick\n", both ? "takes for both hands" : "a take", static_cast<double>(whole), static_cast<double>(brake), back, static_cast<double>(round), static_cast<double>(speed), goes, runs, turns, others, static_cast<double>(way), static_cast<double>(first));
            if (round > 46 && round < 134) ++(speed > 0 ? ahead_still : back_already);
            const bool the_other = both && speed < 0 && round > 107;  // with the velocity still ahead no turn is due
            JAGE_CHECK(turned && way < round + (the_other ? 21 : 11) && first < 5.1f && std::abs(s.body_turn) < 1 && s.planar.z > 5.9f);
            JAGE_CHECK(the_other ? others > 0 && turns == others + 1 : runs >= 1 && runs <= goes + 2 && turns == runs - 1);
        }
    }
    JAGE_CHECK(ahead_still >= 8 && back_already >= 8);
}

// A view that turns on under a held stick leads the body round, and its path with it. A flick, a swing that ends and a view that stands ask for the way straight on.
JAGE_TEST(third_person, the_path_goes_round_with_a_view_that_turns_on) {
    if (!available()) return;
    animation::reset_system();
    animation::link_animation_components();
    auto takes = matching_rig::database();
    takes.horizons = {0.2f, 0.6f, 1.5f};
    animation::register_pose_database(matching_rig::kDatabase, takes);
    constexpr int kHorizons = 3;
    struct Case { const char* name; float x, y; bool looks; std::uint32_t hz; float rate; int every; float turns_for; float key = 0; };  // degrees a second, ticks from look to look, seconds the view turns, the side of a second key after 3 s
    const Case cases[] = {
        {"circle", 0, 1, false, 60, 120, 1, 9},          {"circle by the wish", 0, 1, true, 60, 120, 1, 9},   {"circle to the left", 0, 1, false, 30, -90, 1, 9},
        {"wide circle", 0, 1, false, 60, 20, 1, 9},      {"circle aside", 0.6f, -0.8f, false, 60, 120, 1, 9}, {"circle, every other tick", 0, 1, false, 60, 120, 2, 9},
        {"a key in the circle", 0, 1, false, 60, 120, 1, 9, 0.7f}, {"a key against the circle", 0, 1, false, 60, 120, 1, 9, -0.7f},
        {"against it to the left", 0, 1, false, 30, -90, 1, 9, 0.7f}, {"against it, every other tick", 0, 1, false, 60, 120, 2, 9, -0.7f}, {"straight run", 0, 1, false, 60, 0, 1, 0.1f},
        {"flick in a tick", 0, 1, false, 60, 5400, 1, 1.0f / 60}, {"flick", 0, 1, false, 60, 600, 1, 0.2f},    {"flick by the wish", 0, 1, true, 60, 600, 1, 0.2f},
        {"flick at 30 Hz", 0, 1, false, 30, 600, 1, 0.2f},       {"swing", 0, 1, false, 60, 200, 1, 0.45f},    {"circle that ends", 0, 1, false, 60, 120, 1, 2},
    };
    for (const Case& k : cases) {
        Matched c(k.hz);
        auto& motor = c.get<physics::CharacterMotor>();
        motor.acceleration = 9, motor.reversal = 13.5f;
        if (k.looks) motor.facing = physics::MotorFacing::Wish;
        c.push(k.x, k.y);
        c.run(k.hz);
        struct Tick { schema::Vec3 at; float yaw; std::array<animation::TrajectoryPoint, kHorizons> path; };
        std::vector<Tick> ticks;
        const bool goes_on = k.turns_for > 3, flick = k.turns_for < 0.21f;
        bool straight = true;
        const int hz = static_cast<int>(k.hz), looks = static_cast<int>(std::lround(k.turns_for * static_cast<float>(hz)));
        for (int i = 0; i < 6 * hz; ++i) {
            if (i < looks && i % k.every == 0) c.get<CharacterCommand>().yaw += k.rate * static_cast<float>(k.every) / static_cast<float>(hz);
            if (k.key != 0 && i == 3 * hz) c.push(k.key, 0.7f);
            c.run(1);
            straight = straight && c.get<ThirdPerson>().wish_turn == 0;
            const auto& path = c.get<animation::MotionMatcher>().trajectory;
            JAGE_CHECK(path.size() == kHorizons);
            ticks.push_back({c.position(), motor.yaw, {path[0], path[1], path[2]}});
        }
        // a circle is judged once it runs, the others from their last look on
        const int from = k.key != 0 ? 3 * hz : goes_on ? 2 * hz : looks - 1, to = 4 * hz, settled = from + (goes_on ? 0 : hz / 15);
        float askew = 0;
        const auto worst = [&](int first, int last, int horizon) {
            float off = 0;
            for (int i = first; i < last; ++i) {
                const Tick& now = ticks[static_cast<std::size_t>(i)];
                const auto& p = now.path[static_cast<std::size_t>(horizon)];
                const Tick& then = ticks[static_cast<std::size_t>(i + std::lround(p.time * static_cast<float>(hz)))];
                const auto went = animation::qrotate(animation::qaxis_angle({0, 1, 0}, -now.yaw * 0.01745329252f), animation::sub(then.at, now.at));
                if (i >= settled && !k.looks) askew = std::max(askew, std::abs(std::remainder(then.yaw - now.yaw - p.facing_deg, 360.0f)));
                off = std::max(off, std::hypot(went.x - p.position.x, went.z - p.position.y));
            }
            return off;
        };
        const float near = worst(settled, to, 1), far = worst(settled, to, 2), at_once = worst(from, to, 2);
        std::printf("    %-28s %u Hz: %.3f m off at 0.6 s, %.3f m at 1.5 s; %.2f degrees; from the last look on %.3f m\n", k.name, k.hz, static_cast<double>(near), static_cast<double>(far), static_cast<double>(askew), static_cast<double>(at_once));
        // between two looks nobody knows the next: 4 degrees of the way there are 0.17 m at 0.6 s
        if (goes_on) JAGE_CHECK(near < (k.every > 1 ? 0.1f : 0.05f) && far < 0.15f && askew < (k.every > 1 ? 4.1f : 1.0f));
        else JAGE_CHECK(askew < 1 && near < 0.03f && far < 0.03f && straight == flick && (!flick || at_once < 0.03f));
    }
}

// A view that turns on takes the wish round with it: the drawn body goes the way it runs, and the key let go brakes it straight ahead.
// Let go in a turn straight back the capsule already looks the other way: there the stop that turns round is the right one.
JAGE_TEST(third_person, a_stop_out_of_a_circle_does_not_turn_round) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kStand = 1, kRuns = 4, kStops = 128;
    enum { Idle, Run, Stops, Refaces };
    const auto rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto ahead = [](float) { return 0.0f; };
    const auto brakes = [](float t) { return V{0, std::max(0.0f, 4 - 10 * t)}; };
    const std::vector<an::Clip> clips{matching_rig::take(&rig, "idle", 1, true, [](float) { return V{0, 0}; }, ahead), matching_rig::take(&rig, "run", 1, true, [](float) { return V{0, 4}; }, ahead),
                                      matching_rig::take(&rig, "stop", 1.5f, false, brakes, ahead), matching_rig::take(&rig, "reface", 1.5f, false, brakes, [](float t) { return std::clamp(300 * (t - 0.2f), 0.0f, 180.0f); })};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kStand, true}, {"0000000000000001", kRuns, true}, {"0000000000000001", kStops | kRuns, false}, {"0000000000000001", kStops | kRuns, false}};
    register_paces(rig, clips, doc);
    for (const bool circles : {true, false}) {
        Course c;
        pace(c);
        auto& s = c.get<ThirdPerson>();
        s.movement_tags = kStand, s.run_tags = kRuns, s.stop_tags = kStops, s.turn_limit = 180;
        auto& motor = c.get<physics::CharacterMotor>();
        motor.acceleration = 10, motor.facing = physics::MotorFacing::Wish, motor.turn_speed = 100000;
        auto& command = c.get<CharacterCommand>();
        const auto drawn = [&] { return motor.yaw + s.body_turn; };
        command.y = 1;
        c.run(60);
        float off = 0;
        for (int i = 0; i < 180 && circles; ++i) {
            command.yaw += 2;
            c.run(1);
            if (i > 30) off = std::max(off, std::abs(std::remainder(drawn() - std::atan2(s.planar.x, s.planar.z) * 57.29578f, 360.0f)));
        }
        if (!circles) command.y = -1, c.run(4);
        const float from = drawn();
        command.y = 0;
        float step = 0, last = from;
        std::uint32_t seen = 0;
        for (int i = 0; i < 150; ++i) {
            c.run(1);
            step = std::max(step, std::abs(std::remainder(drawn() - last, 360.0f)));
            last = drawn();
            if (i > 1) seen |= 1u << c.get<an::MotionMatchState>().clip_index;
        }
        std::printf("    %s: %.2f degrees off the way it runs, then takes %x play, the body turns %.1f degrees, at most %.1f in a tick\n", circles ? "out of a circle" : "out of a turn back",
                    static_cast<double>(off), seen, static_cast<double>(std::remainder(last - from, 360.0f)), static_cast<double>(step));
        JAGE_CHECK(off < 1 && std::abs(std::remainder(last - motor.yaw, 360.0f)) < 1 && step < 9);
        JAGE_CHECK(seen == (1u << (circles ? Stops : Refaces) | 1u << Idle));
    }
}

// A stick on its way round names a smaller turn first: the one it ends in plays, whatever the steps are.
JAGE_TEST(third_person, a_wish_that_goes_on_turning_gets_the_turn_it_ends_in) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::int32_t kLeads = 4;
    const auto rig = matching_rig::biped();
    const Pace run{2, 4};
    std::vector<an::Clip> clips{paced(rig, "loop", run)};
    an::PoseDbDocument doc;
    doc.sample_rate = 60;
    doc.clips.push_back({"0000000000000001", 4, true, 0, 0, 0, false, -1.0f});
    for (const float angle : {90.0f, 180.0f})
        for (std::int32_t i = 0; i < kLeads; ++i) {
            clips.push_back(paced(rig, "turn", run, 0.5f + 0.125f * static_cast<float>(i), angle));
            doc.clips.push_back({"0000000000000001", 64, false, 0, 0, 0.7f, true, 10.0f});
        }
    register_paces(rig, clips, doc);
    struct Case { const char* name; physics::MotorFacing facing; float limit; std::array<float, 5> wish; };
    for (const Case& k : {Case{"in steps", physics::MotorFacing::Wish, 180, {100, 140, 180, 180, 180}}, Case{"in small steps", physics::MotorFacing::Wish, 180, {80, 105, 130, 155, 180}},
                          Case{"at once, the capsule turns", physics::MotorFacing::Velocity, 0, {90, 90, 90, 180, 180}}})
        for (const int phase : {0, 7, 15, 22}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = 4, s.turn_tags = 64, s.turn_limit = k.limit;
            auto& motor = c.get<physics::CharacterMotor>();
            motor.acceleration = Pace::kFaster, motor.reversal = run.reversal(), motor.facing = k.facing;
            auto& command = c.get<CharacterCommand>();
            command.y = 1;
            c.run(static_cast<std::uint64_t>(120 + phase));
            const auto turn_of = [&] { const auto clip = c.get<an::MotionMatchState>().clip_index; return clip == 0 ? 0 : clip <= kLeads ? 90 : 180; };
            int smaller = 0, whole = 0, after = 0;
            for (int tick = 0; tick < 90; ++tick) {
                const float to = k.wish[static_cast<std::size_t>(std::min(tick, 4))] * 0.01745329252f;
                command.x = std::sin(to), command.y = std::cos(to);
                c.run(1);
                smaller += turn_of() == 90, whole += turn_of() == 180;
                after += turn_of() == 90 && whole > 0;
            }
            const float drawn = std::remainder(motor.yaw + s.body_turn - 180, 360.0f);
            std::printf("    %s, phase %2d: the quarter turn plays for %d ticks, the half turn for %d, %.2f degrees off in the end\n", k.name, phase, smaller, whole, static_cast<double>(drawn));
            JAGE_CHECK(smaller > 0 && smaller <= 6 && after == 0 && whole > 30 && std::abs(drawn) < 1);
        }
    // a swing that ends short of the half turn gets the take nearest to its end, not the one it would have gone on to
    struct Swing { float to, seconds; };
    for (const Swing& k : {Swing{120, 0.2f}, Swing{120, 0.3f}, Swing{120, 0.35f}, Swing{120, 0.4f}, Swing{120, 0.5f}, Swing{90, 0.3f}})
        for (const int phase : {0, 7, 15, 22}) {
            Course c;
            pace(c);
            auto& s = c.get<ThirdPerson>();
            s.movement_tags = 4, s.turn_tags = 64, s.turn_limit = 180;
            auto& motor = c.get<physics::CharacterMotor>();
            motor.acceleration = Pace::kFaster, motor.reversal = run.reversal(), motor.facing = physics::MotorFacing::Wish;
            auto& command = c.get<CharacterCommand>();
            command.y = 1;
            c.run(static_cast<std::uint64_t>(120 + phase));
            int quarter = 0, half = 0;
            for (int tick = 0; tick < 90; ++tick) {
                const float to = k.to * std::min(1.0f, static_cast<float>(tick + 1) / (60 * k.seconds)) * 0.01745329252f;
                command.x = std::sin(to), command.y = std::cos(to);
                c.run(1);
                const auto clip = c.get<an::MotionMatchState>().clip_index;
                quarter += clip > 0 && clip <= kLeads, half += clip > kLeads;
            }
            const float drawn = std::remainder(motor.yaw + s.body_turn - k.to, 360.0f);
            std::printf("    a swing of %.0f degrees in %.2f s, phase %2d: the quarter turn plays for %d ticks, the half turn for %d, %.2f degrees off in the end\n", static_cast<double>(k.to), static_cast<double>(k.seconds), phase,
                        quarter, half, static_cast<double>(drawn));
            JAGE_CHECK(quarter > 30 && half == 0 && std::abs(drawn) < 1);
        }
}

// Not even where a tick goes as far forward as back; a push against a wall does stand.
JAGE_TEST(third_person, no_tick_of_a_turn_straight_back_stands) {
    if (!available()) return;
    for (const std::uint32_t hz : {60u, 30u})
        for (const float rate : {16.0f, 4.0f})
            for (const std::uint8_t gait : {std::uint8_t{1}, std::uint8_t{2}}) {
                Course c(hz);
                c.start();
                c.get<physics::CharacterMotor>().acceleration = rate;
                auto& command = c.get<CharacterCommand>();
                command.gait = gait;
                const auto stands = [&](float y, std::uint32_t ticks) {
                    command.y = y;
                    std::uint32_t n = 0;
                    for (std::uint32_t i = 0; i < ticks; ++i) c.run(1), n += c.get<ThirdPerson>().gait == 0;
                    return n;
                };
                (void)stands(1, 2 * hz);
                const std::uint32_t back = stands(-1, 2 * hz), forth = stands(1, 2 * hz);
                (void)stands(0, 2 * hz);
                (void)c.box({c.position().x, 2, c.position().z + 1}, {10, 4, 1});
                physics::sync(c.world);
                (void)stands(1, hz);
                (void)stands(0, hz);
                const std::uint32_t wall = stands(1, hz);
                std::printf("    %2u Hz, %2.0f m/s2, gait %u: %u and %u ticks of a turn stand, %u of %u at a wall\n", hz, static_cast<double>(rate), unsigned{gait}, back, forth, wall, hz);
                JAGE_CHECK(back == 0 && forth == 0 && wall == hz);
            }
}

JAGE_TEST(third_person, planting_uses_the_animator_lock_and_releases_on_takeoff) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<animation::FootLock>());
    c.world.add(c.body, ecs::type_id<animation::FootPlacement>());
    c.get<animation::FootLock>().left_contact = 1;
    c.start();
    JAGE_CHECK(c.get<animation::FootLock>().enabled && c.get<animation::FootPlacement>().enabled);
    c.get<CharacterCommand>().jump.count = 1;
    c.run(1);
    c.get<CharacterCommand>().jump.count = 0;
    JAGE_CHECK(!c.get<animation::FootLock>().enabled && !c.get<animation::FootPlacement>().enabled);
    c.run(65);
    JAGE_CHECK(c.get<animation::FootLock>().enabled && c.get<animation::FootPlacement>().enabled);
}

JAGE_TEST(third_person, a_new_barrier_interrupts_the_crossing) {
    if (!available()) return;
    Course c;
    c.box({0, 0.6f, 2.25f}, {3, 1.2f, 3});
    c.start();
    c.get<CharacterCommand>().y = 1;
    c.get<CharacterCommand>().jump.count = 1;
    c.run(5);
    c.get<CharacterCommand>() = {};
    JAGE_CHECK(c.get<ThirdPerson>().traversal == TraversalKind::Mantle);
    c.box({0, 3, 0.8f}, {3, 4, 0.2f});
    c.run(100);
    JAGE_CHECK(c.get<ThirdPerson>().traversal == TraversalKind::None);
    JAGE_CHECK(c.position().z < 0.5f && c.position().y < 0.06f && c.get<physics::CharacterMotor>().grounded);
}

JAGE_TEST(third_person, measured_obstacles_warp_to_supported_landings_and_blocked_routes_are_refused) {
    if (!available()) return;
    for (const auto kind : {TraversalKind::Ledge, TraversalKind::Vault, TraversalKind::Mantle, TraversalKind::Climb, TraversalKind::None}) {
        Course c;
        const float h = kind == TraversalKind::Climb ? 2.08f : kind == TraversalKind::Mantle || kind == TraversalKind::None ? 1.31f : 0.72f;
        const float depth = kind == TraversalKind::Vault ? 0.55f : 3.0f;
        c.box({0, h * 0.5f, 0.75f + depth * 0.5f}, {3, h, depth});
        if (kind == TraversalKind::None) c.box({0, 2.25f, 0}, {4, 0.2f, 4});
        c.start();
        c.get<CharacterCommand>().y = 1;
        c.get<CharacterCommand>().jump.count = 1;
        c.run(1);
        const auto goal = scene::to_local(c.world, c.get<ThirdPerson>().destination);
        JAGE_CHECK(c.get<ThirdPerson>().traversal == kind);
        if (kind == TraversalKind::None) continue;
        c.get<CharacterCommand>() = {};
        float peak = 0;
        for (int i = 0; i < 120 && c.get<ThirdPerson>().traversal != TraversalKind::None; ++i) {
            c.run(1);
            peak = std::max(peak, c.position().y);
        }
        JAGE_CHECK(peak > h && peak < h + 0.4f);
        JAGE_CHECK(goal.z > 1 && std::abs(c.position().z - goal.z) < 0.01f);
        c.run(4);
        JAGE_CHECK(c.get<physics::CharacterMotor>().grounded);
        JAGE_CHECK(std::abs(c.position().y - (kind == TraversalKind::Vault ? 0 : h)) < 0.05f);
    }
}

// The origin moves 1 km before the rise and in its middle: the capsule lands where it lands without the move, and a restore to
// before the move, whose components hold the old frame, ends there too.
JAGE_TEST(third_person, a_floating_origin_move_takes_a_running_crossing_along) {
    if (!available()) return;
    for (const int at : {2, 25}) {
        schema::Vec3 landed{};
        bool crossed = true;
        float phase = 0, moved = 1, restored = 1;
        for (const int run : {0, 1, 2}) {
            Course c;
            c.box({0, 0.655f, 2.25f}, {3, 1.31f, 3});
            const auto origin = c.world.create<scene::SceneOrigin>();
            c.world.get<scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
            scene::OriginWatch watch(c.world);
            (void)watch.moved();
            c.start();
            c.get<CharacterCommand>().y = 1;
            c.get<CharacterCommand>().jump.count = 1;
            c.run(static_cast<std::uint64_t>(at));
            c.get<CharacterCommand>() = {};
            phase = c.get<ThirdPerson>().phase;
            crossed = crossed && c.get<ThirdPerson>().traversal == TraversalKind::Mantle;
            std::vector<std::uint8_t> bytes;
            std::string error;
            JAGE_CHECK(ecs::capture(c.world, bytes, error));
            const auto kept = ecs::Snapshot::open(std::move(bytes), error);
            if (run > 0) {
                // the origin and every root in the new frame, as geo-origin writes them
                c.world.get<scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
                (void)watch.moved();
                ecs::Query roots(c.world, ecs::QueryDesc{{ecs::type_id<Transform>()}, {}, {}, {}, false});
                for (auto& chunk : roots.chunks())
                    for (Transform& t : chunk.get<Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
            }
            if (run == 2) {
                c.run(3);
                JAGE_CHECK(kept != nullptr && ecs::restore(c.world, *kept, error));
            }
            for (int i = 0; i < 160 && c.get<ThirdPerson>().traversal != TraversalKind::None; ++i) c.run(1);
            c.run(4);
            crossed = crossed && c.get<physics::CharacterMotor>().grounded && std::abs(c.position().y - 1.31f) < 0.2f;
            if (run == 0) landed = c.position();
            if (run == 1) moved = animation::length(animation::sub(c.position(), watch.map(landed)));
            if (run == 2) restored = animation::length(animation::sub(c.position(), landed));
        }
        std::printf("    after %d ticks, phase %.2f: %.3f mm from the crossing without the move, %.3f mm after a restore\n", at, static_cast<double>(phase), static_cast<double>(moved) * 1000, static_cast<double>(restored) * 1000);
        JAGE_CHECK(crossed && moved < 0.001f && restored < 0.001f);
    }
}

// Root motion stays exposed on a controller's animator, and a row already exposed is not written.
// Runs until `done` or `most` ticks; the ticks it took.
template <class Done> int until(Course& c, int most, Done&& done) {
    int i = 0;
    for (; i < most && !done(); ++i) c.run(1);
    return i;
}

ecs::Entity volume(Course& c, CharacterVolumeMode mode, schema::Vec3 at, schema::Vec3 size) {
    const auto e = c.world.create<Transform, CharacterVolume>();
    c.world.get<Transform>(e)->position = at;
    c.world.get<CharacterVolume>(e)->mode = mode;
    c.world.get<CharacterVolume>(e)->size = size;
    return e;
}

// A wall 5 m high whose face stands at z 0.75, a climb volume 1.2 m wide and 1 m deep in front of it.
ecs::Entity wall(Course& c) {
    c.box({0, 2.5f, 2.25f}, {3, 5, 3});
    return volume(c, CharacterVolumeMode::Climb, {0, 2.5f, 0.25f}, {1.2f, 5, 1});
}

JAGE_TEST(third_person, a_crouch_volume_shortens_the_capsule_and_standing_up_waits_for_the_ceiling) {
    if (!available()) return;
    Course c;
    c.box({0, 2, 2.75f}, {3, 1, 2.5f});  // over z 1.5 to 4, its underside at 1.5 m
    const auto v = volume(c, CharacterVolumeMode::Crouch, {0, 0.5f, 2.25f}, {2, 1, 2.5f});  // z 1 to 3.5: it ends under the ceiling
    c.world.get<CharacterVolume>(v)->speed = 1;
    c.start();
    c.get<CharacterCommand>().y = 1;
    (void)until(c, 200, [&] { return c.get<ThirdPerson>().crouched; });
    JAGE_CHECK(c.position().z >= 1 && c.position().z < 1.1f && c.get<ThirdPerson>().height == c.get<ThirdPerson>().crouch_height);
    c.run(30);
    JAGE_CHECK(std::abs(c.get<ThirdPerson>().velocity.z - 1) < 0.01f);
    (void)until(c, 400, [&] { return c.position().z > 3.6f; });
    JAGE_CHECK(c.get<ThirdPerson>().crouched && c.position().z < 3.7f);
    (void)until(c, 400, [&] { return !c.get<ThirdPerson>().crouched; });
    JAGE_CHECK(c.position().z > 4 && c.position().z < 4.4f && c.get<physics::CharacterMotor>().grounded);
}

JAGE_TEST(third_person, overlapping_climb_volumes_are_ruled_by_priority_and_then_the_nearer_face) {
    if (!available()) return;
    for (const bool first : {false, true}) {
        for (const int raised : {0, 1}) {
            Course c;
            c.box({0, 2.5f, 2.25f}, {3, 5, 3});
            const auto add = [&](bool near) {
                const auto e = volume(c, CharacterVolumeMode::Climb, {0, 2.5f, near ? 0.25f : 0.3f}, {1.2f, 5, 1});
                c.world.get<CharacterVolume>(e)->speed = near ? 1.0f : 2.0f;
                c.world.get<CharacterVolume>(e)->priority = near ? 0 : raised;
            };
            add(first);
            add(!first);
            c.start();
            c.get<CharacterCommand>().y = 1;
            (void)until(c, 100, [&] { return c.position().y > 1; });
            JAGE_CHECK(c.get<ThirdPerson>().traversal == TraversalKind::Region && std::abs(c.get<ThirdPerson>().velocity.y - (raised ? 2.0f : 1.0f)) < 0.01f);
        }
    }
}

JAGE_TEST(third_person, a_climb_mounts_the_floor_at_the_top_and_comes_back_down_over_its_edge) {
    if (!available()) return;
    Course c;
    (void)wall(c);
    c.start();
    auto& s = c.get<ThirdPerson>();
    auto& m = c.get<physics::CharacterMotor>();
    auto& in = c.get<CharacterCommand>();
    in.y = 1;
    const int walk = until(c, 100, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::Region; });
    c.run(30);
    JAGE_CHECK(std::abs(c.get<ThirdPerson>().velocity.y - 1.5f) < 0.01f && !c.get<physics::CharacterMotor>().grounded);
    JAGE_CHECK(std::abs(c.position().z - (0.75f - m.radius - m.skin)) < 0.01f);
    in.y = 0;
    const float rest = c.position().y;
    c.run(60);
    JAGE_CHECK(std::abs(c.position().y - rest) < 1e-4f && s.traversal == TraversalKind::Region);
    in.y = 1;
    const int climb = until(c, 400, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::Climb; });
    const float reached = c.position().y;
    (void)until(c, 200, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::None; });
    in.y = 0;
    c.run(10);
    std::printf("    holds after %d ticks, climbs %d ticks to %.3f m, stands at %.3f m\n", walk, climb, static_cast<double>(reached), static_cast<double>(c.position().y));
    JAGE_CHECK(reached > 5 - s.mantle_height && reached < 5 - s.mantle_height + 0.15f);
    JAGE_CHECK(m.grounded && std::abs(c.position().y - 5) < 0.05f && c.position().z > 0.75f + m.radius);
    in.y = -1;
    (void)until(c, 200, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::Region; });
    c.run(180);
    const float below = c.position().y;
    std::printf("    walked out over the edge, it hangs at %.3f m\n", static_cast<double>(below));
    c.run(30);
    JAGE_CHECK(s.traversal == TraversalKind::Region && std::abs(below - (5 - s.mantle_height)) < 0.06f && c.position().y == below);
    JAGE_CHECK(std::abs(m.yaw) < 1);
    in.y = 0;
    c.run(2);
    in.y = -1;
    const auto landings = m.landings;
    (void)until(c, 400, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::None; });
    JAGE_CHECK(m.grounded && m.landings == landings && c.position().y < 0.06f);
    c.run(30);
    JAGE_CHECK(c.position().z < 0 && m.grounded && s.traversal == TraversalKind::None);
}

// A character that crosses ledges by clips climbs a volume and mounts its top as one without them does.
JAGE_TEST(third_person, a_character_with_clips_climbs_a_volume_to_its_top) {
    if (!available()) return;
    Course c;
    (void)wall(c);
    c.start();
    c.world.add(c.body, ecs::type_id<animation::Traversal>());
    c.get<CharacterCommand>().y = 1;
    const int held = until(c, 100, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::Region; });
    const int up = until(c, 400, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::Climb; });
    c.get<CharacterCommand>().y = 0;
    const int done = until(c, 200, [&] { return c.get<ThirdPerson>().traversal == TraversalKind::None; });
    c.run(10);
    std::printf("    held after %d ticks, over the top after %d and %d more, at y %.3f\n", held, up, done, static_cast<double>(c.position().y));
    JAGE_CHECK(held < 100 && up < 400 && done < 200 && c.get<physics::CharacterMotor>().grounded && std::abs(c.position().y - 5) < 0.05f);
}

JAGE_TEST(third_person, a_climb_ends_at_its_exits_and_when_its_volume_goes) {
    if (!available()) return;
    enum class Way { Jump, Drop, Side, Destroyed, Disabled };
    for (const Way way : {Way::Jump, Way::Drop, Way::Side, Way::Destroyed, Way::Disabled}) {
        for (const bool open : {false, true}) {
            Course c;
            const auto region = wall(c);
            auto& rule = *c.world.get<CharacterVolume>(region);
            rule.exit_jump = rule.exit_drop = rule.exit_sides = open;
            c.start();
            auto& in = c.get<CharacterCommand>();
            in.y = 1;
            (void)until(c, 200, [&] { return c.position().y > 1.5f; });
            in = {};
            c.run(1);
            JAGE_CHECK(c.get<ThirdPerson>().traversal == TraversalKind::Region);
            if (way == Way::Jump) in.jump.count = 1;
            if (way == Way::Drop) c.get<ThirdPersonInput>().crouch = true;
            if (way == Way::Side) in.x = 1;
            if (way == Way::Destroyed) c.world.destroy(region);
            if (way == Way::Disabled) c.world.set_enabled(region, false);
            c.run(1);
            in.jump.count = 0;
            if (way == Way::Jump && open) JAGE_CHECK(c.get<physics::CharacterMotor>().velocity.z < -1.5f && c.get<physics::CharacterMotor>().velocity.y > 3);
            c.run(120);
            const bool leaves = open || way == Way::Destroyed || way == Way::Disabled;
            const bool held = c.get<ThirdPerson>().traversal == TraversalKind::Region && c.position().y > 1.4f && std::abs(c.position().x) < 0.601f;
            const bool down = c.get<ThirdPerson>().traversal == TraversalKind::None && c.get<physics::CharacterMotor>().grounded && c.position().y < 0.06f;
            JAGE_CHECK(leaves ? down : held);
        }
    }
}

JAGE_TEST(third_person, a_stick_still_pushed_at_the_wall_takes_hold_again_only_after_it_was_let_go) {
    if (!available()) return;
    enum class Way { Leap, Drop, Landing };
    for (const Way way : {Way::Leap, Way::Drop, Way::Landing}) {
        for (const bool turns : {false, true}) {
            Course c;
            (void)wall(c);
            c.start();
            const auto& s = c.get<ThirdPerson>();
            auto& in = c.get<CharacterCommand>();
            in.y = 1;
            (void)until(c, 200, [&] { return c.position().y > 1.5f; });
            JAGE_CHECK(s.traversal == TraversalKind::Region);
            if (way == Way::Leap) in.jump.count = 1;
            if (way == Way::Drop) c.get<ThirdPersonInput>().crouch = true;
            if (way == Way::Landing) in.yaw = 180, in.y = -1;  // the camera looks away from the wall, down is towards it
            (void)until(c, 200, [&] { return s.traversal == TraversalKind::None; });
            in.jump.count = 0;
            c.get<ThirdPersonInput>().crouch = false;
            bool stays = true;
            for (int i = 0; i < (turns ? 5 : 30); ++i) {
                c.run(1);
                stays = stays && s.traversal == TraversalKind::None;
            }
            JAGE_CHECK(stays);
            const float yaw = in.yaw, y = in.y;
            if (turns) in.yaw = yaw + 180;
            else in.y = 0;
            c.run(turns ? 1 : 90);
            in.yaw = yaw;
            in.y = y;
            const int ticks = until(c, 60, [&] { return s.traversal == TraversalKind::Region; });
            std::printf("    way %d, %s: takes hold after %d ticks at %.2f m\n", static_cast<int>(way), turns ? "turned away once" : "let go", ticks, static_cast<double>(c.position().y));
            JAGE_CHECK(s.traversal == TraversalKind::Region && (turns && way != Way::Landing ? c.position().y > 0.1f : c.position().y < 0.1f));
        }
    }
}

JAGE_TEST(third_person, a_character_looks_only_at_the_volumes_around_it) {
    auto rng = core::Rng::stream(3294, "volumes");
    const auto some = [&](double low, double high) { return static_cast<float>(rng.uniform(low, high)); };
    std::vector<VolumeBox> boxes(300);
    for (VolumeBox& b : boxes) {
        const auto turn = animation::qaxis_angle({0, 1, 0}, some(-3, 3));
        b.side = animation::qrotate(turn, {1, 0, 0});
        b.ahead = animation::qrotate(turn, {0, 0, 1});
        b.origin = {some(-250, 250), some(0, 10), some(-250, 250)};
        b.half = {some(0.3, 3), some(1, 5), some(0.3, 3)};
    }
    std::vector<schema::Vec3> places(500);
    for (std::size_t i = 0; i < places.size(); ++i) {
        const schema::Vec3 by = boxes[i % boxes.size()].origin;
        places[i] = i % 2 == 0 ? schema::Vec3{by.x + some(-2, 2), by.y + some(-2, 2), by.z + some(-2, 2)} : schema::Vec3{some(-250, 250), some(0, 10), some(-250, 250)};
    }
    const float reach = 0.4f;
    const auto within = [&](const VolumeBox& b, schema::Vec3 at) {
        const schema::Vec3 in = inside(b, at);
        return std::abs(in.x) <= b.half.x && std::abs(in.y) <= b.half.y + reach && std::abs(in.z) <= b.half.z;
    };
    VolumeSet set;
    const auto a = platform::thread_cpu_ns();
    set.assign(boxes);
    std::size_t looked = 0, found = 0, all = 0;
    for (const schema::Vec3 at : places)
        set.around(at, reach + 0.01f, [&](const VolumeBox& b) { ++looked, found += within(b, at); });
    const auto b = platform::thread_cpu_ns();
    for (const schema::Vec3 at : places)
        for (const VolumeBox& box : boxes) all += within(box, at);
    const auto end = platform::thread_cpu_ns();
    std::printf("    500 places among 300 volumes: %zu inside, %zu looked at in %.1f us with the sorting, each asked in %.1f us\n", found, looked, static_cast<double>(b - a) / 1000, static_cast<double>(end - b) / 1000);
    JAGE_CHECK(set.size() == 300 && all > 50 && found == all && looked < 4 * all);
    // of two at one place an order that no entity id decides
    VolumeBox large = boxes[0], quick = boxes[0];
    large.half.x += 1;
    quick.rule.speed = 2;
    for (const VolumeBox& other : {large, quick}) JAGE_CHECK(rules_before(boxes[0], other, places[0]) != rules_before(other, boxes[0], places[0]));
}

JAGE_TEST(third_person, a_volume_on_a_moving_body_carries_its_climber_to_the_top) {
    if (!available()) return;
    for (const bool drop : {false, true}) {
        Course c;
        const auto mast = c.box({0, 2.55f, 2.25f}, {3, 5, 3});
        c.world.add(mast, ecs::type_id<physics::RigidBody>());
        c.world.get<physics::RigidBody>(mast)->motion = physics::MotionType::Kinematic;
        c.world.add(mast, ecs::type_id<CharacterVolume>());
        *c.world.get<CharacterVolume>(mast) = {CharacterVolumeMode::Climb, {1.2f, 5, 1}, {0, 0, -2}};
        c.start();
        c.get<CharacterCommand>().y = 1;
        (void)until(c, 200, [&] { return c.position().y > 1.5f; });
        const auto sail = [&] { c.world.get<Transform>(mast)->position.x += 3.0f / 60; c.run(1); };
        for (int i = 0; i < 300; ++i) {
            sail();
            if (drop && i == 20) c.get<ThirdPersonInput>().crouch = true;
            if (drop && i == 25) break;
            if (c.position().y > 5) c.get<CharacterCommand>().y = 0;
        }
        if (!drop) c.run(3);
        const float lag = c.position().x - c.world.get<Transform>(mast)->position.x;
        std::printf("    %s: %.4f m beside the body's own way\n", drop ? "let go" : "on top", static_cast<double>(lag));
        const auto& m = c.get<physics::CharacterMotor>();
        JAGE_CHECK(std::abs(lag) < (drop ? 0.08f : 0.03f));  // a step runs on the body's pose of the step before
        JAGE_CHECK(drop ? c.get<ThirdPerson>().air == AirPhase::Fall && std::abs(m.carried_velocity.x - 3) < 0.05f : m.grounded && std::abs(c.position().y - 5.05f) < 0.05f);
    }
}

JAGE_TEST(third_person, the_root_pass_writes_only_an_animator_that_differs) {
    if (!available()) return;
    ecs::World w;
    const auto body = w.create<Transform, ThirdPerson, animation::Animator>();
    const auto other = w.create<Transform, ThirdPerson, animation::Animator>();
    w.get<animation::Animator>(body)->apply_root_motion = true;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ThirdPerson>()}, {}, {}, {}, false});
    w.advance_tick();
    expose_root_motion(q);
    const auto exposed = w.change_version(body, ecs::type_id<animation::Animator>());
    JAGE_CHECK(w.get_read<animation::Animator>(body)->root_motion_mode == animation::RootMotionMode::Expose);
    JAGE_CHECK(w.get_read<animation::Animator>(other)->root_motion_mode == animation::RootMotionMode::Apply);
    w.advance_tick();
    expose_root_motion(q);
    JAGE_CHECK(w.change_version(body, ecs::type_id<animation::Animator>()) == exposed);
}

// Under a 2.4 m ceiling the top is measured below the slab; a wall up to it and a window the capsule cannot pass refuse.
JAGE_TEST(third_person, a_crossing_under_a_ceiling_measures_the_top_below_it) {
    if (!available()) return;
    for (int row = 0; row < 3; ++row) {
        Course c;
        if (row < 2) c.box({0, 2.5f, 0.5f}, {6, 0.2f, 6});
        if (row == 0) c.box({0, 0.36f, 1.025f}, {3, 0.72f, 0.55f});
        if (row == 1) c.box({0, 1.2f, 2.25f}, {3, 2.4f, 3});
        if (row == 2) {
            c.box({0, 0.5f, 0.85f}, {3, 1, 0.2f});
            c.box({0, 2.5f, 0.85f}, {3, 1, 0.2f});
        }
        c.start();
        c.get<CharacterCommand>().y = 1;
        c.get<CharacterCommand>().jump.count = 1;
        c.run(1);
        c.get<CharacterCommand>() = {};
        JAGE_CHECK(c.get<ThirdPerson>().traversal == (row == 0 ? TraversalKind::Vault : TraversalKind::None));
        if (row != 0) continue;
        const auto goal = scene::to_local(c.world, c.get<ThirdPerson>().destination);
        bool tucked = false;
        for (int i = 0; i < 120 && c.get<ThirdPerson>().traversal != TraversalKind::None; ++i) {
            c.run(1);
            tucked |= c.get<ThirdPerson>().height == c.get<ThirdPerson>().crouch_height;
        }
        c.run(4);
        JAGE_CHECK(tucked && std::abs(c.position().z - goal.z) < 0.01f && c.position().y < 0.06f);
        JAGE_CHECK(c.get<physics::CharacterMotor>().grounded && !c.get<ThirdPerson>().crouched);
    }
}

JAGE_TEST(third_person, a_crossing_runs_up_to_the_face_before_it_rises) {
    if (!available()) return;
    Course c;
    c.box({0, 0.36f, 2.6f}, {3, 0.72f, 3});
    c.start();
    const float floor = c.position().y;
    c.get<CharacterCommand>().y = 1;
    c.get<CharacterCommand>().jump.count = 1;
    c.run(1);
    c.get<CharacterCommand>() = {};
    JAGE_CHECK(c.get<ThirdPerson>().traversal == TraversalKind::Ledge);
    float rise = -1;
    for (int i = 0; i < 120 && c.get<ThirdPerson>().traversal != TraversalKind::None; ++i) {
        c.run(1);
        if (rise < 0 && c.position().y > floor + 0.005f) rise = c.position().z;
    }
    const auto& motor = c.get<physics::CharacterMotor>();
    const float contact = 1.1f - motor.radius - motor.skin;
    std::printf("    rise starts %.4f m from the face, contact %.4f m\n", static_cast<double>(1.1f - rise), static_cast<double>(1.1f - contact));
    JAGE_CHECK(std::abs(rise - contact) < 0.002f);
}

// The root's capsule collider and the published height follow the stance; an unchanged stance writes nothing.
JAGE_TEST(third_person, crouch_publishes_its_height_and_keeps_the_root_collider_in_step) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<physics::Collider>());
    c.start();
    const auto& motor = c.get<physics::CharacterMotor>();
    const auto fits = [&](float height) {
        const auto& col = c.get<physics::Collider>();
        return c.get<ThirdPerson>().height == height && col.shape == physics::ShapeKind::Capsule && col.size.y == height &&
               col.size.x == 2 * motor.radius && col.center.y == height * 0.5f;
    };
    JAGE_CHECK(fits(motor.height) && stance_scale(c.world, c.body) == 1);
    c.get<ThirdPersonInput>().crouch = true;
    c.run(1);
    const float crouch = c.get<ThirdPerson>().crouch_height;
    JAGE_CHECK(fits(crouch) && std::abs(stance_scale(c.world, c.body) - crouch / motor.height) < 1e-6f);
    const auto stamp = c.world.change_version(c.body, ecs::type_id<physics::Collider>());
    c.run(3);
    JAGE_CHECK(c.world.change_version(c.body, ecs::type_id<physics::Collider>()) == stamp);
    c.get<ThirdPersonInput>().crouch = false;
    c.run(1);
    JAGE_CHECK(fits(motor.height));
}

// Start, stop and landing inputs come from the motor, so its travel matches what distance matching predicts.
JAGE_TEST(third_person, distance_matching_reads_starts_stops_and_landings_from_the_motor) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<animation::DistanceMatch>());
    c.world.add(c.body, ecs::type_id<animation::CapsuleMotion>());
    c.start();
    const auto& motor = c.get<physics::CharacterMotor>();
    const auto& match = c.get<animation::DistanceMatch>();
    const auto velocity = [&] { return c.get<animation::CapsuleMotion>().velocity; };
    const auto flat = [](schema::Vec3 a, schema::Vec3 b) { return std::hypot(a.x - b.x, a.z - b.z); };
    JAGE_CHECK(match.start_distance == 0 && match.braking == motor.acceleration && match.gravity == motor.gravity);
    const auto from = c.position();
    c.get<CharacterCommand>().y = 1;
    c.run(30);
    const float started = flat(c.position(), from), counted = match.start_distance;
    animation::DistancePrediction stop;
    JAGE_CHECK(animation::predict_distance("stop", match, c.position(), velocity(), stop));
    const auto braking = c.position();
    c.get<CharacterCommand>().y = 0;
    c.run(40);
    const float braked = flat(c.position(), braking), rested = match.start_distance;
    c.get<CharacterCommand>().jump.count = 1;
    c.run(1);
    c.get<CharacterCommand>().jump.count = 0;
    while (c.get<ThirdPerson>().air != AirPhase::Fall) c.run(1);
    animation::DistancePrediction land;
    JAGE_CHECK(animation::predict_distance("landing", match, c.position(), velocity(), land));
    int ticks = 0;
    while (c.get<ThirdPerson>().air != AirPhase::Land && ticks < 120) {
        c.run(1);
        ++ticks;
    }
    const float predicted_ticks = land.seconds * 60;
    std::printf("    start %.4f of %.4f m, stop %.4f of %.4f m, landing in %d ticks of %.2f predicted at %.4f m, landed %.4f m\n",
                static_cast<double>(counted), static_cast<double>(started), static_cast<double>(-stop.metres),
                static_cast<double>(braked), ticks, static_cast<double>(predicted_ticks), static_cast<double>(land.point.y),
                static_cast<double>(c.position().y));
    JAGE_CHECK(started > 1 && std::abs(counted - started) < 0.001f && rested == 0 && std::abs(braked + stop.metres) < 0.05f);
    JAGE_CHECK(std::abs(land.point.y - static_cast<double>(c.position().y)) < 0.01 && std::abs(static_cast<float>(ticks) - predicted_ticks) <= 3);
}

// A run reversed on ground that changes its slope every few steps: the predicted turning point stands still while the motor brakes.
JAGE_TEST(third_person, a_turn_on_uneven_ground_is_predicted_at_one_place) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<animation::DistanceMatch>());
    c.world.add(c.body, ecs::type_id<animation::CapsuleMotion>());
    constexpr float kLength = 0.5f;
    float height = 0.3f;
    core::Rng rng = core::Rng::stream(7, "slabs");
    for (int i = 0; i < 60; ++i) {
        const float slope = 0.16f * (rng.uniform_f32() - 0.5f), z = 1 + kLength * (static_cast<float>(i) + 0.5f), rise = kLength * slope;
        const auto slab = c.box({0, height + rise * 0.5f - 0.1f, z}, {4, 0.2f, kLength * std::sqrt(1 + slope * slope)});
        c.world.get<Transform>(slab)->rotation = animation::qaxis_angle({1, 0, 0}, -std::atan(slope));
        height += rise;
    }
    c.get<Transform>().position = {0, 0.4f, 1.5f};
    c.start();
    auto& motor = c.get<physics::CharacterMotor>();
    motor.run_speed = 5;
    motor.acceleration = 10;
    const auto& match = c.get<animation::DistanceMatch>();
    c.get<CharacterCommand>().y = 1;
    c.run(150);
    c.get<CharacterCommand>().y = -1;
    c.run(1);
    double first = 0, low = 1e9, high = -1e9;
    int ticks = 0;
    for (; ticks < 26; ++ticks) {
        c.run(1);
        animation::DistancePrediction turn;
        const auto velocity = c.get<animation::CapsuleMotion>().velocity;
        if (velocity.z < 0.5f || !animation::predict_distance("pivot", match, c.position(), velocity, turn)) break;
        if (ticks == 0) first = turn.point.z;
        low = std::min(low, turn.point.z);
        high = std::max(high, turn.point.z);
    }
    std::printf("    %d ticks of braking, the turning point at %.4f m moves within %.4f m\n", ticks, first, high - low);
    JAGE_CHECK(ticks > 15 && high - low < 0.1);
}

// Distance matching switched on in full run reads no brake from the speed it did not know before.
constexpr std::uint64_t kBlast = 0x7d60, kDazed = 0x7d61, kLanding = 0x7d62;
void reaction(std::uint64_t id, const std::string& text) {
    core::json::Value v;
    core::json::ParseError error;
    animation::MoveModifier m;
    std::vector<std::string> issues;
    const bool read = core::json::parse("{\"format\":\"jage-move-modifier\"," + text + "}", v, error) && animation::modifier_from_json(v, m, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(read && issues.empty());
    animation::register_modifier(id, m);
}
// At strength 0.5 the stagger, which begins at 0.35, has 0.23 of its own: 0.82 m in 38 ticks, control is back after 54 and a dodge may break it off from the 15th.
void reactions() {
    reaction(kDazed, R"("name":"dazed","in":0.1,"out":0.2,"hold":1.2,"parts":[{"kind":"pace","run":[1,0.5]}])");
    reaction(kBlast, R"("name":"blast","group":"reaction","rank":50,"in":0,"hold":"parts","out":0.2,"again":"stronger","parts":[
        {"kind":"flinch","seconds":0.35,"trunk":[0,24],"head":[0,14]},
        {"kind":"stagger","from":0.35,"way":[0.4,2.2],"seconds":[0.5,1.1],"back":[0.2,0.5],"dodge_from":0.4,"lean":[5,18]},
        {"kind":"takes","from":0.35,"tags":["stagger"]}])");
    reaction(kLanding, R"("name":"landing","group":"reaction","rank":40,"in":0,"hold":"parts","out":0.2,"again":"stronger","parts":[
        {"kind":"flinch","seconds":0.4,"trunk":[4,14],"sink":[0.05,0.3]},
        {"kind":"after","from":0.5,"modifier":"0000000000007d61","strength":[0,1]},
        {"kind":"fall","from":0.9,"after":0.1,"down":1}])");
}
animation::Clip standing(const animation::Skeleton& rig) {
    return matching_rig::take(&rig, "idle", 1, true, [](float) { return std::array<float, 2>{0, 0}; }, [](float) { return 0.0f; });
}
bool has(Course& c, std::uint64_t id) {
    for (const auto& a : c.get<animation::MoveModifiers>().active) if (a.modifier.id == id) return true;
    return false;
}

JAGE_TEST(third_person, a_blast_from_any_side_moves_its_figure_as_far_as_its_asset_says) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint32_t kGround = 1, kStaggers = 2;
    const auto rig = matching_rig::biped();
    const auto side = [](int k) { const float a = static_cast<float>(k) * 0.785398163f; return std::array<float, 2>{std::sin(a), std::cos(a)}; };
    std::vector<an::Clip> clips{standing(rig)};
    an::PoseDbDocument doc;
    doc.tags = {"ground", "stagger"};
    doc.clips.push_back({"0000000000000001", kGround, true});
    for (int k = 0; k < 8; ++k) {
        clips.push_back(matching_rig::take(&rig, "stagger", 1.4f, false, [way = side(k)](float t) { const float v = 3.25f * std::max(0.0f, 1 - t / 0.8f); return std::array<float, 2>{way[0] * v, way[1] * v}; },
                                           [](float) { return 0.0f; }, 0.3f));
        doc.clips.push_back({"0000000000000001", kStaggers, false});
    }
    register_paces(rig, clips, doc);
    reactions();
    for (const float strength : {0.2f, 0.5f, 0.9f}) {
        const float way = strength < 0.35f ? 0 : 0.4f + 1.8f * (strength - 0.35f) / 0.65f;
        float least = 1e9f, most = 0, aside = 0;
        int longest = 0, others = 0, found = 0;
        for (int k = 0; k < 8; ++k) {
            Course c;
            pace(c);
            c.get<ThirdPerson>().movement_tags = kGround;
            c.run(20);
            const auto from = c.position();
            const auto to = side(k);
            JAGE_CHECK(an::react_from(c.world, c.body, kBlast, {from.x - 2 * to[0], from.y + 1, from.z - 2 * to[1]}, {.strength = strength}));
            int lasts = 0;
            std::uint32_t seen = 0;
            for (int i = 1; i <= 150; ++i) {
                c.run(1);
                if (has(c, kBlast)) lasts = i;
                if (way == 0 || an::length(an::pace_of(c.world, c.body).way) > 0.1f) seen |= 1u << c.get<an::MotionMatchState>().clip_index;  // the ends of all takes stand alike
            }
            const auto gone = an::sub(c.position(), from);
            const float along = gone.x * to[0] + gone.z * to[1];
            least = std::min(least, along), most = std::max(most, along), aside = std::max(aside, std::abs(gone.x * to[1] - gone.z * to[0]));
            longest = std::max(longest, lasts);
            found += seen == (way > 0 ? 1u | 2u << k : 1u);
            others += (seen & ~(1u | 2u << k)) != 0;
        }
        std::printf("    strength %.1f: %.3f to %.3f m of %.3f, %.4f m aside, gone after %d ticks, the take of its own side %d times of 8, another one %d times\n", static_cast<double>(strength), static_cast<double>(least),
                    static_cast<double>(most), static_cast<double>(way), static_cast<double>(aside), longest, found, others);
        JAGE_CHECK(least > 0.99f * way - 0.001f && most < 1.01f * way + 0.001f && aside < 0.01f && found == 8 && others == 0);
        JAGE_CHECK(longest > (way > 0 ? 48 : 20) && longest < 130);
    }
}

JAGE_TEST(third_person, a_wall_stops_a_stagger_and_past_an_edge_it_falls) {
    if (!available()) return;
    animation::reset_system();
    animation::link_animation_components();
    reactions();
    {
        Course c;
        c.box({0, 1, 1.5f}, {4, 2, 1});
        c.start();
        JAGE_CHECK(animation::react(c.world, c.body, kBlast, {0, 0, 1}, {.strength = 0.9f}));
        c.run(120);
        const float gap = 1 - c.position().z - c.get<physics::CharacterMotor>().radius;
        std::printf("    it stands %.3f m before the wall and %.4f m beside its way\n", static_cast<double>(gap), static_cast<double>(std::abs(c.position().x)));
        JAGE_CHECK(gap > 0 && gap < 0.06f && std::abs(c.position().x) < 0.01f && c.get<physics::CharacterMotor>().grounded);
    }
    Course c;
    c.box({0, 1.5f, 0}, {2, 3, 2});
    c.get<Transform>().position.y = 3.03f;
    c.start();
    JAGE_CHECK(animation::react(c.world, c.body, kBlast, {1, 0, 0}, {.strength = 0.9f}));
    bool fell = false;
    for (int i = 0; i < 150; ++i) c.run(1), fell |= !c.get<physics::CharacterMotor>().grounded;
    std::printf("    past the edge it lands %.2f m aside at a height of %.2f m\n", static_cast<double>(c.position().x), static_cast<double>(c.position().y));
    JAGE_CHECK(fell && c.position().y < 0.1f && c.position().x > 1.2f && c.get<physics::CharacterMotor>().grounded && !has(c, kBlast));
}

JAGE_TEST(third_person, control_comes_back_and_a_dodge_breaks_off_at_the_ticks_the_asset_names) {
    if (!available()) return;
    animation::reset_system();
    animation::link_animation_components();
    reactions();
    const auto pace = [](Course& c) { return animation::pace_of(c.world, c.body); };
    const auto blown = [](Course& c) {
        c.start();
        JAGE_CHECK(animation::react(c.world, c.body, kBlast, {1, 0, 0}, {.strength = 0.5f}));
        c.get<CharacterCommand>().y = 1;
        c.get<CharacterCommand>().jump.count = 1;
    };
    Course c;
    blown(c);
    int none = 0, whole = 0;
    bool jumped = false, rises = true;
    float ahead = 0, before = 0;
    for (int i = 1; i <= 90; ++i) {
        c.run(1);
        const float share = pace(c).control;
        if (share == 0) none = i, ahead = c.position().z;
        if (whole == 0 && share == 1) whole = i;
        jumped |= whole == 0 && !c.get<physics::CharacterMotor>().grounded;
        rises = rises && share >= before;
        before = share;
    }
    std::printf("    no control for %d ticks, all of it from tick %d; it went %.4f m its player's way in the first, %.2f m in 90 ticks\n", none, whole, static_cast<double>(ahead), static_cast<double>(c.position().z));
    JAGE_CHECK(none == 38 && whole == 54 && rises && !jumped && std::abs(ahead) < 0.001f && c.position().z > 0.5f);
    for (const int at : {14, 15}) {
        Course d;
        blown(d);
        d.run(static_cast<std::uint64_t>(at));
        const bool off = animation::break_off(d.world, d.body);
        d.run(1);
        JAGE_CHECK(off == (at == 15) && (pace(d).control == 1) == off && (animation::length(pace(d).push) == 0) == off);
    }
}

// Without a take the feet step after the body: each stands where it was put down until the next step.
JAGE_TEST(third_person, a_stagger_without_takes_steps_on_planted_feet) {
    namespace an = animation;
    if (!available()) return;
    const auto rig = matching_rig::biped();
    an::PoseDbDocument doc;
    doc.tags = {"ground", "stagger"};
    doc.clips = {{"0000000000000001", 1, true}};
    register_paces(rig, {standing(rig)}, doc);
    an::Avatar avatar = an::auto_map(rig, *an::builtin_profile("humanoid"));
    avatar.name = "biped";
    an::register_avatar(kPaced, avatar);
    reactions();
    an::Clip stand = standing(rig);
    an::register_clip(0x7d63, stand);
    stand.markers = {{0, "plant.L"}, {0, "plant.R"}};
    an::register_clip(0x7d64, stand);
    for (const char* clip : {"7d63", "7d64"}) {
        core::json::Value v;
        core::json::ParseError error;
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(core::json::parse(std::string(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"stand","clip":"000000000000)") + clip + R"("}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand","motion":0}]}}]})", v, error) && an::graph_from_json(v, g, issues));
        an::register_graph(clip[3] == '3' ? 0x7d65 : 0x7d66, g);
    }
    struct Figure { const char* name; std::uint64_t graph; an::FootContactSource source; };  // what says when its feet stand
    constexpr Figure figures[] = {{"no FootLock", 0, {}}, {"a clip without markers", 0x7d65, an::FootContactSource::Markers}, {"no contact curve", 0x7d65, an::FootContactSource::Curves}, {"a clip with markers", 0x7d66, an::FootContactSource::Markers}};
    for (const Figure& figure : figures) for (const float strength : {0.4f, 0.9f}) for (int k = 0; k < 10; k += 2) {
        const bool sails = k == 8;  // on a deck that goes a metre a second, and turns 14 degrees a second while the figure is moved
        Course c;
        if (sails) c.world.add(c.floor, ecs::type_id<physics::RigidBody>()), c.world.get<physics::RigidBody>(c.floor)->motion = physics::MotionType::Kinematic;
        const bool placed = sails && figure.graph == 0 && strength < 0.5f;
        if (placed) {
            c.box({0, -0.8f, 0}, {100, 1, 100});
            c.world.add(c.body, ecs::type_id<an::FootPlacement>());
            c.get<an::FootPlacement>().foot_height = 0;
        }
        const bool marked = figure.graph == 0x7d66;
        if (figure.graph == 0) {
            pace(c);
            c.get<ThirdPerson>().movement_tags = 1;
        } else {
            for (const auto t : {ecs::type_id<an::Animator>(), ecs::type_id<an::CapsuleMotion>(), ecs::type_id<an::FootLock>()}) c.world.add(c.body, t);
            c.get<an::Animator>().avatar.id = kPaced, c.get<an::Animator>().graph.id = figure.graph;
            c.get<an::FootLock>().source = figure.source;
            c.start();
        }
        std::array<an::Vec3, 2> foot{}, print{}, start{};
        std::array<float, 2> was{};
        std::array<int, 2> steps{};
        float slid = 0, home = 0, lift = 0;  // while it is moved, and as its feet are given back
        bool shown = false;
        float turned = 0;
        const auto deck = [&] { const auto& at = *c.world.get_read<Transform>(c.floor); return an::Bone{at.position, at.rotation, {1, 1, 1}}; };
        const auto on_deck = [&](an::Vec3 at) { return an::compose(an::inverse(deck()), an::Bone{at, {}, {1, 1, 1}}).t; };
        const auto show = [&] {
            if (sails) {
                auto& at = *c.world.get<Transform>(c.floor);
                if (an::length(an::pace_of(c.world, c.body).way) > 0) turned += 0.004f;
                at.position.x += 1.0f / 60;
                at.rotation = {0, std::sin(turned / 2), 0, std::cos(turned / 2)};
            }
            c.run(1);
            an::present_world(c.world, 1, 1.0f / 60);
            an::Pose model;
            rig.to_model(an::last_pose(c.world, c.body), model);
            const an::Bone body{c.position(), c.get<Transform>().rotation, {1, 1, 1}};
            for (std::size_t s = 0; s < 2; ++s) {
                foot[s] = on_deck(an::compose(body, model[static_cast<std::size_t>(rig.find(s == 0 ? "LeftFoot" : "RightFoot"))]).t);
                const float up = foot[s].y - (shown ? start[s].y : foot[s].y);
                const bool stands = up < 0.001f && was[s] < 0.001f;
                if (shown && stands) (an::length(an::pace_of(c.world, c.body).way) > 0 ? slid : home) = std::max(an::length(an::pace_of(c.world, c.body).way) > 0 ? slid : home, an::length(an::sub({foot[s].x, 0, foot[s].z}, print[s])));
                if (shown && up >= 0.001f && was[s] < 0.001f) ++steps[s];
                if (up < 0.001f && !stands) print[s] = {foot[s].x, 0, foot[s].z};
                if (!shown) print[s] = {foot[s].x, 0, foot[s].z};
                was[s] = up;
                lift = std::max(lift, up);
            }
        };
        const auto from_body = [&](std::size_t s) { return an::sub(an::compose(deck(), an::Bone{foot[s], {}, {1, 1, 1}}).t, c.position()); };  // a floor that turns does not turn who stands on it
        for (int i = 0; i < 30; ++i) show();
        start = foot, shown = true;
        if (placed) for (const auto& at : start) JAGE_CHECK(std::abs(at.y - 0.5f - c.get<physics::CharacterMotor>().skin) < 0.005f);
        const std::array<an::Vec3, 2> before{from_body(0), from_body(1)};
        for (std::size_t s = 0; s < 2; ++s) print[s] = {foot[s].x, 0, foot[s].z}, was[s] = 0;
        const auto from = on_deck(c.position());
        const float a = static_cast<float>(k) * 0.785398163f;
        JAGE_CHECK(an::react(c.world, c.body, kBlast, {std::sin(a), 0, std::cos(a)}, {.strength = strength}));
        for (int i = 0; i < 150; ++i) show();
        const auto way = an::sub(on_deck(c.position()), from);
        const float under = std::max(an::length(an::sub(from_body(0), before[0])), an::length(an::sub(from_body(1), before[1])));
        std::printf("    %s: %s%.2f m to %3d degrees: %d and %d steps, %.3f m high, a planted foot slides %.2f mm, %.2f as it is given back; at the end the feet are %.1f mm from under it\n", figure.name, sails ? "under way, " : "", static_cast<double>(an::length(way)), k % 8 * 45, steps[0], steps[1],
                    static_cast<double>(lift), static_cast<double>(slid * 1000), static_cast<double>(home * 1000), static_cast<double>(under * 1000));
        JAGE_CHECK(slid < 0.002f && home < 0.012f && under < (marked ? 0.11f : 0.02f) && std::min(steps[0], steps[1]) >= 1 && (strength < 0.5f || steps[0] + steps[1] >= 4));
    }
}

// A figure caught by a blast keeps its left foot left of its right one, on the level, across a slope and with a wounded leg, whatever its build.
JAGE_TEST(third_person, a_staggering_figures_feet_do_not_cross) {
    namespace an = animation;
    if (!available()) return;
    constexpr std::uint64_t kWound = 0x7d67;
    struct Build { const char* name; float half, toes; };  // metres from the middle to a foot, and from the ankle to the ball
    for (const Build& b : {Build{"slim", 0.06f, 0}, Build{"usual", 0.1f, 0.13f}, Build{"broad", 0.18f, 0.16f}}) {
        auto rig = matching_rig::biped();
        rig.rest[4].t.x = b.half, rig.rest[7].t.x = -b.half;
        if (b.toes > 0) for (const int foot : {6, 9}) {
            rig.names.push_back(foot == 6 ? "LeftToes" : "RightToes");
            rig.parents.push_back(foot);
            rig.rest.push_back(an::Bone{{0, 0, b.toes}, {}, {1, 1, 1}});
        }
        an::PoseDbDocument doc;
        doc.tags = {"ground"};
        doc.clips = {{"0000000000000001", 1, true}};
        register_paces(rig, {standing(rig)}, doc);
        an::Avatar avatar = an::auto_map(rig, *an::builtin_profile("humanoid"));
        avatar.name = "biped";
        an::register_avatar(kPaced, avatar);
        reactions();
        reaction(kWound, R"("name":"wound","in":0,"out":0.3,"parts":[{"kind":"gait","leg":"left","ground_time":[1,0.6],"step":[1,0.5],"stiff":[0,0.6],"sink":[0,0.04],"hips_drop":[0,6],"trunk_over":[0,8]}])");
        an::register_clip(0x7d63, standing(rig));
        core::json::Value v;
        core::json::ParseError error;
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(core::json::parse(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"stand","clip":"0000000000007d63"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand","motion":"stand"}]}}]})", v, error) &&
                   an::graph_from_json(v, g, issues));
        an::register_graph(0x7d65, g);
        for (const bool slope : {false, true}) for (const bool wounded : {false, true}) for (const float strength : {0.6f, 1.0f}) {
            float nearest = 1e9f, under = 0;
            int least = 99;
            for (int k = 0; k < 8; ++k) {
                Course c;
                if (slope) c.world.get<Transform>(c.floor)->rotation = an::qaxis_angle({0, 0, 1}, 0.17f), c.get<Transform>().position.y = 0.05f;
                for (const auto t : {ecs::type_id<an::Animator>(), ecs::type_id<an::CapsuleMotion>(), ecs::type_id<an::FootLock>(), ecs::type_id<an::FootPlacement>()}) c.world.add(c.body, t);
                c.get<an::Animator>().avatar.id = kPaced, c.get<an::Animator>().graph.id = 0x7d65;
                c.get<an::FootLock>().source = an::FootContactSource::Markers;
                c.get<an::FootPlacement>().foot_height = 0;
                c.start();
                if (wounded) JAGE_CHECK(an::put_modifier(c.world, c.body, kWound, {.strength = 1}));
                std::array<an::Vec3, 2> foot{}, before{};
                std::array<bool, 2> up{};
                int steps = 0;
                const auto show = [&] {
                    c.run(1);
                    an::present_world(c.world, 1, 1.0f / 60);
                    an::Pose model;
                    rig.to_model(an::last_pose(c.world, c.body), model);
                    const auto last = foot;
                    for (std::size_t s = 0; s < 2; ++s) {
                        foot[s] = an::compose(an::Bone{c.position(), c.get<Transform>().rotation, {1, 1, 1}}, model[s == 0 ? 6 : 9]).t;
                        const bool moves = an::length(an::sub(foot[s], last[s])) > 0.002f;
                        steps += moves && !up[s];
                        up[s] = moves;
                    }
                };
                for (int i = 0; i < 40; ++i) show();
                before = {an::sub(foot[0], c.position()), an::sub(foot[1], c.position())};
                const float width = foot[0].x - foot[1].x, a = static_cast<float>(k) * 0.785398163f;
                steps = 0;
                JAGE_CHECK(an::react(c.world, c.body, kBlast, {std::sin(a), 0, std::cos(a)}, {.strength = strength}));
                for (int i = 0; i < 180; ++i) {
                    show();
                    nearest = std::min(nearest, (foot[0].x - foot[1].x) / width);
                }
                least = std::min(least, steps);
                for (std::size_t s = 0; s < 2; ++s) under = std::max(under, an::length(an::sub(an::sub(foot[s], c.position()), before[s])));
            }
            std::printf("    %s%s%s, strength %.1f: the feet come as near as %.2f of the stance's width, %d steps at least, at the end %.0f mm from under it\n", b.name, slope ? ", across a slope of 10 degrees" : "", wounded ? ", the left leg wounded" : "",
                        static_cast<double>(strength), static_cast<double>(nearest), least, static_cast<double>(under * 1000));
            JAGE_CHECK(nearest > 0.45f && least >= 2 && under < 0.02f);
        }
    }
}

JAGE_TEST(third_person, a_landing_reacts_as_hard_as_the_fall_was_high) {
    namespace an = animation;
    if (!available()) return;
    an::reset_system();
    an::link_animation_components();
    reactions();
    const auto falls = [](Course& c, float height) {
        c.start();
        auto& s = c.get<ThirdPerson>();
        s.land_reaction.id = kLanding, s.land_from = 4, s.land_to = 11;
        c.get<Transform>().position.y += height;
        c.run(3);
        int i = 0;
        while (!c.get<physics::CharacterMotor>().grounded && i < 200) c.run(1), ++i;
    };
    struct Case { float height; bool slower, thrown; };
    for (const Case& k : {Case{2, false, false}, Case{4, true, false}, Case{6, true, true}}) {
        Course c;
        c.world.add(c.body, ecs::type_id<an::PhysicalAnimation>());
        falls(c, k.height);
        const float strength = c.get<an::MoveModifiers>().active.empty() ? 0.0f : c.get<an::MoveModifiers>().active[0].strength;
        c.get<CharacterCommand>().y = 1;
        int lasts = 0, thrown = 0, raised = 0;
        float slowest = 100;
        for (int i = 1; i <= 240; ++i) {
            c.run(1);
            auto& body = c.get<an::PhysicalAnimation>();
            if (thrown == 0 && body.limp) thrown = i;
            if (raised == 0 && thrown != 0 && (body.get_up || !body.limp)) raised = i, body.limp = body.get_up = false;
            if (!c.get<an::MoveModifiers>().active.empty()) lasts = i;
            if (has(c, kDazed) && !has(c, kLanding)) slowest = std::min(slowest, an::length(c.get<ThirdPerson>().velocity));
        }
        const float speed = an::length(c.get<ThirdPerson>().velocity);
        std::printf("    %.0f m: lands at %.2f m/s, strength %.2f, thrown down at tick %d and raised at %d, all over after %d; %.2f m/s at the slowest, %.2f at the end\n", static_cast<double>(k.height),
                    static_cast<double>(c.get<physics::CharacterMotor>().land_speed), static_cast<double>(strength), thrown, raised, lasts, static_cast<double>(slowest), static_cast<double>(speed));
        JAGE_CHECK(strength > 0 && lasts < 230 && speed > 3.9f && (slowest < 3.2f) == k.slower && (thrown != 0) == k.thrown && (!k.thrown || (thrown >= 5 && thrown <= 8 && raised - thrown >= 59 && raised - thrown <= 61)));
    }
    // over an edge in a stagger and then the ground: the stronger of the two works
    for (const bool hard : {false, true}) {
        Course c;
        c.box({0, 0.6f, 0}, {2, 1.2f, 2});
        c.get<Transform>().position = {0.8f, 1.23f, 0};
        c.start();
        auto& s = c.get<ThirdPerson>();
        s.land_reaction.id = kLanding, s.land_from = 0, s.land_to = hard ? 6.0f : 100.0f;
        JAGE_CHECK(an::react(c.world, c.body, kBlast, {1, 0, 0}, {.strength = 0.6f}));
        int i = 0;
        while (c.get<physics::CharacterMotor>().grounded && i < 60) c.run(1), ++i;
        while (!c.get<physics::CharacterMotor>().grounded && i < 60) c.run(1), ++i;
        c.run(13);  // the weaker one goes out over its own time
        const auto now = an::pace_of(c.world, c.body);
        std::printf("    lands at tick %d of the stagger, the landing %s: pushed at %.2f m/s, control %.2f\n", i, hard ? "harder" : "lighter", static_cast<double>(an::length(now.push)), static_cast<double>(now.control));
        JAGE_CHECK(has(c, kLanding) && has(c, kBlast) && i < 50 && (an::length(now.push) > 0) == !hard && (now.control == 1) == hard);
        c.run(240);
        JAGE_CHECK(c.get<an::MoveModifiers>().active.empty());
    }
}

JAGE_TEST(third_person, distance_matching_added_in_a_run_starts_without_a_brake) {
    if (!available()) return;
    Course c;
    c.world.add(c.body, ecs::type_id<animation::CapsuleMotion>());
    c.start();
    c.get<CharacterCommand>().y = 1;
    c.run(60);
    c.world.add(c.body, ecs::type_id<animation::DistanceMatch>());
    float most = 0;
    for (int i = 0; i < 5; ++i) {
        c.run(1);
        most = std::max(most, animation::length(c.get<animation::DistanceMatch>().turn_acceleration));
    }
    std::printf("    at %.2f m/s at most %.4f m/s2\n", static_cast<double>(animation::length(c.get<animation::CapsuleMotion>().velocity)), static_cast<double>(most));
    JAGE_CHECK(c.get<animation::CapsuleMotion>().velocity.z > 3 && most < 0.1f);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
