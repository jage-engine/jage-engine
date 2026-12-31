// `jage nav bench`: the time of a search over a fixed query set, or of a step of agents, on a reference scene (manual 47, "CLI and MCP").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "scenes.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"

namespace jage::navigation::detail {
namespace {

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}

double at(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0;
    const auto i = static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1) + 0.5);
    return sorted[std::min(i, sorted.size() - 1)];
}

}  // namespace

bool run_agents(std::string_view scene, std::uint32_t agents, std::uint32_t steps, AgentRun& out, std::string& error) {
    out = AgentRun{};
    link_navigation_components();
    TileSet set;
    ecs::World world;
    if (!bake_reference(scene, set, error) || !load_tile_set(world, set, error)) return false;
    sim::Simulation simulation(world, 30);
    core::Rng rng = core::Rng::stream(1, "navigation.agents");
    // points of the region most draws reach: box tops and other islands are no start or goal
    std::vector<Vec3> corners(kMaxPathCorners);
    std::vector<Vec3> probes;
    for (int i = 0; i < 16; ++i) {
        NavHit h;
        if (!random_point(world, NavQuery{}, rng, h)) { error = "the " + std::string(scene) + " scene has no polygon to sample"; return false; }
        probes.push_back(h.point);
    }
    NavHit anchor;
    std::size_t best = 0;
    for (const Vec3& c : probes) {
        std::size_t reached = 0;
        for (const Vec3& o : probes) {
            const PathResult r = find_path(world, c, o, NavQuery{}, corners);
            reached += r.status == NavStatus::Complete && !r.partial ? 1u : 0u;
        }
        if (reached > best) { best = reached; anchor.point = c; }
    }
    const auto point = [&](Vec3& p) {
        for (int tries = 0; tries < 64; ++tries) {
            NavHit h;
            if (!random_point(world, NavQuery{}, rng, h)) return false;
            const PathResult r = find_path(world, anchor.point, h.point, NavQuery{}, corners);
            if (r.status != NavStatus::Complete || r.partial) continue;
            p = h.point;
            return true;
        }
        return false;
    };
    std::vector<ecs::Entity> list;
    for (std::uint32_t i = 0; i < agents; ++i) {
        Vec3 start{}, goal{};
        if (!point(start) || !point(goal)) { error = "the " + std::string(scene) + " scene has no polygon to sample"; return false; }
        const ecs::Entity e = world.create();
        if (!world.set(e, scene::Transform::from_position(start)) || !world.set(e, ecs::StableId{i + 1}) || !set_destination(world, e, goal)) { error = "an agent could not be made"; return false; }
        list.push_back(e);
    }
    out.step_us.reserve(steps);
    for (std::uint32_t step = 0; step < steps; ++step) {
        const core::Nanoseconds t0 = core::now();
        simulation.step_once();
        out.step_us.push_back(static_cast<double>(core::now() - t0) / 1000.0);
        for (const ecs::Entity e : list) {
            const NavAgent& a = *world.get_read<NavAgent>(e);
            out.metres += std::sqrt(static_cast<double>(a.velocity.x) * static_cast<double>(a.velocity.x) + static_cast<double>(a.velocity.z) * static_cast<double>(a.velocity.z)) / 30.0;
        }
        for (const ecs::Entity e : list) {
            const NavAgent& a = *world.get_read<NavAgent>(e);
            if (a.state != NavAgentState::Arrived && a.state != NavAgentState::NoPath && a.state != NavAgentState::OffMesh) continue;
            out.arrivals += a.state == NavAgentState::Arrived ? 1u : 0u;
            out.no_paths += a.state != NavAgentState::Arrived ? 1u : 0u;
            Vec3 goal{};
            if (point(goal)) (void)set_destination(world, e, goal);
        }
    }
    for (const ecs::Entity e : list) {
        const NavAgent& a = *world.get_read<NavAgent>(e);
        ++out.states[static_cast<std::size_t>(a.state) % std::size(out.states)];
    }
    out.hash = ecs::world_hash(world);
    return true;
}

namespace {

int agents_bench(std::span<const std::string_view> args, bool json) {
    const long agents = std::strtol(option(args, "--agents", "300").c_str(), nullptr, 10);
    const long steps = std::strtol(option(args, "--steps", "300").c_str(), nullptr, 10);
    const std::string scene = option(args, "--scene", "workload");
    if (agents < 1 || agents > 100000 || steps < 1 || steps > 100000) { std::printf("nav bench: --agents 1 to 100000, --steps 1 to 100000\n"); return 2; }
    AgentRun run;
    std::string error;
    if (!run_agents(scene, static_cast<std::uint32_t>(agents), static_cast<std::uint32_t>(steps), run, error)) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    std::vector<double> sorted = run.step_us;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (const double m : sorted) sum += m;
    const double median = at(sorted, 0.5) / 1000.0, p99 = at(sorted, 0.99) / 1000.0, mean = sum / static_cast<double>(sorted.size()) / 1000.0;
    char hash[20];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(run.hash));
    if (json) {
        using core::json::Object;
        using core::json::Value;
        const Value v(Object{{"scene", Value(scene)}, {"agents", Value(static_cast<std::int64_t>(agents))}, {"steps", Value(static_cast<std::int64_t>(steps))},
                             {"arrivals", Value(static_cast<std::int64_t>(run.arrivals))}, {"no_paths", Value(static_cast<std::int64_t>(run.no_paths))},
                             {"median_ms", Value(median)}, {"p99_ms", Value(p99)}, {"mean_ms", Value(mean)}, {"hash", Value(std::string(hash))}});
        std::printf("%s\n", core::json::write(v).c_str());
    } else {
        std::printf("nav bench: %s, %ld agents x %ld steps at 30 Hz (%u arrivals, %u without a path): a step median %.3f ms, p99 %.3f ms, mean %.3f ms; hash %s\n", scene.c_str(), agents, steps,
                    run.arrivals, run.no_paths, median, p99, mean, hash);
    }
    return 0;
}

// The rebuild of one tile from its layer with one obstacle on it, what nav.tiles does for each tile a carve reaches.
int carves_bench(std::span<const std::string_view> args, bool json) {
    const std::string scene = option(args, "--scene", "workload");
    const long carves = std::strtol(option(args, "--carves", "1000").c_str(), nullptr, 10);
    if (carves < 1 || carves > 1000000) { std::printf("nav bench: --carves 1 to 1000000\n"); return 2; }
    TileSet set;
    std::string error;
    if (!bake_reference(scene, set, error)) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    const TileSetProfile& profile = set.profiles[0];
    std::vector<double> micros;
    core::Rng rng = core::Rng::stream(1, "navigation.carves");
    std::vector<std::uint8_t> bytes;
    for (long i = 0; i < carves; ++i) {
        const BakedTile& t = profile.tiles[static_cast<std::size_t>(i) % profile.tiles.size()];
        Carve c;
        c.shape = i % 2 == 0 ? NavObstacleShape::Box : NavObstacleShape::Cylinder;
        c.center = Vec3{(static_cast<float>(t.x) + rng.uniform_f32()) * profile.profile.tile, 1, (static_cast<float>(t.z) + rng.uniform_f32()) * profile.profile.tile};
        c.half = Vec3{1, 1, 1};
        c.yaw = 360 * rng.uniform_f32();
        std::uint32_t polygons = 0;
        const core::Nanoseconds t0 = core::now();
        const bool ok = build_mesh_tile(profile.profile, t.layer_data, bytes, polygons, error, std::span<const Carve>(&c, 1));
        micros.push_back(static_cast<double>(core::now() - t0) / 1000.0);
        if (!ok) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    }
    std::sort(micros.begin(), micros.end());
    const double median = at(micros, 0.5), p99 = at(micros, 0.99);
    if (json) {
        using core::json::Object;
        using core::json::Value;
        std::printf("%s\n", core::json::write(Value(Object{{"scene", Value(scene)}, {"tiles", Value(static_cast<std::int64_t>(profile.tiles.size()))}, {"carves", Value(static_cast<std::int64_t>(carves))},
                                                           {"median_us", Value(median)}, {"p99_us", Value(p99)}})).c_str());
    } else {
        std::printf("nav bench: %s, %ld tiles rebuilt with one 2 m obstacle each on one thread: median %.2f us, p99 %.2f us\n", scene.c_str(), carves, median, p99);
    }
    return 0;
}

}  // namespace

int nav_bench(std::span<const std::string_view> args) {
    bool json = false, agents = false, carves = false;
    for (const std::string_view a : args) {
        json = json || a == "--json";
        agents = agents || a == "--agents";
        carves = carves || a == "--carves";
    }
    if (agents) return agents_bench(args, json);
    if (carves) return carves_bench(args, json);
    const std::string scene = option(args, "--scene", "bridge");
    const long searches = std::strtol(option(args, "--searches", "256").c_str(), nullptr, 10);
    const long runs = std::strtol(option(args, "--runs", "8").c_str(), nullptr, 10);
    if (searches < 1 || searches > 1000000 || runs < 1 || runs > 1000) { std::printf("nav bench: --searches 1 to 1000000, --runs 1 to 1000\n"); return 2; }
    TileSet set;
    std::string error;
    if (!bake_reference(scene, set, error)) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    std::unique_ptr<Mesh> mesh = Mesh::create(settings_of(set), 0, static_cast<std::uint32_t>(set.profiles[0].tiles.size()), error);
    if (mesh == nullptr) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    for (const BakedTile& t : set.profiles[0].tiles)
        if (!mesh->add_tile_copy(t.mesh_data, error)) { std::printf("nav bench: %s\n", error.c_str()); return 1; }
    // the query set: pairs of area-weighted points from a fixed stream
    core::Rng rng = core::Rng::stream(1, "navigation.bench");
    std::vector<Vec3> ends;
    ends.reserve(static_cast<std::size_t>(searches) * 2);
    for (long i = 0; i < searches * 2; ++i) {
        NavHit h;
        if (!mesh->random_point(NavQuery{}, rng, h)) { std::printf("nav bench: the %s scene has no polygon to sample\n", scene.c_str()); return 1; }
        ends.push_back(h.point);
    }
    std::vector<Vec3> corners(kMaxPathCorners);
    std::uint64_t complete = 0, partial = 0, polygons = 0;
    for (long i = 0; i < searches; ++i) {
        const PathResult r = mesh->find_path(ends[static_cast<std::size_t>(i) * 2], ends[static_cast<std::size_t>(i) * 2 + 1], NavQuery{}, corners);
        complete += r.status == NavStatus::Complete && !r.partial ? 1u : 0u;
        partial += r.partial ? 1u : 0u;
        polygons += r.polygons;
    }
    std::vector<double> micros;
    micros.reserve(static_cast<std::size_t>(searches * runs));
    for (long run = 0; run < runs; ++run)
        for (long i = 0; i < searches; ++i) {
            const core::Nanoseconds t0 = core::now();
            const PathResult r = mesh->find_path(ends[static_cast<std::size_t>(i) * 2], ends[static_cast<std::size_t>(i) * 2 + 1], NavQuery{}, corners);
            const core::Nanoseconds t1 = core::now();
            (void)r;
            micros.push_back(static_cast<double>(t1 - t0) / 1000.0);
        }
    std::sort(micros.begin(), micros.end());
    double sum = 0;
    for (const double m : micros) sum += m;
    const double median = at(micros, 0.5), p99 = at(micros, 0.99), mean = sum / static_cast<double>(micros.size());
    const MeshStats ms = mesh->stats();
    if (json) {
        using core::json::Object;
        using core::json::Value;
        const Value v(Object{{"scene", Value(scene)}, {"tiles", Value(static_cast<std::int64_t>(ms.tiles))}, {"polygons", Value(static_cast<std::int64_t>(ms.polygons))},
                             {"searches", Value(static_cast<std::int64_t>(searches))}, {"runs", Value(static_cast<std::int64_t>(runs))}, {"complete", Value(static_cast<std::int64_t>(complete))},
                             {"partial", Value(static_cast<std::int64_t>(partial))}, {"mean_polygons", Value(static_cast<double>(polygons) / static_cast<double>(searches))},
                             {"median_us", Value(median)}, {"p99_us", Value(p99)}, {"mean_us", Value(mean)}});
        std::printf("%s\n", core::json::write(v).c_str());
    } else {
        std::printf("nav bench: %s, %u tiles, %u polygons; %ld searches x %ld runs on one thread (%llu complete, %llu partial, %.1f polygons a path): median %.2f us, p99 %.2f us, mean %.2f us\n",
                    scene.c_str(), ms.tiles, ms.polygons, searches, runs, static_cast<unsigned long long>(complete), static_cast<unsigned long long>(partial),
                    static_cast<double>(polygons) / static_cast<double>(searches), median, p99, mean);
    }
    return 0;
}

}  // namespace jage::navigation::detail
