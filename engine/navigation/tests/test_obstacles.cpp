// Obstacles carved through their rows, run-time bakes and snapshots (manual 47, "Obstacles", "Snapshots")
#include <cstdio>
#include <memory>
#include <vector>

#include "scenes.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace d = jage::navigation::detail;
using nav::Vec3;
using jage::scene::Transform;

namespace {

bool load(jage::ecs::World& w, std::string_view scene) {
    nav::TileSet set;
    std::string error;
    const bool ok = d::bake_reference(scene, set, error) && nav::load_tile_set(w, set, error);
    if (!ok) std::printf("    %.*s: %s\n", static_cast<int>(scene.size()), scene.data(), error.c_str());
    return ok;
}

jage::ecs::Entity obstacle(jage::ecs::World& w, Vec3 at, Vec3 size, std::uint64_t stable) {
    const jage::ecs::Entity e = w.create();
    JAGE_CHECK(w.set(e, Transform::from_position(at)));
    nav::NavObstacle o;
    o.shape = nav::NavObstacleShape::Box;
    o.size = size;
    JAGE_CHECK(w.set(e, o));
    JAGE_CHECK(w.set(e, jage::ecs::StableId{stable}));
    return e;
}

bool through(jage::ecs::World& w) {
    Vec3 corners[64];
    const nav::PathResult r = nav::find_path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, nav::NavQuery{}, corners);
    return r.status == nav::NavStatus::Complete && !r.partial;
}

bool ground(jage::ecs::World& w, float x, float z) {
    nav::NavQuery tight;
    tight.extents = Vec3{0.1f, 1, 0.1f};
    nav::NavHit hit;
    return nav::sample(w, Vec3{x, 0, z}, tight, hit);
}

std::uint64_t hash_of(const jage::ecs::World& w) { return jage::ecs::world_hash(w) * 0x100000001b3ull ^ nav::state_hash(w); }

}  // namespace

// Acceptance: a carve in a doorway reroutes in its tick and the path returns when it goes; a tile rebuilt without obstacles equals its baked
// bytes; carves wait their turn in (StableId, entity) order within carves_per_tick; a move under the threshold carves nothing.
JAGE_TEST(obstacles, a_carve_in_a_doorway_blocks_it_in_its_tick_and_the_path_returns) {
    nav::link_navigation_components();
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(d::bake_reference("wall", set, error));
    for (const nav::BakedTile& t : set.profiles[0].tiles) {
        std::vector<std::uint8_t> again;
        std::uint32_t polygons = 0;
        JAGE_CHECK(nav::build_mesh_tile(set.profiles[0].profile, t.layer_data, again, polygons, error) && again == t.mesh_data);
    }
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    s.step_once();
    const std::uint64_t clean = nav::state_hash(w);
    JAGE_CHECK(through(w));
    const jage::ecs::Entity door = obstacle(w, Vec3{48, 1, 28}, Vec3{4, 2, 9}, 7);
    s.step_once();
    const bool blocked = !through(w);
    JAGE_CHECK(w.get_read<nav::NavObstacle>(door)->carved);
    std::printf("    the doorway carved in its tick: blocked %d\n", blocked);
    JAGE_CHECK(blocked);
    // a move under the threshold carves nothing, one over it carves again
    w.get<Transform>(door)->position.z += 0.05f;
    s.step_once();
    JAGE_CHECK(w.get_read<nav::NavObstacle>(door)->carved_center.z == 28);
    w.get<Transform>(door)->position.z += 0.5f;
    s.step_once();
    JAGE_CHECK(w.get_read<nav::NavObstacle>(door)->carved_center.z == 28.55f);
    w.destroy(door);
    s.step_once();
    std::printf("    after it went: through %d, the clean state %d\n", through(w), nav::state_hash(w) == clean);
    JAGE_CHECK(through(w) && nav::state_hash(w) == clean);

    // a budget of one carve a tick serves three obstacles over three ticks in StableId order
    const jage::ecs::Entity settings = w.create();
    nav::NavSettings one;
    one.carves_per_tick = 1;
    JAGE_CHECK(w.set(settings, one));
    const jage::ecs::Entity c = obstacle(w, Vec3{20, 1, 10}, Vec3{1, 2, 1}, 30), a = obstacle(w, Vec3{70, 1, 10}, Vec3{1, 2, 1}, 10), b = obstacle(w, Vec3{80, 1, 10}, Vec3{1, 2, 1}, 20);
    std::vector<int> order;
    for (int i = 0; i < 3; ++i) {
        s.step_once();
        order.push_back((w.get_read<nav::NavObstacle>(a)->carved ? 1 : 0) + (w.get_read<nav::NavObstacle>(b)->carved ? 2 : 0) + (w.get_read<nav::NavObstacle>(c)->carved ? 4 : 0));
    }
    std::printf("    carved after each tick: %d %d %d\n", order[0], order[1], order[2]);
    JAGE_CHECK(order[0] == 1 && order[1] == 3 && order[2] == 7);
}

// Failure class: an obstacle switched off and on again blocked nothing, because its row still said carved.
JAGE_TEST(obstacles, an_obstacle_switched_off_and_on_carves_again) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity door = obstacle(w, Vec3{48, 1, 28}, Vec3{4, 2, 9}, 7);
    s.step_once();
    const bool first = through(w);
    w.set_enabled(door, false);
    s.step_once();
    const bool off = through(w), held = w.get_read<nav::NavObstacle>(door)->carved;
    w.set_enabled(door, true);
    s.step_once();
    const bool on = through(w);
    std::printf("    the doorway open: carved %d, switched off %d (its row carved %d), on again %d\n", first, off, held, on);
    JAGE_CHECK(!first && off && !held && !on);
}

// Failure class: a carve was the bare footprint, so a path ran along the crate's face with the agent's centre on it.
JAGE_TEST(obstacles, a_carve_keeps_the_agents_radius_and_height_off_the_obstacle) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    (void)obstacle(w, Vec3{20, 1, 20}, Vec3{4, 2, 4}, 1);
    (void)obstacle(w, Vec3{20, 2.5f, 40}, Vec3{4, 2, 4}, 2);
    (void)obstacle(w, Vec3{40, 3.5f, 40}, Vec3{4, 2, 4}, 3);
    (void)obstacle(w, Vec3{0, 60, 0}, Vec3{4.0e6f, 2, 4.0e6f}, 4);
    s.step_once();
    const bool near = ground(w, 22.2f, 20), beside = ground(w, 22.9f, 20), low = ground(w, 20, 40), high = ground(w, 40, 40);
    std::printf("    0.2 m beside the crate %d, 0.9 m %d; under a crate 1.5 m up %d, 2.5 m up %d\n", near, beside, low, high);
    JAGE_CHECK(!near && beside && !low && high);
}

// Failure class: a carve the tile could not hold was tried, and reported, in every tick. Walls in both directions leave more than 255 pockets
// in one tile: the second set is refused once, the first stays.
JAGE_TEST(obstacles, a_refused_carve_is_reported_once_and_leaves_the_others) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    const jage::ecs::Entity settings = w.create();
    nav::NavSettings many;
    many.carves_per_tick = 64;
    JAGE_CHECK(w.set(settings, many));
    jage::sim::Simulation s(w, 30);
    std::vector<jage::ecs::Entity> along, across;
    for (int i = 0; i < 19; ++i) along.push_back(obstacle(w, Vec3{1.6f + 1.6f * static_cast<float>(i), 1, 16}, Vec3{0.05f, 2, 30}, 1u + static_cast<std::uint64_t>(i)));
    s.step_once();
    const std::uint64_t first = nav::state_hash(w);
    for (int i = 0; i < 19; ++i) across.push_back(obstacle(w, Vec3{16, 1, 1.6f + 1.6f * static_cast<float>(i)}, Vec3{30, 2, 0.05f}, 101u + static_cast<std::uint64_t>(i)));
    std::uint32_t errors = 0;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& g, void* n) { *static_cast<std::uint32_t*>(n) += g.severity == jage::core::Severity::Error && g.subsystem == "navigation" ? 1u : 0u; }, &errors);
    for (int i = 0; i < 5; ++i) s.step_once();
    jage::core::replace_diagnostic_sink(before, user);
    std::uint32_t held = 0, refused = 0;
    for (const jage::ecs::Entity e : along) held += w.get_read<nav::NavObstacle>(e)->carved ? 1u : 0u;
    for (const jage::ecs::Entity e : across) refused += w.get_read<nav::NavObstacle>(e)->refused ? 1u : 0u;
    std::printf("    %u Errors in five ticks; the first walls carved %u, the second refused %u, the tiles as before %d\n", errors, held, refused, nav::state_hash(w) == first);
    JAGE_CHECK(errors == 1 && held == along.size() && refused == across.size() && nav::state_hash(w) == first);
}

// Acceptance: a restore in mid-path, one between an obstacle's move and its carve, and one of a run-time bake each end on the hash of the
// straight run; a snapshot without the navigation section leaves run-time tiles cold.
JAGE_TEST(snapshot, restores_end_on_the_hash_of_the_straight_run) {
    nav::link_navigation_components();
    jage::physics::link_physics_components();
    jage::ecs::World w;
    // a floor and a wall as static colliders, baked at run time
    for (const auto& [at, size] : {std::pair{Vec3{32, -0.5f, 32}, Vec3{64, 1, 64}}, std::pair{Vec3{32, 1.5f, 20}, Vec3{2, 3, 30}}}) {
        const jage::ecs::Entity e = w.create();
        JAGE_CHECK(w.set(e, Transform::from_position(at)));
        jage::physics::Collider col;
        col.shape = jage::physics::ShapeKind::Box;
        col.size = size;
        JAGE_CHECK(w.set(e, col));
    }
    {
        // and water 2 m deep over a corner, a trigger marked as a water surface
        const jage::ecs::Entity e = w.create();
        JAGE_CHECK(w.set(e, Transform::from_position(Vec3{8, 2, 56})));
        jage::physics::Collider col;
        col.shape = jage::physics::ShapeKind::Box;
        col.size = Vec3{12, 0.1f, 12};
        col.trigger = true;
        JAGE_CHECK(w.set(e, col));
        nav::NavModifier m;
        m.water = true;
        JAGE_CHECK(w.set(e, m));
    }
    const jage::ecs::Entity settings = w.create();
    nav::NavSettings one;
    one.carves_per_tick = 1;
    one.profiles.push_back(nav::NavProfile{});
    one.profiles[0].max_water_depth = 1.155f;
    JAGE_CHECK(w.set(settings, one));
    jage::sim::Simulation s(w, 30);
    s.step_once();
    jage::physics::sync(w);
    std::string error;
    const bool baked = nav::bake_world(w, error);
    std::printf("    run-time bake: %d %s, %u tiles\n", baked, error.c_str(), nav::stats(w).tiles);
    JAGE_CHECK(baked && nav::stats(w).tiles > 0);
    std::printf("    ground under the water %d, beside it %d\n", ground(w, 8, 56), ground(w, 20, 56));
    JAGE_CHECK(!ground(w, 8, 56) && ground(w, 20, 56));
    std::vector<jage::ecs::Entity> agents;
    for (int i = 0; i < 4; ++i) {
        const jage::ecs::Entity e = w.create();
        JAGE_CHECK(w.set(e, Transform::from_position(Vec3{4 + 2.0f * static_cast<float>(i), 0, 4})));
        JAGE_CHECK(w.set(e, jage::ecs::StableId{100u + static_cast<std::uint64_t>(i)}));
        JAGE_CHECK(nav::set_destination(w, e, Vec3{60 - 2.0f * static_cast<float>(i), 0, 30}));
        agents.push_back(e);
    }
    const jage::ecs::Entity o1 = obstacle(w, Vec3{50, 1, 10}, Vec3{2, 2, 2}, 1), o2 = obstacle(w, Vec3{50, 1, 50}, Vec3{2, 2, 2}, 2);
    for (int i = 0; i < 20; ++i) s.step_once();
    // both obstacles move in one tick; with one carve a tick the second waits: the capture lies between its move and its carve
    w.get<Transform>(o1)->position.x -= 6;
    w.get<Transform>(o2)->position.x -= 6;
    s.step_once();
    JAGE_CHECK(w.get_read<nav::NavObstacle>(o1)->carved_center.x == 44 && w.get_read<nav::NavObstacle>(o2)->carved_center.x == 50);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::sim::capture(s, nullptr, bytes, error));
    const std::shared_ptr<const jage::ecs::Snapshot> snap = jage::ecs::Snapshot::open(bytes, error);
    JAGE_CHECK(snap != nullptr && !snap->section(jage::ecs::snapshot_tag("NAVT")).empty());
    for (int i = 0; i < 60; ++i) s.step_once();
    const std::uint64_t straight = hash_of(w);
    JAGE_CHECK(jage::sim::restore(snap, s, nullptr, error));
    for (int i = 0; i < 60; ++i) s.step_once();
    const std::uint64_t again = hash_of(w);
    std::printf("    straight %016llx, restored %016llx\n", static_cast<unsigned long long>(straight), static_cast<unsigned long long>(again));
    JAGE_CHECK(straight == again);

    // Failure class: of two obstacles that go in one tick the second waited for the budget, which a restore cannot know
    w.destroy(o1);
    w.destroy(o2);
    s.step_once();
    const std::uint64_t meshes = nav::state_hash(w);
    JAGE_CHECK(jage::sim::capture(s, nullptr, bytes, error));
    const std::shared_ptr<const jage::ecs::Snapshot> gone = jage::ecs::Snapshot::open(bytes, error);
    JAGE_CHECK(gone != nullptr && jage::sim::restore(gone, s, nullptr, error));
    std::printf("    two obstacles gone: the meshes after the restore are the same %d\n", nav::state_hash(w) == meshes);
    JAGE_CHECK(nav::state_hash(w) == meshes);

    // a snapshot without the section: the run-time tiles go cold with a Warning
    jage::ecs::World other;
    std::vector<std::uint8_t> bare;
    JAGE_CHECK(jage::ecs::capture(other, bare, error));
    const std::shared_ptr<const jage::ecs::Snapshot> none = jage::ecs::Snapshot::open(bare, error);
    JAGE_CHECK(none != nullptr && !none->has(jage::ecs::snapshot_tag("NAVT")));
    JAGE_CHECK(jage::ecs::restore(w, *none, error));
    JAGE_CHECK(!nav::has_mesh(w));
}
