// Path requests as NavPath rows: their schema, the request and take calls, and the system nav.requests that serves them (manual 47).
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

#include "world_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/sim/sim.hpp"

using NavStatus = jage::navigation::NavStatus;
using NavQuery = jage::navigation::NavQuery;
using NavPath = jage::navigation::NavPath;
using NavPathReady = jage::navigation::NavPathReady;
using NavSettings = jage::navigation::NavSettings;

JAGE_ENUM(NavStatus, {"Pending", 0}, {"Complete", 1}, {"NoPath", 2}, {"NoMesh", 3});
JAGE_STRUCT_IMPL(NavQuery, 1) {
    JAGE_FIELD(profile).range(0, 7).doc("the agent profile whose mesh the query reads");
    JAGE_FIELD(extents).range(0, 1000).doc("half extents in metres of the nearest-polygon box; zero: the profile's snap");
    JAGE_FIELD(areas).doc("the allowed areas, bit a for area a; 0: every area");
    JAGE_FIELD(max_nodes).range(0, 65535).doc("polygons the search may open; 0: the settings' max_nodes");
}
JAGE_COMPONENT_IMPL(NavPath, 2) {
    b.engine_owned();
    b.doc("a path request and its answer: nav.requests serves paths_per_tick rows a tick in request order (manual 47, \"Path requests\")");
    JAGE_FIELD(from).range(-1e7, 1e7).doc("the start in world space");
    JAGE_FIELD(to).range(-1e7, 1e7).doc("the goal in world space");
    JAGE_FIELD(query).doc("the profile, the nearest-polygon box, the allowed areas and the node budget");
    JAGE_FIELD(tick).doc("the tick of the request: earlier ticks are served first");
    JAGE_FIELD(status).read_only().doc("Pending until served, then Complete, NoPath or NoMesh; written by nav.requests");
    JAGE_FIELD(partial).read_only().doc("the goal was not reached: the path ends nearest to it; written by nav.requests");
    JAGE_FIELD(truncated).read_only().doc("the path has more corners than the row keeps (256); written by nav.requests");
    JAGE_FIELD(corners).read_only().doc("the corners from start to goal; written by nav.requests");
    JAGE_FIELD(polygons).read_only().doc("the stable ids of the path's polygons; written by nav.requests");
    JAGE_FIELD(links).read_only().doc("the links the path takes in order, each with its polygons, ends, link entity and entry corner; written by nav.requests");
}
JAGE_MIGRATION(NavPath, 1)(jage::core::json::Value&) {}
JAGE_EVENT_IMPL(NavPathReady, 1) {
    b.doc("nav.requests served a NavPath row: its entity, status, bits and corner count");
    JAGE_FIELD(entity);
    JAGE_FIELD(status);
    JAGE_FIELD(partial);
    JAGE_FIELD(truncated);
    JAGE_FIELD(corners);
}

namespace jage::navigation {

bool request_path(ecs::World& world, ecs::Entity entity, Vec3 from, Vec3 to, const NavQuery& query, std::uint64_t tick) {
    if (!world.alive(entity)) return false;
    for (const float f : {from.x, from.y, from.z, to.x, to.y, to.z})
        if (!std::isfinite(f)) {
            core::emit(core::Severity::Error, "navigation", "request_path: a point is not finite");
            return false;
        }
    if (tick == kCurrentTick) {
        const detail::NavWorld* w = detail::find_world(world);
        tick = w != nullptr ? w->next_tick : 0;
    }
    if (!world.has<NavPath>(entity)) {
        if (world.in_command_scope()) {
            core::emit(core::Severity::Error, "navigation", "request_path: the entity has no NavPath and a chunk call cannot add one; add the component before the step (manual 47, \"Path requests\")");
            return false;
        }
        if (!world.add(entity, ecs::type_id<NavPath>())) return false;
    }
    NavPath& p = *world.get<NavPath>(entity);
    p.from = from;
    p.to = to;
    p.query = query;
    p.tick = tick;
    p.status = NavStatus::Pending;
    p.partial = false;
    p.truncated = false;
    p.corners.clear();
    p.polygons.clear();
    p.links.clear();
    return true;
}

bool take_path(const ecs::World& world, ecs::Entity entity, std::span<Vec3> corners, PathResult& out, std::span<StableId> polygons, std::span<NavPathLink> links) {
    out = PathResult{};
    const NavPath* p = world.get_read<NavPath>(entity);
    if (p == nullptr) return false;
    out.status = p->status;
    if (p->status == NavStatus::Pending) return false;
    const std::size_t n = std::min(corners.size(), p->corners.size());
    std::copy_n(p->corners.data(), n, corners.data());
    for (std::size_t i = 0; i < polygons.size() && i < p->polygons.size(); ++i) polygons[i] = StableId{p->polygons[i]};
    for (std::size_t i = 0; i < links.size() && i < p->links.size(); ++i) links[i] = p->links[i];
    out.links = static_cast<std::uint32_t>(p->links.size());
    out.partial = p->partial;
    out.truncated = p->truncated || n < p->corners.size();
    out.corners = static_cast<std::uint32_t>(n);
    out.polygons = static_cast<std::uint32_t>(p->polygons.size());
    return true;
}

std::vector<NavPathReady> path_events(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr ? w->ready : std::vector<NavPathReady>{};
}

std::uint32_t queued_requests(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr ? w->queued : 0;
}

namespace {

struct Request {
    std::uint64_t tick = 0, stable = 0, entity = 0;
    NavPath* row = nullptr;
    const Mesh* mesh = nullptr;
};

bool before(const Request& a, const Request& b) noexcept {
    if (a.tick != b.tick) return a.tick < b.tick;
    if (a.stable != b.stable) return a.stable < b.stable;
    return a.entity < b.entity;
}

// per-thread scratch of the searches, grown once
struct Scratch {
    std::vector<Vec3> corners;
    std::vector<StableId> polygons;
    std::vector<NavPathLink> links;
};
Scratch& scratch() {
    static thread_local Scratch s;
    return s;
}

void serve(Request& q, std::uint32_t budget, const detail::MeshFrame& mf) {
    NavPath& row = *q.row;
    Scratch& s = scratch();
    if (s.corners.size() < kMaxPathCorners) s.corners.resize(kMaxPathCorners);
    if (s.polygons.size() < budget) s.polygons.resize(budget);
    if (s.links.size() < budget) s.links.resize(budget);
    PathResult r;
    if (q.mesh != nullptr)
        r = q.mesh->find_path(mf.to_mesh_point(row.from), mf.to_mesh_point(row.to), row.query, std::span<Vec3>(s.corners.data(), kMaxPathCorners), std::span<StableId>(s.polygons.data(), budget), std::span<NavPathLink>(s.links.data(), budget));
    row.status = r.status;
    row.partial = r.partial;
    row.truncated = r.truncated;
    if (mf.shifted) {
        for (std::uint32_t i = 0; i < r.corners; ++i) s.corners[i] = mf.to_local_point(s.corners[i]);
        const std::uint32_t nl = std::min(r.links, budget);
        for (std::uint32_t i = 0; i < nl; ++i) {
            s.links[i].start = mf.to_local_point(s.links[i].start);
            s.links[i].end = mf.to_local_point(s.links[i].end);
        }
    }
    row.corners.assign(s.corners.data(), s.corners.data() + r.corners);
    const std::uint32_t kept = std::min(r.polygons, budget);
    row.polygons.resize(kept);
    for (std::uint32_t i = 0; i < kept; ++i) row.polygons[i] = s.polygons[i].value;
    row.links.assign(s.links.data(), s.links.data() + std::min(r.links, budget));
}

struct RequestsState {
    ecs::World* world = nullptr;
    ecs::Query rows, settings;
    std::vector<Request> pending;
    explicit RequestsState(ecs::World& w) : world(&w), rows(w, ecs::QueryDesc{{ecs::type_id<NavPath>()}, {}, {}, {}, false}), settings(w, ecs::QueryDesc{{ecs::type_id<NavSettings>()}, {}, {}, {}, false}) {}
};

void run_requests(ecs::World& world, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("nav.requests", "navigation");
    RequestsState& state = *static_cast<RequestsState*>(user);
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    detail::apply_world_settings(*w, state.settings);
    detail::refresh_links(world, *w, false);
    w->next_tick = tick.step + 1;
    state.pending.clear();
    for (ecs::ChunkView& v : state.rows.chunks()) {
        const std::span<const ecs::Entity> entities = v.entities();
        const std::span<const NavPath> paths = v.get_read<NavPath>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r) || paths[r].status != NavStatus::Pending) continue;
            const ecs::StableId* stable = world.get_read<ecs::StableId>(entities[r]);
            state.pending.push_back(Request{paths[r].tick, stable != nullptr ? stable->value : 0, entities[r].id(), nullptr, nullptr});
        }
    }
    const std::size_t serve_count = std::min<std::size_t>(state.pending.size(), w->settings.paths_per_tick);
    std::partial_sort(state.pending.begin(), state.pending.begin() + static_cast<std::ptrdiff_t>(serve_count), state.pending.end(), before);
    w->queued = static_cast<std::uint32_t>(state.pending.size() - serve_count);
    core::counter("nav.queued_requests", "navigation", static_cast<std::int64_t>(w->queued));
    core::counter("nav.searches", "navigation", static_cast<std::int64_t>(serve_count));
    w->ready.clear();
    if (serve_count == 0) return;
    for (std::size_t i = 0; i < serve_count; ++i) {
        Request& q = state.pending[i];
        q.row = world.get<NavPath>(ecs::Entity::from_id(q.entity));
        q.mesh = detail::query_mesh(world, q.row->query.profile);
    }
    const std::uint32_t budget = std::max<std::uint32_t>(2, w->settings.max_nodes);
    const detail::MeshFrame mf = detail::mesh_frame(world);
    const auto run = [&state, budget, mf](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            Request& q = state.pending[i];
            serve(q, std::min<std::uint32_t>(kMaxSearchNodes, std::max<std::uint32_t>(budget, q.row->query.max_nodes)), mf);
        }
    };
    if (serve_count > 1 && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "nav.requests";
        d.subsystem = "navigation";
        d.count = serve_count;
        d.batch = 1;
        d.fn = run;
        d.signal = &done;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        run(0, serve_count);
    }
    w->searches += serve_count;
    for (std::size_t i = 0; i < serve_count; ++i) {
        const NavPath& row = *state.pending[i].row;
        w->ready.push_back(NavPathReady{schema::EntityRef{state.pending[i].entity}, row.status, row.partial, row.truncated, static_cast<std::uint32_t>(row.corners.size())});
    }
}

}  // namespace
}  // namespace jage::navigation

JAGE_SYSTEM("nav.requests", "navigation") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::max() - 104).reads<NavSettings, jage::ecs::StableId, jage::scene::SceneOrigin>().writes<NavPath>()
        .doc("serves paths_per_tick NavPath requests a tick in (request tick, StableId, entity) order on jobs and records a NavPathReady for each, which path_events polls (manual 47)");
}

namespace jage::navigation {
namespace {

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<RequestsState>(simulation.world());
    sim::System requests = sim::declared("nav.requests");
    requests.main = &run_requests;
    requests.user = state.get();
    requests.should_run = [](void* user) { return has_mesh(*static_cast<RequestsState*>(user)->world); };
    std::string error;
    if (simulation.add(std::move(requests), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "navigation", "nav.requests: " + error); return nullptr; }
    return state;
}

const schema::Registration g_systems{[] { sim::register_world_systems(&attach); }};

}  // namespace
}  // namespace jage::navigation
