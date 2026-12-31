#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "jage/animation/system.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/starter_kits.hpp"
#include "jage/character/third_person.hpp"
#include "jage/character/top_down.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/replication/character.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
using namespace character;

JAGE_TEST(starter_kits, parse_and_name_round_trip_and_reject_unknown_kit) {
    StarterKit parsed{};
    for (const StarterKit k : {StarterKit::ThirdPerson, StarterKit::FirstPerson, StarterKit::TopDown}) {
        JAGE_CHECK(parse_starter_kit(starter_kit_name(k), parsed) && parsed == k);
    }
    JAGE_CHECK(!parse_starter_kit("invalid-kit", parsed));
}

JAGE_TEST(starter_kits, each_starter_kit_is_independently_selectable_and_passes_all_checks) {
    const StarterKitResult tp = run_starter_kit(StarterKit::ThirdPerson);
    const StarterKitResult fp = run_starter_kit(StarterKit::FirstPerson);
    const StarterKitResult td = run_starter_kit(StarterKit::TopDown);
    for (const StarterKitResult* r : {&tp, &fp, &td}) {
        std::printf("    kit %-12s passed=%d pose=%d cam=%d vis=%d plat=%d done=%d replay=%d hash=0x%016llx tick_us=%.2f\n",
                    std::string(starter_kit_name(r->kit)).c_str(), r->passed ? 1 : 0, r->pose_ok ? 1 : 0,
                    r->camera_ok ? 1 : 0, r->target_visible ? 1 : 0, r->platform_carried ? 1 : 0,
                    r->completed ? 1 : 0, r->replay_matched ? 1 : 0,
                    static_cast<unsigned long long>(r->replay_hash), r->tick_us);
        JAGE_CHECK(r->pose_ok);
        JAGE_CHECK(r->camera_ok);
        JAGE_CHECK(r->target_visible);
        JAGE_CHECK(r->platform_carried);
        JAGE_CHECK(r->completed);
        JAGE_CHECK(r->replay_matched);
        JAGE_CHECK(r->replay_hash != 0);
        JAGE_CHECK(r->passed);
    }
    // the motions a new project starts with: a change of these values changes every such game
    JAGE_CHECK(tp.replay_hash == 0x3ba40688efe5eb40ull && fp.replay_hash == 0x43c1f437244cacc4ull && td.replay_hash == 0x2cb1f0b8e429c913ull);
}

// The picture of a character is its place less the gap on every frame: standing, on a step, on a ramp, while a clip has its motor off, at a take-off and at a landing. No step sees it.
JAGE_TEST(starter_kits, the_picture_of_a_character_keeps_one_distance_to_its_capsule_and_no_step_sees_it) {
    struct Drawn {
        ecs::World world;
        sim::Simulation sim{world, 60};
        ecs::Entity body, part, below, camera, hand;
        ecs::Entity child(ecs::Entity parent, schema::Vec3 at) {
            const auto e = world.create<scene::Transform>();
            world.get<scene::Transform>(e)->position = at;
            ecs::set_parent(world, e, parent);
            return e;
        }
        ecs::Entity box(schema::Vec3 at, schema::Vec3 size) {
            const auto e = world.create<scene::Transform, physics::Collider>();
            world.get<scene::Transform>(e)->position = at;
            world.get<physics::Collider>(e)->size = size;
            return e;
        }
        explicit Drawn(bool on_ground) {
            renderer::link_renderer_components();
            box({0, -0.5f, 0}, {100, 1, 100});
            box({0, 0.12f, 1.5f}, {3, 0.24f, 1.5f});
            world.get<scene::Transform>(box({0, 0.36f, 5}, {3, 0.1f, 3}))->rotation = {-0.13f, 0, 0, 0.99151397f};
            body = world.create<scene::Transform, physics::CharacterMotor, replication::CharacterCommand, ThirdPerson, ThirdPersonInput>();
            world.get<physics::CharacterMotor>(body)->drawn_on_ground = on_ground;
            part = child(body, {0, 1, 0});
            below = child(part, {0, 0.5f, 0.1f});
            camera = child(body, {0, 1.6f, 0});
            JAGE_CHECK(world.add(camera, ecs::type_id<renderer::Camera>()));
            hand = child(camera, {0.2f, -0.2f, 0.4f});
            // a script that moves a part after the pose stage is drawn where it moved it
            sim::System late;
            late.name = "test.late";
            late.group = sim::Group::Presentation;
            late.order = 900;
            late.user = this;
            late.main = [](ecs::World& w, const sim::Tick&, void* user) { w.get<scene::Transform>(static_cast<Drawn*>(user)->below)->position.y += 0.001f; };
            std::string error;
            JAGE_CHECK(sim.add(std::move(late), &error) != sim::kNoSystem);
            physics::sync(world);
        }
        float under(ecs::Entity e) {
            const auto* worlds = animation::presented(world).worlds;
            if (worlds == nullptr) return 0;
            const auto it = worlds->find(e.id());
            return it != worlds->end() ? scene::world_matrix(world, e).transform_point({}).y - it->second.transform_point({}).y : 0;
        }
    };
    Drawn on(true), off(false);
    float least = 1, most = 0, apart = 0, high = 0;
    bool same = true, fell = false, landed = false;
    for (Drawn* d : {&on, &off}) {
        d->sim.present(16'666'667, 1);
        apart = std::max(apart, std::abs(d->under(d->body)));  // before the first tick a body stands where it was placed
    }
    for (int tick = 0; tick < 210; ++tick) {
        for (Drawn* d : {&on, &off}) {
            auto& command = *d->world.get<replication::CharacterCommand>(d->body);
            command.y = tick >= 25 ? 1.0f : 0.0f;
            command.jump.count = tick == 120 ? 1 : 0;
            d->world.set_component_enabled(d->body, ecs::type_id<physics::CharacterMotor>(), tick < 15 || tick >= 20);
            (void)d->sim.run(1);
            d->sim.present(16'666'667, 1);
        }
        for (const ecs::Entity e : {on.body, on.part, on.below}) least = std::min(least, on.under(e)), most = std::max(most, on.under(e));
        for (const ecs::Entity e : {on.camera, on.hand}) apart = std::max(apart, std::abs(on.under(e)));
        for (const ecs::Entity e : {off.body, off.part, off.below}) apart = std::max(apart, std::abs(off.under(e)));
        const auto a = on.world.get<scene::Transform>(on.body)->position, b = off.world.get<scene::Transform>(off.body)->position;
        same = same && std::memcmp(&a, &b, sizeof a) == 0;
        high = std::max(high, a.y);
        fell = fell || on.world.get<ThirdPerson>(on.body)->air == AirPhase::Fall;
        landed = landed || (fell && on.world.get<physics::CharacterMotor>(on.body)->grounded);
    }
    std::printf("    over a step, a ramp and a jump the body, its part and that part's part are drawn %.4f to %.4f mm lower, the camera and what it holds %.4f mm\n", static_cast<double>(least) * 1000,
                static_cast<double>(most) * 1000, static_cast<double>(apart) * 1000);
    std::printf("    the two bodies %s, highest %.3f m, fell %d, landed %d\n", same ? "went the same way to the bit" : "went apart", static_cast<double>(high), fell, landed);
    JAGE_CHECK(same && high > 0.2f && landed);
    JAGE_CHECK(std::abs(least - 0.025f) < 1e-5f && std::abs(most - 0.025f) < 1e-5f && apart == 0);
}

// A model of an older scene that was lowered by hand stays where it was drawn; one of a new scene stands on the ground without that.
JAGE_TEST(starter_kits, a_model_lowered_by_hand_in_an_older_scene_is_drawn_where_it_was) {
    struct Case { const char* what; const char* version; const char* model_y; float drawn; };
    for (const Case& k : {Case{"version 2, lowered by hand", "2", "-0.025", 0}, Case{"version 2, as it came", "2", "0", 0.025f}, Case{"version 3, as it came", "3", "0", 0}}) {
        test::TempDir dir("lowered-by-hand");
        const std::string folder = dir.child("scenes/main");
        JAGE_CHECK(platform::create_directories(folder + "/objects"));
        JAGE_CHECK(platform::write_text(folder + "/scene.json", R"({"format": "jage-scene", "version": 4, "name": "main", "kind": "scene", "objects": ["aaaaab", "aaaaad"], "next_id": 4})"));
        JAGE_CHECK(platform::write_text(folder + "/objects/aaaaad.json", R"({"id": "aaaaad", "stable": "a0d10000000000d3", "name": "Floor", "components": {"Transform": {"position": [0, -0.5, 0]}, "Collider": {"size": [20, 1, 20]}}, "children": []})"));
        JAGE_CHECK(platform::write_text(folder + "/objects/aaaaab.json", std::string(R"({"id": "aaaaab", "stable": "a0d10000000000d1", "name": "Body", "components": {"Transform": {}, "CharacterCommand": {}, "ThirdPerson": {}, "ThirdPersonInput": {}, "CharacterMotor": {"$v": )") + k.version +
                                                                                     R"(, "height": 1.8}}, "children": [{"id": "aaaaac", "stable": "a0d10000000000d2", "name": "Model", "components": {"Transform": {"position": [0, )" + k.model_y + R"(, 0]}}, "children": []}]})"));
        scene::Document document;
        std::vector<scene::Issue> issues;
        JAGE_CHECK(document.load(folder, issues) && issues.empty());
        ecs::World world;
        const scene::Instantiated made = scene::instantiate(document, world);
        const auto it = made.entities.find(scene::LocalId::parse("aaaaac"));
        JAGE_CHECK(it != made.entities.end());
        if (it == made.entities.end()) return;
        sim::Simulation sim{world, 60};
        physics::sync(world);
        (void)sim.run(30);
        sim.present(16'666'667, 1);
        const auto* worlds = animation::presented(world).worlds;
        const auto shown = worlds != nullptr ? worlds->find(it->second.id()) : decltype(worlds->end()){};
        const float y = (worlds != nullptr && shown != worlds->end() ? shown->second : scene::world_of(world, it->second)).transform_point({}).y;
        std::printf("    %s: the model's foot is drawn %.3f mm above the floor\n", k.what, static_cast<double>(y) * 1000);
        JAGE_CHECK(std::abs(y - k.drawn) < 1e-5f);
        physics::release(world);
    }
}

JAGE_TEST(starter_kits, all_three_kits_coexist_without_interference_in_one_simulation) {
    ecs::World world;
    const auto floor = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    world.get<physics::Collider>(floor)->size = {60, 1, 60};

    const auto tp = world.create<scene::Transform, physics::CharacterMotor, replication::CharacterCommand,
                                 ThirdPerson, ThirdPersonInput>();
    world.get<scene::Transform>(tp)->position = {-4.0f, 0.0f, 0.0f};
    const auto fp = world.create<scene::Transform, physics::CharacterMotor, replication::CharacterCommand,
                                 FirstPerson, replication::FirstPersonInput>();
    world.get<scene::Transform>(fp)->position = {0.0f, 0.0f, 0.0f};
    const auto td = world.create<scene::Transform, physics::CharacterMotor, replication::CharacterCommand,
                                 TopDown, replication::TopDownInput>();
    world.get<scene::Transform>(td)->position = {4.0f, 0.0f, 0.0f};

    sim::Simulation sim{world, 60};
    physics::sync(world);
    (void)sim.run(4);

    // Move only first-person forward while third-person crouches in place and top-down steers to a destination.
    world.get<ThirdPersonInput>(tp)->crouch = true;
    world.get<replication::CharacterCommand>(fp)->y = 1.0f;
    world.get<replication::TopDownInput>(td)->move_to.count = 1;
    world.get<replication::TopDownInput>(td)->target_point = {4, 0, -2};
    (void)sim.run(1);
    world.get<replication::TopDownInput>(td)->move_to.count = 0;
    (void)sim.run(29);

    JAGE_CHECK(world.get_read<ThirdPerson>(tp)->crouched && std::abs(world.get_read<scene::Transform>(tp)->position.z) < 0.05f);
    JAGE_CHECK(world.get_read<scene::Transform>(fp)->position.z > 0.8f);
    JAGE_CHECK(world.get_read<scene::Transform>(td)->position.z < -0.8f);
    physics::release(world);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
