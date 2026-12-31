#include "jage/streaming/client_package.hpp"
#include "client_groups.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>

#include "placement.hpp"
#include "rows.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::streaming {
namespace {

struct SectionEntry { std::uint32_t id = 0, items = 0, offset = 0, bytes = 0; };
static_assert(sizeof(SectionEntry) == 16);
constexpr std::size_t kTableAt = sizeof(ClientPackageHeader);
constexpr std::size_t kSections = 6;
constexpr std::size_t kSectionsCells = 7;
constexpr std::size_t kSectionsBlend = 8;
constexpr std::size_t kFlowSections = 9;
constexpr std::size_t kMemberSections = 11;

std::size_t align_up(std::size_t v) { return (v + kPackageAlign - 1) & ~(kPackageAlign - 1); }
void put(std::vector<std::uint8_t>& b, std::size_t at, const void* p, std::size_t n) { if (n != 0) std::memcpy(b.data() + at, p, n); }

const schema::Field* field_of(const schema::Type& t, std::string_view name) {
    for (const schema::Field& f : t.fields) if (f.name == name) return &f;
    return nullptr;
}

// The render key of a MeshRenderer row: its mesh, material and layers, read through the schema (the renderer is not linked here).
struct RenderKeyReader {
    const schema::Type* type = nullptr;
    const schema::Field *mesh = nullptr, *material = nullptr, *layers = nullptr;
    bool init() {
        type = schema::find_type("MeshRenderer");
        if (type == nullptr) return false;
        mesh = field_of(*type, "mesh");
        material = field_of(*type, "material");
        layers = field_of(*type, "layers");
        return mesh != nullptr && mesh->size == 8 && material != nullptr && material->size == 8 && layers != nullptr && layers->size == 4;
    }
    [[nodiscard]] std::uint64_t key(const void* row, bool flipped) const {
        std::uint8_t k[20];
        std::memcpy(k, static_cast<const std::uint8_t*>(row) + mesh->offset, 8);
        std::memcpy(k + 8, static_cast<const std::uint8_t*>(row) + material->offset, 8);
        std::memcpy(k + 16, static_cast<const std::uint8_t*>(row) + layers->offset, 4);
        std::uint64_t h = core::xxh64(k, sizeof k, 0x52454e44ull);
        if (flipped) h = core::hash_combine(h, 0x464c4950ull);
        return h == 0 ? 1 : h;
    }
};

// the corridor beside a ground patch, which may take its width, and beside a river, which falls over its drops; no client reads a bare one
constexpr std::string_view kBed = "SplineCorridor";
bool keeps_bed(const scene::Entity& e) { return e.components.contains("GroundPatch") || e.components.contains("Water"); }

}  // namespace

bool is_client_component(const schema::Type& type) noexcept {
    // no player has a type of a module's editor library, no client one of its server libraries
    if (type.place == schema::LibraryPlace::Editor || type.place == schema::LibraryPlace::Server) return false;
    return type.is_component && (type.presentation || type.client || type.client_chunk || type.both_sides);
}

core::Sha256 client_schema_fingerprint() {
    core::Sha256Stream s;
    s.update(std::string_view("jage-client-schema 1\n"));
    // the placement, the hierarchy, the owner and the client components by name; a whole template's server components migrate by name
    static constexpr std::string_view placement[] = {"Transform", "AffineTransform", "LocalToWorld", "StableId", "SceneOwner", "Parent", "Children", "EntityName", kBed};
    std::vector<const schema::Type*> kept;
    for (const schema::Type* t : schema::types())
        if (is_client_component(*t) || std::find(std::begin(placement), std::end(placement), t->name) != std::end(placement)) kept.push_back(t);
    std::sort(kept.begin(), kept.end(), [](const schema::Type* a, const schema::Type* b) { return a->name < b->name; });
    for (const schema::Type* t : kept) {
        s.update(t->name);
        s.update(std::string_view("\0", 1));
        const std::uint64_t fields[2] = {t->version, schema::layout_fingerprint(*t)};
        s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(fields), sizeof fields));
    }
    return s.finish();
}

core::Sha256 client_bake_context(const scene::WorldGrid& grid, const core::Sha256& schema) {
    core::Sha256Stream s;
    // the statics section embeds a server package and its saved shapes, so their versions are the client's too
    const std::string head = "jage-client-chunk package " + std::to_string(kClientPackageVersion) + " bake " + std::to_string(kClientBakeVersion) + " server package " + std::to_string(kPackageVersion) + " bake " +
                             std::to_string(kBakeVersion) + " physics " + std::to_string(physics::static_block_format()) + "\n" + grid.key + "\n";
    s.update(head);
    const double g[3] = {grid.origin_x, grid.origin_z, grid.cell};
    const std::uint32_t c[2] = {grid.count_x, grid.count_z};
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g), sizeof g));
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c), sizeof c));
    s.update(std::span<const std::uint8_t>(schema.bytes));
    return s.finish();
}

bool bake_client_package(scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& place, std::vector<std::uint8_t>& out, ClientStats& stats,
                         std::vector<scene::Issue>& issues, std::span<const std::uint8_t> statics, std::span<const std::uint8_t> terrain, std::span<const std::uint8_t> vegetation,
                         std::span<const std::uint16_t> blend) {
    JAGE_PROFILE_ZONE("streaming.client-bake", "streaming");
    stats = ClientStats{};
    const std::string dir(chunk_dir);
    const auto fail = [&](std::string entity, std::string component, std::string message) {
        issues.push_back(scene::Issue{dir, std::move(entity), std::move(component), "", "", std::move(message)});
        return false;
    };
    std::vector<std::uint8_t> flows;
    if (const auto bake = flow_section().bake) {
        std::string why;
        if (!bake(place.root, doc, flows, why)) return fail("", "Water", why);
    }
    const auto client = [](const std::string& type) { const schema::Type* t = schema::find_type(type); return t != nullptr && is_client_component(*t); };

    // the render entities, then what they need: their ancestors and the targets of their references
    const auto members = detail::client_members(doc);
    const std::vector<scene::LocalId> order = doc.all();
    // a static collider that is off is no record of the statics: its row brings it, so an object the game switches on is solid
    const auto off_ground = [&](scene::LocalId id) {
        const scene::Entity* e = doc.find(id);
        std::uint32_t unregistered = 0;
        if (!e->components.contains("Collider") || scene::enabled_in_hierarchy(doc, id) || carries_state(*e, unregistered)) return false;
        bool is_static = false;
        std::string why;
        if (!detail::static_collider(e->components.at("Collider"), is_static, why) || !is_static) return false;
        for (const scene::Entity* a = e; a != nullptr; a = a->parent.valid() ? doc.find(a->parent) : nullptr) if (a->components.contains("RigidBody")) return false;
        return true;
    };
    std::map<std::uint32_t, std::size_t> slot;
    for (std::size_t i = 0; i < order.size(); ++i) slot[order[i].value] = i;
    std::map<std::uint64_t, std::size_t> by_stable;
    std::vector<std::uint8_t> kept(order.size(), 0);
    std::vector<std::size_t> work;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const scene::Entity* e = doc.find(order[i]);
        if (e->stable != 0) by_stable[e->stable] = i;
        if (std::any_of(e->components.begin(), e->components.end(), [&](const auto& kv) { return client(kv.first); }) || off_ground(order[i])) { kept[i] = 1; work.push_back(i); }
    }
    std::set<std::uint64_t> externals, referrers;
    std::vector<std::uint64_t> assets;
    std::vector<std::uint8_t> whole(order.size(), 0);  // of a template both sides clone: every component stays
    const auto keep = [&](std::size_t i) { if (kept[i] == 0) { kept[i] = 1; work.push_back(i); } };
    // an animator finds what it moves by name: all below it comes along with its name, but not a ragdoll's bodies
    std::vector<scene::LocalId> named;
    if (client("Animator") && std::any_of(order.begin(), order.end(), [&](scene::LocalId id) { return doc.find(id)->components.contains("Animator"); }))
        for (std::size_t i = 0; i < order.size(); ++i) {
            const scene::Entity* const self = doc.find(order[i]);
            for (const scene::Entity* a = self; a != nullptr && !a->components.contains("RagdollBone"); a = a->parent.valid() ? doc.find(a->parent) : nullptr)
                if (a != self && a->components.contains("Animator")) { named.push_back(order[i]); keep(i); break; }
        }
    const auto carried = [&](std::size_t i, const schema::Type& t) {
        return is_client_component(t) || (whole[i] != 0 && is_server_component(t) && t.place != schema::LibraryPlace::Editor && t.place != schema::LibraryPlace::Server);
    };
    const auto keep_whole = [&](auto& self, std::size_t i) -> void {
        if (whole[i] != 0) return;
        whole[i] = kept[i] = 1;
        work.push_back(i);
        for (const scene::LocalId child : doc.find(order[i])->children) if (const auto c = slot.find(child.value); c != slot.end()) self(self, c->second);
    };
    while (!work.empty()) {
        const std::size_t i = work.back();
        work.pop_back();
        const scene::Entity* e = doc.find(order[i]);
        if (e->parent.valid()) if (const auto p = slot.find(e->parent.value); p != slot.end()) keep(p->second);
        double m[12] = {};
        if (const auto affine = e->components.find("AffineTransform"); affine != e->components.end() && (!scene::read_affine_json(affine->second, m) || !scene::affine_matrix_valid(m)))
            return fail(e->name, "AffineTransform", "its matrix is not finite or singular");
        for (const auto& [type, value] : e->components) {
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr || !carried(i, *st)) continue;
            if (is_client_component(*st)) detail::collect_assets(*st, value, assets);
            const auto target = [&](std::size_t t) { if (st->both_sides && doc.find(order[t])->components.contains("PrefabTemplate")) keep_whole(keep_whole, t); else keep(t); };
            std::vector<std::pair<std::string, std::string>> refs;
            detail::collect_refs(*st, value, "", refs);
            for (const auto& [field, text] : refs) {
                std::uint64_t stable = 0;
                if (scene::parse_stable_ref(text, stable)) {
                    if (const auto t = by_stable.find(stable); t != by_stable.end()) target(t->second);
                    else { externals.insert(stable); referrers.insert(e->stable); }
                    continue;
                }
                const scene::LocalId local = scene::LocalId::parse(text);
                if (const auto t = slot.find(local.value); local.valid() && t != slot.end()) target(t->second);
                else return fail(e->name, type, "field " + field + " references " + text + ", which the chunk does not hold");
            }
        }
    }
    for (const std::uint64_t r : referrers) if (r == 0) return fail("", "", "an entity without a stable id references an always-loaded object");
    std::sort(assets.begin(), assets.end());
    assets.erase(std::unique(assets.begin(), assets.end()), assets.end());

    // the document of the kept entities: Transform and the client components, a whole template's server components too; Enabled is read before it goes
    std::uint32_t dropped = 0;
    std::vector<scene::LocalId> off;
    std::set<scene::LocalId> solid;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (kept[i] == 0 || scene::enabled_in_hierarchy(doc, order[i])) continue;
        off.push_back(order[i]);
        if (off_ground(order[i])) solid.insert(order[i]);
    }
    std::set<std::string_view> warned;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const scene::Entity* e = doc.find(order[i]);
        for (const char* source : {"Water", "WaterFall", "SplineSweep", "SplineArray", "GroundPatch", "Animator"}) {
            if (e->components.contains(source) && (kept[i] == 0 || !client(source)) && warned.insert(source).second)
                core::emit(core::Severity::Warning, "streaming", dir + ": the client chunk drops a renderer source of type " + source);
        }
        if (kept[i] == 0) ++dropped;
    }
    for (std::size_t i = 0; i < order.size(); ++i) if (kept[i] == 0) (void)doc.destroy(order[i]);
    for (const scene::LocalId id : doc.all()) {
        scene::Entity* e = doc.find(id);
        const bool bed = keeps_bed(*e);
        const std::size_t i = slot.at(id.value);
        std::erase_if(e->components, [&](const auto& kv) {
            const schema::Type* st = schema::find_type(kv.first);
            return kv.first != "Transform" && kv.first != "AffineTransform" && (st == nullptr || !carried(i, *st)) && !(kv.first == "Collider" && solid.contains(id)) &&
                   !(bed && kv.first == kBed);
        });
    }

    ecs::World world;
    for (const std::uint64_t id : externals) {
        const ecs::Entity placeholder = world.create<ecs::StableId>();
        world.get<ecs::StableId>(placeholder)->value = id;
    }
    const scene::Instantiated made = scene::instantiate(doc, world, scene::chunk_owner(place.chunk));
    if (!made.issues.empty()) { issues.insert(issues.end(), made.issues.begin(), made.issues.end()); return false; }
    {
        const jobs::BesidePool own;  // the waiting reader can run this bake in its private world
        scene::TransformSystem transforms;
        (void)transforms.update(world);
    }
    for (const scene::LocalId id : named) {
        const std::string& name = doc.find(id)->name;
        if (!name.empty()) world.set(made.entities.at(id), scene::EntityName{schema::intern(name)});
    }
    for (const scene::LocalId id : off) world.set_enabled(made.entities.at(id), false);
    // static mesh renderers: rows of nothing but their placement and the renderer share a render key, one archetype per key
    std::uint32_t batched = 0;
    RenderKeyReader rk;
    if (rk.init()) {
        const ecs::TypeId renderer = core::fnv1a64("MeshRenderer");
        const ecs::TypeId plain[] = {ecs::type_id<scene::Transform>(), ecs::type_id<scene::AffineTransform>(), ecs::type_id<scene::LocalToWorld>(), ecs::type_id<ecs::StableId>(),
                                     ecs::type_id<scene::SceneOwner>(), ecs::type_id<ecs::Parent>(), ecs::type_id<ecs::Children>(), renderer};
        std::vector<std::pair<ecs::Entity, std::uint64_t>> keyed;
        for (const ecs::Entity entity : made.order) {
            const ecs::Archetype* a = world.archetype_of(entity);
            if (a == nullptr || !a->shared().empty()) continue;
            bool has_renderer = false, plain_only = true;
            for (const ecs::Archetype::Column& col : a->columns()) {
                if (col.type == renderer) has_renderer = true;
                if (std::find(std::begin(plain), std::end(plain), col.type) == std::end(plain)) plain_only = false;
            }
            if (!has_renderer || !plain_only) continue;
            bool flipped = false;
            if (const scene::LocalToWorld* ltw = world.get_read<scene::LocalToWorld>(entity)) {
                const float* m = ltw->value.m;
                const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) + m[8] * (m[1] * m[6] - m[2] * m[5]);
                flipped = det < 0.0f;
            }
            keyed.emplace_back(entity, rk.key(world.get_read(entity, renderer), flipped));
        }
        // in document order, so equal documents give equal archetype orders
        for (const auto& [entity, key] : keyed) world.set_shared(entity, ecs::SharedValue{kRenderBatchKey, key});
        batched = static_cast<std::uint32_t>(keyed.size());
    }
    const std::vector<std::uint8_t> entities = ecs::bake(world);

    std::vector<StableEntry> table;
    std::vector<std::uint32_t> referrer_rows;
    std::uint32_t rows = 0;
    {
        ecs::World scratch;
        std::vector<ecs::Entity> created;
        if (!ecs::load_baked(scratch, entities, &created)) return fail("", "", "the chunk's client bake does not load again");
        rows = static_cast<std::uint32_t>(created.size());
        std::set<const ecs::Archetype*> archetypes;
        for (std::uint32_t r = 0; r < rows; ++r) {
            archetypes.insert(scratch.archetype_of(created[r]));
            const ecs::StableId* s = scratch.get_read<ecs::StableId>(created[r]);
            if (s == nullptr || s->value == 0) continue;
            const bool external = externals.contains(s->value) && scratch.archetype_of(created[r])->columns().size() == 1;
            table.push_back(StableEntry{s->value, static_cast<std::uint32_t>(external ? StableKind::External : StableKind::Row), r});
            if (!external && referrers.contains(s->value)) referrer_rows.push_back(r);
        }
        stats.archetypes = static_cast<std::uint32_t>(archetypes.size());
    }
    std::sort(table.begin(), table.end(), [](const StableEntry& a, const StableEntry& b) { return a.stable < b.stable; });
    for (std::size_t i = 1; i < table.size(); ++i)
        if (table[i].stable == table[i - 1].stable) return fail("", "", "stable id " + scene::stable_ref_text(table[i].stable) + " is held twice in the chunk");
    std::sort(referrer_rows.begin(), referrer_rows.end());

    ClientPackageHeader h;
    h.x = place.x;
    h.z = place.z;
    h.rows = rows;
    h.assets = static_cast<std::uint32_t>(assets.size());
    h.stable = static_cast<std::uint32_t>(table.size());
    h.externals = static_cast<std::uint32_t>(externals.size());
    h.batched = batched;
    h.dropped = dropped;
    const core::Sha256 fingerprint = client_schema_fingerprint();
    std::memcpy(&h.schema, fingerprint.bytes.data(), 8);
    const std::size_t count = !members.empty() ? kMemberSections : !flows.empty() ? kFlowSections : !blend.empty() ? kSectionsBlend : vegetation.empty() ? kSections : kSectionsCells;
    h.version = !members.empty() ? kClientGroupPackageVersion : !flows.empty() ? kClientFlowPackageVersion : !blend.empty() ? kClientPackageVersionBlend : vegetation.empty() ? kClientPackageVersion : kClientPackageVersionCells;
    h.sections = static_cast<std::uint32_t>(count);
    SectionEntry sections[kMemberSections];
    ServerPackage ground;
    if (!statics.empty()) {
        std::string error;
        if (!decode_server_package(statics, ground, error)) return fail("", "Collider", "the chunk's static colliders do not decode: " + error);
    }
    ClientTerrainHead terrain_head;
    if (!terrain.empty()) {
        if (terrain.size() < sizeof terrain_head) return fail("", "", "the chunk's terrain section is shorter than its head");
        std::memcpy(&terrain_head, terrain.data(), sizeof terrain_head);
    }
    std::uint32_t cell_quads = 0;
    if (!vegetation.empty()) {
        if (vegetation.size() < sizeof(ClientVegetationHead)) return fail("", "", "the chunk's vegetation section is shorter than its head");
        std::memcpy(&cell_quads, vegetation.data(), 4);
    }
    const std::size_t sizes[kMemberSections] = {entities.size(), assets.size() * 8, table.size() * sizeof(StableEntry), referrer_rows.size() * 4, statics.size(), terrain.size(), vegetation.size(), blend.size() * 2, flows.size(), 0, members.size() * sizeof(ClientMember)};
    const std::uint32_t items[kMemberSections] = {rows, h.assets, h.stable, static_cast<std::uint32_t>(referrer_rows.size()), ground.header.statics, terrain_head.samples, cell_quads, blend.empty() ? 0u : terrain_head.samples, flows.empty() ? 0u : 1u, 0, static_cast<std::uint32_t>(members.size())};
    std::size_t at = align_up(kTableAt + count * sizeof(SectionEntry));
    for (std::size_t s = 0; s < count; ++s) {
        sections[s] = SectionEntry{static_cast<std::uint32_t>(s + 1), items[s], static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(sizes[s])};
        at = align_up(at + sizes[s]);
    }
    out.assign(sections[count - 1].offset + sizes[count - 1], 0);
    put(out, 0, &h, sizeof h);
    put(out, kTableAt, sections, count * sizeof(SectionEntry));
    put(out, sections[0].offset, entities.data(), entities.size());
    put(out, sections[1].offset, assets.data(), assets.size() * 8);
    put(out, sections[2].offset, table.data(), table.size() * sizeof(StableEntry));
    put(out, sections[3].offset, referrer_rows.data(), referrer_rows.size() * 4);
    put(out, sections[4].offset, statics.data(), statics.size());
    put(out, sections[5].offset, terrain.data(), terrain.size());
    if (!vegetation.empty()) put(out, sections[6].offset, vegetation.data(), vegetation.size());
    if (!blend.empty()) put(out, sections[7].offset, blend.data(), blend.size() * 2);
    if (!flows.empty()) put(out, sections[8].offset, flows.data(), flows.size());
    if (!members.empty()) put(out, sections[10].offset, members.data(), sizes[10]);
    stats.rows = rows;
    stats.assets = h.assets;
    stats.stable = h.stable;
    stats.externals = h.externals;
    stats.batched = batched;
    stats.dropped = dropped;
    stats.entity_bytes = entities.size();
    stats.statics = ground.header.statics;
    stats.samples = terrain_head.samples;
    stats.static_bytes = statics.size();
    stats.terrain_bytes = terrain.size();
    stats.blend_bytes = blend.size() * 2;
    stats.cell_quads = cell_quads;
    stats.vegetation_bytes = vegetation.size();
    stats.bytes = out.size();
    return true;
}

bool bake_client_chunk(const scene::Project& project, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z,
                       std::vector<std::uint8_t>& out, ClientStats& stats, std::vector<scene::Issue>& issues) {
    return bake_client_chunk(project, chunk_dir, ChunkSlot::cell(grid, x, z), out, stats, issues);
}

bool bake_client_statics(scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues) {
    out.clear();
    stats = PackageStats{};
    std::uint32_t unregistered = 0;
    // the server's static colliders: a static shape of no entity with state, under no body; and their ancestors for the placement
    const std::vector<scene::LocalId> order = doc.all();
    std::map<std::uint32_t, std::size_t> slot_of;
    for (std::size_t i = 0; i < order.size(); ++i) slot_of[order[i].value] = i;
    std::vector<std::uint8_t> kept(order.size(), 0);
    std::size_t colliders = 0;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const scene::Entity* e = doc.find(order[i]);
        if (!e->components.contains("Collider") || carries_state(*e, unregistered) || !scene::enabled_in_hierarchy(doc, order[i])) continue;
        bool is_static = false;
        std::string error;
        if (!detail::static_collider(e->components.at("Collider"), is_static, error)) {
            issues.push_back(scene::Issue{std::string(chunk_dir), e->name, "Collider", "", "", error});
            return false;
        }
        if (!is_static) continue;
        bool under_body = false;
        std::vector<std::size_t> chain;
        for (const scene::Entity* a = e; a->parent.valid();) {
            const auto p = slot_of.find(a->parent.value);
            if (p == slot_of.end()) break;
            a = doc.find(a->parent);
            if (a->components.contains("RigidBody")) { under_body = true; break; }
            chain.push_back(p->second);
        }
        if (under_body) continue;
        kept[i] = 2;
        ++colliders;
        for (const std::size_t c : chain) if (kept[c] == 0) kept[c] = 1;
    }
    stats.unregistered = unregistered;
    if (colliders == 0) return true;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (kept[i] == 0) { (void)doc.destroy(order[i]); continue; }
        scene::Entity* e = doc.find(order[i]);
        std::erase_if(e->components, [&](const auto& kv) { return kv.first != "Transform" && kv.first != "AffineTransform" && (kept[i] == 1 || kv.first != "Collider"); });
    }
    ChunkSlot colliders_only = slot;
    colliders_only.heights = false;
    if (!bake_server_package(doc, chunk_dir, colliders_only, out, stats, issues)) return false;
    stats.unregistered = unregistered;
    // every collider left out: the chunk is one without static colliders
    if (stats.statics == 0) { out.clear(); return true; }
    // no row to read by a schema: the server's fingerprint, which names the game's loaded code, stays out of the client's bytes
    PackageHeader h;
    std::memcpy(&h, out.data(), sizeof h);
    h.schema = 0;
    std::memcpy(out.data(), &h, sizeof h);
    return true;
}

bool bake_client_terrain(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, std::vector<scene::Issue>& issues) {
    JAGE_PROFILE_ZONE("streaming.client-terrain", "streaming");
    out.clear();
    const std::string dir(chunk_dir);
    const auto fail = [&](std::string message) {
        issues.push_back(scene::Issue{dir, "", "", "", "", std::move(message)});
        return false;
    };
    std::string file, refused;
    if (!platform::checked_child(slot.root, dir, scene::kTerrainFile, file, refused)) return fail(refused);
    if (!platform::exists(file)) return true;
    if (slot.terrain == nullptr || !slot.terrain->set || slot.grid == nullptr) return fail("a client package codes its terrain on the world's u16 grid: the chunk needs the world's terrain block and its grid cell (manual 42)");
    const scene::WorldTerrain& world = *slot.terrain;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return fail("cannot read " + file);
    scene::HeightsHead hh;
    std::string error;
    if (!scene::check_heights(bytes, hh, error)) return fail(std::string(scene::kTerrainFile) + ": " + error);
    const std::uint32_t samples = hh.samples, q = samples - 1;
    const std::span<const float> own(reinterpret_cast<const float*>(bytes.data() + sizeof hh), static_cast<std::size_t>(samples) * samples);
    // the heights the server package bakes: the same apron from the same neighbours, each turned into its world code
    const std::string parent(platform::parent_path(dir));
    std::vector<float> field;
    core::Sha256 copied;
    if (!terrain::apron_heights(parent, *slot.grid, slot.x, slot.z, own, samples, field, copied, error, slot.root, &world)) return fail("the terrain's apron: " + error);
    const std::uint32_t side = samples + 2 * terrain::kApron;
    std::vector<std::uint16_t> codes(field.size());
    for (std::size_t i = 0; i < field.size(); ++i) {
        codes[i] = terrain::height_code(world, field[i]);
        if (std::bit_cast<std::uint32_t>(terrain::code_height(world, codes[i])) == std::bit_cast<std::uint32_t>(field[i])) continue;
        char text[200];
        std::snprintf(text, sizeof text, "the aproned height %.9g at (%zu, %zu) is off the world's u16 grid (base %.17g, quantum %.17g): a client package codes every height exactly", static_cast<double>(field[i]),
                      i % side, i / side, world.base, world.quantum);
        return fail(text);
    }
    // the surface map: the tile's and its eight neighbours' paint and holes
    struct Files {
        std::vector<std::uint8_t> paint, holes, cut;
        std::uint32_t cut_count = 0;
    };
    const auto load = [&](const std::string& d, Files& f, terrain::TileSurface& t) {
        t.present = true;
        std::string paint, holes;
        if (!platform::checked_child(slot.root, d, scene::kPaintFile, paint, error) || !platform::checked_child(slot.root, d, scene::kHolesFile, holes, error)) return fail(error);
        if (terrain::read_tile_file(paint, f.paint)) {
            std::span<const std::uint8_t> indices;
            if (!scene::check_paint(f.paint, q, static_cast<std::uint32_t>(world.layers.size()), indices, error)) return fail(paint + ": " + error);
            t.paint = indices;
        }
        if (terrain::read_tile_file(holes, f.holes)) {
            if (!scene::check_holes(f.holes, q, f.cut, f.cut_count, error)) return fail(holes + ": " + error);
            t.cut = f.cut;
        }
        return true;
    };
    Files own_files;
    std::array<Files, 8> neighbour_files;
    terrain::TileSurface own_surface;
    terrain::SurfaceNeighbours neighbours{};
    if (!load(dir, own_files, own_surface)) return false;
    static constexpr int kOffsets[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (std::size_t n = 0; n < 8; ++n) {
        const std::int64_t ax = static_cast<std::int64_t>(slot.x) + kOffsets[n][0], az = static_cast<std::int64_t>(slot.z) + kOffsets[n][1];
        if (ax < 0 || az < 0 || ax >= slot.grid->count_x || az >= slot.grid->count_z) continue;
        std::string d, tile;
        if (!platform::checked_child(slot.root, parent, slot.grid->key_of(static_cast<std::uint32_t>(ax), static_cast<std::uint32_t>(az)), d, error) || !platform::checked_child(slot.root, d, scene::kTerrainFile, tile, error)) return fail(error);
        if (!platform::exists(tile)) continue;
        if (!load(d, neighbour_files[n], neighbours[n])) return false;
    }
    std::vector<std::uint8_t> quads;
    if (!terrain::surface_quads(own_surface, neighbours, q, quads, error)) return fail("the surface map: " + error);
    ClientTerrainHead head;
    head.heights = hh;
    head.base = world.base;
    head.quantum = world.quantum;
    head.samples = samples;
    head.apron = terrain::kApron;
    head.hole_quads = own_files.cut_count;
    // the neighbours' cut quads three beyond each edge, as the server's shape takes them (manual 35, "Holes")
    std::vector<std::uint8_t> ring;
    if (!terrain::apron_holes(parent, *slot.grid, slot.x, slot.z, samples, ring, error, slot.root)) return fail("the terrain's apron: " + error);
    head.ring_bytes = static_cast<std::uint32_t>(ring.size());
    // the world layers' materials and the paint of the shape's quads, as the server package bakes them
    std::vector<physics::TerrainLayerMaterial> layers;
    std::vector<std::uint8_t> field_paint;
    if (std::any_of(world.layer_materials.begin(), world.layer_materials.end(), [](std::uint64_t m) { return m != 0; })) {
        for (std::size_t i = 0; i < world.layers.size(); ++i) {
            const std::uint64_t id = i < world.layer_materials.size() ? world.layer_materials[i] : 0;
            const physics::MaterialValues m = physics::material_values(id);
            if (id != 0 && !physics::material_bound(id)) return fail("terrain layer " + world.layers[i] + ": its physics material is not bound");
            layers.push_back(physics::TerrainLayerMaterial{id, id != 0 ? m.friction : hh.friction, id != 0 ? m.restitution : hh.restitution});
        }
        if (!terrain::apron_paint(parent, *slot.grid, slot.x, slot.z, samples, field_paint, error, slot.root)) return fail("the terrain's paint: " + error);
        if (field_paint.empty()) layers.clear();
    }
    TerrainLayersHead lh;
    lh.layers = static_cast<std::uint32_t>(layers.size());
    lh.paint_bytes = static_cast<std::uint32_t>(field_paint.size());
    const std::size_t layers_at = (sizeof head + codes.size() * 2 + quads.size() + ring.size() + 7) & ~std::size_t{7};
    out.assign(layers_at + sizeof lh + layers.size() * sizeof(physics::TerrainLayerMaterial) + field_paint.size(), 0);
    put(out, 0, &head, sizeof head);
    put(out, sizeof head, codes.data(), codes.size() * 2);
    put(out, sizeof head + codes.size() * 2, quads.data(), quads.size());
    if (!ring.empty()) put(out, sizeof head + codes.size() * 2 + quads.size(), ring.data(), ring.size());
    put(out, layers_at, &lh, sizeof lh);
    if (!layers.empty()) put(out, layers_at + sizeof lh, layers.data(), layers.size() * sizeof(physics::TerrainLayerMaterial));
    if (!field_paint.empty()) put(out, layers_at + sizeof lh + layers.size() * sizeof(physics::TerrainLayerMaterial), field_paint.data(), field_paint.size());
    return true;
}

bool bake_client_blend(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint16_t>& out, std::vector<scene::Issue>& issues) {
    out.clear();
    if (slot.terrain == nullptr || slot.grid == nullptr || !slot.terrain->set) return true;
    const std::string dir(chunk_dir), parent(platform::parent_path(chunk_dir));
    const std::uint32_t q = slot.terrain->samples - 1;
    std::string error;
    const auto fail = [&](const std::string& message) { issues.push_back(scene::Issue{dir, "", "", "", "", message}); return false; };
    struct Files { std::vector<std::uint8_t> cut; std::vector<std::uint16_t> blend; };
    std::array<Files, 9> files;
    terrain::TileSurface own;
    terrain::SurfaceNeighbours neighbours{};
    // the tile, then its neighbours in SurfaceNeighbours order
    static constexpr int kOffsets[9][2] = {{0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (std::size_t n = 0; n < 9; ++n) {
        const std::int64_t ax = static_cast<std::int64_t>(slot.x) + kOffsets[n][0], az = static_cast<std::int64_t>(slot.z) + kOffsets[n][1];
        if (ax < 0 || az < 0 || ax >= slot.grid->count_x || az >= slot.grid->count_z) continue;
        std::string d = dir, tile, blend, holes;
        if (n != 0 && !platform::checked_child(slot.root, parent, slot.grid->key_of(static_cast<std::uint32_t>(ax), static_cast<std::uint32_t>(az)), d, error)) return fail(error);
        if (!platform::checked_child(slot.root, d, scene::kTerrainFile, tile, error) || !platform::checked_child(slot.root, d, scene::kBlendFile, blend, error) || !platform::checked_child(slot.root, d, scene::kHolesFile, holes, error)) return fail(error);
        if (!platform::exists(tile)) continue;
        terrain::TileSurface& t = n == 0 ? own : neighbours[n - 1];
        t.present = true;
        std::vector<std::uint8_t> bytes;
        std::uint32_t count = 0;
        if (terrain::read_tile_file(blend, bytes)) {
            if (!scene::check_blend(bytes, q, static_cast<std::uint32_t>(slot.terrain->layers.size()), files[n].blend, error)) return fail(blend + ": " + error);
            t.blend = files[n].blend;
        }
        if (terrain::read_tile_file(holes, bytes)) {
            if (!scene::check_holes(bytes, q, files[n].cut, count, error)) return fail(holes + ": " + error);
            t.cut = files[n].cut;
        }
    }
    if (!own.present) return true;
    if (!terrain::surface_blend(own, neighbours, q, out, error)) return fail("the soft borders: " + error);
    return true;
}

bool bake_client_vegetation(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, std::vector<scene::Issue>& issues) {
    out.clear();
    const std::string dir(chunk_dir);
    const auto fail = [&](std::string message) {
        issues.push_back(scene::Issue{dir, "", "", "", "", std::string(vegetation::kCellsFile) + ": " + std::move(message)});
        return false;
    };
    std::string file, refused;
    if (!platform::checked_child(slot.root, dir, vegetation::kCellsFile, file, refused)) return fail(refused);
    if (!platform::exists(file)) return true;
    if (slot.terrain == nullptr || !slot.terrain->set) return fail("a cell is a terrain quad: the chunk needs the world's terrain block (manual 48)");
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return fail("cannot read " + file);
    std::uint32_t quads = slot.terrain->samples - 1;
    std::span<const std::uint8_t> stream;
    std::vector<std::uint32_t> cells;
    std::string error;
    if (!vegetation::check_cells_head(bytes, quads, stream, error) || !vegetation::inflate_cells(stream, quads, 0, cells, error)) return fail(error);
    ClientVegetationHead head;
    head.quads = quads;
    head.stream = static_cast<std::uint32_t>(stream.size());
    out.assign(sizeof head + stream.size(), 0);
    put(out, 0, &head, sizeof head);
    put(out, sizeof head, stream.data(), stream.size());
    return true;
}

namespace {

// The chunk directory loaded with its prefabs expanded from the project's registered ones.
bool expand_in_project(const scene::Project& project, const scene::Document& doc, std::string_view chunk_dir, scene::Document& out, std::vector<LeftOut>& left_out,
                       const scene::PrefabLoader* prefab_loader = nullptr) {
    scene::PrefabCache loaded;
    const scene::PrefabLoader loader = [&](std::string_view path) -> const scene::Document* {
        const bool registered = std::any_of(project.documents().begin(), project.documents().end(), [&](const scene::DocumentEntry& d) { return d.kind == "prefab" && d.path == path; });
        if (!registered) return nullptr;
        if (prefab_loader != nullptr && *prefab_loader) return (*prefab_loader)(path);
        return loaded.get(project, path);
    };
    std::vector<scene::Issue> unexpanded;
    if (!scene::expand_prefabs(doc, loader, out, unexpanded, loaded) && unexpanded.empty()) return false;
    detail::leave_out_prefabs(chunk_dir, unexpanded, left_out);
    return true;
}

// A bake's two documents, each made anew because a bake consumes it.
using MakeExpanded = std::function<bool(scene::Document&, std::vector<LeftOut>&)>;

// `bake` on the expanded document, and once more without the objects and components that do not read when it refuses.
bool bake_whole(const MakeExpanded& make, std::string_view chunk_dir, const std::function<bool(scene::Document&, std::vector<scene::Issue>&)>& bake, std::vector<LeftOut>& left_out, std::vector<scene::Issue>& issues) {
    scene::Document doc;
    if (!make(doc, left_out)) return false;
    std::vector<scene::Issue> first, again;
    if (bake(doc, first)) return true;
    scene::Document clean;
    std::vector<LeftOut> same, broken;
    if (make(clean, same)) detail::leave_out_broken(clean, chunk_dir, broken);
    if (broken.empty() || !bake(clean, again)) {
        const std::vector<scene::Issue>& why = again.empty() ? first : again;
        issues.insert(issues.end(), why.begin(), why.end());
        return false;
    }
    detail::join_left_out(std::move(broken), left_out);
    return true;
}

}  // namespace

bool bake_client_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& place, std::vector<std::uint8_t>& out, ClientStats& stats,
                       std::vector<scene::Issue>& issues) {
    ChunkSlot slot = place;
    slot.root = project.resolved_root().get();
    // what the load only reports is no reason of a refusal
    std::vector<scene::Issue> reported;
    const MakeExpanded load = [&](scene::Document& expanded, std::vector<LeftOut>& left_out) {
        scene::Document doc;
        std::string load_error;
        std::vector<scene::Issue> loaded;
        if (!project.load_folder(chunk_dir, doc, loaded, load_error)) {
            issues.insert(issues.end(), loaded.begin(), loaded.end());
            issues.push_back(scene::Issue{std::string(chunk_dir), "", "", "", "", load_error.empty() ? "the chunk does not load" : load_error});
            return false;
        }
        reported = std::move(loaded);
        return expand_in_project(project, doc, chunk_dir, expanded, left_out);
    };
    std::vector<std::uint8_t> statics;
    std::vector<LeftOut> left_out, drawn;
    PackageStats ps;
    const auto bake_ground = [&](scene::Document& ground, std::vector<scene::Issue>& why) {
        bind_chunk_materials(project, ground, slot.terrain);
        std::vector<LeftOut> unread;
        detail::bind_colliders(project, ground, chunk_dir, unread);
        const bool baked = bake_client_statics(ground, chunk_dir, slot, statics, ps, why);
        detail::join_left_out(std::move(unread), ps.left_out);
        return baked;
    };
    if (!bake_whole(load, chunk_dir, bake_ground, left_out, issues)) return false;
    detail::join_left_out(std::move(left_out), ps.left_out);
    std::vector<std::uint8_t> terrain, cells;
    std::vector<std::uint16_t> blend;
    if (!bake_client_terrain(chunk_dir, slot, terrain, issues) || !bake_client_vegetation(chunk_dir, slot, cells, issues) || (!terrain.empty() && !bake_client_blend(chunk_dir, slot, blend, issues))) return false;
    if (!bake_whole(load, chunk_dir, [&](scene::Document& doc, std::vector<scene::Issue>& why) { return bake_client_package(doc, chunk_dir, slot, out, stats, why, statics, terrain, cells, blend); }, drawn, issues)) return false;
    detail::join_left_out(std::move(drawn), ps.left_out);
    stats.unregistered = ps.unregistered;
    stats.left_out = std::move(ps.left_out);
    issues.insert(issues.end(), std::make_move_iterator(reported.begin()), std::make_move_iterator(reported.end()));
    return true;
}

namespace {
// The mesh assets the document's colliders name, ascending, each once.
std::vector<std::uint64_t> collider_meshes(const scene::Document& expanded) {
    std::set<std::uint64_t> ids;
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        const auto c = e->components.find("Collider");
        const core::json::Value* mesh = c != e->components.end() ? c->second.find("mesh") : nullptr;
        if (mesh == nullptr || mesh->type() != core::json::Type::String) continue;
        if (const std::uint64_t asset = std::strtoull(mesh->as_string().c_str(), nullptr, 16); asset != 0) ids.insert(asset);
    }
    return {ids.begin(), ids.end()};
}

// What the statics of a chunk are baked from: every collider with its components, its ancestors with theirs, what its meshes hold, and the terrain files.
core::Sha256 statics_key(const scene::Document& expanded, std::string_view chunk_dir, const platform::ResolvedRoot* root, const core::Sha256& mesh_digest) {
    core::Sha256Stream h;
    h.update(std::span<const std::uint8_t>(mesh_digest.bytes));
    std::set<std::uint32_t> done;
    const auto entity = [&](const scene::Entity& e) {
        if (!done.insert(e.id.value).second) return;
        h.update(e.id.str() + " " + e.parent.str() + "\n");
        for (const auto& [type, value] : e.components) h.update(type + "=" + core::json::write(value) + "\n");
        // the bake writes a material's values: an edited material keys apart
        if (const auto c = e.components.find("Collider"); c != e.components.end())
            if (const core::json::Value* m = c->second.find("material"); m != nullptr && m->type() == core::json::Type::String && !m->as_string().empty()) {
                const physics::MaterialValues v = physics::material_values(std::strtoull(m->as_string().c_str(), nullptr, 16));
                h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v.friction), 4));
                h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v.restitution), 4));
            }
    };
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        if (!e->components.contains("Collider")) continue;
        for (const scene::Entity* a = e; a != nullptr; a = a->parent.valid() ? expanded.find(a->parent) : nullptr) entity(*a);
    }
    for (const char* f : {"terrain.heights", "terrain.holes", "terrain.paint", "terrain.sculpt"}) {
        std::vector<std::uint8_t> bytes;
        std::string path, refused;
        // a refused file keys apart from an absent one, without the refusal's machine path
        if (!platform::checked_child(root, chunk_dir, f, path, refused)) { h.update(std::string(f) + " refused\n"); continue; }
        if (!terrain::read_tile_file(path, bytes)) continue;
        h.update(std::string(f) + " " + std::to_string(bytes.size()) + "\n");
        h.update(bytes);
    }
    return h.finish();
}

// What section 6 is baked from: the terrain files of the chunk and its eight neighbours, by path, size and time, and the world's grid.
core::Sha256 terrain_key(std::string_view chunk_dir, const ChunkSlot& slot) {
    core::Sha256Stream h;
    const std::string parent(platform::parent_path(chunk_dir));
    const double grid[2] = {slot.terrain->base, slot.terrain->quantum};
    h.update(std::to_string(slot.terrain->samples) + "\n");
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(grid), sizeof grid));
    for (const std::uint64_t m : slot.terrain->layer_materials) {
        const physics::MaterialValues v = physics::material_values(m);
        const std::uint64_t parts[2] = {m, (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(v.friction)) << 32) | std::bit_cast<std::uint32_t>(v.restitution)};
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(parts), sizeof parts));
    }
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const std::int64_t ax = static_cast<std::int64_t>(slot.x) + dx, az = static_cast<std::int64_t>(slot.z) + dz;
            if (ax < 0 || az < 0 || ax >= slot.grid->count_x || az >= slot.grid->count_z) continue;
            const std::string key = slot.grid->key_of(static_cast<std::uint32_t>(ax), static_cast<std::uint32_t>(az));
            for (const std::string_view f : {scene::kTerrainFile, scene::kPaintFile, scene::kHolesFile, terrain::kSculptFile, scene::kBlendFile}) {
                std::string path, stamp, refused;
                if (platform::checked_child(slot.root, platform::join(parent, key), f, path, refused) && terrain::tile_file_stamp(path, stamp)) h.update(key + "/" + std::string(f) + " " + stamp + "\n");
            }
        }
    return h.finish();
}
}  // namespace

bool bake_client_document(const scene::Project& project, const scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& place, std::vector<std::uint8_t>& out,
                          ClientStats& stats, std::vector<scene::Issue>& issues, ClientStaticsCache* cache, const scene::PrefabLoader* prefab_loader) {
    ChunkSlot slot = place;
    slot.root = project.resolved_root().get();
    std::vector<std::uint8_t> statics;
    const MakeExpanded expand = [&](scene::Document& expanded, std::vector<LeftOut>& unexpanded) { return expand_in_project(project, doc, chunk_dir, expanded, unexpanded, prefab_loader); };
    std::vector<LeftOut> left_out, unexpanded, drawn;
    {
        scene::Document ground;
        if (!expand_in_project(project, doc, chunk_dir, ground, unexpanded, prefab_loader)) return false;
        bind_chunk_materials(project, ground, slot.terrain);
        std::vector<std::uint64_t> meshes;
        core::Sha256 mesh_digest{};
        if (cache != nullptr) {
            meshes = collider_meshes(ground);
            mesh_digest = collider_mesh_digests(project, std::span<const std::vector<std::uint64_t>>(&meshes, 1)).front();
        }
        const core::Sha256 key = cache != nullptr ? statics_key(ground, chunk_dir, project.resolved_root().get(), mesh_digest) : core::Sha256{};
        if (cache != nullptr && cache->set && cache->key == key) {
            statics = cache->bytes;
            left_out = cache->left_out;
            ++cache->reused;
        } else {
            PackageStats ps;
            std::vector<LeftOut> broken;
            const auto bake_ground = [&](scene::Document& d, std::vector<scene::Issue>& why) {
                std::vector<LeftOut> unread;
                detail::bind_colliders(project, d, chunk_dir, unread);
                const bool baked = bake_client_statics(d, chunk_dir, slot, statics, ps, why);
                detail::join_left_out(std::move(unread), ps.left_out);
                return baked;
            };
            if (!bake_whole(expand, chunk_dir, bake_ground, broken, issues)) return false;
            left_out = std::move(ps.left_out);
            detail::join_left_out(std::move(broken), left_out);
            if (cache != nullptr) {
                cache->key = key;
                cache->set = true;
                cache->bytes = statics;
                cache->left_out = left_out;
                cache->meshes = std::move(meshes);
                cache->mesh_digest = mesh_digest;
                ++cache->baked;
            }
        }
    }
    std::vector<std::uint8_t> terrain;
    if (slot.terrain != nullptr && slot.grid != nullptr) {
        const core::Sha256 key = cache != nullptr ? terrain_key(chunk_dir, slot) : core::Sha256{};
        if (cache != nullptr && cache->terrain_set && cache->terrain_key == key) {
            terrain = cache->terrain;
        } else {
            if (!bake_client_terrain(chunk_dir, slot, terrain, issues)) return false;
            if (cache != nullptr) { cache->terrain_key = key; cache->terrain_set = true; cache->terrain = terrain; }
        }
    }
    std::vector<std::uint8_t> cells;
    std::vector<std::uint16_t> blend;
    if (!bake_client_vegetation(chunk_dir, slot, cells, issues) || (!terrain.empty() && !bake_client_blend(chunk_dir, slot, blend, issues))) return false;
    if (!bake_whole(expand, chunk_dir, [&](scene::Document& d, std::vector<scene::Issue>& why) { return bake_client_package(d, chunk_dir, slot, out, stats, why, statics, terrain, cells, blend); }, drawn, issues)) return false;
    detail::join_left_out(std::move(drawn), left_out);
    // each edit bakes again: what the last bake of the unit has said is not said twice
    std::set<std::string> said;
    std::vector<LeftOut> fresh;
    for (const LeftOut& l : left_out) if (said.insert(l.text()).second && (cache == nullptr || !cache->said.contains(l.text()))) fresh.push_back(l);
    report_left_out(fresh);
    if (cache != nullptr) cache->said = std::move(said);
    stats.left_out = std::move(left_out);
    return true;
}

namespace {
// Whether a local placement mirrors: such a row draws with the other winding.
bool mirrored(const scene::Transform* t, const scene::AffineTransform* a) {
    if (a != nullptr) {
        const double* m = a->matrix;
        return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[3] * (m[1] * m[8] - m[2] * m[7]) + m[6] * (m[1] * m[5] - m[2] * m[4]) < 0;
    }
    return t != nullptr && (t->scale.x < 0) != ((t->scale.y < 0) != (t->scale.z < 0));
}
bool mirrored(const ecs::World& world, ecs::Entity e) { return mirrored(world.get_read<scene::Transform>(e), world.get_read<scene::AffineTransform>(e)); }
bool mirrored(const scene::Entity& e) {
    scene::Transform t;
    scene::AffineTransform a;
    std::vector<schema::Issue> issues;
    const auto read = [&](const char* type, void* into) {
        const auto it = e.components.find(type);
        const schema::Type* st = schema::find_type(type);
        return it != e.components.end() && st != nullptr && schema::from_json(*st, it->second, into, issues);
    };
    const bool affine = read("AffineTransform", &a);
    return mirrored(read("Transform", &t) ? &t : nullptr, affine ? &a : nullptr);
}
}  // namespace

RowUpdate update_client_row(ecs::World& world, std::uint32_t unit, const scene::Entity& e, const std::function<std::uint64_t(scene::LocalId)>& stable_of, std::span<const std::uint64_t> assets) {
    bool draws = false;
    std::vector<std::uint64_t> used;
    for (const auto& [name, value] : e.components) {
        const schema::Type* st = schema::find_type(name);
        if (st == nullptr || !is_client_component(*st)) continue;
        draws = true;
        detail::collect_assets(*st, value, used);
    }
    const auto name_of = [&](ecs::Entity at) { return world.get_read<scene::EntityName>(at); };
    if (const ecs::Entity above = e.parent.valid() ? ecs::find_stable(world, stable_of(e.parent)) : ecs::Entity{}; above.valid() && !draws)
        draws = name_of(above) != nullptr || world.has(above, core::fnv1a64("Animator"));  // what an animator may move by name
    const ecs::Entity row = ecs::find_stable(world, e.stable);
    const scene::SceneOwner* owner = row.valid() ? world.get_read<scene::SceneOwner>(row) : nullptr;
    if (owner == nullptr || owner->scene != scene::chunk_owner(unit)) return draws ? RowUpdate::Rebake : RowUpdate::Same;
    for (const std::uint64_t a : used) if (!std::binary_search(assets.begin(), assets.end(), a)) return RowUpdate::Rebake;
    if (mirrored(world, row) != mirrored(e)) return RowUpdate::Rebake;
    if (const scene::EntityName* n = name_of(row); n != nullptr && schema::intern_text(n->name) != e.name) return RowUpdate::Rebake;
    const bool bed = keeps_bed(e);
    const auto kept = [bed](const schema::Type& t) { return is_client_component(t) || t.name == "Transform" || t.name == "AffineTransform" || (bed && t.name == kBed); };
    switch (scene::update_values(world, row, e, kept, stable_of)) {
        case scene::ValueUpdate::Mismatch: return RowUpdate::Rebake;
        case scene::ValueUpdate::Same: return RowUpdate::Same;
        case scene::ValueUpdate::Written: break;
    }
    // rows that share a render key share an archetype: a new mesh, material or layer moves the row to its key's
    if (world.shared_value(row, kRenderBatchKey) != 0) {
        RenderKeyReader rk;
        if (!rk.init()) return RowUpdate::Written;
        bool flipped = false;
        for (ecs::Entity at = row; at.valid(); at = ecs::parent_of(world, at)) flipped = flipped != mirrored(world, at);
        if (const std::uint64_t key = rk.key(world.get_read(row, core::fnv1a64("MeshRenderer")), flipped); key != world.shared_value(row, kRenderBatchKey)) world.set_shared(row, ecs::SharedValue{kRenderBatchKey, key});
    }
    return RowUpdate::Written;
}

bool set_client_blend(std::vector<std::uint8_t>& package, std::span<const std::uint16_t> blend, std::string& error) {
    ClientPackage p;
    if (!decode_client_package(package, p, error)) return false;
    if (!blend.empty() && (p.terrain.head == nullptr || blend.size() != p.terrain.quads.size())) { error = "a package's soft borders hold a word per quad of its surface map"; return false; }
    if (blend.empty() && p.terrain.blend.empty()) return true;
    SectionEntry old[kMemberSections]{}, now[kMemberSections]{};
    std::memcpy(old, package.data() + kTableAt, p.header.sections * sizeof(SectionEntry));
    for (std::size_t k = 0; k < kMemberSections; ++k) now[k] = SectionEntry{static_cast<std::uint32_t>(k + 1), k != 7 ? old[k].items : blend.empty() ? 0u : p.terrain.head->samples, 0, k != 7 ? old[k].bytes : static_cast<std::uint32_t>(blend.size() * 2)};
    const std::size_t count = p.header.sections >= kFlowSections ? p.header.sections : !blend.empty() ? kSectionsBlend : now[6].bytes == 0 ? kSections : kSectionsCells;
    std::size_t at = align_up(kTableAt + count * sizeof(SectionEntry));
    for (std::size_t k = 0; k < count; ++k) { now[k].offset = static_cast<std::uint32_t>(at); at = align_up(at + now[k].bytes); }
    ClientPackageHeader h = p.header;
    h.sections = static_cast<std::uint32_t>(count);
    h.version = count == kMemberSections ? kClientGroupPackageVersion : count == kFlowSections ? kClientFlowPackageVersion : count == kSectionsBlend ? kClientPackageVersionBlend : count == kSectionsCells ? kClientPackageVersionCells : kClientPackageVersion;
    std::vector<std::uint8_t> out(now[count - 1].offset + now[count - 1].bytes, 0);
    put(out, 0, &h, sizeof h);
    put(out, kTableAt, now, count * sizeof(SectionEntry));
    for (std::size_t k = 0; k < count; ++k) if (k != 7) put(out, now[k].offset, package.data() + old[k].offset, now[k].bytes);
    if (!blend.empty()) put(out, now[7].offset, blend.data(), blend.size() * 2);
    package = std::move(out);
    return true;
}

bool decode_client_package(std::span<const std::uint8_t> bytes, ClientPackage& out, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.client-decode", "streaming");
    static_assert(alignof(ClientTerrainHead) <= alignof(std::uint64_t) && alignof(ClientVegetationHead) <= alignof(std::uint64_t) && alignof(StableEntry) <= alignof(std::uint64_t));
    if (reinterpret_cast<std::uintptr_t>(bytes.data()) % alignof(std::uint64_t) != 0) { error = "the package bytes do not start on 8 bytes"; return false; }
    if (bytes.size() < kTableAt + kSections * sizeof(SectionEntry)) { error = "shorter than its header and section table"; return false; }
    ClientPackage p;
    std::memcpy(&p.header, bytes.data(), sizeof p.header);
    const ClientPackageHeader& h = p.header;
    if (std::memcmp(h.magic, kClientPackageMagic, 8) != 0) { error = "not a client package (magic JAGECPKG)"; return false; }
    if (h.version < kClientPackageVersion || h.version > kClientGroupPackageVersion || h.version == 9) { error = "client package version " + std::to_string(h.version) + ", this engine reads " + std::to_string(kClientPackageVersion) + " to " + std::to_string(kClientGroupPackageVersion); return false; }
    const std::size_t count = h.version == kClientGroupPackageVersion ? kMemberSections : h.version == kClientFlowPackageVersion ? kFlowSections : h.version == kClientPackageVersion ? kSections : h.version == kClientPackageVersionCells ? kSectionsCells : kSectionsBlend;
    if (h.sections != count || h.zero != 0 || h.zero2 != 0) { error = "the header of version " + std::to_string(h.version) + " does not name " + std::to_string(count) + " sections"; return false; }
    if (bytes.size() < kTableAt + count * sizeof(SectionEntry)) { error = "shorter than its header and section table"; return false; }
    SectionEntry s[kMemberSections];
    std::memcpy(s, bytes.data() + kTableAt, count * sizeof(SectionEntry));
    std::uint64_t end = kTableAt + count * sizeof(SectionEntry);
    for (std::size_t i = 0; i < count; ++i) {
        if (s[i].id != i + 1 || s[i].offset % kPackageAlign != 0 || static_cast<std::uint64_t>(s[i].offset) + s[i].bytes > bytes.size()) { error = "section " + std::to_string(i + 1) + " lies outside the package"; return false; }
        // in id order and disjoint, as written: the statics are the last section
        if (s[i].offset < end) { error = "section " + std::to_string(i + 1) + " overlaps the section or table before it"; return false; }
        end = static_cast<std::uint64_t>(s[i].offset) + s[i].bytes;
    }
    const auto at = [&](std::size_t i) { return bytes.data() + s[i].offset; };
    if (s[0].items != h.rows || s[0].bytes < 8 || std::memcmp(at(0), "JAGECHNK", 8) != 0) { error = "the entity section is not a JAGECHNK bake of the header's rows"; return false; }
    p.entities = bytes.subspan(s[0].offset, s[0].bytes);
    if (s[1].items != h.assets || s[1].bytes != static_cast<std::uint64_t>(h.assets) * 8) { error = "the asset section does not hold the header's ids"; return false; }
    p.assets = std::span<const std::uint64_t>(reinterpret_cast<const std::uint64_t*>(at(1)), h.assets);
    for (std::size_t i = 0; i < p.assets.size(); ++i)
        if (p.assets[i] == 0 || (i != 0 && !(p.assets[i - 1] < p.assets[i]))) { error = "asset id " + std::to_string(i) + " is zero or out of order"; return false; }
    if (s[2].items != h.stable || s[2].bytes != static_cast<std::uint64_t>(h.stable) * sizeof(StableEntry)) { error = "the stable-id section does not hold the header's entries"; return false; }
    p.stable = std::span<const StableEntry>(reinterpret_cast<const StableEntry*>(at(2)), h.stable);
    std::uint32_t externals = 0;
    for (std::size_t i = 0; i < p.stable.size(); ++i) {
        const StableEntry& e = p.stable[i];
        const bool row = e.kind == static_cast<std::uint32_t>(StableKind::Row) || e.kind == static_cast<std::uint32_t>(StableKind::External);
        if (!row || e.index >= h.rows || (i != 0 && !(p.stable[i - 1].stable < e.stable))) { error = "stable-id entry " + std::to_string(i) + " is out of range or out of order"; return false; }
        if (e.kind == static_cast<std::uint32_t>(StableKind::External)) ++externals;
    }
    if (externals != h.externals) { error = "the header's external count differs from the stable-id table"; return false; }
    if (s[3].bytes != static_cast<std::uint64_t>(s[3].items) * 4) { error = "the referrer section has the wrong size"; return false; }
    p.referrers = std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(at(3)), s[3].items);
    for (std::size_t i = 0; i < p.referrers.size(); ++i)
        if (p.referrers[i] >= h.rows || (i != 0 && !(p.referrers[i - 1] < p.referrers[i]))) { error = "referrer " + std::to_string(i) + " is out of range or out of order"; return false; }
    if (s[4].bytes != 0) {
        // the static colliders are a server package of their own, checked when the decode job restores its block
        if (s[4].bytes < 8 || std::memcmp(at(4), kPackageMagic, 8) != 0) { error = "the statics section is not a server package"; return false; }
        p.statics = bytes.subspan(s[4].offset, s[4].bytes);
    } else if (s[4].items != 0) {
        error = "the statics section names colliders and holds none";
        return false;
    }
    if (s[5].bytes != 0) {
        if (s[5].bytes < sizeof(ClientTerrainHead)) { error = "the terrain section is shorter than its head"; return false; }
        const auto* t = reinterpret_cast<const ClientTerrainHead*>(at(5));
        const std::uint32_t n = t->samples;
        if (n < scene::kMinHeightSamples || n > scene::kMaxHeightSamples || s[5].items != n || t->heights.samples != n) { error = "the terrain section's samples per axis are not one tile's"; return false; }
        scene::WorldTerrain grid;
        grid.samples = n;
        grid.base = t->base;
        grid.quantum = t->quantum;
        std::string why;
        const std::uint64_t wide = static_cast<std::uint64_t>(n) + 5, inner = static_cast<std::uint64_t>(n) - 1, ring = (wide * wide - inner * inner + 7) / 8;
        if (t->apron != terrain::kApron || (t->ring_bytes != 0 && t->ring_bytes != ring) || !grid.valid(why)) { error = "the terrain head is out of range" + (why.empty() ? std::string() : ": " + why); return false; }
        if (!scene::check_heights_head(t->heights, why)) { error = "the terrain's heights head: " + why; return false; }
        const std::uint64_t side = static_cast<std::uint64_t>(n) + 2ull * terrain::kApron, quads = static_cast<std::uint64_t>(n) + 1;
        const std::uint64_t layers_at = (sizeof(ClientTerrainHead) + side * side * 2 + quads * quads + t->ring_bytes + 7) & ~std::uint64_t{7};
        TerrainLayersHead lh;
        if (s[5].bytes >= layers_at + sizeof lh) std::memcpy(&lh, at(5) + layers_at, sizeof lh);
        const bool layers_fine = lh.layers <= 255 && (lh.paint_bytes == 0 ? lh.layers == 0 : lh.paint_bytes == (side - 1) * (side - 1) && lh.layers != 0);
        if (!layers_fine || s[5].bytes != layers_at + sizeof lh + static_cast<std::uint64_t>(lh.layers) * sizeof(physics::TerrainLayerMaterial) + lh.paint_bytes) {
            error = "the terrain section does not hold its head's codes, surface quads, apron holes, layer materials and paint";
            return false;
        }
        if (lh.layers != 0) {
            p.terrain.layers = std::span<const physics::TerrainLayerMaterial>(reinterpret_cast<const physics::TerrainLayerMaterial*>(at(5) + layers_at + sizeof lh), lh.layers);
            p.terrain.paint = std::span<const std::uint8_t>(at(5) + layers_at + sizeof lh + static_cast<std::size_t>(lh.layers) * sizeof(physics::TerrainLayerMaterial), lh.paint_bytes);
            for (const physics::TerrainLayerMaterial& l : p.terrain.layers) if (!std::isfinite(l.friction) || !std::isfinite(l.restitution)) { error = "a terrain layer's friction or restitution is not finite"; return false; }
        }
        p.terrain.head = t;
        p.terrain.codes = std::span<const std::uint16_t>(reinterpret_cast<const std::uint16_t*>(at(5) + sizeof(ClientTerrainHead)), static_cast<std::size_t>(side * side));
        p.terrain.quads = std::span<const std::uint8_t>(at(5) + sizeof(ClientTerrainHead) + side * side * 2, static_cast<std::size_t>(quads * quads));
        p.terrain.apron_holes = std::span<const std::uint8_t>(at(5) + sizeof(ClientTerrainHead) + side * side * 2 + quads * quads, t->ring_bytes);
        std::uint64_t cut = 0;
        for (std::uint64_t z = 1; z < n; ++z)
            for (std::uint64_t x = 1; x < n; ++x) cut += p.terrain.quads[static_cast<std::size_t>(z * quads + x)] == terrain::kCutQuad ? 1u : 0u;
        if (cut != t->hole_quads) { error = "the terrain's cut quads differ from its head's count"; return false; }
    } else if (s[5].items != 0) {
        error = "the terrain section names samples and holds none";
        return false;
    }
    if (count >= kSectionsBlend && s[6].bytes == 0 && s[6].items != 0) { error = "the vegetation section names quads and holds none"; return false; }
    if (count == kSectionsCells || (count >= kSectionsBlend && s[6].bytes != 0)) {
        if (s[6].bytes < sizeof(ClientVegetationHead)) { error = "the vegetation section is shorter than its head"; return false; }
        const auto* v = reinterpret_cast<const ClientVegetationHead*>(at(6));
        if (v->quads == 0 || v->quads > vegetation::kMaxQuads || s[6].items != v->quads || v->zero[0] != 0 || v->zero[1] != 0) { error = "the vegetation head's quads per axis are out of range"; return false; }
        if (p.terrain.head != nullptr && v->quads + 1 != p.terrain.head->samples) { error = "the vegetation section's " + std::to_string(v->quads) + " quads per axis are not the terrain's"; return false; }
        if (s[6].bytes != sizeof(ClientVegetationHead) + static_cast<std::uint64_t>(v->stream)) { error = "the vegetation section does not hold its head's stream"; return false; }
        p.vegetation.head = v;
        p.vegetation.stream = bytes.subspan(s[6].offset + sizeof(ClientVegetationHead), v->stream);
    }
    if (count == kSectionsBlend || (count >= kFlowSections && (s[7].bytes != 0 || s[7].items != 0))) {
        if (p.terrain.head == nullptr || s[7].items != p.terrain.head->samples || s[7].bytes != p.terrain.quads.size() * 2) { error = "the soft border section does not hold a word per quad of the terrain's surface map"; return false; }
        p.terrain.blend = std::span<const std::uint16_t>(reinterpret_cast<const std::uint16_t*>(at(7)), p.terrain.quads.size());
        for (const std::uint16_t v : p.terrain.blend) if (v != 0 && (v >> 8) == 0) { error = "the soft border section names a second layer without a share"; return false; }
    }
    if (count == kFlowSections || (count > kFlowSections && (s[8].bytes || s[8].items))) {
        const auto decode = flow_section().decode;
        if (s[8].items != 1 || !s[8].bytes || !decode) { error = "missing water flow data or reader"; return false; }
        if (!decode(bytes.subspan(s[8].offset, s[8].bytes), p.flows, error)) return false;
    }
    if (count == kMemberSections && (s[9].bytes || s[9].items)) { error = "unsupported client section 10"; return false; }
    if (count == kMemberSections) {
        if (!s[10].items || s[10].bytes != sizeof(ClientMember) * s[10].items) { error = "invalid group member table"; return false; }
        p.members = {reinterpret_cast<const ClientMember*>(at(10)), s[10].items};
        for (const auto& member : p.members) {
            if (!member.group || member.levels < 2 || member.level >= member.levels || member.zero || !member.mesh ||
                !std::isfinite(member.x) || !std::isfinite(member.y) || !std::isfinite(member.z) || !std::isfinite(member.size)) {
                error = "invalid group member";
                return false;
            }
        }
    }
    p.bytes = bytes.size();
    p.terrain_bytes = s[5].bytes;
    out = p;
    return true;
}

void client_terrain_desc(const ClientTerrain& terrain, std::vector<float>& heights, std::vector<std::uint8_t>& holes, physics::StaticTerrain& out) {
    out = physics::StaticTerrain{};
    heights.clear();
    holes.clear();
    if (terrain.head == nullptr) return;
    const ClientTerrainHead& t = *terrain.head;
    scene::WorldTerrain grid;
    grid.base = t.base;
    grid.quantum = t.quantum;
    heights.resize(terrain.codes.size());
    for (std::size_t i = 0; i < heights.size(); ++i) heights[i] = terrain::code_height(grid, terrain.codes[i]);
    const std::uint32_t q = t.samples - 1, stride = t.samples + 1;
    if (t.hole_quads != 0) {
        holes.assign((static_cast<std::size_t>(q) * q + 7) / 8, 0);
        for (std::uint32_t z = 0; z < q; ++z)
            for (std::uint32_t x = 0; x < q; ++x) {
                if (terrain.quads[static_cast<std::size_t>(z + 1) * stride + x + 1] != terrain::kCutQuad) continue;
                const std::size_t i = static_cast<std::size_t>(z) * q + x;
                holes[i >> 3] = static_cast<std::uint8_t>(holes[i >> 3] | (1u << (i & 7u)));
            }
    }
    const scene::HeightsHead& h = t.heights;
    out.stable_id = h.stable;
    out.samples = t.samples;
    out.spacing = h.spacing;
    out.origin = physics::Vec3{static_cast<float>(h.corner[0]), static_cast<float>(h.corner[1]), static_cast<float>(h.corner[2])};
    out.heights = heights;
    out.apron = t.apron;
    out.min_height = static_cast<float>(t.base);
    out.max_height = static_cast<float>(t.base + t.quantum * 65535.0);
    out.holes = holes;
    out.apron_holes = terrain.apron_holes;
    out.friction = h.friction;
    out.restitution = h.restitution;
    out.paint = terrain.paint;
    out.layers = terrain.layers;
    out.layer = h.layer;
    out.collides_with = h.collides_with;
}

bool prepare_client_block(const ClientPackage& package, const ServerPackage& statics, std::uint32_t chunk, physics::PreparedBlock& out, bool& restored, std::string& error,
                          std::span<const std::uint64_t> excluded, const schema::Vec3d* frame_ecef) {
    JAGE_PROFILE_ZONE("streaming.client-block", "streaming");
    restored = false;
    const bool colliders = statics.header.statics != 0;
    if (!colliders && package.terrain.head == nullptr) { error = "chunk " + std::to_string(chunk) + ": no static colliders and no terrain"; return false; }
    std::vector<physics::StaticRecord> records;
    physics::StaticBlockDesc desc;
    static_block_desc(statics, chunk, records, desc);
    if (frame_ecef != nullptr) {
        desc.frame_ecef = *frame_ecef;
        desc.has_frame = true;
    }
    // without colliders the block sits where the server's does: at the cell's corner, which is the tile's
    if (!colliders) desc.origin = physics::Vec3{static_cast<float>(package.terrain.head->heights.corner[0]), static_cast<float>(package.terrain.head->heights.corner[1]), static_cast<float>(package.terrain.head->heights.corner[2])};
    std::vector<float> heights;
    std::vector<std::uint8_t> holes;
    client_terrain_desc(package.terrain, heights, holes, desc.terrain);
    // a relative desc takes the terrain corner from the block's f32 origin, as static_block_desc does
    if (desc.relative && package.terrain.head != nullptr) {
        const double* c = package.terrain.head->heights.corner;
        desc.terrain.origin = physics::Vec3{static_cast<float>(c[0] - static_cast<double>(desc.origin.x)), static_cast<float>(c[1] - static_cast<double>(desc.origin.y)), static_cast<float>(c[2] - static_cast<double>(desc.origin.z))};
    }
    if (!excluded.empty()) {
        std::erase_if(records, [&](const physics::StaticRecord& r) { return std::binary_search(excluded.begin(), excluded.end(), r.stable_id); });
        desc.records = records;
    }
    restored = excluded.empty() && colliders && !statics.shapes.empty() && statics.shapes_format == physics::static_block_format();
    if (restored) return physics::restore_static_block_building_terrain(desc, statics.shapes, out, error);
    return physics::prepare_static_block(desc, out, error);
}

bool commit_client_package(ecs::World& world, const ClientPackage& package, std::vector<ecs::Entity>& rows, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.client-commit", "streaming");
    if (!detail::commit_baked_rows(world, package.entities, package.names_taken, package.stable, package.referrers, package.header.externals, package.header.rows, rows, error)) return false;
    if (package.flows) package.flows(world, rows);
    return true;
}

std::int32_t cells_for_radius(double radius_m, double cell_m) noexcept {
    if (!(radius_m > 0) || !(cell_m > 0)) return 0;
    return core::saturate_cast<std::int32_t>(std::ceil(radius_m / cell_m));
}

std::uint64_t sources_key(ecs::Query& sources) {
    std::uint64_t key = sources.entity_count();
    for (ecs::ChunkView& v : sources.chunks()) {
        const auto src = v.get_read<StreamingSource>();
        const auto ids = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const std::uint64_t item[2] = {ids[r].id(), static_cast<std::uint32_t>(src[r].activate_radius)};
            key = core::xxh64(item, sizeof item, key);
        }
    }
    return key;
}

bool client_ring_covers_interest(std::int32_t activate_radius, double cell_m, double leave_radius_m, std::uint32_t door_hops, std::string& error) {
    const std::int64_t need = static_cast<std::int64_t>(cells_for_radius(leave_radius_m, cell_m)) + door_hops;
    if (activate_radius >= need) return true;
    error = "the client's activate ring of " + std::to_string(activate_radius) + " cells does not hold every chunk a ghost at the interest's leave radius of " + std::to_string(leave_radius_m) + " m can stand in: " +
            "it needs " + std::to_string(need) + " hops, cells of " + std::to_string(cell_m) + " m" + (door_hops != 0 ? " and " + std::to_string(door_hops) + " door hops" : std::string());
    return false;
}

}  // namespace jage::streaming
