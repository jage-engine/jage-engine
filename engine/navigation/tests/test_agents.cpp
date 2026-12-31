// Agents (manual 47, "Agents"): stopping, walking round a wall, the drives, warp and stop, the authority seam, and the load
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include "recast.hpp"
#include "scenes.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/geo/geo.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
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

jage::ecs::Entity agent(jage::ecs::World& w, Vec3 at) {
    const jage::ecs::Entity e = w.create();
    JAGE_CHECK(w.set(e, Transform::from_position(at)));
    JAGE_CHECK(w.set(e, nav::NavAgent{}));
    return e;
}

float dist_xz(Vec3 a, Vec3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }
float len_xz(Vec3 v) { return std::sqrt(v.x * v.x + v.z * v.z); }

bool load(jage::ecs::World& w, const nav::BakeTriangles& g) {
    nav::NavSettings s;
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(s);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(s, 0);
    std::string error;
    return nav::bake_tiles(s, 0, g, nav::tiles_touched(set.profiles[0].profile, g), set.profiles[0].tiles, error) && nav::load_tile_set(w, set, error);
}

// The workload scene moved by `offset`, baked and loaded; far from the origin a float holds a point to half a millimetre, as on a big island.
bool load_moved(jage::ecs::World& w, Vec3 offset, nav::TileSet& set) {
    nav::BakeTriangles g;
    JAGE_CHECK(d::reference_scene("workload", g));
    for (Vec3& v : g.vertices) v = Vec3{v.x + offset.x, v.y + offset.y, v.z + offset.z};
    const nav::NavSettings s;
    set = nav::TileSet{};
    set.settings_hash = nav::settings_hash(s);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(s, 0);
    std::string error;
    const bool ok = nav::bake_tiles(s, 0, g, nav::tiles_touched(set.profiles[0].profile, g), set.profiles[0].tiles, error) && nav::load_tile_set(w, set, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    return ok;
}

// Every polygon edge with a neighbour, read from the tiles' Detour bytes, and the way out of its polygon.
struct Edge {
    Vec3 a, b, out;
    bool border = false;  // on a tile border, linked along part of it or all
};
std::vector<Edge> shared_edges(const nav::TileSet& set) {
    std::vector<Edge> out;
    for (const nav::BakedTile& t : set.profiles[0].tiles) {
        dtMeshHeader h;
        std::memcpy(&h, t.mesh_data.data(), sizeof h);
        const std::size_t at = static_cast<std::size_t>(dtAlign4(sizeof(dtMeshHeader)));
        std::vector<float> verts(static_cast<std::size_t>(h.vertCount) * 3);
        std::vector<dtPoly> polys(static_cast<std::size_t>(h.polyCount));
        std::memcpy(verts.data(), t.mesh_data.data() + at, verts.size() * sizeof(float));
        std::memcpy(static_cast<void*>(polys.data()), t.mesh_data.data() + at + static_cast<std::size_t>(dtAlign4(static_cast<int>(verts.size() * sizeof(float)))), polys.size() * sizeof(dtPoly));
        for (const dtPoly& poly : polys) {
            if (poly.getType() != DT_POLYTYPE_GROUND) continue;
            float cx = 0, cz = 0;
            for (unsigned j = 0; j < poly.vertCount; ++j) {
                cx += verts[std::size_t{poly.verts[j]} * 3] / static_cast<float>(poly.vertCount);
                cz += verts[std::size_t{poly.verts[j]} * 3 + 2] / static_cast<float>(poly.vertCount);
            }
            for (unsigned j = 0; j < poly.vertCount; ++j) {
                if (poly.neis[j] == 0) continue;
                const float* a = &verts[std::size_t{poly.verts[j]} * 3];
                const float* b = &verts[std::size_t{poly.verts[(j + 1) % poly.vertCount]} * 3];
                const float dx = b[0] - a[0], dz = b[2] - a[2], l = std::sqrt(dx * dx + dz * dz);
                Vec3 n{dz / l, 0, -dx / l};
                if (n.x * ((a[0] + b[0]) * 0.5f - cx) + n.z * ((a[2] + b[2]) * 0.5f - cz) < 0) n = Vec3{-n.x, 0, -n.z};
                out.push_back(Edge{{a[0], a[1], a[2]}, {b[0], b[1], b[2]}, n, (poly.neis[j] & DT_EXT_LINK) != 0});
            }
        }
    }
    return out;
}

jage::ecs::Entity g_no_authority{};
bool test_authority(const jage::ecs::World&, jage::ecs::Entity e) { return e != g_no_authority; }

}  // namespace

// Acceptance: an agent stops within its stopping distance, and walks round a wall through its gap to the destination.
JAGE_TEST(agents, an_agent_stops_within_its_stopping_distance) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity near = agent(w, Vec3{4, 0, 4}), round = agent(w, Vec3{8, 0, 8});
    w.get<nav::NavAgent>(near)->stopping_distance = 1.5f;
    JAGE_CHECK(nav::set_destination(w, near, Vec3{30, 0, 20}));
    JAGE_CHECK(nav::set_destination(w, round, Vec3{88, 0, 8}));
    bool gap = false;
    int steps = 0;
    for (; steps < 900; ++steps) {
        s.step_once();
        gap = gap || w.get_read<nav::NavAgent>(round)->mesh_position.z > 24;
        if (w.get_read<nav::NavAgent>(near)->state == nav::NavAgentState::Arrived && w.get_read<nav::NavAgent>(round)->state == nav::NavAgentState::Arrived) break;
    }
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(near);
    const nav::NavAgent& b = *w.get_read<nav::NavAgent>(round);
    const float short_by = dist_xz(w.get_read<Transform>(near)->position, Vec3{30, 0, 20});
    std::printf("    %d steps; stopping 1.5 m: %.4f m short; round the wall: %.4f m short, through the gap %d\n", steps, static_cast<double>(short_by),
                static_cast<double>(dist_xz(w.get_read<Transform>(round)->position, Vec3{88, 0, 8})), gap);
    JAGE_CHECK(a.state == nav::NavAgentState::Arrived && short_by <= 1.5f + 0.01f && short_by >= 1.5f - 0.05f);
    JAGE_CHECK(b.state == nav::NavAgentState::Arrived && gap && dist_xz(w.get_read<Transform>(round)->position, Vec3{88, 0, 8}) <= 0.01f);
    JAGE_CHECK(a.velocity.x == 0 && a.velocity.z == 0 && a.desired_velocity.x == 0);
}

// Bug: an agent with a solid body of its own, on itself or below it, took that body for its ground and walked its climb above the floor.
JAGE_TEST(agents, a_solid_agent_walks_on_the_floor_and_not_on_itself) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity floor = w.create();
    JAGE_CHECK(w.set(floor, Transform::from_position(Vec3{30, -0.5f, 10})));
    JAGE_CHECK(w.set(floor, jage::physics::Collider{.size = {80, 1, 40}}));
    const jage::physics::Collider body{.size = {0.6f, 1.8f, 0.6f}, .center = {0, 0.9f, 0}};
    const jage::ecs::Entity bare = agent(w, Vec3{4, 0, 4}), solid = agent(w, Vec3{4, 0, 8}), built = agent(w, Vec3{4, 0, 12}), part = w.create();
    JAGE_CHECK(w.set(solid, body));
    JAGE_CHECK(w.set(part, Transform{}) && w.set(part, body) && jage::ecs::set_parent(w, part, built));
    jage::physics::sync(w);
    const jage::ecs::Entity all[] = {bare, solid, built};
    float highest[3]{};
    for (const jage::ecs::Entity e : all) JAGE_CHECK(nav::set_destination(w, e, Vec3{12, 0, w.get_read<Transform>(e)->position.z}));
    for (int step = 0; step < 240; ++step) {
        s.step_once();
        jage::physics::sync(w);
        for (std::size_t i = 0; i < 3; ++i) highest[i] = std::max(highest[i], w.get_read<Transform>(all[i])->position.y);
    }
    std::printf("    highest: without a body %.3f m, with one %.3f m, with one below it %.3f m\n", static_cast<double>(highest[0]), static_cast<double>(highest[1]), static_cast<double>(highest[2]));
    for (std::size_t i = 0; i < 3; ++i) JAGE_CHECK(highest[i] < 0.01f && w.get_read<nav::NavAgent>(all[i])->state == nav::NavAgentState::Arrived);
    jage::physics::release(w);
}

// A game sends its agents off in a loop over them, also in the step they appear in: the call moves no row, and nav.follow adds the path row.
JAGE_TEST(agents, a_destination_for_an_agent_moves_no_row) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4}), bare = w.create();
    JAGE_CHECK(w.set(bare, Transform::from_position(Vec3{4, 0, 8})));
    const std::uint64_t rows = w.row_changes();
    JAGE_CHECK(nav::set_destination(w, e, Vec3{30, 0, 4}) && w.row_changes() == rows && !w.has<nav::NavPath>(e));
    JAGE_CHECK(nav::set_destination(w, bare, Vec3{30, 0, 8}) && w.row_changes() != rows && w.has<nav::NavAgent>(bare) && w.has<nav::NavPath>(bare));
    for (int i = 0; i < 60; ++i) s.step_once();
    JAGE_CHECK(w.has<nav::NavPath>(e) && w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving && w.get_read<Transform>(e)->position.x > 4.5f);
}

// Acceptance: a Velocity drive writes desired_velocity and leaves the Transform to the game's motor; warp and stop act at once.
JAGE_TEST(agents, drives_warp_and_stop) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    w.get<nav::NavAgent>(e)->drive = nav::NavDrive::Velocity;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 4}));
    for (int i = 0; i < 10; ++i) s.step_once();
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    JAGE_CHECK(a.state == nav::NavAgentState::Moving && a.desired_velocity.x > 0.5f && w.get_read<Transform>(e)->position.x == 4);
    // the game's motor moves the body; the corridor follows it
    w.get<Transform>(e)->position = Vec3{20, 0, 4};
    s.step_once();
    JAGE_CHECK(std::fabs(w.get_read<nav::NavAgent>(e)->mesh_position.x - 20) < 0.01f && w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving);

    JAGE_CHECK(nav::warp(w, e, Vec3{40, 3, 40}));
    JAGE_CHECK(w.get_read<Transform>(e)->position.x == 40 && w.get_read<Transform>(e)->position.z == 40 && w.get_read<nav::NavAgent>(e)->corridor.empty());
    JAGE_CHECK(!nav::warp(w, e, Vec3{400, 0, 400}));
    JAGE_CHECK(nav::stop(w, e));
    s.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Idle && !w.get_read<nav::NavAgent>(e)->has_destination);
    const jage::ecs::Entity bare = w.create();
    JAGE_CHECK(!nav::stop(w, bare) && !nav::warp(w, bare, Vec3{4, 0, 4}));
}

// Acceptance: a call a tick for a moving goal asks for a path only past repath_distance, and the agent still ends at the goal.
JAGE_TEST(agents, a_goal_set_every_tick_asks_only_when_it_moved) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    float x = 20;
    for (int i = 0; i < 300; ++i) {
        if (i < 120) x += 0.05f;
        JAGE_CHECK(nav::set_destination(w, e, Vec3{x, 0, 20}));
        s.step_once();
    }
    const std::uint64_t searches = nav::stats(w).searches;
    const float off = dist_xz(w.get_read<Transform>(e)->position, Vec3{x, 0, 20});
    std::printf("    goal moved %.1f m in 120 of 300 calls: %llu searches, ended %.3f m off\n", static_cast<double>(x - 20), static_cast<unsigned long long>(searches), static_cast<double>(off));
    JAGE_CHECK(searches >= 2 && searches <= 13 && off < 0.05f && w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Arrived);
}

// Acceptance: a body the game's motor drops from a deck to the ground below walks on from the ground, not from the deck's edge.
JAGE_TEST(agents, a_body_that_fell_to_the_floor_below_paths_from_there) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "bridge"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{48, 4, 72});
    w.get<nav::NavAgent>(e)->drive = nav::NavDrive::Velocity;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{48, 0, 90}));
    for (int i = 0; i < 5; ++i) s.step_once();
    const float before = w.get_read<nav::NavAgent>(e)->mesh_position.y, far = w.get_read<nav::NavAgent>(e)->remaining;
    w.get<Transform>(e)->position = Vec3{48, 0, 72};
    for (int i = 0; i < 5; ++i) s.step_once();
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    std::printf("    on the deck at %.2f with %.1f m to go, after the fall at %.2f with %.1f m\n", static_cast<double>(before), static_cast<double>(far), static_cast<double>(a.mesh_position.y), static_cast<double>(a.remaining));
    JAGE_CHECK(before > 3 && a.mesh_position.y < 1 && a.state == nav::NavAgentState::Moving && a.remaining < 20 && far > 30);
}

// Bug: an agent on a vertex several polygons share got a path that starts on another of them, asked again every tick and stood for ever.
JAGE_TEST(agents, an_agent_on_a_shared_vertex_takes_its_path) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    // four tiles meet at (32, 32): the search starts from the least stable id, the agent stands on the greatest
    nav::NavHit least, greatest;
    JAGE_CHECK(nav::sample(w, Vec3{32, 0, 32}, nav::NavQuery{}, least) && nav::sample(w, Vec3{33, 0, 33}, nav::NavQuery{}, greatest));
    JAGE_CHECK(nav::sample(w, least.point, nav::NavQuery{}, least));
    JAGE_CHECK(least.polygon < greatest.polygon);
    const jage::ecs::Entity e = agent(w, Vec3{32, 0, 32});
    JAGE_CHECK(nav::set_destination(w, e, Vec3{10, 0, 10}));
    nav::NavAgent& a = *w.get<nav::NavAgent>(e);
    a.polygon = greatest.polygon.value;
    a.mesh_position = least.point;
    for (int i = 0; i < 60; ++i) s.step_once();
    const nav::NavAgent& now = *w.get_read<nav::NavAgent>(e);
    std::printf("    after 60 steps at (%.2f, %.2f), %llu searches\n", static_cast<double>(now.mesh_position.x), static_cast<double>(now.mesh_position.z), static_cast<unsigned long long>(nav::stats(w).searches));
    JAGE_CHECK(now.state == nav::NavAgentState::Moving && now.mesh_position.x < 29 && nav::stats(w).searches == 1);
}

// Bug: with many corners ahead the rest was counted as a straight line, so a goal behind a wall was in reach of a long stopping distance.
JAGE_TEST(agents, a_goal_behind_a_wall_is_as_far_as_the_walk) {
    nav::link_navigation_components();
    jage::ecs::World w;
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 64}, {64, 0, 64}, {64, 0, 0});
    d::add_box(g, {32, 0, 0}, {33, 3, 60});       // the long wall, its gap at z 60
    d::add_box(g, {19.5f, 0, 0}, {20, 3, 11.5f});  // a lane of two turns in front of the agent
    d::add_box(g, {24, 0, 8}, {32, 3, 8.5f});
    d::add_box(g, {20, 0, 11}, {30, 3, 11.5f});
    JAGE_CHECK(load(w, g));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{30, 0, 5});
    w.get<nav::NavAgent>(e)->stopping_distance = 30;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{35, 0, 10}));
    for (int i = 0; i < 5; ++i) s.step_once();
    const nav::NavAgent start = *w.get_read<nav::NavAgent>(e);
    for (int i = 0; i < 1800 && w.get_read<nav::NavAgent>(e)->state != nav::NavAgentState::Arrived; ++i) s.step_once();
    const nav::NavAgent& end = *w.get_read<nav::NavAgent>(e);
    std::printf("    %.1f m to walk at the start, arrived at (%.1f, %.1f) with %.2f m to go\n", static_cast<double>(start.remaining), static_cast<double>(end.mesh_position.x),
                static_cast<double>(end.mesh_position.z), static_cast<double>(end.remaining));
    JAGE_CHECK(start.state == nav::NavAgentState::Moving && start.remaining > 100);
    JAGE_CHECK(end.state == nav::NavAgentState::Arrived && end.mesh_position.x > 33 && end.remaining > 29 && end.remaining <= 30.01f);
}

// Bug: an agent that had arrived read Arrived for a goal far away until its new path was served.
JAGE_TEST(agents, no_arrival_while_the_path_to_a_new_goal_is_pending) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    w.get<nav::NavAgent>(e)->stopping_distance = 45;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{6, 0, 6}));
    for (int i = 0; i < 4; ++i) s.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Arrived);
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 60}));
    for (int i = 0; i < 4; ++i) {
        s.step_once();
        JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state != nav::NavAgentState::Arrived);
    }
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving);
}

// Bug: a Velocity body moved off the mesh kept walking from the point it left.
JAGE_TEST(agents, a_body_off_the_mesh_says_so_and_bad_points_are_refused) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    w.get<nav::NavAgent>(e)->drive = nav::NavDrive::Velocity;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 4}));
    for (int i = 0; i < 4; ++i) s.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving);
    w.get<Transform>(e)->position = Vec3{4, 40, 4};
    s.step_once();
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    JAGE_CHECK(a.state == nav::NavAgentState::OffMesh && a.desired_velocity.x == 0);
    w.get<Transform>(e)->position = Vec3{10, 0, 4};
    for (int i = 0; i < 3; ++i) s.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!nav::set_destination(w, e, Vec3{nan, 0, 4}) && !nav::warp(w, e, Vec3{4, nan, 4}) && w.get_read<nav::NavAgent>(e)->destination.x == 60);
}

// Bug: every agent chunk counted as written by each of the systems every tick, so sleeping creatures cost replication and transforms work.
JAGE_TEST(agents, sleeping_agents_are_not_written) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    std::vector<jage::ecs::Entity> sleepers;
    for (int i = 0; i < 40; ++i) {
        sleepers.push_back(agent(w, Vec3{4 + static_cast<float>(i), 0, 20}));
        JAGE_CHECK(w.set(sleepers.back(), nav::NavPath{}));
    }
    // the awake one in an archetype of its own
    const jage::ecs::Entity awake = agent(w, Vec3{4, 0, 4});
    JAGE_CHECK(w.set(awake, jage::ecs::StableId{1}) && nav::set_destination(w, awake, Vec3{60, 0, 4}));
    for (int i = 0; i < 3; ++i) s.step_once();
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<nav::NavAgent>()}, {jage::ecs::type_id<jage::ecs::StableId>()}, {}, {}, false});
    const auto versions = [&] {
        std::vector<std::uint32_t> v;
        for (jage::ecs::ChunkView& c : q.chunks())
            for (const jage::ecs::TypeId t : {jage::ecs::type_id<nav::NavAgent>(), jage::ecs::type_id<nav::NavPath>(), jage::ecs::type_id<Transform>()}) v.push_back(c.change_version(t));
        return v;
    };
    const std::vector<std::uint32_t> before = versions();
    for (int i = 0; i < 10; ++i) s.step_once();
    const bool same = versions() == before;
    std::printf("    40 sleeping agents in %zu chunks, written in 10 steps: %d; the awake one at x %.2f\n", before.size() / 3, !same, static_cast<double>(w.get_read<Transform>(awake)->position.x));
    JAGE_CHECK(same && !before.empty() && w.get_read<Transform>(awake)->position.x > 4.2f);
}

// Acceptance: an entity the authority seam answers false for (replication's ghost in a client world) is not moved.
JAGE_TEST(agents, an_entity_without_authority_is_not_moved) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity ghost = agent(w, Vec3{4, 0, 4}), own = agent(w, Vec3{4, 0, 8});
    JAGE_CHECK(nav::set_destination(w, ghost, Vec3{60, 0, 4}) && nav::set_destination(w, own, Vec3{60, 0, 8}));
    g_no_authority = ghost;
    nav::set_authority(&test_authority);
    for (int i = 0; i < 30; ++i) s.step_once();
    nav::set_authority(nullptr);
    std::printf("    ghost at x %.2f, own at x %.2f\n", static_cast<double>(w.get_read<Transform>(ghost)->position.x), static_cast<double>(w.get_read<Transform>(own)->position.x));
    JAGE_CHECK(w.get_read<Transform>(ghost)->position.x == 4 && w.get_read<Transform>(own)->position.x > 6);
}

// Acceptance: meshes made anew make every agent find its polygon and path again.
JAGE_TEST(agents, a_new_mesh_makes_agents_path_again) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 60}));
    for (int i = 0; i < 5; ++i) s.step_once();
    JAGE_CHECK(!w.get_read<nav::NavAgent>(e)->corridor.empty());
    JAGE_CHECK(load(w, "floor"));
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->corridor.empty() && w.get_read<nav::NavAgent>(e)->replan);
    for (int i = 0; i < 5; ++i) s.step_once();
    JAGE_CHECK(!w.get_read<nav::NavAgent>(e)->corridor.empty() && w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving);
}

// Acceptance: an agent sent on its way before its world has tiles keeps its goal, stands where it is, and walks once they are there.
JAGE_TEST(agents, an_agent_without_tiles_keeps_its_goal_and_walks_once_they_are_there) {
    nav::link_navigation_components();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 60}));
    for (int i = 0; i < 30; ++i) s.step_once();
    const Vec3 at = w.get_read<Transform>(e)->position;
    const nav::NavAgentState waits = w.get_read<nav::NavAgent>(e)->state;
    std::printf("    without tiles: state %d at %.2f %.2f\n", static_cast<int>(waits), static_cast<double>(at.x), static_cast<double>(at.z));
    JAGE_CHECK(waits != nav::NavAgentState::NoPath && waits != nav::NavAgentState::OffMesh && dist_xz(at, Vec3{4, 0, 4}) == 0);
    JAGE_CHECK(load(w, "floor"));
    for (int i = 0; i < 60; ++i) s.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Moving && dist_xz(w.get_read<Transform>(e)->position, Vec3{4, 0, 4}) > 1);
}

// Acceptance: two agents head on pass each other without their radii overlapping, and both arrive; without avoidance they meet.
JAGE_TEST(steering, two_agents_head_on_pass_without_overlapping) {
    nav::link_navigation_components();
    const auto run = [](bool avoid, float& closest) {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "floor"));
        jage::sim::Simulation s(w, 30);
        const jage::ecs::Entity a = agent(w, Vec3{8, 0, 32}), b = agent(w, Vec3{56, 0, 32});
        w.get<nav::NavAgent>(a)->avoidance = avoid;
        w.get<nav::NavAgent>(b)->avoidance = avoid;
        JAGE_CHECK(nav::set_destination(w, a, Vec3{56, 0, 32}) && nav::set_destination(w, b, Vec3{8, 0, 32}));
        closest = 1e9f;
        int steps = 0;
        for (; steps < 900; ++steps) {
            s.step_once();
            closest = std::min(closest, dist_xz(w.get_read<Transform>(a)->position, w.get_read<Transform>(b)->position));
            if (w.get_read<nav::NavAgent>(a)->state == nav::NavAgentState::Arrived && w.get_read<nav::NavAgent>(b)->state == nav::NavAgentState::Arrived) break;
        }
        return steps < 900;
    };
    float with = 0, without = 0;
    const bool arrived = run(true, with);
    (void)run(false, without);
    std::printf("    closest with avoidance %.3f m (radii 0.8 m), both arrived %d; without %.3f m\n", static_cast<double>(with), arrived, static_cast<double>(without));
    JAGE_CHECK(arrived && with >= 0.8f - 0.01f);
    JAGE_CHECK(without < 0.8f);
}

// Bug: an agent on a deck and one under it, crossing at one point of the plan, avoided each other.
JAGE_TEST(steering, agents_on_two_floors_do_not_avoid_each_other) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "bridge"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity deck = agent(w, Vec3{32, 4, 72}), under = agent(w, Vec3{64, 0, 72});
    JAGE_CHECK(nav::set_destination(w, deck, Vec3{64, 4, 72}) && nav::set_destination(w, under, Vec3{32, 0, 72}));
    float aside = 0;
    for (int i = 0; i < 420; ++i) {
        s.step_once();
        for (const jage::ecs::Entity e : {deck, under}) aside = std::max(aside, std::fabs(w.get_read<Transform>(e)->position.z - 72));
    }
    std::printf("    aside of the straight line at most %.4f m\n", static_cast<double>(aside));
    JAGE_CHECK(aside < 0.02f && w.get_read<nav::NavAgent>(deck)->state == nav::NavAgentState::Arrived && w.get_read<nav::NavAgent>(under)->state == nav::NavAgentState::Arrived);
}

// Acceptance: a Velocity drive's body that gains less than a quarter of its step for a second asks for a new path, and again each second;
// one the game holds keeps its path, is told to stand and never counts.
JAGE_TEST(agents, a_stuck_body_asks_for_a_new_path_and_a_held_one_does_not) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = agent(w, Vec3{4, 0, 4});
    w.get<nav::NavAgent>(e)->drive = nav::NavDrive::Velocity;
    w.get<nav::NavAgent>(e)->acceleration = 10000;
    JAGE_CHECK(nav::set_destination(w, e, Vec3{60, 0, 4}));
    // the motor: the body gains `share` of the velocity it was told
    const auto run = [&](int steps, float share) {
        const std::uint64_t before = nav::stats(w).searches;
        for (int i = 0; i < steps; ++i) {
            const Vec3 v = w.get_read<nav::NavAgent>(e)->desired_velocity;
            Transform& t = *w.get<Transform>(e);
            t.position.x += v.x * share / 30;
            t.position.z += v.z * share / 30;
            s.step_once();
        }
        return static_cast<std::uint32_t>(nav::stats(w).searches - before);
    };
    const std::uint32_t first = run(40, 1), slow = run(60, 0.3f), stuck = run(64, 0.2f);
    const double stuck_time = w.get_read<nav::NavAgent>(e)->stuck_time;
    const std::uint32_t freed = run(5, 1);
    const double freed_time = w.get_read<nav::NavAgent>(e)->stuck_time;
    w.get<nav::NavAgent>(e)->hold = true;
    const std::uint32_t held = run(90, 0);
    const nav::NavAgent h = *w.get_read<nav::NavAgent>(e);
    w.get<nav::NavAgent>(e)->hold = false;
    const std::uint32_t released = run(10, 1);
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    std::printf("    searches: %u first, %u at 0.3 of the step, %u at 0.2 for 64 steps (stuck %.2f s), %u free, %u held 3 s, %u released\n", first, slow, stuck, stuck_time, freed, held, released);
    JAGE_CHECK(first == 1 && slow == 0 && stuck == 2 && stuck_time > 2 && freed == 0 && freed_time == 0);
    JAGE_CHECK(held == 0 && h.state == nav::NavAgentState::Moving && h.desired_velocity.x == 0 && h.stuck_time == 0 && !h.corridor.empty());
    JAGE_CHECK(released == 0 && a.desired_velocity.x > 3);
}

// Bug: an agent on the corner of four tiles stepped into the one its corridor does not cross, was pulled back to the corner and swung about
// it for good.
JAGE_TEST(agents, an_agent_passes_the_corner_of_four_tiles) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    std::vector<jage::ecs::Entity> all;
    // along the border and across the corner at (32, 32), at speeds whose steps meet it at different distances
    for (int i = 0; i < 12; ++i)
        for (const float turn : {0.0f, 0.02f, -0.02f, 8.0f}) {
            const jage::ecs::Entity e = agent(w, Vec3{20 - 0.013f * static_cast<float>(i), 0, 32 + turn});
            w.get<nav::NavAgent>(e)->avoidance = false;
            w.get<nav::NavAgent>(e)->speed = 2 + 0.21f * static_cast<float>(i);
            JAGE_CHECK(nav::set_destination(w, e, Vec3{50, 0, 32 - turn}));
            all.push_back(e);
        }
    int steps = 0, left = 1;
    for (; steps < 600 && left != 0; ++steps) {
        s.step_once();
        left = 0;
        for (const jage::ecs::Entity e : all) left += w.get_read<nav::NavAgent>(e)->state != nav::NavAgentState::Arrived ? 1 : 0;
    }
    std::printf("    %d of %zu not there after %d steps\n", left, all.size(), steps);
    JAGE_CHECK(left == 0);
}

// Bug: Detour's walk answered a target on a shared edge, or past a tile border's unlinked stretch, with the nearest wall however far.
JAGE_TEST(agents, a_walk_to_a_shared_edge_ends_no_further_than_it_began) {
    nav::link_navigation_components();
    for (const Vec3 offset : {Vec3{0, 0, 0}, Vec3{5120, 0, -12288}}) {
        jage::ecs::World w;
        nav::TileSet set;
        JAGE_CHECK(load_moved(w, offset, set));
        const nav::Mesh& m = *nav::mesh(w, 0);
        const std::vector<Edge> edges = shared_edges(set);
        jage::core::Rng rng = jage::core::Rng::stream(7, "navigation.edges");
        std::uint64_t walks = 0, borders = 0, further[2] = {0, 0};
        float worst = 0;
        std::uint64_t visited[64];
        const auto try_walk = [&](Vec3 from_near, Vec3 to, int kind) {
            nav::NavHit from;
            if (!m.sample(from_near, nav::NavQuery{}, from)) return;
            Vec3 end{};
            std::uint32_t n = 0;
            if (!m.move_along(from.polygon, from.point, to, nav::NavQuery{}, end, visited, n)) return;
            ++walks;
            borders += kind == 1 ? 1 : 0;
            const float over = dist_xz(end, to) - dist_xz(from.point, to);
            worst = std::max(worst, over);
            further[kind] += over > 0.01f ? 1 : 0;
        };
        for (const Edge& e : edges) {
            const Vec3 a = e.a, b = e.b;
            const float t = rng.uniform_f32();
            for (const Vec3 to : {a, b, Vec3{a.x + (b.x - a.x) * 0.5f, a.y, a.z + (b.z - a.z) * 0.5f}, Vec3{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}})
                for (int i = 0; i < 4; ++i) {
                    const float angle = rng.uniform_f32() * 6.2831853f, r = 0.02f + 2 * rng.uniform_f32() * rng.uniform_f32();
                    try_walk(Vec3{to.x + r * std::cos(angle), to.y, to.z + r * std::sin(angle)}, to, 0);
                }
            if (!e.border) continue;
            // from inside its polygon to 5 cm past the border, where a link may or may not lead on
            for (int i = 0; i < 4; ++i) {
                const float u = rng.uniform_f32(), r = 0.1f + 0.5f * rng.uniform_f32();
                const Vec3 on{a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u};
                try_walk(Vec3{on.x - e.out.x * r, on.y, on.z - e.out.z * r}, Vec3{on.x + e.out.x * 0.05f, on.y, on.z + e.out.z * 0.05f}, 1);
            }
        }
        std::printf("    at (%.0f, %.0f): %zu shared edges, %llu walks to their ends, middles and points between and %llu past tile borders; %llu and %llu ended further than they began, at worst %.2f m\n",
                    static_cast<double>(offset.x), static_cast<double>(offset.z), edges.size(), static_cast<unsigned long long>(walks - borders), static_cast<unsigned long long>(borders),
                    static_cast<unsigned long long>(further[0]), static_cast<unsigned long long>(further[1]), static_cast<double>(worst));
        JAGE_CHECK(walks > 10000 && borders > 400 && further[0] == 0 && further[1] == 0);
    }
}

// Bug: an agent whose step ended on such an edge moved as far as the walk answered; its velocity is never more than its speed.
JAGE_TEST(agents, an_agent_stepping_onto_shared_vertices_moves_no_more_than_its_speed) {
    nav::link_navigation_components();
    for (const Vec3 offset : {Vec3{0, 0, 0}, Vec3{5120, 0, -12288}}) {
        jage::ecs::World w;
        nav::TileSet set;
        JAGE_CHECK(load_moved(w, offset, set));
        const nav::Mesh& m = *nav::mesh(w, 0);
        // at 32 Hz and 2 m/s a step is 1/16 m exactly: an agent 1 m before a vertex in x or z steps onto it in its sixteenth step
        jage::sim::Simulation s(w, 32);
        std::vector<Vec3> vertices;
        for (const Edge& e : shared_edges(set)) vertices.push_back(e.a);
        std::vector<jage::ecs::Entity> all;
        const Vec3 ways[] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
        for (std::size_t i = 0; i < vertices.size() && all.size() < 2000; i += 3) {
            const Vec3 v = vertices[i], way = ways[i % 4];
            nav::NavHit start;
            const Vec3 at{v.x - way.x, v.y, v.z - way.z};
            if (!m.sample(at, nav::NavQuery{}, start) || start.point.x != at.x || start.point.z != at.z) continue;
            all.push_back(agent(w, start.point));
            nav::NavAgent& a = *w.get<nav::NavAgent>(all.back());
            a.speed = 2;
            a.acceleration = 10000;
            a.avoidance = false;
            JAGE_CHECK(nav::set_destination(w, all.back(), Vec3{v.x + way.x * 2, v.y, v.z + way.z * 2}));
        }
        std::vector<Vec3> before(all.size());
        float worst = 0;
        for (int step = 0; step < 64; ++step) {
            for (std::size_t i = 0; i < all.size(); ++i) before[i] = w.get_read<Transform>(all[i])->position;
            s.step_once();
            for (std::size_t i = 0; i < all.size(); ++i) {
                const nav::NavAgent& a = *w.get_read<nav::NavAgent>(all[i]);
                worst = std::max({worst, dist_xz(before[i], w.get_read<Transform>(all[i])->position), len_xz(a.velocity) / 32, len_xz(a.desired_velocity) / 32});
            }
        }
        // four roundings of the coordinates a step is measured in
        const float limit = 0.0625f + 4 * std::numeric_limits<float>::epsilon() * std::max(std::fabs(offset.x), std::fabs(offset.z) + 128);
        std::printf("    at (%.0f, %.0f): %zu agents stepping onto shared vertices, the longest step %.4f m of %.4f m, %llu steps refused\n", static_cast<double>(offset.x),
                    static_cast<double>(offset.z), all.size(), static_cast<double>(worst), static_cast<double>(limit), static_cast<unsigned long long>(nav::stats(w).refused_steps));
        JAGE_CHECK(all.size() > 200 && worst <= limit);
    }
}

// The game's motor of a Velocity drive, as simple as one can be: the body moves by what it is told.
void drive(jage::ecs::World& w, std::span<const jage::ecs::Entity> bodies) {
    for (const jage::ecs::Entity e : bodies) {
        const Vec3 v = w.get_read<nav::NavAgent>(e)->desired_velocity;
        Transform& t = *w.get<Transform>(e);
        t.position.x += v.x / 30;
        t.position.z += v.z / 30;
    }
}

// Bug: agents at one point with one velocity pushed each other the same way, along +x, for good.
JAGE_TEST(steering, agents_at_one_point_part_and_arrive) {
    nav::link_navigation_components();
    for (const int count : {2, 3}) {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "floor"));
        jage::sim::Simulation s(w, 30);
        std::vector<jage::ecs::Entity> all;
        for (int i = 0; i < count; ++i) {
            all.push_back(agent(w, Vec3{10, 0, 10}));
            w.get<nav::NavAgent>(all.back())->stopping_distance = 2;
            JAGE_CHECK(nav::set_destination(w, all.back(), Vec3{10, 0, 50}));
        }
        float aside = 0, apart = 1e9f;
        int steps = 0, there = 0;
        for (; steps < 600 && there < count; ++steps) {
            s.step_once();
            there = 0;
            for (const jage::ecs::Entity e : all) {
                there += w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Arrived ? 1 : 0;
                aside = std::max(aside, std::fabs(w.get_read<Transform>(e)->position.x - 10));
            }
            if (steps != 90) continue;
            for (std::size_t i = 0; i < all.size(); ++i)
                for (std::size_t k = i + 1; k < all.size(); ++k) apart = std::min(apart, dist_xz(w.get_read<Transform>(all[i])->position, w.get_read<Transform>(all[k])->position));
        }
        std::printf("    %d at one point: %d there after %d steps, %.2f m apart after 3 s, at most %.2f m aside\n", count, there, steps, static_cast<double>(apart), static_cast<double>(aside));
        JAGE_CHECK(there == count && apart >= 0.79f && aside < 4);
    }
}

// Bug: steering pushed a Velocity drive's body over the edge of the mesh, because only nav.move ends a step there.
JAGE_TEST(steering, a_crowd_on_a_platform_pushes_no_body_over_its_edge) {
    nav::link_navigation_components();
    nav::BakeTriangles g;
    d::add_quad(g, {8, 4, 8}, {8, 4, 23}, {23, 4, 23}, {23, 4, 8});
    const nav::NavSettings settings;
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(settings);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(settings, 0);
    std::string error;
    JAGE_CHECK(nav::bake_tiles(settings, 0, g, nav::tiles_touched(set.profiles[0].profile, g), set.profiles[0].tiles, error));
    jage::ecs::World w;
    JAGE_CHECK(nav::load_tile_set(w, set, error));
    jage::sim::Simulation s(w, 30);
    // 40 bodies from all over it crowd round its middle, then round each corner in turn
    std::vector<jage::ecs::Entity> all;
    for (int i = 0; i < 40; ++i) {
        all.push_back(agent(w, Vec3{9 + 1.8f * static_cast<float>(i % 8), 4, 9 + 2.9f * static_cast<float>(i / 8)}));
        nav::NavAgent& a = *w.get<nav::NavAgent>(all.back());
        a.drive = nav::NavDrive::Velocity;
        a.acceleration = 10000;
        a.speed = 2.5f;
    }
    const Vec3 goals[] = {{15.5f, 4, 15.5f}, {9, 4, 9}, {22, 4, 9}, {22, 4, 22}, {9, 4, 22}, {15.5f, 4, 15.5f}};
    float off = 0, outside = -1e9f;
    for (int i = 0; i < 1800; ++i) {
        if (i % 300 == 0)
            for (const jage::ecs::Entity e : all) JAGE_CHECK(nav::set_destination(w, e, goals[i / 300]));
        drive(w, all);
        s.step_once();
        for (const jage::ecs::Entity e : all) {
            const Vec3 at = w.get_read<Transform>(e)->position;
            off = std::max(off, dist_xz(at, w.get_read<nav::NavAgent>(e)->mesh_position));
            outside = std::max({outside, 8 - at.x, at.x - 23, 8 - at.z, at.z - 23});
        }
    }
    std::printf("    40 bodies for 60 s: at most %.4f m off the mesh, never nearer to the edge than %.2f m\n", static_cast<double>(off), static_cast<double>(-outside));
    JAGE_CHECK(off < 0.02f && outside < -0.25f);
}

// Acceptance: a closed row of standing agents holds one back for a second, then lets it through; behind the row it avoids again.
JAGE_TEST(steering, a_row_of_standing_agents_lets_one_through_after_a_second) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    for (int i = 0; i < 70; ++i) (void)agent(w, Vec3{32, 0, 0.5f + 0.9f * static_cast<float>(i)});
    const jage::ecs::Entity e = agent(w, Vec3{20, 0, 32});
    JAGE_CHECK(nav::set_destination(w, e, Vec3{50, 0, 32}));
    int held = 0, steps = 0;
    bool passed = false;
    for (; steps < 900 && w.get_read<nav::NavAgent>(e)->state != nav::NavAgentState::Arrived; ++steps) {
        s.step_once();
        const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
        held += a.stuck_time > 0 ? 1 : 0;
        passed = passed || a.passing;
    }
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    std::printf("    arrived after %d steps, held back for %d of them, passing %d then %d\n", steps, held, passed, a.passing);
    JAGE_CHECK(steps < 900 && passed && !a.passing && held >= 30 && held < 120);
}

// Acceptance: 300 NPCs path in the load-test scene (the server workload of `jage physics bench`) deterministically: 900 steps at
// 30 Hz give one hash inline and on the job system's workers, pinned on arm64.
JAGE_TEST(load, three_hundred_agents_path_deterministically) {
    constexpr std::uint64_t kPinned = 0x239527aa7725e6feull;
    d::AgentRun inline_run, jobs_run;
    std::string error;
    if (jage::jobs::started()) jage::jobs::stop();
    JAGE_CHECK(d::run_agents("workload", 300, 900, inline_run, error));
    jage::jobs::start(4);
    JAGE_CHECK(d::run_agents("workload", 300, 900, jobs_run, error));
    jage::jobs::stop();
    double sum = 0;
    for (const double us : jobs_run.step_us) sum += us;
    std::printf("    inline %016llx, %u workers %016llx; %u arrivals, %u without a path; a step %.3f ms mean on the workers\n", static_cast<unsigned long long>(inline_run.hash), 4u,
                static_cast<unsigned long long>(jobs_run.hash), jobs_run.arrivals, jobs_run.no_paths, sum / static_cast<double>(jobs_run.step_us.size()) / 1000.0);
    const std::uint32_t* st = jobs_run.states;
    std::printf("    %.0f m walked; at the end idle %u waiting %u moving %u arrived %u no path %u off the mesh %u\n", jobs_run.metres, st[0], st[1], st[2], st[3], st[4], st[5]);
    JAGE_CHECK(inline_run.hash == jobs_run.hash && inline_run.arrivals == jobs_run.arrivals);
    // they walk: about 0.8 of full pace over the run, every agent reached a destination or is on its way, none stuck off the mesh
    JAGE_CHECK(jobs_run.arrivals >= 200 && jobs_run.metres >= 300 * 3.5 * 30 * 0.8 && st[4] == 0 && st[5] == 0);
    JAGE_CHECK(jobs_run.hash == kPinned);
}

JAGE_TEST(steering, a_moving_formation_rotates_two_slots_avoids_and_stops_on_leader_loss) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation sim(w, 30);
    const auto leader = w.create();
    JAGE_CHECK(w.set(leader, Transform::from_position(10, 0, 10)));
    const auto a = agent(w, {12, 0, 4}), b = agent(w, {8, 0, 4});
    JAGE_CHECK(w.set(a, nav::NavFormation{{leader.id()}, {-2, 0, 0}}));
    JAGE_CHECK(w.set(b, nav::NavFormation{{leader.id()}, {2, 0, 0}}));
    g_no_authority = a;
    nav::set_authority(&test_authority);
    sim.step_once();
    nav::set_authority(nullptr);
    JAGE_CHECK(!w.get_read<nav::NavAgent>(a)->has_destination);
    float closest = 4;
    for (int i = 0; i < 300; ++i) {
        if (i < 90) w.get<Transform>(leader)->position.z += 0.05f;
        sim.step_once();
        closest = std::min(closest, dist_xz(w.get_read<Transform>(a)->position, w.get_read<Transform>(b)->position));
    }
    const float z = w.get_read<Transform>(leader)->position.z;
    std::printf("    formation separation %.4f m, anchor z %.4f m\n", static_cast<double>(closest), static_cast<double>(z));
    JAGE_CHECK(closest >= 0.79f);
    JAGE_CHECK(dist_xz(w.get_read<Transform>(a)->position, {8, 0, z}) < 0.05f);
    JAGE_CHECK(dist_xz(w.get_read<Transform>(b)->position, {12, 0, z}) < 0.05f);
    w.get<Transform>(leader)->rotation = {0, 1, 0, 0};
    sim.step_once();
    JAGE_CHECK(w.get_read<nav::NavAgent>(a)->destination.x == 12 && w.get_read<nav::NavAgent>(b)->destination.x == 8);
    w.destroy(leader);
    sim.step_once();
    JAGE_CHECK(!w.get_read<nav::NavAgent>(a)->has_destination && !w.get_read<nav::NavAgent>(b)->has_destination);
}

// A walking agent crosses a floating origin move in Flat and Geodetic worlds and arrives at its world destination.
JAGE_TEST(agents, a_walking_agent_arrives_across_a_floating_origin_move) {
    nav::link_navigation_components();
    for (const jage::scene::WorldSpace space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "wall"));
        jage::sim::Simulation sim(w, 30);
        const jage::core::Vec3d authored = space == jage::scene::WorldSpace::Flat ? jage::core::Vec3d{} : jage::core::geo::to_ecef({54.5, 10.5, 0});
        jage::geo::FloatingOrigin origin(sim, authored, 100000.0, space);
        const jage::ecs::Entity e = w.create<Transform, jage::scene::WorldPosition, nav::NavAgent, nav::NavPath>();
        JAGE_CHECK(jage::scene::place_root_local(w, e, Vec3{8, 0, 8}, {}));
        const Vec3 goal_authored{88, 0, 8};
        const jage::core::Vec3d goal_world = jage::scene::to_world(w, goal_authored);
        JAGE_CHECK(nav::set_destination(w, e, goal_authored));
        int walked = 0;
        for (; walked < 300; ++walked) {
            sim.step_once();
            const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
            if (a.state == nav::NavAgentState::Moving && !a.corridor.empty() && dist_xz(w.get_read<Transform>(e)->position, Vec3{8, 0, 8}) >= 12.0f) break;
        }
        JAGE_CHECK(walked < 300);
        const jage::core::Vec3d before_dest = jage::scene::to_world(w, w.get_read<nav::NavAgent>(e)->destination);
        const jage::core::Vec3d before_goal = jage::scene::to_world(w, w.get_read<nav::NavAgent>(e)->path_goal);
        const jage::core::Vec3d before_mesh = jage::scene::to_world(w, w.get_read<nav::NavAgent>(e)->mesh_position);
        const Vec3 shift_local = space == jage::scene::WorldSpace::Flat ? Vec3{600, 15, -400} : Vec3{1000, 0, -600};
        origin.request(jage::scene::to_world(w, shift_local));
        sim.step_once();
        JAGE_CHECK(origin.state().shifts == 1);
        const auto apart = [](const jage::core::Vec3d& p, const jage::core::Vec3d& q) {
            return jage::core::geo::length(jage::core::geo::sub(p, q));
        };
        const nav::NavAgent& after = *w.get_read<nav::NavAgent>(e);
        const double dest_err = apart(jage::scene::to_world(w, after.destination), before_dest);
        const double goal_err = apart(jage::scene::to_world(w, after.path_goal), before_goal);
        const double mesh_err = apart(jage::scene::to_world(w, after.mesh_position), before_mesh);
        JAGE_CHECK(dest_err < 5e-3 && goal_err < 5e-3 && mesh_err < 0.5);
        JAGE_CHECK(after.state != nav::NavAgentState::OffMesh && after.state != nav::NavAgentState::NoPath);
        int rest = 0;
        for (; rest < 1500; ++rest) {
            sim.step_once();
            if (w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::Arrived) break;
        }
        const nav::NavAgent& end = *w.get_read<nav::NavAgent>(e);
        const jage::core::Vec3d end_world = jage::scene::to_world(w, w.get_read<Transform>(e)->position);
        const double end_err = apart(end_world, goal_world);
        nav::NavHit hit;
        JAGE_CHECK(nav::sample(w, w.get_read<Transform>(e)->position, {}, hit));
        std::printf("    space=%d shifted after %d steps, arrived after %d more: dest_err=%.5f m goal_err=%.5f m end_err=%.4f m\n",
                    static_cast<int>(space), walked, rest, dest_err, goal_err, end_err);
        JAGE_CHECK(end.state == nav::NavAgentState::Arrived && !end.partial && end_err < 0.15);
    }
}
