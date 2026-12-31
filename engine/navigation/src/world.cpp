// The navigation world of an ecs::World: one mesh per profile, the tiles each unit brought, the refusal while the mesh changes (manual 47).
#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>

#include "world_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"

namespace jage::navigation {
namespace detail {
namespace {

// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unique_ptr<NavWorld>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}

void release_world(ecs::World& world) {
    Tables& t = tables();
    std::unique_ptr<NavWorld> gone;
    const std::lock_guard<std::mutex> lock(t.mutex);
    const auto it = t.map.find(&world);
    if (it == t.map.end()) return;
    gone = std::move(it->second);
    t.map.erase(it);
}

const schema::Registration g_world_hook{[] { ecs::on_world_destroy(&release_world); }};

}  // namespace

NavWorld* find_world(const ecs::World& world) {
    Tables& t = tables();
    const std::lock_guard<std::mutex> lock(t.mutex);
    const auto it = t.map.find(&world);
    return it == t.map.end() ? nullptr : it->second.get();
}

NavWorld& world_of(ecs::World& world) {
    Tables& t = tables();
    const std::lock_guard<std::mutex> lock(t.mutex);
    auto& slot = t.map[&world];
    if (slot == nullptr) slot = std::make_unique<NavWorld>();
    return *slot;
}

void apply_world_settings(ecs::World& world) {
    NavWorld* w = find_world(world);
    if (w == nullptr || w->meshes.empty()) return;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<NavSettings>()}, {}, {}, {}, false});
    apply_world_settings(*w, q);
}

void apply_world_settings(NavWorld& w, ecs::Query& q) {
    if (w.meshes.empty()) return;
    ecs::Entity first{};
    const NavSettings* row = nullptr;
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const NavSettings> rows = v.get_read<NavSettings>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && (!first.valid() || v.entities()[r].id() < first.id())) {
                first = v.entities()[r];
                row = &rows[r];
            }
    }
    const NavSettings defaults;
    const NavSettings& from = row != nullptr ? *row : defaults;
    const std::uint32_t budgets[] = {from.max_nodes, from.paths_per_tick, from.carves_per_tick};
    std::uint64_t key = core::xxh64(budgets, sizeof budgets, core::fnv1a64("jage-nav-costs"));
    for (const NavArea& a : from.areas) {
        key = core::xxh64(&a.id, sizeof a.id, key);
        key = core::xxh64(a.cost, sizeof a.cost, key);
    }
    if (key == w.costs_key) return;
    w.costs_key = key;
    w.settings.areas = from.areas;
    w.settings.max_nodes = from.max_nodes;
    w.settings.paths_per_tick = from.paths_per_tick;
    w.settings.carves_per_tick = from.carves_per_tick;
    for (const auto& m : w.meshes) m->set_costs(w.settings);
}

bool install(NavWorld& w, const NavSettings& settings, std::span<const std::uint32_t> max_tiles, std::string& error) {
    w.meshes.clear();
    w.costs_key = ~0ull;
    w.settings = settings;
    w.settings_hash = settings_hash(settings);
    for (std::uint32_t p = 0; p < profile_count(settings); ++p) {
        std::unique_ptr<Mesh> m = Mesh::create(settings, p, p < max_tiles.size() ? max_tiles[p] : 1, error);
        if (m == nullptr) { w.meshes.clear(); return false; }
        w.meshes.push_back(std::move(m));
    }
    return true;
}

MeshFrame mesh_frame(const ecs::World& world) noexcept {
    MeshFrame f;
    const scene::SceneOrigin* o = scene::find_scene_origin(world);
    if (o == nullptr) return f;
    const bool flat = o->space == scene::WorldSpace::Flat;
    const core::Vec3d authored = flat ? core::Vec3d{0, 0, 0} : (scene::authored_frame(o->space, o->frame_ecef) ? o->frame_ecef : o->ecef);
    if (o->ecef.x == authored.x && o->ecef.y == authored.y && o->ecef.z == authored.z) return f;
    f.shifted = true;
    f.rotated = !flat;
    f.to_mesh = scene::origin_map(o->space, o->ecef, authored);
    f.to_local = scene::origin_map(o->space, authored, o->ecef);
    return f;
}

// a query while tiles enter, leave or are carved would read links being written: refused with one Error
const Mesh* query_mesh(ecs::World& world, std::uint32_t profile) {
    NavWorld* w = find_world(world);
    if (w == nullptr || profile >= w->meshes.size()) {
        NavWorld& own = w != nullptr ? *w : world_of(world);
        if (!own.warned_no_mesh.exchange(true))
            core::emit(core::Severity::Warning, "navigation", "the world has no navigation mesh for profile " + std::to_string(profile) + ": a query answers NoMesh (bake the packages or the scene, manual 47)");
        return nullptr;
    }
    if (w->changing) {
        core::emit(core::Severity::Error, "navigation", "a query ran while the navigation mesh changed (a tile entering, leaving or being carved); it answers NoMesh (manual 47, \"Queries in a world\")");
        return nullptr;
    }
    return w->meshes[profile].get();
}

}  // namespace detail

namespace detail {

bool install_set(ecs::World& world, TileSet set, bool runtime, std::string& error, bool notify) {
    NavWorld& w = world_of(world);
    if (!w.unit_tiles.empty()) { error = "the world's tiles ride its residency: bake its packages instead"; return false; }
    NavSettings settings = settings_of(set);
    std::vector<std::uint32_t> counts;
    for (const TileSetProfile& p : set.profiles) counts.push_back(static_cast<std::uint32_t>(p.tiles.size()));
    if (!install(w, settings, counts, error)) return false;
    w.sources.clear();
    w.carved.clear();
    w.loaded = std::move(set);
    w.runtime = runtime;
    w.of_scene = false;
    w.settings_hash = w.loaded.settings_hash;
    w.changing = true;
    for (std::size_t p = 0; p < w.loaded.profiles.size(); ++p)
        for (BakedTile& t : w.loaded.profiles[p].tiles) {
            if (!w.meshes[p]->add_tile_copy(t.mesh_data, error)) {
                w.changing = false;
                w.meshes.clear();
                w.sources.clear();
                return false;
            }
            w.sources[SourceKey{static_cast<std::uint32_t>(p), t.z, t.x, t.layer}] = TileSource{t.layer_data, t.mesh_data, false, false};
        }
    w.changing = false;
    w.warned_no_mesh = false;
    apply_world_settings(world);
    if (notify) meshes_replaced(world);
    recarve_from_rows(world, notify);
    refresh_links(world, w, true);
    return true;
}

}  // namespace detail

bool load_tile_set(ecs::World& world, const TileSet& set, std::string& error) { return detail::install_set(world, set, false, error); }

bool has_mesh(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr && !w->meshes.empty();
}

const Mesh* mesh(const ecs::World& world, std::uint32_t profile) {
    const detail::NavWorld* w = detail::find_world(world);
    return w != nullptr && profile < w->meshes.size() ? w->meshes[profile].get() : nullptr;
}

bool sample(ecs::World& world, Vec3 point, const NavQuery& query, NavHit& out) {
    const Mesh* m = detail::query_mesh(world, query.profile);
    out = NavHit{};
    if (m == nullptr) return false;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    if (!m->sample(mf.to_mesh_point(point), query, out)) return false;
    out.point = mf.to_local_point(out.point);
    return true;
}

PathResult find_path(ecs::World& world, Vec3 from, Vec3 to, const NavQuery& query, std::span<Vec3> corners, std::span<StableId> polygons, std::span<NavPathLink> links) {
    const Mesh* m = detail::query_mesh(world, query.profile);
    if (m == nullptr) return PathResult{};
    const detail::MeshFrame mf = detail::mesh_frame(world);
    const PathResult r = m->find_path(mf.to_mesh_point(from), mf.to_mesh_point(to), query, corners, polygons, links);
    if (mf.shifted) {
        const std::size_t nc = std::min<std::size_t>(r.corners, corners.size());
        for (std::size_t i = 0; i < nc; ++i) corners[i] = mf.to_local_point(corners[i]);
        const std::size_t nl = std::min<std::size_t>(r.links, links.size());
        for (std::size_t i = 0; i < nl; ++i) {
            links[i].start = mf.to_local_point(links[i].start);
            links[i].end = mf.to_local_point(links[i].end);
        }
    }
    return r;
}

bool raycast(ecs::World& world, Vec3 from, Vec3 to, const NavQuery& query, RayResult& out) {
    const Mesh* m = detail::query_mesh(world, query.profile);
    out = RayResult{};
    if (m == nullptr) return false;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    if (!m->raycast(mf.to_mesh_point(from), mf.to_mesh_point(to), query, out)) return false;
    out.point = mf.to_local_point(out.point);
    out.normal = mf.to_local_direction(out.normal);
    return true;
}

bool random_point(ecs::World& world, const NavQuery& query, core::Rng& rng, NavHit& out) {
    const Mesh* m = detail::query_mesh(world, query.profile);
    out = NavHit{};
    if (m == nullptr) return false;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    if (!m->random_point(query, rng, out)) return false;
    out.point = mf.to_local_point(out.point);
    return true;
}

bool random_reachable_point(ecs::World& world, Vec3 from, float radius, const NavQuery& query, core::Rng& rng, NavHit& out) {
    const Mesh* m = detail::query_mesh(world, query.profile);
    out = NavHit{};
    if (m == nullptr) return false;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    if (!m->random_reachable_point(mf.to_mesh_point(from), radius, query, rng, out)) return false;
    out.point = mf.to_local_point(out.point);
    return true;
}

WorldStats stats(const ecs::World& world) {
    WorldStats s;
    const detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return s;
    s.profiles = static_cast<std::uint32_t>(w->meshes.size());
    for (const auto& m : w->meshes) {
        const MeshStats ms = m->stats();
        s.tiles += ms.tiles;
        s.polygons += ms.polygons;
        s.tile_bytes += ms.tile_bytes;
        s.full_link_pools += ms.full_link_pools;
        s.links += ms.links;
    }
    s.searches = w->searches;
    s.refused_steps = w->refused_steps;
    return s;
}

std::uint64_t state_hash(const ecs::World& world) {
    const detail::NavWorld* w = detail::find_world(world);
    std::uint64_t h = 0;
    if (w == nullptr) return h;
    for (const auto& m : w->meshes) h = h * 0x100000001b3ull ^ m->state_hash();
    return h;
}

}  // namespace jage::navigation
