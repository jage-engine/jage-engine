// The CLI twin (`jage nav`, MCP `cli.nav`) and the test-scene probes of navigation (manual 47).
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "recast.hpp"
#include "scenes.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/navigation/graph.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"

namespace jage::navigation {
namespace detail {
int nav_bench(std::span<const std::string_view> args);
}  // namespace detail
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value num(double v) { return Value(v); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value vec(Vec3 v) { return Value(Array{num(static_cast<double>(v.x)), num(static_cast<double>(v.y)), num(static_cast<double>(v.z))}); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
bool parse_vec(const std::string& text, Vec3& out) {
    const char* p = text.c_str();
    float v[3];
    for (int i = 0; i < 3; ++i) {
        char* stop = nullptr;
        v[i] = std::strtof(p, &stop);
        if (stop == p) return false;
        p = stop;
        if (i < 2) { if (*p != ',') return false; ++p; }
    }
    out = Vec3{v[0], v[1], v[2]};
    return *p == 0;
}

// --link ax,ay,az:bx,by,bz[:cost[:oneway]], each one a link of the mesh's table
bool parse_links(std::span<const std::string_view> args, std::vector<LinkDesc>& out, std::string& error) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] != "--link") continue;
        const std::string text(args[i + 1]);
        std::vector<std::string> parts;
        for (std::size_t at = 0;;) {
            const std::size_t colon = text.find(':', at);
            parts.push_back(text.substr(at, colon == std::string::npos ? std::string::npos : colon - at));
            if (colon == std::string::npos) break;
            at = colon + 1;
        }
        LinkDesc d;
        d.kind = NavLinkKind::Jump;
        d.entity = out.size() + 1;
        d.stable = d.entity;
        char* stop = nullptr;
        if (parts.size() < 2 || parts.size() > 4 || !parse_vec(parts[0], d.start) || !parse_vec(parts[1], d.end)) { error = "--link " + text + ": pass ax,ay,az:bx,by,bz[:cost[:oneway]]"; return false; }
        if (parts.size() >= 3) {
            d.cost = std::strtof(parts[2].c_str(), &stop);
            if (stop == parts[2].c_str() || *stop != 0) { error = "--link " + text + ": the cost is no number"; return false; }
        }
        if (parts.size() == 4) {
            if (parts[3] != "oneway") { error = "--link " + text + ": the fourth field is oneway"; return false; }
            d.bidirectional = false;
        }
        out.push_back(d);
    }
    return true;
}

const char* kind_name(NavLinkKind k) {
    switch (k) {
        case NavLinkKind::Jump: return "jump";
        case NavLinkKind::Ladder: return "ladder";
        case NavLinkKind::Teleport: return "teleport";
        case NavLinkKind::Custom: return "custom";
    }
    return "?";
}

// a tile set file or reference:<scene>
bool load(std::string_view source, TileSet& set, std::string& error) {
    if (source.starts_with("reference:")) return detail::bake_reference(source.substr(10), set, error);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(source, bytes)) { error = "cannot read " + std::string(source); return false; }
    return read_tile_set(bytes, set, error);
}

std::unique_ptr<Mesh> mesh_of(const TileSet& set, std::uint32_t profile, std::string& error) {
    if (profile >= set.profiles.size()) { error = "the tile set has no profile " + std::to_string(profile); return nullptr; }
    std::unique_ptr<Mesh> m = Mesh::create(settings_of(set), profile, static_cast<std::uint32_t>(set.profiles[profile].tiles.size()), error);
    if (m == nullptr) return nullptr;
    for (const BakedTile& t : set.profiles[profile].tiles)
        if (!m->add_tile_copy(t.mesh_data, error)) return nullptr;
    return m;
}

const char* status_name(NavStatus s) {
    switch (s) {
        case NavStatus::Pending: return "pending";
        case NavStatus::Complete: return "complete";
        case NavStatus::NoPath: return "no-path";
        case NavStatus::NoMesh: return "no-mesh";
    }
    return "?";
}

void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

Value profile_value(const NavProfile& p) {
    const detail::Voxels vx = detail::voxels_of(p);
    return Value(Object{{"height", num(static_cast<double>(p.height))}, {"radius", num(static_cast<double>(p.radius))}, {"climb", num(static_cast<double>(p.climb))},
                        {"slope", num(static_cast<double>(p.slope))}, {"cell", num(static_cast<double>(p.cell))}, {"cell_height", num(static_cast<double>(p.cell_height))},
                        {"tile", num(static_cast<double>(p.tile))}, {"snap", vec(p.snap)}, {"max_water_depth", num(static_cast<double>(p.max_water_depth))},
                        {"tile_voxels", whole(static_cast<std::uint64_t>(vx.size))}});
}

std::atomic<BakeCommand> g_bake_command{nullptr};

bool node_id(const Value* v, std::uint32_t& result) {
    if (!v || v->type() != core::json::Type::Int || v->as_uint() > UINT32_MAX) return false;
    result = static_cast<std::uint32_t>(v->as_uint());
    return true;
}

int graph_command(std::span<const std::string_view> args) {
    auto refuse = [](std::string_view why) {
        core::emit(core::Severity::Error, "navigation", std::string("nav graph: ") + std::string(why));
        return 2;
    };
    if (args.empty()) return refuse("expected a graph JSON file");
    std::string text;
    Value doc;
    core::json::ParseError error;
    if (!platform::read_text(std::string(args.front()), text)) return refuse("cannot read the graph");
    if (!core::json::parse(text, doc, error)) return refuse(error.message);
    const auto* name = doc.find("kind");
    const auto* nodes = doc.find("costs");
    if (!name || !nodes || nodes->type() != core::json::Type::Array || nodes->as_array().size() > kGraphNodes)
        return refuse("expected kind and an array of at most 1048576 costs");
    GraphKind kind;
    if (name->as_string() == "grid") kind = GraphKind::Grid;
    else if (name->as_string() == "hex") kind = GraphKind::Hex;
    else if (name->as_string() == "point") kind = GraphKind::Point;
    else return refuse("kind must be grid, hex or point");
    std::uint32_t width = 0, from = 0, to = 0;
    if ((doc.find("width") && !node_id(doc.find("width"), width)) || !node_id(doc.find("from"), from) ||
        !node_id(doc.find("to"), to) || from >= nodes->as_array().size()) return refuse("invalid width, from or to");
    std::vector<std::uint32_t> costs(nodes->as_array().size());
    for (std::size_t i = 0; i < costs.size(); ++i)
        if (!node_id(&nodes->as_array()[i], costs[i])) return refuse("expected unsigned node costs");
    std::vector<GraphEdge> edges;
    if (const auto* links = doc.find("edges")) {
        if (links->type() != core::json::Type::Array || links->as_array().size() > kGraphEdges) return refuse("expected an array of at most 4194304 edges");
        for (const auto& link : links->as_array()) {
            GraphEdge e{};
            if (link.type() != core::json::Type::Array || link.as_array().size() != 3 || !node_id(&link.as_array()[0], e.from) ||
                !node_id(&link.as_array()[1], e.to) || !node_id(&link.as_array()[2], e.cost)) return refuse("expected [from,to,cost] triples");
            edges.push_back(e);
        }
    }
    FlowField field;
    if (!build_flow({kind, width, costs, edges}, to, field)) return refuse("invalid graph or blocked goal");
    std::vector<std::uint32_t> path(costs.size());
    path.resize(field.path(from, path, has_flag(args, "--turns")));
    Array route;
    for (const auto id : path) route.push_back(whole(id));
    Value result(Object{{"reachable", Value(!path.empty())}, {"cost", path.empty() ? Value{} : whole(field.distance[from])}, {"path", Value(std::move(route))}});
    if (has_flag(args, "--flow")) {
        Array next, distance;
        for (const auto id : field.next) next.push_back(id == kNoHop ? Value{} : whole(id));
        for (const auto d : field.distance) distance.push_back(d == UINT64_MAX ? Value{} : whole(d));
        result.set("next", Value(std::move(next)));
        result.set("distance", Value(std::move(distance)));
    }
    print(result);
    return 0;
}

int cmd_nav(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage nav info | graph <file> [--turns] [--flow] | tile <file|reference:scene> [--out file] | path <source> --from x,y,z --to x,y,z [--link ax,ay,az:bx,by,bz[:cost[:oneway]]] | raycast <source> --from x,y,z --to x,y,z | bench [--scene name] [--searches n] [--runs n] | bench --agents n [--steps n]\n"); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    const bool json = has_flag(rest, "--json");
    if (sub == "graph") return graph_command(rest);
    if (sub == "bake") {
        const BakeCommand bake = g_bake_command.load();
        if (bake == nullptr) { std::printf("nav bake reads projects: this program has no project tools (the server profile)\n"); return 2; }
        return bake(rest);
    }
    if (sub == "bench") return detail::nav_bench(rest);
    if (sub == "info") {
        const NavSettings defaults;
        Array scenes;
        for (const std::string_view s : detail::reference_scenes()) scenes.emplace_back(Value(std::string(s)));
        const Value v(Object{{"recast", Value(recast_version())}, {"tile_set_version", whole(kTileSetVersion)}, {"settings_hash", Value(hex(settings_hash(defaults)))},
                             {"default_profile", profile_value(profile_of(defaults, 0))}, {"paths_per_tick", whole(defaults.paths_per_tick)}, {"max_nodes", whole(defaults.max_nodes)},
                             {"reference_scenes", Value(std::move(scenes))}});
        if (json) print(v);
        else std::printf("navigation: recastnavigation %s, tile set format %u, default settings %s\n", recast_version(), kTileSetVersion, hex(settings_hash(defaults)).c_str());
        return 0;
    }
    if (rest.empty() || rest[0].starts_with("--")) { std::printf("nav %.*s: name a tile set file or reference:<scene>\n", static_cast<int>(sub.size()), sub.data()); return 2; }
    TileSet set;
    std::string error;
    if (!load(rest[0], set, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (sub == "tile") {
        const std::string out = option(rest, "--out", "");
        if (!out.empty() && !platform::write_file(out, write_tile_set(set))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        Array profiles;
        for (const TileSetProfile& p : set.profiles) {
            Array tiles;
            std::uint64_t bytes = 0, polys = 0;
            for (const BakedTile& t : p.tiles) {
                bytes += t.layer_data.size() + t.mesh_data.size();
                polys += t.polygons;
                tiles.emplace_back(Value(Object{{"x", Value(static_cast<std::int64_t>(t.x))}, {"z", Value(static_cast<std::int64_t>(t.z))}, {"layer", whole(t.layer)}, {"polygons", whole(t.polygons)},
                                                {"layer_bytes", whole(t.layer_data.size())}, {"mesh_bytes", whole(t.mesh_data.size())}}));
            }
            profiles.emplace_back(Value(Object{{"profile", profile_value(p.profile)}, {"tiles", whole(p.tiles.size())}, {"polygons", whole(polys)}, {"bytes", whole(bytes)}, {"list", Value(std::move(tiles))}}));
        }
        if (json) print(Value(Object{{"settings_hash", Value(hex(set.settings_hash))}, {"digest", Value(hex(tile_set_digest(set)))}, {"profiles", Value(std::move(profiles))}}));
        else {
            std::printf("tile set %s: settings %s, %zu profiles\n", hex(tile_set_digest(set)).c_str(), hex(set.settings_hash).c_str(), set.profiles.size());
            for (std::size_t i = 0; i < set.profiles.size(); ++i) std::printf("  profile %zu: %zu tiles\n", i, set.profiles[i].tiles.size());
        }
        return 0;
    }
    if (sub != "path" && sub != "raycast") { std::printf("unknown nav command %.*s\n", static_cast<int>(sub.size()), sub.data()); return 2; }
    Vec3 from, to;
    if (!parse_vec(option(rest, "--from", ""), from) || !parse_vec(option(rest, "--to", ""), to)) { std::printf("nav %.*s: pass --from x,y,z --to x,y,z\n", static_cast<int>(sub.size()), sub.data()); return 2; }
    NavQuery q;
    q.profile = static_cast<std::uint32_t>(std::strtoul(option(rest, "--profile", "0").c_str(), nullptr, 10));
    const std::unique_ptr<Mesh> mesh = mesh_of(set, q.profile, error);
    if (mesh == nullptr) { std::printf("%s\n", error.c_str()); return 1; }
    std::vector<LinkDesc> descs;
    if (!parse_links(rest, descs, error)) { std::printf("%s\n", error.c_str()); return 2; }
    std::vector<std::uint64_t> off;
    mesh->set_links(descs, &off);
    for (const std::uint64_t e : off) std::printf("--link %llu: an end lies off the mesh; the link is inactive\n", static_cast<unsigned long long>(e));
    if (sub == "path") {
        std::vector<Vec3> corners(256);
        std::vector<NavPathLink> taken(64);
        const PathResult r = mesh->find_path(from, to, q, corners, {}, taken);
        double length = 0;
        Array list;
        for (std::uint32_t i = 0; i < r.corners; ++i) {
            list.emplace_back(vec(corners[i]));
            if (i > 0) {
                const double dx = static_cast<double>(corners[i].x - corners[i - 1].x), dy = static_cast<double>(corners[i].y - corners[i - 1].y), dz = static_cast<double>(corners[i].z - corners[i - 1].z);
                length += std::sqrt(dx * dx + dy * dy + dz * dz);
            }
        }
        Array links;
        for (std::uint32_t i = 0; i < r.links && i < taken.size(); ++i)
            links.emplace_back(Value(Object{{"link", whole(taken[i].link.id)}, {"kind", Value(kind_name(taken[i].kind))}, {"corner", whole(taken[i].corner)}, {"start", vec(taken[i].start)}, {"end", vec(taken[i].end)}}));
        if (json) print(Value(Object{{"status", Value(status_name(r.status))}, {"partial", Value(r.partial)}, {"truncated", Value(r.truncated)}, {"polygons", whole(r.polygons)}, {"length", num(length)}, {"corners", Value(std::move(list))}, {"links", Value(std::move(links))}}));
        else std::printf("%s%s: %u corners, %u polygons, %u links, %.3f m\n", status_name(r.status), r.partial ? " (partial)" : "", r.corners, r.polygons, r.links, length);
        return json || (r.status == NavStatus::Complete && !r.partial) ? 0 : 1;
    }
    RayResult r;
    if (!mesh->raycast(from, to, q, r)) { std::printf("no polygon under %g,%g,%g\n", static_cast<double>(from.x), static_cast<double>(from.y), static_cast<double>(from.z)); return 1; }
    if (json) print(Value(Object{{"hit", Value(r.hit)}, {"t", num(static_cast<double>(r.t))}, {"point", vec(r.point)}, {"normal", vec(r.normal)}, {"polygon", Value(hex(r.polygon.value))}}));
    else std::printf("%s at t %.4f: %g,%g,%g\n", r.hit ? "hit" : "clear", static_cast<double>(r.t), static_cast<double>(r.point.x), static_cast<double>(r.point.y), static_cast<double>(r.point.z));
    return 0;
}

// navigation/bake: the wall scene bakes to the same bytes twice, on one worker and on the job system
bool probe_bake() {
    TileSet a, b;
    std::string error;
    if (!detail::bake_reference("wall", a, error) || !detail::bake_reference("wall", b, error)) { core::emit(core::Severity::Error, "navigation", "bake: " + error); return false; }
    if (a.profiles[0].tiles.empty() || tile_set_digest(a) != tile_set_digest(b)) { core::emit(core::Severity::Error, "navigation", "two bakes of the wall scene differ or are empty"); return false; }
    core::set_probe_metric("tiles", a.profiles[0].tiles.size());
    core::set_probe_metric("digest", hex(tile_set_digest(a)));
    return true;
}

// navigation/path: a path from one side of the wall to the other goes round it through the gap
bool probe_path() {
    TileSet set;
    std::string error;
    if (!detail::bake_reference("wall", set, error)) { core::emit(core::Severity::Error, "navigation", "path: " + error); return false; }
    const std::unique_ptr<Mesh> mesh = mesh_of(set, 0, error);
    if (mesh == nullptr) { core::emit(core::Severity::Error, "navigation", "path: " + error); return false; }
    std::vector<Vec3> corners(64);
    const PathResult r = mesh->find_path(Vec3{8, 0, 8}, Vec3{88, 0, 8}, NavQuery{}, corners);
    if (r.status != NavStatus::Complete || r.partial || r.corners < 3) { core::emit(core::Severity::Error, "navigation", "no complete path round the wall"); return false; }
    bool through_gap = false;
    for (std::uint32_t i = 0; i < r.corners; ++i) through_gap = through_gap || corners[i].z > 24;
    if (!through_gap) { core::emit(core::Severity::Error, "navigation", "the path does not pass the gap"); return false; }
    core::set_probe_metric("corners", r.corners);
    return true;
}

bool probe_agents() {
    TileSet set;
    std::string error;
    ecs::World world;
    if (!detail::bake_reference("wall", set, error) || !load_tile_set(world, set, error)) { core::emit(core::Severity::Error, "navigation", "agents: " + error); return false; }
    sim::Simulation simulation(world, 30);
    const ecs::Entity e = world.create();
    if (!world.set(e, scene::Transform::from_position(Vec3{8, 0, 8})) || !set_destination(world, e, Vec3{88, 0, 8})) { core::emit(core::Severity::Error, "navigation", "agents: no agent"); return false; }
    bool through_gap = false;
    std::uint32_t steps = 0;
    for (; steps < 900; ++steps) {
        simulation.step_once();
        const NavAgent& a = *world.get_read<NavAgent>(e);
        through_gap = through_gap || a.mesh_position.z > 24;
        if (a.state == NavAgentState::Arrived) break;
    }
    const NavAgent& a = *world.get_read<NavAgent>(e);
    const scene::Transform& t = *world.get_read<scene::Transform>(e);
    if (a.state != NavAgentState::Arrived || !through_gap || std::fabs(t.position.x - 88) > 0.05f) { core::emit(core::Severity::Error, "navigation", "the agent did not walk round the wall to its destination"); return false; }
    core::set_probe_metric("steps", steps);
    return true;
}

bool probe_obstacle() {
    TileSet set;
    std::string error;
    ecs::World world;
    if (!detail::bake_reference("wall", set, error) || !load_tile_set(world, set, error)) { core::emit(core::Severity::Error, "navigation", "obstacle: " + error); return false; }
    sim::Simulation simulation(world, 30);
    std::vector<Vec3> corners(64);
    const auto through = [&] {
        const PathResult r = find_path(world, Vec3{8, 0, 8}, Vec3{88, 0, 8}, NavQuery{}, corners);
        return r.status == NavStatus::Complete && !r.partial;
    };
    const ecs::Entity door = world.create();
    NavObstacle o;
    o.shape = NavObstacleShape::Box;
    o.size = Vec3{4, 2, 9};
    if (!world.set(door, scene::Transform::from_position(Vec3{48, 1, 28})) || !world.set(door, o)) { core::emit(core::Severity::Error, "navigation", "obstacle: no obstacle"); return false; }
    simulation.step_once();
    const bool blocked = !through();
    world.destroy(door);
    simulation.step_once();
    if (!blocked || !through()) { core::emit(core::Severity::Error, "navigation", "an obstacle in the doorway did not block it in its tick, or the path did not return when it went"); return false; }
    core::set_probe_metric("tiles", stats(world).tiles);
    return true;
}

// navigation/link: an agent takes a one-way jump over the wall where it is cheaper than the gap, entering and leaving it once; the way
// back walks through the gap
bool probe_link() {
    TileSet set;
    std::string error;
    ecs::World world;
    if (!detail::bake_reference("wall", set, error) || !load_tile_set(world, set, error)) { core::emit(core::Severity::Error, "navigation", "link: " + error); return false; }
    sim::Simulation simulation(world, 30);
    const ecs::Entity link = world.create();
    NavLink l;
    l.start = Vec3{44, 0, 8};
    l.end = Vec3{52, 0, 8};
    l.cost = 1;
    l.bidirectional = false;
    const ecs::Entity e = world.create();
    if (!world.set(link, l) || !world.set(e, scene::Transform::from_position(Vec3{8, 0, 8})) || !set_destination(world, e, Vec3{88, 0, 8})) { core::emit(core::Severity::Error, "navigation", "link: no agent"); return false; }
    std::uint32_t entered = 0, left = 0, steps = 0;
    bool through_gap = false;
    for (; steps < 900; ++steps) {
        simulation.step_once();
        entered += static_cast<std::uint32_t>(links_entered(world).size());
        left += static_cast<std::uint32_t>(links_left(world).size());
        through_gap = through_gap || world.get_read<NavAgent>(e)->mesh_position.z > 24;
        if (world.get_read<NavAgent>(e)->state == NavAgentState::Arrived) break;
    }
    if (world.get_read<NavAgent>(e)->state != NavAgentState::Arrived || entered != 1 || left != 1 || through_gap) {
        core::emit(core::Severity::Error, "navigation", "the agent did not take the jump over the wall once to its destination");
        return false;
    }
    std::vector<Vec3> corners(64);
    std::vector<NavPathLink> links(4);
    const PathResult back = find_path(world, Vec3{88, 0, 8}, Vec3{8, 0, 8}, NavQuery{}, corners, {}, links);
    if (back.status != NavStatus::Complete || back.partial || back.links != 0) { core::emit(core::Severity::Error, "navigation", "the way back took the one-way jump"); return false; }
    core::set_probe_metric("steps", steps);
    return true;
}

}  // namespace

void set_bake_command(BakeCommand command) noexcept { g_bake_command.store(command); }

}  // namespace jage::navigation

JAGE_COMMAND("nav", "navigation", "navigation: tile sets, bakes, paths, rays and the search bench (manual 47)",
             "info [--json] | graph <file> [--turns] [--flow] [--json] | bake <project> <world or scene> [--chunk name] [--profile n] [--out dir] [--json] | tile <file|reference:scene> [--out file.jagenav] [--json] | "
             "path <file|reference:scene> --from x,y,z --to x,y,z [--profile n] [--link ax,ay,az:bx,by,bz[:cost[:oneway]]]... [--json] | raycast <file|reference:scene> --from x,y,z --to x,y,z [--profile n] [--json] | "
             "bench [--scene floor|wall|steps|bridge|workload] [--searches n] [--runs n] [--json] | bench --agents n [--steps n] [--scene name] [--json] | bench --carves n [--scene name] [--json]",
             &jage::navigation::cmd_nav, None,
             {.values = "chunk profile from to link scene searches runs agents steps carves", .paths = "out", .flags = "json turns flow"});
JAGE_TEST_SCENE_PROBE("bake", "navigation", &jage::navigation::probe_bake);
JAGE_TEST_SCENE_PROBE("path", "navigation", &jage::navigation::probe_path);
JAGE_TEST_SCENE_PROBE("agents", "navigation", &jage::navigation::probe_agents);
JAGE_TEST_SCENE_PROBE("obstacle", "navigation", &jage::navigation::probe_obstacle);
JAGE_TEST_SCENE_PROBE("link", "navigation", &jage::navigation::probe_link);
