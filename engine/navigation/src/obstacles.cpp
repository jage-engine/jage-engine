// Obstacles carved through their rows (nav.tiles), tile rebuilds from coded layers, run-time bakes and their snapshot section (manual 47).
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>

#include "world_impl.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/water.hpp"

using NavObstacleShape = jage::navigation::NavObstacleShape;
using NavObstacle = jage::navigation::NavObstacle;
using NavSettings = jage::navigation::NavSettings;

JAGE_ENUM(NavObstacleShape, {"Cylinder", 0}, {"Box", 1});
JAGE_COMPONENT_IMPL(NavObstacle, 1) {
    b.doc("an obstacle carved into the navigation tiles under it: nav.tiles carves it when it appears, goes or moves (manual 47, \"Obstacles\")");
    JAGE_FIELD(shape).doc("Cylinder (upright) or Box (turned about +y with the entity; a tilted entity carves its box's bounds)");
    JAGE_FIELD(center).range(-1e6, 1e6).doc("offset from the entity's origin in its space");
    JAGE_FIELD(size).range(0.01, 10000).doc("Box: the full extents; Cylinder: x the diameter, y the height; scaled by the entity");
    JAGE_FIELD(move_threshold).range(0.001, 1000).doc("metres a point of the footprint moves before it is carved again");
    JAGE_FIELD(carved).read_only().doc("the tiles hold this obstacle's carve; written by navigation");
    JAGE_FIELD(refused).read_only().doc("a tile under it could not hold this carve, so no tile does; tried again when the obstacle moves; written by navigation");
    JAGE_FIELD(carved_center).read_only().doc("the carved footprint's centre in world space; written by navigation");
    JAGE_FIELD(carved_half).read_only().doc("the carved footprint's half extents (a cylinder: radius, half height, radius); written by navigation");
    JAGE_FIELD(carved_yaw).read_only().doc("the carved box's turn in degrees about +y; written by navigation");
}

namespace jage::navigation {
namespace detail {
namespace {

constexpr double kPi = 3.14159265358979323846;

// the footprint's reach from its centre in xz
float reach_of(const Carve& c) { return c.shape == NavObstacleShape::Cylinder ? c.half.x : std::sqrt(c.half.x * c.half.x + c.half.z * c.half.z); }

bool overlaps(const Carve& c, float radius, float x0, float z0, float x1, float z1) {
    const float r = reach_of(c) + radius;
    return c.center.x + r >= x0 && c.center.x - r <= x1 && c.center.z + r >= z0 && c.center.z - r <= z1;
}

Vec3 rotate(schema::Quat q, Vec3 v) {
    // v + 2 w (u x v) + 2 u x (u x v), u the vector part
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
    return Vec3{v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z), v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

// The footprint of an obstacle at its entity's pose: upright turns keep the shape, a tilted entity carves its box's bounds.
Carve footprint(const NavObstacle& o, const scene::Transform& t) {
    Carve c;
    const Vec3 s{std::fabs(t.scale.x), std::fabs(t.scale.y), std::fabs(t.scale.z)};
    const Vec3 off = rotate(t.rotation, Vec3{o.center.x * t.scale.x, o.center.y * t.scale.y, o.center.z * t.scale.z});
    c.center = Vec3{t.position.x + off.x, t.position.y + off.y, t.position.z + off.z};
    const schema::Quat q = t.rotation;
    const bool tilted = std::fabs(q.x) > 1e-4f || std::fabs(q.z) > 1e-4f;
    if (o.shape == NavObstacleShape::Cylinder && !tilted) {
        c.shape = NavObstacleShape::Cylinder;
        c.half = Vec3{0.5f * o.size.x * std::max(s.x, s.z), 0.5f * o.size.y * s.y, 0.5f * o.size.x * std::max(s.x, s.z)};
        return c;
    }
    c.shape = NavObstacleShape::Box;
    const Vec3 h = o.shape == NavObstacleShape::Cylinder ? Vec3{0.5f * o.size.x * s.x, 0.5f * o.size.y * s.y, 0.5f * o.size.x * s.z} : Vec3{0.5f * o.size.x * s.x, 0.5f * o.size.y * s.y, 0.5f * o.size.z * s.z};
    if (!tilted) {
        c.half = h;
        c.yaw = static_cast<float>(core::detmath::atan2(2.0 * (static_cast<double>(q.w) * static_cast<double>(q.y)), 1.0 - 2.0 * static_cast<double>(q.y) * static_cast<double>(q.y)) * (180.0 / kPi));
        return c;
    }
    // the bounds of the turned box
    const Vec3 ax = rotate(q, Vec3{h.x, 0, 0}), ay = rotate(q, Vec3{0, h.y, 0}), az = rotate(q, Vec3{0, 0, h.z});
    c.half = Vec3{std::fabs(ax.x) + std::fabs(ay.x) + std::fabs(az.x), std::fabs(ax.y) + std::fabs(ay.y) + std::fabs(az.y), std::fabs(ax.z) + std::fabs(ay.z) + std::fabs(az.z)};
    c.yaw = 0;
    return c;
}

// whether the footprint moved further than the threshold from the carved one: its centre, its extents, its corners by the turn
bool moved(const Carve& now, const Carve& was, float threshold) {
    if (now.shape != was.shape) return true;
    const float dx = now.center.x - was.center.x, dy = now.center.y - was.center.y, dz = now.center.z - was.center.z;
    if (dx * dx + dy * dy + dz * dz > threshold * threshold) return true;
    if (std::fabs(now.half.x - was.half.x) > threshold || std::fabs(now.half.y - was.half.y) > threshold || std::fabs(now.half.z - was.half.z) > threshold) return true;
    float turn = std::fabs(now.yaw - was.yaw);
    if (turn > 180) turn = 360 - turn;
    return now.shape == NavObstacleShape::Box && static_cast<double>(turn) * (kPi / 180.0) * static_cast<double>(reach_of(now)) > static_cast<double>(threshold);
}

Carve carve_of(const NavObstacle& o) { return Carve{o.shape, o.carved_center, o.carved_half, o.carved_yaw}; }

}  // namespace

void tiles_of(const NavWorld& w, const Carve& carve, std::vector<SourceKey>& out) {
    for (std::uint32_t p = 0; p < w.meshes.size(); ++p) {
        const float tile = w.meshes[p]->profile().tile, r = reach_of(carve) + w.meshes[p]->profile().radius;
        const std::int32_t x0 = core::saturate_cast<std::int32_t>(std::floor((carve.center.x - r) / tile)), x1 = core::saturate_cast<std::int32_t>(std::floor((carve.center.x + r) / tile));
        const std::int32_t z0 = core::saturate_cast<std::int32_t>(std::floor((carve.center.z - r) / tile)), z1 = core::saturate_cast<std::int32_t>(std::floor((carve.center.z + r) / tile));
        const double cells = (static_cast<double>(x1) - static_cast<double>(x0) + 1) * (static_cast<double>(z1) - static_cast<double>(z0) + 1);
        if (cells > static_cast<double>(w.sources.size())) {
            for (auto it = w.sources.lower_bound(SourceKey{p, z0, x0, 0}); it != w.sources.end() && std::get<0>(it->first) == p && std::get<1>(it->first) <= z1; ++it)
                if (std::get<2>(it->first) >= x0 && std::get<2>(it->first) <= x1) out.push_back(it->first);
            continue;
        }
        for (std::int64_t z = z0; z <= z1; ++z)
            for (std::int64_t x = x0; x <= x1; ++x) {
                const auto tz = static_cast<std::int32_t>(z), tx = static_cast<std::int32_t>(x);
                for (auto it = w.sources.lower_bound(SourceKey{p, tz, tx, 0}); it != w.sources.end() && std::get<0>(it->first) == p && std::get<1>(it->first) == tz && std::get<2>(it->first) == tx; ++it)
                    out.push_back(it->first);
            }
    }
}

namespace {

// Rebuilds the tiles of `keys` from their layers with every carve reaching them and swaps them in; the tiles that could not be built go
// into `failed` and keep the bytes they have.
void rebuild_tiles(ecs::World& world, NavWorld& w, std::span<const SourceKey> keys, bool notify, std::vector<SourceKey>& failed) {
    JAGE_PROFILE_ZONE("nav.carve", "navigation");
    struct Job {
        SourceKey key;
        std::vector<Carve> carves;
        std::vector<std::uint8_t> bytes;
        std::uint32_t polygons = 0;
        bool ok = true;
        std::string error;
    };
    std::vector<Job> jobs_list;
    for (const SourceKey& k : keys) {
        const auto src = w.sources.find(k);
        if (src == w.sources.end() || std::get<0>(k) >= w.meshes.size()) continue;
        const float tile = w.meshes[std::get<0>(k)]->profile().tile, radius = w.meshes[std::get<0>(k)]->profile().radius;
        const float x0 = static_cast<float>(std::get<2>(k)) * tile, z0 = static_cast<float>(std::get<1>(k)) * tile;
        Job j;
        j.key = k;
        for (const auto& [entity, c] : w.carved)
            if (overlaps(c.carve, radius, x0, z0, x0 + tile, z0 + tile)) j.carves.push_back(c.carve);
        jobs_list.push_back(std::move(j));
    }
    const auto build = [&](Job& j) {
        if (j.carves.empty()) return;
        const TileSource& src = w.sources.at(j.key);
        j.ok = build_mesh_tile(w.meshes[std::get<0>(j.key)]->profile(), src.layer, j.bytes, j.polygons, j.error, j.carves);
    };
    if (jobs_list.size() > 1 && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "nav.carve";
        d.subsystem = "navigation";
        d.count = jobs_list.size();
        d.batch = 1;
        d.fn = [&jobs_list, &build](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) build(jobs_list[i]);
        };
        d.signal = &done;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        for (Job& j : jobs_list) build(j);
    }
    std::vector<std::vector<UnitTile>> swapped(w.meshes.size());
    w.changing = true;
    for (Job& j : jobs_list) {
        const auto [p, z, x, layer] = j.key;
        const std::string name = "tile " + std::to_string(x) + "," + std::to_string(z) + " layer " + std::to_string(layer);
        if (!j.ok) {
            core::emit(core::Severity::Error, "navigation", name + ": the carve is refused: " + j.error);
            failed.push_back(j.key);
            continue;
        }
        TileSource& src = w.sources.at(j.key);
        if (j.carves.empty() && !src.carved) continue;
        Mesh& mesh = *w.meshes[p];
        (void)mesh.remove_tile(x, z, layer);
        std::string error;
        bool added = false;
        if (j.carves.empty()) added = src.in_place ? mesh.add_tile(src.mesh, error) : mesh.add_tile_copy(src.mesh, error);
        else if (!j.bytes.empty()) added = mesh.add_tile_copy(j.bytes, error);
        else added = true;  // the carve leaves no polygon: the tile stays out until the carve goes
        src.carved = !j.carves.empty();
        if (!added) core::emit(core::Severity::Error, "navigation", name + ": " + error);
        swapped[p].push_back(UnitTile{p, x, z, layer});
    }
    w.changing = false;
    core::counter("nav.carves", "navigation", static_cast<std::int64_t>(jobs_list.size()));
    if (!jobs_list.empty()) refresh_links(world, w, true);
    for (std::uint32_t p = 0; notify && p < swapped.size(); ++p)
        if (!swapped[p].empty()) tiles_changed(world, p, swapped[p], false);
}

}  // namespace

void carve_tiles(ecs::World& world, NavWorld& w, std::vector<SourceKey>& keys, std::span<const std::uint64_t> fresh, bool notify) {
    const auto tidy = [](std::vector<SourceKey>& k) {
        std::sort(k.begin(), k.end());
        k.erase(std::unique(k.begin(), k.end()), k.end());
    };
    tidy(keys);
    std::vector<SourceKey> failed;
    std::vector<std::uint64_t> refused;
    while (!keys.empty()) {
        failed.clear();
        rebuild_tiles(world, w, keys, notify, failed);
        if (failed.empty()) return;
        // a tile that cannot hold its carves refuses the ones that are new to it, else all of them; each round takes at least one away
        refused.clear();
        for (const SourceKey& k : failed) {
            const NavProfile& profile = w.meshes[std::get<0>(k)]->profile();
            const float x0 = static_cast<float>(std::get<2>(k)) * profile.tile, z0 = static_cast<float>(std::get<1>(k)) * profile.tile;
            const auto take = [&](bool any) {
                bool found = false;
                for (const auto& [entity, c] : w.carved) {
                    if (!overlaps(c.carve, profile.radius, x0, z0, x0 + profile.tile, z0 + profile.tile) || !(any || std::find(fresh.begin(), fresh.end(), entity) != fresh.end())) continue;
                    refused.push_back(entity);
                    found = true;
                }
                return found;
            };
            if (!take(false)) (void)take(true);
        }
        keys = failed;
        for (const std::uint64_t entity : refused) {
            const auto it = w.carved.find(entity);
            if (it == w.carved.end()) continue;
            tiles_of(w, it->second.carve, keys);
            w.carved.erase(it);
            if (NavObstacle* row = world.get<NavObstacle>(ecs::Entity::from_id(entity)); row != nullptr) {
                row->carved = false;
                row->refused = true;
            }
        }
        if (refused.empty()) return;
        tidy(keys);
    }
}

void recarve_from_rows(ecs::World& world, bool notify) {
    NavWorld* w = find_world(world);
    if (w == nullptr || w->meshes.empty()) return;
    std::vector<SourceKey> keys;
    for (const auto& [k, src] : w->sources)
        if (src.carved) keys.push_back(k);
    w->carved.clear();
    // a row switched off since the last run of nav.tiles still holds its carve, so it counts until that run
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<NavObstacle>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const NavObstacle> rows = v.get_read<NavObstacle>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!rows[r].carved) continue;
            w->carved[v.entities()[r].id()] = CarvedObstacle{carve_of(rows[r])};
            tiles_of(*w, carve_of(rows[r]), keys);
        }
    }
    carve_tiles(world, *w, keys, {}, notify);
}

}  // namespace detail

namespace {

using detail::CarvedObstacle;
using detail::NavWorld;
using detail::SourceKey;

struct Candidate {
    std::uint64_t stable = 0, entity = 0;
    Carve now{};
};

struct TilesState {
    ecs::World* world = nullptr;
    ecs::Query rows, settings;
    std::vector<Candidate> list;
    std::vector<std::pair<std::uint64_t, Carve>> held;  // the rows that say they are carved
    std::vector<std::uint64_t> loose, fresh;
    std::vector<SourceKey> keys;
    explicit TilesState(ecs::World& w)
        : world(&w), rows(w, ecs::QueryDesc{{ecs::type_id<NavObstacle>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}),
          settings(w, ecs::QueryDesc{{ecs::type_id<NavSettings>()}, {}, {}, {}, false}) {}
};

bool same(const Carve& a, const Carve& b) {
    return a.shape == b.shape && a.center.x == b.center.x && a.center.y == b.center.y && a.center.z == b.center.z && a.half.x == b.half.x && a.half.y == b.half.y && a.half.z == b.half.z && a.yaw == b.yaw;
}

bool finite(const Carve& c) {
    const float sum = c.center.x + c.center.y + c.center.z + c.half.x + c.half.y + c.half.z + c.yaw;
    return std::isfinite(sum);
}

scene::Transform to_mesh_transform(const scene::Transform& t, const detail::MeshFrame& mf) noexcept {
    if (!mf.shifted) return t;
    scene::Transform out = t;
    out.position = mf.to_mesh_point(t.position);
    if (mf.rotated) out.rotation = mf.to_mesh.rotation(t.rotation);
    return out;
}

// What the meshes hold follows the rows before any new carve: a carve whose row went, is switched off, lost its Transform or says
// something else leaves in this tick, outside the budget, and a row that claims a carve the meshes lack (a copied one) asks for its own.
void follow_rows(ecs::World& world, NavWorld& w, TilesState& s, const detail::MeshFrame& mf) {
    std::sort(s.held.begin(), s.held.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    s.loose.clear();
    auto row = s.held.begin();
    for (auto it = w.carved.begin(); it != w.carved.end();) {
        for (; row != s.held.end() && row->first < it->first; ++row) s.loose.push_back(row->first);
        const bool held = row != s.held.end() && row->first == it->first;
        if (held && same(row->second, it->second.carve)) {
            ++row;
            ++it;
            continue;
        }
        s.loose.push_back(it->first);
        if (held) ++row;
        detail::tiles_of(w, it->second.carve, s.keys);
        it = w.carved.erase(it);
    }
    for (; row != s.held.end(); ++row) s.loose.push_back(row->first);
    for (const std::uint64_t id : s.loose) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        NavObstacle* o = world.get<NavObstacle>(e);
        if (o == nullptr) continue;
        o->carved = false;
        const scene::Transform* t = world.get_read<scene::Transform>(e);
        if (!world.enabled(e) || t == nullptr || std::any_of(s.list.begin(), s.list.end(), [id](const Candidate& c) { return c.entity == id; })) continue;
        const Carve now = detail::footprint(*o, to_mesh_transform(*t, mf));
        const ecs::StableId* st = world.get_read<ecs::StableId>(e);
        if (finite(now)) s.list.push_back(Candidate{st != nullptr ? st->value : 0, id, now});
    }
}

void run_tiles(ecs::World& world, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("nav.tiles", "navigation");
    TilesState& s = *static_cast<TilesState*>(user);
    NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    w->next_tick = tick.step;
    detail::apply_world_settings(*w, s.settings);
    detail::refresh_links(world, *w, false);
    s.list.clear();
    s.held.clear();
    s.keys.clear();
    s.fresh.clear();
    const detail::MeshFrame mf = detail::mesh_frame(world);
    for (ecs::ChunkView& v : s.rows.chunks()) {
        const std::span<const NavObstacle> obstacles = v.get_read<NavObstacle>();
        const std::span<const scene::Transform> transforms = v.get_read<scene::Transform>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            const NavObstacle& o = obstacles[r];
            const Carve now = detail::footprint(o, to_mesh_transform(transforms[r], mf));
            if (!finite(now)) continue;
            if (o.carved) s.held.emplace_back(e.id(), detail::carve_of(o));
            if ((o.carved || o.refused) && !detail::moved(now, detail::carve_of(o), o.move_threshold)) continue;
            const ecs::StableId* st = world.get_read<ecs::StableId>(e);
            s.list.push_back(Candidate{st != nullptr ? st->value : 0, e.id(), now});
        }
    }
    follow_rows(world, *w, s, mf);
    std::sort(s.list.begin(), s.list.end(), [](const Candidate& a, const Candidate& b) { return a.stable != b.stable ? a.stable < b.stable : a.entity < b.entity; });
    const std::size_t take = std::min<std::size_t>(s.list.size(), w->settings.carves_per_tick);
    for (std::size_t i = 0; i < take; ++i) {
        const Candidate& c = s.list[i];
        NavObstacle* row = world.get<NavObstacle>(ecs::Entity::from_id(c.entity));
        if (row == nullptr) continue;
        if (const auto was = w->carved.find(c.entity); was != w->carved.end()) detail::tiles_of(*w, was->second.carve, s.keys);
        detail::tiles_of(*w, c.now, s.keys);
        w->carved[c.entity] = CarvedObstacle{c.now};
        s.fresh.push_back(c.entity);
        row->carved = true;
        row->refused = false;
        row->carved_center = c.now.center;
        row->carved_half = c.now.half;
        row->carved_yaw = c.now.yaw;
    }
    if (!s.keys.empty()) detail::carve_tiles(world, *w, s.keys, s.fresh, true);
    core::counter("nav.carves_queued", "navigation", static_cast<std::int64_t>(s.list.size() - take));
}

// ---- run-time bake -------------------------------------------------------------------------------------------------------------

Vec3 apply(const scene::Mat4& m, Vec3 p) {
    return Vec3{m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z + m.m[12], m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z + m.m[13], m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14]};
}

bool moving_body(ecs::World& world, ecs::Entity e) {
    const ecs::Entity body = physics::body_of(world, e);
    const physics::RigidBody* rb = body.valid() ? world.get_read<physics::RigidBody>(body) : nullptr;
    return rb != nullptr && rb->motion != physics::MotionType::Static;
}

void gather_world(ecs::World& world, const NavProfile& profile, BakeTriangles& g) {
    const detail::MeshFrame mf = detail::mesh_frame(world);
    const auto to_mesh = [&mf](Vec3 p) { return mf.to_mesh_point(p); };
    ecs::Query colliders(world, ecs::QueryDesc{{ecs::type_id<physics::Collider>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : colliders.chunks()) {
        const std::span<const physics::Collider> cs = v.get_read<physics::Collider>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const ecs::Entity e = v.entities()[r];
            const NavModifier* m = world.get_read<NavModifier>(e);
            const bool water = m != nullptr && m->water;
            if (!v.enabled(r) || (m != nullptr && m->ignore) || (!water && (cs[r].trigger || ((profile.layers >> (cs[r].layer & 31u)) & 1u) == 0)) || moving_body(world, e)) continue;
            std::vector<Vec3> tris;
            if (!physics::shape_triangles(world, e, tris)) continue;
            if (mf.shifted) for (Vec3& p : tris) p = to_mesh(p);
            if (water) {
                g.water.insert(g.water.end(), tris.begin(), tris.end());
                continue;
            }
            const std::uint8_t area = m != nullptr ? static_cast<std::uint8_t>(m->area & 63u) : kWalkableArea;
            for (std::size_t t = 0; t + 2 < tris.size(); t += 3) {
                const auto base = static_cast<std::uint32_t>(g.vertices.size());
                g.vertices.insert(g.vertices.end(), {tris[t], tris[t + 1], tris[t + 2]});
                g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
                g.areas.push_back(area);
            }
        }
    }
    ecs::Query volumes(world, ecs::QueryDesc{{ecs::type_id<NavModifierVolume>(), ecs::type_id<scene::LocalToWorld>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : volumes.chunks()) {
        const std::span<const NavModifierVolume> vs = v.get_read<NavModifierVolume>();
        const std::span<const scene::LocalToWorld> ms = v.get_read<scene::LocalToWorld>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const NavModifierVolume& vol = vs[r];
            const scene::Mat4& m = ms[r].value;
            BakeVolume bv;
            bv.area = static_cast<std::uint8_t>(vol.area & 63u);
            std::vector<Vec3> corners;
            if (vol.shape == NavVolumeShape::Box) {
                const float hx = vol.size.x * 0.5f, hy = vol.size.y * 0.5f, hz = vol.size.z * 0.5f;
                for (const Vec3 q : {Vec3{-hx, -hy, -hz}, Vec3{-hx, -hy, hz}, Vec3{hx, -hy, hz}, Vec3{hx, -hy, -hz}, Vec3{-hx, hy, -hz}, Vec3{-hx, hy, hz}, Vec3{hx, hy, hz}, Vec3{hx, hy, -hz}}) corners.push_back(to_mesh(apply(m, q)));
                bv.footprint.assign(corners.begin(), corners.begin() + 4);
            } else {
                for (const schema::Vec2& q : vol.points) {
                    const Vec3 base = to_mesh(apply(m, {q.x, 0, q.y}));
                    corners.push_back(base);
                    corners.push_back(to_mesh(apply(m, {q.x, vol.height, q.y})));
                    bv.footprint.push_back(base);
                }
            }
            if (bv.footprint.size() < 3) continue;
            bv.bottom = bv.top = corners[0].y;
            for (const Vec3& q : corners) { bv.bottom = std::min(bv.bottom, q.y); bv.top = std::max(bv.top, q.y); }
            g.volumes.push_back(std::move(bv));
        }
    }
    ecs::Query waters(world, ecs::QueryDesc{{ecs::type_id<water::Water>(), ecs::type_id<scene::LocalToWorld>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : waters.chunks()) {
        const std::span<const water::Water> ws = v.get_read<water::Water>();
        const std::span<const scene::LocalToWorld> ms = v.get_read<scene::LocalToWorld>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const water::Water& wt = ws[r];
            const scene::Mat4& m = ms[r].value;
            if (wt.kind == water::WaterKind::Lake) {
                if (const auto* outline = world.get_read<water::LakeOutline>(v.entities()[r])) {
                    const auto shape = water::lake_shape(*outline, {core::detmath::hypotf(m.m[0], m.m[2]), core::detmath::hypotf(m.m[8], m.m[10])});
                    for (const auto p : shape.triangles()) g.water.push_back(to_mesh(apply(m, {p.x, wt.size.y * 0.5f, p.y})));
                    continue;
                }
                const float hx = wt.size.x * 0.5f, hy = wt.size.y * 0.5f, hz = wt.size.z * 0.5f;
                const Vec3 a = to_mesh(apply(m, {-hx, hy, -hz})), b = to_mesh(apply(m, {-hx, hy, hz})), c = to_mesh(apply(m, {hx, hy, hz})), d = to_mesh(apply(m, {hx, hy, -hz}));
                g.water.insert(g.water.end(), {a, b, c, a, c, d});
                continue;
            }
            const spline::Spline* sp = world.get_read<spline::Spline>(v.entities()[r]);
            const spline::SplineSweep* sw = world.get_read<spline::SplineSweep>(v.entities()[r]);
            if (sp == nullptr || sw == nullptr) continue;
            const spline::SweepMesh mesh = spline::sweep_mesh(spline::Curve::from(*sp), spline::sweep_params(*sw));
            for (const std::uint32_t i : mesh.indices) g.water.push_back(to_mesh(apply(m, mesh.positions[i])));
        }
    }
}

// the snapshot section: the run-time tiles, the one navigation state no package or row derives
constexpr std::uint32_t kSnapshotTag = ecs::snapshot_tag("NAVT");
constexpr std::uint32_t kSnapshotVersion = 1;

bool capture_nav(const ecs::World& world, std::vector<std::uint8_t>& out, std::string&) {
    out.clear();
    const NavWorld* w = detail::find_world(world);
    if (w != nullptr && w->runtime) out = write_tile_set(w->loaded);
    return true;
}

bool check_nav(std::span<const std::uint8_t> section, std::uint32_t version, std::string& error) {
    if (section.empty()) return true;
    if (version != kSnapshotVersion) { error = "the snapshot's navigation section is of version " + std::to_string(version) + ", this build reads " + std::to_string(kSnapshotVersion); return false; }
    TileSet set;
    return read_tile_set(section, set, error);
}

void restore_nav(ecs::World& world, std::span<const std::uint8_t> section, std::uint32_t) {
    NavWorld* w = detail::find_world(world);
    std::string error;
    if (!section.empty()) {
        TileSet set;
        if (!read_tile_set(section, set, error) || !detail::install_set(world, std::move(set), true, error, false)) core::emit(core::Severity::Error, "navigation", "the snapshot's run-time tiles do not load: " + error);
        return;
    }
    if (w != nullptr && w->runtime) {
        w->meshes.clear();
        w->sources.clear();
        w->carved.clear();
        w->loaded = TileSet{};
        w->runtime = false;
        core::emit(core::Severity::Warning, "navigation", "the snapshot holds no navigation section: the run-time tiles are gone until the world is baked again");
        detail::meshes_replaced(world);
        return;
    }
    detail::recarve_from_rows(world, false);
    if (w != nullptr) detail::refresh_links(world, *w, true);
}

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<TilesState>(simulation.world());
    sim::System sys = sim::declared("nav.tiles");
    sys.main = &run_tiles;
    sys.user = state.get();
    sys.should_run = [](void* user) { return has_mesh(*static_cast<TilesState*>(user)->world); };
    std::string error;
    if (simulation.add(std::move(sys), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "navigation", "nav.tiles: " + error); return nullptr; }
    return state;
}

const schema::Registration g_systems{[] {
    sim::register_world_systems(&attach);
    ecs::register_snapshot_section(ecs::SnapshotSectionHooks{kSnapshotTag, kSnapshotVersion, &capture_nav, &check_nav, &restore_nav});
}};

}  // namespace

bool read_world_geometry(ecs::World& world, WorldGeometry& out, std::string& error) {
    out = WorldGeometry{};
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<NavSettings>()}, {}, {}, {}, false});
    ecs::Entity first{};
    NavSettings& settings = out.settings;
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && (!first.valid() || v.entities()[r].id() < first.id())) {
                first = v.entities()[r];
                settings = v.get_read<NavSettings>()[r];
            }
    if (!validate(settings, 0, error)) return false;
    for (std::uint32_t p = 0; p < profile_count(settings); ++p) gather_world(world, profile_of(settings, p), out.profiles.emplace_back());
    return true;
}

bool bake_world_tiles(ecs::World& world, TileSet& set, std::vector<MissingTile>& missing, std::string& error) {
    WorldGeometry geometry;
    return read_world_geometry(world, geometry, error) && bake_world_tiles(geometry, set, missing, error);
}

bool bake_world_tiles(const WorldGeometry& geometry, TileSet& set, std::vector<MissingTile>& missing, std::string& error, const std::atomic<bool>* stop) {
    const NavSettings& settings = geometry.settings;
    set = TileSet{};
    set.settings_hash = settings_hash(settings);
    std::size_t tiles = 0;
    for (std::uint32_t p = 0; p < geometry.profiles.size(); ++p) {
        const BakeTriangles& g = geometry.profiles[p];
        const NavProfile profile = profile_of(settings, p);
        TileSetProfile tp;
        tp.profile = profile;
        if (!bake_tiles(settings, p, g, tiles_touched(profile, g), tp.tiles, error, 0, &missing, 0, stop)) return false;
        tiles += tp.tiles.size();
        set.profiles.push_back(std::move(tp));
    }
    if (tiles == 0) { error = "the world has no static collider to bake"; return false; }
    return true;
}

bool bake_world(ecs::World& world, std::string& error) {
    JAGE_PROFILE_ZONE("nav.bake", "navigation");
    const NavWorld* existing = detail::find_world(world);
    if (existing != nullptr && !existing->unit_tiles.empty()) { error = "the world's tiles ride its residency: bake its packages (jage nav bake)"; return false; }
    TileSet set;
    std::vector<MissingTile> missing;
    if (!bake_world_tiles(world, set, missing, error)) return false;
    for (const MissingTile& m : missing) core::emit(core::Severity::Error, "navigation", "the run-time bake leaves a navigation tile out: " + m.reason);
    return detail::install_set(world, std::move(set), true, error);
}

}  // namespace jage::navigation

JAGE_SYSTEM("nav.tiles", "navigation") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::min() + 100).reads<jage::scene::Transform, NavSettings, jage::ecs::StableId, jage::scene::SceneOrigin>().writes<NavObstacle>()
        .doc("carves each obstacle that appeared, went or moved past its threshold into the tiles under it, carves_per_tick a tick in (StableId, entity) order, rebuilding the tiles on jobs and swapping them in the tick (manual 47)");
}
