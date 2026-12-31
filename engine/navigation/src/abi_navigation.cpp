// The script ABI of navigation (manual 47, "C#"): queries on a world's mesh, path requests as NavPath rows, agents and their links, outputs into caller buffers.
#include <algorithm>
#include <vector>

#include "jage/navigation/graph.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/core/rng.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::navigation {
namespace {

Vec3 vec(const float* p) { return p != nullptr ? Vec3{p[0], p[1], p[2]} : Vec3{}; }
void put(Vec3 v, float* out) {
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

// the corners of a call, grown to the largest capacity a thread asked for
std::span<Vec3> corner_scratch(std::uint32_t capacity) {
    static thread_local std::vector<Vec3> s;
    if (s.size() < capacity) s.resize(capacity);
    return {s.data(), capacity};
}
void put_corners(std::span<const Vec3> from, std::uint32_t count, float* out) {
    for (std::uint32_t i = 0; i < count; ++i) put(from[i], out + std::size_t{i} * 3);
}

NavQuery query_of(std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes) {
    NavQuery q;
    q.profile = profile;
    q.extents = vec(extents);
    q.areas = areas;
    q.max_nodes = max_nodes;
    return q;
}

std::int32_t nav_sample(JageWorld* world, const float* point, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes, float* out, std::uint64_t* polygon) {
    if (world == nullptr || point == nullptr) return 0;
    NavHit hit;
    const bool found = sample(scripting::world_of(world), vec(point), query_of(profile, extents, areas, max_nodes), hit);
    if (out != nullptr) put(hit.point, out);
    if (polygon != nullptr) *polygon = hit.polygon.value;
    return found ? 1 : 0;
}

std::uint32_t nav_find_path(JageWorld* world, const float* from, const float* to, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes, float* corners,
                            std::uint32_t capacity, std::uint32_t* result) {
    if (world == nullptr || from == nullptr || to == nullptr) return static_cast<std::uint32_t>(NavStatus::NoMesh);
    const std::span<Vec3> span = corner_scratch(corners != nullptr ? capacity : 0u);
    const PathResult r = find_path(scripting::world_of(world), vec(from), vec(to), query_of(profile, extents, areas, max_nodes), span);
    put_corners(span, r.corners, corners);
    if (result != nullptr) {
        result[0] = r.partial ? 1u : 0u;
        result[1] = r.truncated ? 1u : 0u;
        result[2] = r.corners;
        result[3] = r.polygons;
    }
    return static_cast<std::uint32_t>(r.status);
}

std::int32_t nav_raycast(JageWorld* world, const float* from, const float* to, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes, float* out, std::uint64_t* polygon) {
    if (world == nullptr || from == nullptr || to == nullptr) return 0;
    RayResult r;
    const bool walked = raycast(scripting::world_of(world), vec(from), vec(to), query_of(profile, extents, areas, max_nodes), r);
    if (out != nullptr) {
        out[0] = r.hit ? 1.0f : 0.0f;
        out[1] = r.t;
        put(r.point, out + 2);
        put(r.normal, out + 5);
    }
    if (polygon != nullptr) *polygon = r.polygon.value;
    return walked ? 1 : 0;
}

// the generator state a script holds, six words (core::RngState)
core::Rng rng_of(const std::uint64_t* generator) {
    core::RngState s;
    s.key0 = generator[0];
    s.key1 = generator[1];
    s.entity = generator[2];
    s.index = generator[3];
    s.block = generator[4];
    s.position = static_cast<std::uint32_t>(generator[5] & 3u);
    return core::Rng::from_state(s);
}
void put_rng(const core::Rng& rng, std::uint64_t* generator) {
    const core::RngState& after = rng.state();
    generator[0] = after.key0;
    generator[1] = after.key1;
    generator[2] = after.entity;
    generator[3] = after.index;
    generator[4] = after.block;
    generator[5] = after.position;
}

std::int32_t nav_random_point(JageWorld* world, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes, std::uint64_t* generator, float* out, std::uint64_t* polygon) {
    if (world == nullptr || generator == nullptr) return 0;
    core::Rng rng = rng_of(generator);
    NavHit hit;
    const bool found = random_point(scripting::world_of(world), query_of(profile, extents, areas, max_nodes), rng, hit);
    put_rng(rng, generator);
    if (out != nullptr) put(hit.point, out);
    if (polygon != nullptr) *polygon = hit.polygon.value;
    return found ? 1 : 0;
}

std::int32_t nav_random_reachable_point(JageWorld* world, const float* from, float radius, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes, std::uint64_t* generator,
                                        float* out, std::uint64_t* polygon) {
    if (world == nullptr || from == nullptr || generator == nullptr) return 0;
    core::Rng rng = rng_of(generator);
    NavHit hit;
    const bool found = random_reachable_point(scripting::world_of(world), vec(from), radius, query_of(profile, extents, areas, max_nodes), rng, hit);
    put_rng(rng, generator);
    if (out != nullptr) put(hit.point, out);
    if (polygon != nullptr) *polygon = hit.polygon.value;
    return found ? 1 : 0;
}

std::int32_t nav_request_path(JageWorld* world, std::uint64_t entity, const float* from, const float* to, std::uint32_t profile, const float* extents, std::uint64_t areas, std::uint32_t max_nodes,
                              std::uint64_t tick) {
    if (world == nullptr || from == nullptr || to == nullptr) return 0;
    return request_path(scripting::world_of(world), ecs::Entity::from_id(entity), vec(from), vec(to), query_of(profile, extents, areas, max_nodes), tick) ? 1 : 0;
}

std::int32_t nav_take_path(JageWorld* world, std::uint64_t entity, float* corners, std::uint32_t capacity, std::uint32_t* result) {
    if (world == nullptr) return 0;
    const std::span<Vec3> span = corner_scratch(corners != nullptr ? capacity : 0u);
    PathResult r;
    const bool taken = take_path(scripting::world_of(world), ecs::Entity::from_id(entity), span, r);
    put_corners(span, r.corners, corners);
    if (result != nullptr) {
        result[0] = static_cast<std::uint32_t>(r.status);
        result[1] = r.partial ? 1u : 0u;
        result[2] = r.truncated ? 1u : 0u;
        result[3] = r.corners;
        result[4] = r.polygons;
    }
    return taken ? 1 : 0;
}

std::int32_t nav_set_destination(JageWorld* world, std::uint64_t entity, const float* point) {
    if (world == nullptr || point == nullptr) return 0;
    return set_destination(scripting::world_of(world), ecs::Entity::from_id(entity), vec(point)) ? 1 : 0;
}

std::int32_t nav_warp(JageWorld* world, std::uint64_t entity, const float* point) {
    if (world == nullptr || point == nullptr) return 0;
    return warp(scripting::world_of(world), ecs::Entity::from_id(entity), vec(point)) ? 1 : 0;
}

std::int32_t nav_stop(JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    return stop(scripting::world_of(world), ecs::Entity::from_id(entity)) ? 1 : 0;
}

std::int32_t nav_bake(JageWorld* world) {
    if (world == nullptr) return 0;
    std::string error;
    if (bake_world(scripting::world_of(world), error)) return 1;
    core::emit(core::Severity::Error, "navigation", "Nav.Bake: " + error);
    return 0;
}

std::int32_t nav_complete_link(JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    return complete_link(scripting::world_of(world), ecs::Entity::from_id(entity)) ? 1 : 0;
}

std::int32_t nav_link_state(JageWorld* world, std::uint64_t entity, float* out, std::uint64_t* link, std::uint32_t* info) {
    if (world == nullptr) return 0;
    const NavAgent* a = scripting::world_of(world).get_read<NavAgent>(ecs::Entity::from_id(entity));
    const bool on = a != nullptr && a->state == NavAgentState::OnLink && !a->links.empty();
    const NavPathLink l = on ? a->links[0] : NavPathLink{};
    if (out != nullptr) {
        put(l.start, out);
        put(l.end, out + 3);
    }
    if (link != nullptr) *link = on ? l.link.id : 0;
    if (info != nullptr) {
        info[0] = static_cast<std::uint32_t>(l.kind);
        info[1] = static_cast<std::uint32_t>(l.traverse);
        info[2] = on && a->link_done ? 1u : 0u;
    }
    return on ? 1 : 0;
}

std::int32_t nav_graph(std::uint32_t kind, std::uint32_t width, const std::uint32_t* costs, std::uint32_t nodes,
                       const std::uint32_t* edges, std::uint32_t edge_count, std::uint32_t goal, std::uint32_t* next,
                       std::uint64_t* distance, std::uint32_t start, std::uint32_t turns, std::uint32_t* path,
                       std::uint32_t capacity, std::uint32_t* length) {
    if (!costs || nodes > kGraphNodes || edge_count > kGraphEdges || (edge_count && !edges) || (capacity && !path)) return 0;
    if (length && start >= nodes) return 0;
    std::vector<GraphEdge> arcs;
    arcs.reserve(edge_count);
    for (std::uint32_t i = 0; i < edge_count; ++i)
        arcs.push_back({edges[i * 3], edges[i * 3 + 1], edges[i * 3 + 2]});
    FlowField flow;
    if (!build_flow({static_cast<GraphKind>(kind), width, {costs, nodes}, arcs}, goal, flow)) return 0;
    if (next) std::copy(flow.next.begin(), flow.next.end(), next);
    if (distance) std::copy(flow.distance.begin(), flow.distance.end(), distance);
    if (length) *length = flow.path(start, {path, capacity}, turns != 0);
    return 1;
}

void fill(JageApi& t) {
    t.nav_graph = &nav_graph;
    t.nav_sample = &nav_sample;
    t.nav_find_path = &nav_find_path;
    t.nav_raycast = &nav_raycast;
    t.nav_random_point = &nav_random_point;
    t.nav_request_path = &nav_request_path;
    t.nav_take_path = &nav_take_path;
    t.nav_set_destination = &nav_set_destination;
    t.nav_warp = &nav_warp;
    t.nav_stop = &nav_stop;
    t.nav_random_reachable_point = &nav_random_reachable_point;
    t.nav_bake = &nav_bake;
    t.nav_complete_link = &nav_complete_link;
    t.nav_link_state = &nav_link_state;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::navigation
