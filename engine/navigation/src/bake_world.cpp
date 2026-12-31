// The section baker: a unit's navigation tiles from its own and its neighbours' colliders, modifiers and water, through the derivation
// cache and the project's cache server (manual 47, "Per chunk on streaming"). jage_navigation_assets registers it.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "recast.hpp"
#include "scene_tiles.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/water.hpp"

namespace jage::navigation {
namespace {

using core::json::Value;

Vec3 apply(const scene::Mat4& m, Vec3 p) {
    return Vec3{m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3), m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3),
                m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3)};
}

template <typename T> bool component_of(const scene::Entity& e, std::string_view name, T& out) {
    const auto it = e.components.find(std::string(name));
    const schema::Type* t = schema::find_type(name);
    if (it == e.components.end() || t == nullptr) return false;
    std::vector<schema::Issue> issues;
    return schema::from_json(*t, it->second, &out, issues, scene::scene_ref_codec());
}

bool world_settings(const streaming::BakeWorld& world, NavSettings& out, bool& present) {
    present = false;
    const scene::Document* doc = world.world_document();
    if (doc == nullptr) return false;
    return detail::document_settings(*doc, out, present);
}

double border_metres(const NavSettings& s) {
    double b = 0;
    for (std::uint32_t p = 0; p < profile_count(s); ++p) {
        const NavProfile q = profile_of(s, p);
        b = std::max(b, static_cast<double>(detail::voxels_of(q).border) * static_cast<double>(q.cell));
    }
    return b;
}

struct Box2 {
    double x0 = 0, z0 = 0, x1 = 0, z1 = 0;
};

// the xz box a unit's tiles cover: a grid chunk's cell, a graph chunk's bounds
Box2 unit_box(const streaming::WorldIndex& index, std::uint32_t unit) {
    const std::uint32_t c = index.unit_chunk(unit);
    const streaming::ChunkRecord& r = index.record(c);
    const streaming::GridLookup& g = index.grid();
    if (index.is_graph(c)) return Box2{static_cast<double>(r.min[0]), static_cast<double>(r.min[2]), static_cast<double>(r.max[0]), static_cast<double>(r.max[2])};
    return Box2{g.origin_x + g.cell * r.x, g.origin_z + g.cell * r.z, g.origin_x + g.cell * (r.x + 1), g.origin_z + g.cell * (r.z + 1)};
}

// Drops the triangles, water and volumes whose xz bounds miss the band a unit's tiles read.
void keep_band(BakeTriangles& g, const Box2& band) {
    const auto misses = [&](const Vec3* v, std::size_t n) {
        float x0 = v[0].x, x1 = v[0].x, z0 = v[0].z, z1 = v[0].z;
        for (std::size_t i = 1; i < n; ++i) { x0 = std::min(x0, v[i].x); x1 = std::max(x1, v[i].x); z0 = std::min(z0, v[i].z); z1 = std::max(z1, v[i].z); }
        return static_cast<double>(x1) < band.x0 || static_cast<double>(x0) > band.x1 || static_cast<double>(z1) < band.z0 || static_cast<double>(z0) > band.z1;
    };
    BakeTriangles kept;
    for (std::size_t t = 0; t + 2 < g.indices.size(); t += 3) {
        const Vec3 tri[3] = {g.vertices[g.indices[t]], g.vertices[g.indices[t + 1]], g.vertices[g.indices[t + 2]]};
        if (misses(tri, 3)) continue;
        const auto base = static_cast<std::uint32_t>(kept.vertices.size());
        kept.vertices.insert(kept.vertices.end(), tri, tri + 3);
        kept.indices.insert(kept.indices.end(), {base, base + 1, base + 2});
        kept.areas.push_back(g.areas.empty() ? kWalkableArea : g.areas[t / 3]);
    }
    for (std::size_t t = 0; t + 2 < g.water.size(); t += 3)
        if (!misses(&g.water[t], 3)) kept.water.insert(kept.water.end(), g.water.begin() + static_cast<std::ptrdiff_t>(t), g.water.begin() + static_cast<std::ptrdiff_t>(t + 3));
    for (BakeVolume& v : g.volumes)
        if (!v.footprint.empty() && !misses(v.footprint.data(), v.footprint.size())) kept.volumes.push_back(std::move(v));
    g = std::move(kept);
}

// A collider that stands still and blocks: no trigger, a layer the profile reads, no moving body of its own or of an ancestor. One marked
// as water only has to stand still.
bool static_collider(ecs::World& world, ecs::Entity e, const NavProfile& profile, bool water) {
    const physics::Collider* c = world.get_read<physics::Collider>(e);
    if (c == nullptr || (!water && (c->trigger || ((profile.layers >> (c->layer & 31u)) & 1u) == 0))) return false;
    const ecs::Entity body = physics::body_of(world, e);
    const physics::RigidBody* rb = body.valid() ? world.get_read<physics::RigidBody>(body) : nullptr;
    return rb == nullptr || rb->motion == physics::MotionType::Static;
}

}  // namespace

std::vector<std::uint32_t> reading_units(const streaming::BakeWorld& world, std::uint32_t unit, double border) {
    const streaming::WorldIndex& index = world.index();
    std::vector<std::uint32_t> out;
    if (unit >= index.chunk_count() || !index.unit_present(unit)) return out;
    if (index.is_graph(unit)) return {unit};
    const Box2 b = unit_box(index, unit);
    const Box2 grown{b.x0 - border, b.z0 - border, b.x1 + border, b.z1 + border};
    for (std::uint32_t r = 0; r < index.grid_chunk_count(); ++r) {
        if (!index.unit_present(r)) continue;
        const Box2 rb = unit_box(index, r);
        const streaming::ChunkRecord& rec = index.record(r);
        const bool cell = rb.x0 < grown.x1 && rb.x1 > grown.x0 && rb.z0 < grown.z1 && rb.z1 > grown.z0;
        const bool content = static_cast<double>(rec.min[0]) < grown.x1 && static_cast<double>(rec.max[0]) > grown.x0 && static_cast<double>(rec.min[2]) < grown.z1 && static_cast<double>(rec.max[2]) > grown.z0;
        if (cell || content) out.push_back(r);
    }
    return out;
}

bool gather_unit(const streaming::BakeUnit& u, const NavProfile& profile, BakeTriangles& g, std::string& error) {
    // NavModifier by stable id of the entity that carries it
    std::map<std::uint64_t, NavModifier> modified;
    for (const scene::LocalId id : u.expanded.all()) {
        const scene::Entity* e = u.expanded.find(id);
        NavModifier m;
        if (e != nullptr && e->stable != 0 && component_of(*e, "NavModifier", m)) modified[e->stable] = m;
    }
    const auto add_triangles = [&](const physics::PreparedBlock& block, std::uint8_t area, bool water = false) {
        std::vector<Vec3> tris;
        std::vector<std::uint8_t> layers;
        if (!physics::prepared_block_triangles(block, tris, layers)) return;
        if (water) {
            g.water.insert(g.water.end(), tris.begin(), tris.end());
            return;
        }
        for (std::size_t t = 0; t < layers.size(); ++t) {
            if (((profile.layers >> (layers[t] & 31u)) & 1u) == 0) continue;
            const auto base = static_cast<std::uint32_t>(g.vertices.size());
            g.vertices.insert(g.vertices.end(), {tris[t * 3], tris[t * 3 + 1], tris[t * 3 + 2]});
            g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
            g.areas.push_back(area);
        }
    };
    std::vector<physics::StaticRecord> records;
    physics::StaticBlockDesc desc;
    streaming::static_block_desc(u.view, u.unit, records, desc);
    // the block as the residency makes it: restored from the saved shapes, the terrain among them
    physics::PreparedBlock whole;
    bool restored = false;
    if ((!records.empty() || u.view.header.samples != 0) && !streaming::prepare_package_block(u.view, u.unit, whole, restored, error)) return false;
    std::vector<physics::StaticRecord> plain;
    std::set<std::uint64_t> statics;
    for (const physics::StaticRecord& r : records) {
        statics.insert(r.stable_id);
        const auto m = modified.find(r.stable_id);
        if (m == modified.end()) { plain.push_back(r); continue; }
        if (m->second.ignore) continue;
        physics::StaticBlockDesc one = desc;
        one.records = std::span<const physics::StaticRecord>(&r, 1);
        one.terrain = physics::StaticTerrain{};
        physics::PreparedBlock block;
        if (!physics::prepare_static_block(one, block, error)) return false;
        add_triangles(block, static_cast<std::uint8_t>(m->second.area & 63u), m->second.water);
    }
    if (plain.size() == records.size()) {
        add_triangles(whole, kWalkableArea);
    } else {
        desc.records = plain;
        physics::PreparedBlock kept;
        if (!physics::prepare_static_block_keeping_terrain(desc, whole, kept, error)) return false;
        add_triangles(kept, kWalkableArea);
    }
    gather_document(u.expanded, statics, profile, g);
    return true;
}

void gather_document(const scene::Document& expanded, const std::set<std::uint64_t>& statics, const NavProfile& profile, BakeTriangles& g) {
    // entity rows with a static collider, water surfaces and modifier volumes, from the expanded document
    const physics::MeshHold meshes(scene::document_asset_ids(expanded));
    ecs::World bake;
    physics::mark_bake_world(bake, true);
    const scene::Instantiated made = scene::instantiate(expanded, bake);
    csg::update(bake, true);
    csg::update_combines(bake, true);
    physics::sync(bake);
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        if (e == nullptr) continue;
        const scene::Mat4 world = scene::document_world_matrix(expanded, id);
        const auto made_it = made.entities.find(id);
        if (e->components.contains("Collider") && !statics.contains(e->stable) && made_it != made.entities.end()) {
            NavModifier m;
            const bool has_mod = component_of(*e, "NavModifier", m);
            std::vector<Vec3> tris;
            if (!(has_mod && m.ignore) && static_collider(bake, made_it->second, profile, m.water) && physics::shape_triangles(bake, made_it->second, tris)) {
                if (m.water) g.water.insert(g.water.end(), tris.begin(), tris.end());
                const std::uint8_t area = has_mod ? static_cast<std::uint8_t>(m.area & 63u) : kWalkableArea;
                for (std::size_t t = 0; !m.water && t + 2 < tris.size(); t += 3) {
                    const auto base = static_cast<std::uint32_t>(g.vertices.size());
                    g.vertices.insert(g.vertices.end(), {tris[t], tris[t + 1], tris[t + 2]});
                    g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
                    g.areas.push_back(area);
                }
            }
        }
        water::Water w;
        if (component_of(*e, "Water", w)) {
            if (w.kind == water::WaterKind::Lake) {
                water::LakeOutline outline;
                if (component_of(*e, "LakeOutline", outline)) {
                    const auto shape = water::lake_shape(outline, {core::detmath::hypotf(world.m[0], world.m[2]), core::detmath::hypotf(world.m[8], world.m[10])});
                    for (const auto point : shape.triangles()) g.water.push_back(apply(world, {point.x, w.size.y / 2, point.y}));
                    continue;
                }
                const float hx = w.size.x * 0.5f, hy = w.size.y * 0.5f, hz = w.size.z * 0.5f;
                const Vec3 a = apply(world, {-hx, hy, -hz}), b = apply(world, {-hx, hy, hz}), c = apply(world, {hx, hy, hz}), d = apply(world, {hx, hy, -hz});
                g.water.insert(g.water.end(), {a, b, c, a, c, d});
            } else {
                spline::Spline sp;
                spline::SplineSweep sweep;
                if (component_of(*e, "Spline", sp) && component_of(*e, "SplineSweep", sweep)) {
                    const spline::SweepParams params = spline::sweep_params(sweep);
                    const spline::Curve curve = spline::Curve::from(sp);
                    const std::shared_ptr<const water::RiverFalls> falls = made_it != made.entities.end() ? water::falls_of(bake, made_it->second) : nullptr;
                    if (falls == nullptr) {
                        const spline::SweepMesh mesh = spline::sweep_mesh(curve, params);
                        for (const std::uint32_t i : mesh.indices) g.water.push_back(apply(world, mesh.positions[i]));
                    } else {
                        for (const std::vector<spline::Frame>& reach : water::river_stretches(*falls)) {
                            const spline::SweepMesh mesh = spline::sweep_rings(curve, params, reach);
                            for (const std::uint32_t i : mesh.indices) g.water.push_back(apply(world, mesh.positions[i]));
                        }
                    }
                }
            }
        }
        NavModifierVolume v;
        if (component_of(*e, "NavModifierVolume", v)) {
            BakeVolume bv;
            bv.area = static_cast<std::uint8_t>(v.area & 63u);
            std::vector<Vec3> corners;
            if (v.shape == NavVolumeShape::Box) {
                const float hx = v.size.x * 0.5f, hy = v.size.y * 0.5f, hz = v.size.z * 0.5f;
                for (const Vec3 q : {Vec3{-hx, -hy, -hz}, Vec3{-hx, -hy, hz}, Vec3{hx, -hy, hz}, Vec3{hx, -hy, -hz}, Vec3{-hx, hy, -hz}, Vec3{-hx, hy, hz}, Vec3{hx, hy, hz}, Vec3{hx, hy, -hz}}) corners.push_back(apply(world, q));
                bv.footprint.assign(corners.begin(), corners.begin() + 4);
            } else {
                for (const schema::Vec2& q : v.points) {
                    corners.push_back(apply(world, {q.x, 0, q.y}));
                    corners.push_back(apply(world, {q.x, v.height, q.y}));
                    bv.footprint.push_back(apply(world, {q.x, 0, q.y}));
                }
            }
            if (bv.footprint.size() >= 3) {
                bv.bottom = corners[0].y;
                bv.top = corners[0].y;
                for (const Vec3& q : corners) { bv.bottom = std::min(bv.bottom, q.y); bv.top = std::max(bv.top, q.y); }
                g.volumes.push_back(std::move(bv));
            }
        }
    }
}

core::Sha256 tile_key(const streaming::BakeWorld& world, std::uint32_t unit) {
    NavSettings settings;
    bool present = false;
    core::Sha256Stream h;
    h.update(kBakeRules);
    if (!world_settings(world, settings, present) || !present) return h.finish();
    h.update(recast_version());
    const std::uint64_t format = physics::static_block_format(), shash = settings_hash(settings);
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&format), sizeof format));
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&shash), sizeof shash));
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&unit), sizeof unit));
    h.update("river falls 1");  // how a river's steep drops are read as water
    h.update(world.grid().key);
    const double grid[3] = {world.grid().origin_x, world.grid().origin_z, world.grid().cell};
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(grid), sizeof grid));
    const core::Sha256 doc = world.world_digest(), always = world.built().world_uses;
    h.update(std::span<const std::uint8_t>(doc.bytes.data(), 32));
    h.update(std::span<const std::uint8_t>(always.bytes.data(), 32));
    // the results of its CSG and what its bodies start as, for a set that holds any
    const auto add_csg = [&h, &built = world.built()](std::size_t at) {
        if (at >= built.csg.size() || built.csg[at] == 0) return;
        h.update("csg 1");
        if (at < built.csg_mesh_digests.size()) h.update(std::span<const std::uint8_t>(built.csg_mesh_digests[at].bytes.data(), 32));
    };
    add_csg(world.index().unit_count());
    // the tiles read the neighbours' baked packages: streaming's bake rules and server schema are part of them
    const core::Sha256 context = streaming::bake_context(world.grid(), streaming::server_schema_fingerprint());
    h.update(std::span<const std::uint8_t>(context.bytes.data(), 32));
    for (const std::uint32_t r : reading_units(world, unit, border_metres(settings))) {
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&r), sizeof r));
        if (r < world.built().digests.size()) h.update(std::span<const std::uint8_t>(world.built().digests[r].bytes.data(), 32));
        if (r < world.built().uses.size()) h.update(std::span<const std::uint8_t>(world.built().uses[r].bytes.data(), 32));
        if (r < world.built().mesh_digests.size()) h.update(std::span<const std::uint8_t>(world.built().mesh_digests[r].bytes.data(), 32));  // its colliders' meshes
        if (r < world.built().enabled.size() && world.built().enabled[r] != 0) h.update("enabled " + std::to_string(streaming::kEnabledRules));
        add_csg(r);
    }
    return h.finish();
}

bool bake_unit_tiles(const streaming::BakeWorld& world, std::uint32_t unit, TileSet& out, bool& present, std::vector<MissingTile>& missing, std::string& error) {
    JAGE_PROFILE_ZONE("nav.bake", "navigation");
    out = TileSet{};
    NavSettings settings;
    if (!world_settings(world, settings, present)) { error = "the world's NavSettings do not load"; return false; }
    const streaming::WorldIndex& index = world.index();
    if (!present || unit >= index.chunk_count() || !index.unit_present(unit)) return true;
    const streaming::GridLookup& gl = index.grid();
    if (!validate(settings, gl.cell, error)) return false;
    out.settings_hash = settings_hash(settings);
    // a graph chunk bakes its own geometry alone on its own stack of layers and joins the others at its doors
    const bool graph = index.is_graph(unit);
    const std::uint32_t ordinal = graph ? unit - index.grid_chunk_count() : 0;
    if (graph && ordinal >= kMaxGraphChunks) { error = "graph chunk " + index.unit_name(unit) + " is graph chunk " + std::to_string(ordinal + 1) + ", more than the " + std::to_string(kMaxGraphChunks) + " the stable ids hold"; return false; }
    const std::uint32_t layer_base = graph ? (ordinal + 1) * kLayersPerStack : 0;
    const std::vector<std::uint32_t> readers = reading_units(world, unit, border_metres(settings));
    const Box2 box = unit_box(index, unit);
    // the always-loaded set: the world document's own objects, read by every unit they reach
    const scene::Document* always = graph ? nullptr : world.always_loaded();
    const double border = border_metres(settings);
    const Box2 band{box.x0 - border, box.z0 - border, box.x1 + border, box.z1 + border};
    for (std::uint32_t p = 0; p < profile_count(settings); ++p) {
        const NavProfile profile = profile_of(settings, p);
        const double tile = static_cast<double>(profile.tile);
        const double ox = gl.origin_x / tile, oz = gl.origin_z / tile;
        if (std::floor(ox) != ox || std::floor(oz) != oz) { error = "profile " + std::to_string(p) + ": the world's origin is not on its " + std::to_string(profile.tile) + " m tile grid"; return false; }
        BakeTriangles g;
        for (const std::uint32_t r : readers) {
            const streaming::BakeUnit* u = world.unit(r, error);
            if (u == nullptr) { error = "unit " + index.unit_name(r) + ": " + error; return false; }
            if (!gather_unit(*u, profile, g, error)) { error = "unit " + index.unit_name(r) + ": " + error; return false; }
        }
        if (always != nullptr) gather_document(*always, {}, profile, g);
        keep_band(g, band);
        std::vector<TileKey> keys;
        const std::int32_t x0 = core::saturate_cast<std::int32_t>(std::floor(box.x0 / tile)), x1 = core::saturate_cast<std::int32_t>(std::ceil(box.x1 / tile));
        const std::int32_t z0 = core::saturate_cast<std::int32_t>(std::floor(box.z0 / tile)), z1 = core::saturate_cast<std::int32_t>(std::ceil(box.z1 / tile));
        for (std::int32_t z = z0; z < z1; ++z)
            for (std::int32_t x = x0; x < x1; ++x) keys.push_back(TileKey{x, z});
        TileSetProfile tp;
        tp.profile = profile;
        if (!bake_tiles(settings, p, g, keys, tp.tiles, error, 1, &missing, layer_base)) return false;
        out.profiles.push_back(std::move(tp));
    }
    return true;
}

namespace {

core::Sha256 section_key(const streaming::BakeWorld& world, std::uint32_t unit) { return tile_key(world, unit); }

bool section_bake(const streaming::BakeWorld& world, std::uint32_t unit, std::vector<std::uint8_t>& section, std::string& error) {
    section.clear();
    NavSettings settings;
    bool present = false;
    if (!world_settings(world, settings, present)) { error = "the world's NavSettings do not load"; return false; }
    if (!present || unit >= world.index().chunk_count()) return true;
    const core::Sha256 key = tile_key(world, unit);
    const std::string root(world.project().folder());
    assets::DerivationCache cache(platform::join(root, "cache/derived"), assets::cache_server_for_project(root), assets::derivation_cache_max_bytes_for_project(root));
    std::string why;
    std::vector<MissingTile> missing;
    std::vector<std::uint8_t> partial;
    const bool ok = cache.derive(key, [&](std::vector<std::uint8_t>& bytes) {
        TileSet set;
        bool here = false;
        if (!bake_unit_tiles(world, unit, set, here, missing, why)) return false;
        if (set.profiles.empty()) bytes.clear();
        else bytes = write_tile_set(set);
        if (missing.empty()) return true;
        // the cache keeps no tile set with a gap
        partial = std::move(bytes);
        return false;
    }, section);
    if (!missing.empty() && why.empty()) {
        const std::string chunk = "chunk " + std::string(world.world()) + "/" + world.index().unit_name(unit);
        for (const MissingTile& m : missing) core::emit(core::Severity::Error, "navigation", chunk + " ships without a navigation tile: " + m.reason + (m.profile != 0 ? " (profile " + std::to_string(m.profile) + ")" : ""));
        section = std::move(partial);
        error = std::to_string(missing.size()) + " navigation tiles are missing";
        return true;
    }
    if (!ok) { error = why.empty() ? "the tiles' derivation failed" : why; return false; }
    return true;
}

const schema::Registration g_baker{[] { streaming::set_section_baker(streaming::SectionBaker{&section_key, &section_bake}); }};

}  // namespace

void link_navigation_assets() noexcept {}

}  // namespace jage::navigation
