// Physics materials: the bound values per asset id, the document, and the material of a hit, a move and a terrain point (manual 35).
#include "jolt.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <shared_mutex>
#include <unordered_map>

#include "jage/core/file_format.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"

namespace jage::physics {
namespace {

struct Registry {
    std::shared_mutex mutex;
    std::unordered_map<std::uint64_t, MaterialValues> values;
    std::set<std::uint64_t> migrated;          // bound by the load ladder alone, no document yet
    std::mutex binder_mutex;                   // one binder call at a time; held without `mutex`
    std::function<bool(std::uint64_t)> binder;
    std::set<std::uint64_t> unbindable;        // ids the binder could not bind, asked once
    std::atomic<std::uint64_t> changes{0};
    void changed() noexcept { changes.fetch_add(1, std::memory_order_release); }
};
// never destroyed: a world released from a static destructor still resolves its colliders
Registry& registry() {
    static Registry* r = new Registry;
    return *r;
}

bool lookup(std::uint64_t id, MaterialValues& out) {
    Registry& r = registry();
    const std::shared_lock lock(r.mutex);
    const auto it = r.values.find(id);
    if (it == r.values.end()) return false;
    out = it->second;
    return true;
}

std::string float_text(float v) {
    char text[32];
    const auto [end, ec] = std::to_chars(text, text + sizeof text, v);
    return ec == std::errc{} ? std::string(text, end) : std::string("0");
}

}  // namespace

void bind_material(std::uint64_t asset_id, const MaterialValues& values) {
    if (asset_id == 0) return;
    Registry& r = registry();
    const std::lock_guard lock(r.mutex);
    r.values[asset_id] = values;
    r.migrated.erase(asset_id);
    r.changed();
}

void unbind_material(std::uint64_t asset_id) {
    Registry& r = registry();
    {
        const std::lock_guard lock(r.mutex);
        r.values.erase(asset_id);
        r.migrated.erase(asset_id);
    }
    const std::lock_guard lock(r.binder_mutex);
    r.unbindable.erase(asset_id);
    r.changed();
}

void bind_migrated_material(std::uint64_t asset_id, const MaterialValues& values) {
    if (asset_id == 0) return;
    Registry& r = registry();
    const std::lock_guard lock(r.mutex);
    if (r.values.contains(asset_id) && !r.migrated.contains(asset_id)) return;
    r.values[asset_id] = values;
    r.migrated.insert(asset_id);
    r.changed();
}

std::vector<std::uint64_t> migrated_materials() {
    Registry& r = registry();
    const std::shared_lock lock(r.mutex);
    return {r.migrated.begin(), r.migrated.end()};
}

void set_material_binder(std::function<bool(std::uint64_t asset_id)> binder) {
    Registry& r = registry();
    const std::lock_guard lock(r.binder_mutex);
    r.binder = std::move(binder);
    r.unbindable.clear();
    r.changed();
}

bool material_bound(std::uint64_t asset_id) {
    if (asset_id == 0) return true;
    MaterialValues v;
    return lookup(asset_id, v);
}

MaterialValues material_values(std::uint64_t asset_id) {
    MaterialValues v;
    if (asset_id != 0) (void)lookup(asset_id, v);
    return v;
}

std::uint64_t derived_material_id(float friction, float restitution) {
    std::uint32_t fb = 0, rb = 0;
    std::memcpy(&fb, &friction, 4);
    std::memcpy(&rb, &restitution, 4);
    char name[48];
    std::snprintf(name, sizeof name, "friction-%08x-restitution-%08x", fb, rb);
    char parent[17];
    std::snprintf(parent, sizeof parent, "%016llx", static_cast<unsigned long long>(kDerivedMaterialParent));
    std::uint64_t h = core::hash_combine(core::fnv1a64(parent), core::fnv1a64(name));
    while (h == 0 || core::is_script_local_id(h)) h = core::hash_combine(h, 0x9e3779b97f4a7c15ULL);
    return h;
}

std::string derived_material_path(float friction, float restitution) {
    return "physics/materials/friction-" + float_text(friction) + "-restitution-" + float_text(restitution) + ".physicsmaterial.json";
}

bool check_material_values(float friction, float restitution, std::string& error) {
    if (!std::isfinite(friction) || friction < 0 || friction > 10) { error = "friction " + float_text(friction) + " is not a number from 0 to 10"; return false; }
    if (!std::isfinite(restitution) || restitution < 0 || restitution > 1) { error = "restitution " + float_text(restitution) + " is not a number from 0 to 1"; return false; }
    return true;
}

bool parse_physics_material(std::string_view text, MaterialValues& out, std::string& surface, std::string& error) {
    core::json::Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = "not JSON: " + pe.message; return false; }
    if (doc.type() != core::json::Type::Object) { error = "not a JSON object"; return false; }
    if (core::newer_format(doc, kPhysicsMaterialFormat, error)) return false;
    for (const auto& [key, value] : doc.as_object()) {
        (void)value;
        if (key != "format" && key != "version" && key != "surface" && key != "friction" && key != "restitution") { error = "unknown member " + key; return false; }
    }
    const core::json::Value* format = doc.find("format");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != kPhysicsMaterialFormat) { error = std::string("format is not ") + kPhysicsMaterialFormat; return false; }
    const core::json::Value* version = doc.find("version");
    if (version == nullptr || !version->is_number() || version->as_double() != kPhysicsMaterialVersion) { error = "version is not " + std::to_string(kPhysicsMaterialVersion); return false; }
    MaterialValues v;
    surface.clear();
    if (const core::json::Value* s = doc.find("surface")) {
        if (s->type() != core::json::Type::String) { error = "surface is not a string"; return false; }
        surface = s->as_string();
    }
    const auto number = [&](const char* name, float fallback, float& to) {
        const core::json::Value* n = doc.find(name);
        if (n == nullptr) { to = fallback; return true; }
        if (!n->is_number()) { error = std::string(name) + " is not a number"; return false; }
        to = static_cast<float>(n->as_double());
        return true;
    };
    if (!number("friction", 0.5f, v.friction) || !number("restitution", 0, v.restitution)) return false;
    if (!check_material_values(v.friction, v.restitution, error)) return false;
    if (!surface.empty() && !schema::try_intern(surface, v.surface)) { error = "surface " + surface + " shares its hash with other interned text"; return false; }
    out = v;
    return true;
}

std::string physics_material_json(const MaterialValues& values, std::string_view surface) {
    core::json::Object o;
    o.emplace_back("format", core::json::Value(std::string(kPhysicsMaterialFormat)));
    o.emplace_back("version", core::json::Value(static_cast<std::int64_t>(kPhysicsMaterialVersion)));
    o.emplace_back("surface", core::json::Value(std::string(surface)));
    o.emplace_back("friction", core::json::Value(static_cast<double>(values.friction)));
    o.emplace_back("restitution", core::json::Value(static_cast<double>(values.restitution)));
    return core::json::write(core::json::Value(std::move(o))) + "\n";
}

namespace detail {

std::uint64_t material_changes() noexcept { return registry().changes.load(std::memory_order_acquire); }

MaterialValues resolve_material(std::uint64_t id, bool& bound) {
    bound = true;
    MaterialValues v;
    if (id == 0 || lookup(id, v)) return v;
    Registry& r = registry();
    {
        const std::lock_guard lock(r.binder_mutex);
        if (r.binder && !r.unbindable.contains(id) && !r.binder(id)) r.unbindable.insert(id);
    }
    if (lookup(id, v)) return v;
    bound = false;
    return MaterialValues{};
}

}  // namespace detail

namespace {

using namespace detail;

const PreparedBlock::Impl* resident(const Table& t, std::uint32_t chunk) { return chunk < t.blocks.size() ? t.blocks[chunk].get() : nullptr; }

// The terrain grid of a resident block: the shape's sample (0, 0) in the block's space and the spacing.
bool terrain_grid(const PreparedBlock::Impl& b, JPH::Vec3& first, float& spacing) {
    if (b.parts.empty() || !b.parts.front().terrain || b.terrain_samples < 4) return false;
    const auto& field = static_cast<const JPH::HeightFieldShape&>(*b.parts.front().shape);
    first = field.GetPosition(0, 0);
    spacing = field.GetPosition(1, 0).GetX() - field.GetPosition(0, 0).GetX();
    return spacing > 0;
}

bool cut_quad(const PreparedBlock::Impl& b, std::int64_t qx, std::int64_t qz) {
    const std::int64_t a = b.terrain_apron, q = b.terrain_samples - 1, tx = qx - a, tz = qz - a;
    if (tx >= 0 && tz >= 0 && tx < q && tz < q) {
        if (b.terrain_holes.empty()) return false;
        const std::size_t i = static_cast<std::size_t>(tz * q + tx);
        return ((b.terrain_holes[i >> 3] >> (i & 7u)) & 1u) != 0;
    }
    const std::int64_t r = kTerrainHoleRing;
    if (b.terrain_apron_holes.empty() || tx < -r || tz < -r || tx >= q + r || tz >= q + r) return false;
    const std::size_t i = terrain_ring_index(tx + r, tz + r, q);
    return ((b.terrain_apron_holes[i >> 3] >> (i & 7u)) & 1u) != 0;
}

std::uint64_t quad_material(const PreparedBlock::Impl& b, std::int64_t qx, std::int64_t qz) {
    if (b.terrain_paint.empty()) return b.terrain_leaf.material;
    const std::int64_t quads = static_cast<std::int64_t>(b.terrain_samples) + 2 * b.terrain_apron - 1;
    if (qx < 0 || qz < 0 || qx >= quads || qz >= quads) return b.terrain_leaf.material;
    const std::uint8_t layer = b.terrain_paint[static_cast<std::size_t>(qz * quads + qx)];
    return layer < b.terrain_layers.size() && b.terrain_layers[layer].material != 0 ? b.terrain_layers[layer].material : b.terrain_leaf.material;
}

// A point of the caller's ground plane in quads from a block's sample (0, 0).
struct OnGrid { double u = 0, v = 0; };
OnGrid on_grid(const PreparedBlock::Impl& b, const OriginFrame& frame, JPH::Vec3Arg first, float spacing, double x, double z) {
    double lx = 0, lz = 0;
    if (frame.active && !frame.flat) {
        // the block's plane stands a little askew to the caller's: the column at (x, z) meets it at the block's own height
        const Vec3 at = frame.pos_to_local(b.origin);
        const JPH::Vec3 p = (frame.world_to_local * b.rotation).Conjugated() * JPH::Vec3(static_cast<float>(x - static_cast<double>(at.x)), 0, static_cast<float>(z - static_cast<double>(at.z)));
        lx = static_cast<double>(p.GetX());
        lz = static_cast<double>(p.GetZ());
    } else {
        lx = x + (frame.active ? frame.origin.ecef.x : 0.0) - b.origin.GetX();
        lz = z + (frame.active ? frame.origin.ecef.z : 0.0) - b.origin.GetZ();
    }
    return {(lx - static_cast<double>(first.GetX())) / static_cast<double>(spacing), (lz - static_cast<double>(first.GetZ())) / static_cast<double>(spacing)};
}

// The resident block whose own tile holds (x, z), lowest chunk first, and the point on its grid.
const PreparedBlock::Impl* tile_at(const Table& t, const OriginFrame& frame, double x, double z, OnGrid& at) {
    for (const auto& block : t.blocks) {
        JPH::Vec3 first;
        float spacing = 1;
        if (!block || !terrain_grid(*block, first, spacing)) continue;
        at = on_grid(*block, frame, first, spacing, x, z);
        const double lo = block->terrain_apron, hi = lo + static_cast<double>(block->terrain_samples - 1);
        if (at.u >= lo && at.v >= lo && at.u <= hi && at.v <= hi) return block.get();
    }
    return nullptr;
}

MaterialAt at(std::uint64_t id) { return MaterialAt{id, material_values(id)}; }

}  // namespace

MaterialAt detail::material_of_world(ecs::World& world, const HitWorld& hit) {
    Table* t = find_table(world);
    if (hit.entity.valid()) {
        if (t != nullptr) {
            const auto leaf = t->leaf_of.find(hit.entity.id());
            if (leaf != t->leaf_of.end()) return at(leaf->second->material);
        }
        const Collider* c = world.alive(hit.entity) ? world.get_read<Collider>(hit.entity) : nullptr;
        return at(c != nullptr ? c->material.id : 0);
    }
    if (t == nullptr || hit.chunk == kNoChunk) return at(0);
    const PreparedBlock::Impl* b = resident(*t, hit.chunk);
    if (b == nullptr) return at(0);
    if (b->terrain_samples != 0 && hit.stable_id == b->terrain_id) {
        JPH::Vec3 first;
        float spacing = 1;
        if (!terrain_grid(*b, first, spacing)) return at(b->terrain_leaf.material);
        const JPH::Vec3 p = b->rotation.Conjugated() * JPH::Vec3(to_jolt_r(hit.point) - b->origin);
        const auto qx = core::saturate_cast<std::int64_t>(std::floor((p.GetX() - first.GetX()) / spacing));
        const auto qz = core::saturate_cast<std::int64_t>(std::floor((p.GetZ() - first.GetZ()) / spacing));
        return at(quad_material(*b, qx, qz));
    }
    const auto it = std::lower_bound(b->stable_ids.begin(), b->stable_ids.end(), hit.stable_id);
    if (it == b->stable_ids.end() || *it != hit.stable_id) return at(0);
    return at(b->leaves[static_cast<std::size_t>(it - b->stable_ids.begin())].material);
}

MaterialAt material_of(ecs::World& world, const Hit& hit) {
    HitWorld h;
    h.entity = hit.entity;
    h.body = hit.body;
    h.stable_id = hit.stable_id;
    h.chunk = hit.chunk;
    if (hit.chunk != kNoChunk) h.point = from_jolt_r(OriginFrame(world).pos_to_world(hit.point));
    return detail::material_of_world(world, h);
}

MaterialAt ground_material(ecs::World& world, const MoveResult& result) {
    (void)world;
    return at(result.grounded || result.ground.valid() || result.ground_stable_id != 0 ? result.ground_material : 0);
}

TerrainMaterials terrain_materials(ecs::World& world, double x, double z) {
    TerrainMaterials out;
    Table* t = find_table(world);
    if (t == nullptr || !std::isfinite(x) || !std::isfinite(z)) return out;
    OnGrid grid;
    const PreparedBlock::Impl* b = tile_at(*t, OriginFrame(world), x, z, grid);
    if (b == nullptr) return out;
    // the four quad centres around the point, bilinear
    const double u = grid.u - 0.5, v = grid.v - 0.5;
    const double fu0 = std::floor(u), fv0 = std::floor(v);
    const auto i0 = core::saturate_cast<std::int64_t>(fu0), j0 = core::saturate_cast<std::int64_t>(fv0);
    const double fu = u - fu0, fv = v - fv0;
    const std::int64_t quads = static_cast<std::int64_t>(b->terrain_samples) + 2 * b->terrain_apron - 1;
    struct Corner { std::int64_t i, j; double w; };
    const Corner corners[4] = {{i0, j0, (1 - fu) * (1 - fv)}, {i0 + 1, j0, fu * (1 - fv)}, {i0, j0 + 1, (1 - fu) * fv}, {i0 + 1, j0 + 1, fu * fv}};
    std::uint64_t ids[4] = {};
    double weights[4] = {};
    std::uint32_t n = 0;
    double total = 0;
    for (const Corner& c : corners) {
        const std::int64_t i = std::clamp<std::int64_t>(c.i, 0, quads - 1), j = std::clamp<std::int64_t>(c.j, 0, quads - 1);
        if (c.w <= 0 || cut_quad(*b, i, j)) continue;
        const std::uint64_t id = quad_material(*b, i, j);
        std::uint32_t k = 0;
        while (k < n && ids[k] != id) ++k;
        if (k == n) { ids[n] = id; weights[n] = 0; ++n; }
        weights[k] += c.w;
        total += c.w;
    }
    if (n == 0 || total <= 0) return out;
    std::uint32_t order[4] = {0, 1, 2, 3};
    std::sort(order, order + n, [&](std::uint32_t a, std::uint32_t b2) { return weights[a] != weights[b2] ? weights[a] > weights[b2] : ids[a] < ids[b2]; });
    for (std::uint32_t k = 0; k < n; ++k) {
        out.material[k] = ids[order[k]];
        out.weight[k] = static_cast<float>(weights[order[k]] / total);
    }
    out.count = n;
    return out;
}

}  // namespace jage::physics
