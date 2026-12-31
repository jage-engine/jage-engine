#include "jage/streaming/builder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <utility>

#include "jage/assets/source_stamp.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/references.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/parallel.hpp"
#include "cell_reader.hpp"
#include "placement.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/space.hpp"
#include "jage/terrain/files_behind.hpp"

namespace jage::streaming {
namespace {

using detail::Affine;
using detail::local_transform;
using detail::read_numbers;
using detail::collect_refs;

constexpr char kStateMagic[8] = {'J', 'A', 'G', 'E', 'W', 'S', 'T', 'A'};
constexpr std::uint32_t kStateVersion = 19;  // 19: whether it holds a CSG body or combine, and the meshes its bodies start as; 18: how far a graph chunk's objects reach; 17: the prefabs, each chunk's own among them, and the physics materials; 16: whether a chunk's Water names a flow field; 15: the water fields baked into each chunk; 14: the blend files; 12: the object an issue or a reference is of; 11: whether it holds an Enabled; 8: the mesh assets the colliders name; 9: each directory's stamps and the terrain report; 10: the cells files in it
constexpr std::uint32_t kWorldOwner = 0xFFFFFFFEu;

struct StoredIssue {
    bool error = true;
    std::string file, entity, component, field, expected, message;  // file relative to the chunk directory
    bool of_object = false;
    std::uint64_t stable = 0;
    bool names_nothing = false;  // not in the state: a directory with an error is read again
    bool unknown_type = false;   // nor this
    bool newer = false;          // never stored: a chunk that did not load is read again
    bool unknown_field = false;  // a warning whose chunk is read again: the next code may declare the field
    [[nodiscard]] scene::Issue in(const std::string& dir) const {
        scene::Issue i = scene::Issue{file.empty() ? dir : platform::join(dir, file), entity, component, field, expected, message, unknown_type, of_object, stable};
        i.newer = newer;
        i.unknown_field = unknown_field;
        return i;
    }
};
struct Ref {
    std::string entity, component, field;
    std::uint64_t target = 0, from = 0;  // stable ids
};
struct CsgUse {
    bool any = false;                   // a CsgBody or a CsgCombine
    std::vector<std::uint64_t> meshes;  // what its CsgBodies start as, ascending
};
struct Summary {
    core::Sha256 digest;
    core::Sha256 stamps;   // directory_stamps of the directory the digest was read from
    bool settled = false;  // its newest file was older than the volume's clock by kStampSettleNs: equal stamps keep the digest
    bool loaded = false;
    std::uint32_t flags = 0;  // always-loaded, explicit bounds, outlier
    std::uint32_t layers = 0;
    bool has_bounds = false, has_cover = false;
    double min[3]{}, max[3]{};
    double cover_min[2]{}, cover_max[2]{};  // x and z of the content inside the grid: an outlier is left out of the cover
    std::uint32_t entities = 0, shapes = 0;
    std::vector<std::pair<std::uint64_t, std::string>> stable;  // by id, with the entity's name
    std::vector<Ref> refs;                                      // references by stable id
    std::vector<StoredIssue> issues;
    std::vector<scene::ChunkPortal> portals;
    std::vector<MaterialUse> materials;                         // deduplicated (material_id, layout_hash) pairs used in the chunk
    std::vector<MaterialUse> flipped_materials;                 // deduplicated pairs drawn under det < 0
    std::vector<std::uint64_t> meshes;                          // collider meshes and water fields in the package, ascending
    std::vector<std::uint64_t> physics;                         // the physics materials of its colliders, ascending
    std::vector<std::string> prefabs;                           // the prefabs its objects name, ascending
    core::Sha256 prefab_state;                                  // prefab_state() of them when it was summarised
    bool enabled = false;                                       // an object or a prefab of it has an Enabled
    bool flows = false;                                         // a Water of it or of a prefab of it names a flow field
    CsgUse csg;                                                 // of it and of its prefabs
    bool unread = false;                                        // an object file was not read; not in the state: a directory with an error is read again
    bool gone = false;                                          // a field names a local id the document lacks; as `unread`
    bool unknown = false;                                       // a component no code knows, whose fields were not looked at; as `unread`
    bool declared = false;                                      // chunk.json bounds, the space of a graph chunk
    double declared_min[3]{}, declared_max[3]{};
    SpaceReach stands;                                              // the positions of a graph chunk's or a layer directory's objects
};

bool parse_material_hex(std::string_view text, std::uint64_t& out) noexcept {
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    for (const char c : text) {
        const std::uint64_t d = c >= '0' && c <= '9' ? static_cast<std::uint64_t>(c - '0')
            : c >= 'a' && c <= 'f' ? static_cast<std::uint64_t>(c - 'a' + 10)
            : c >= 'A' && c <= 'F' ? static_cast<std::uint64_t>(c - 'A' + 10) : 16u;
        if (d >= 16u) return false;
        v = (v << 4) | d;
    }
    if (v == 0) return false;
    out = v;
    return true;
}

void collect_material_value(const core::json::Value& v, std::vector<MaterialUse>& out) {
    if (v.type() == core::json::Type::String) {
        std::uint64_t id = 0;
        if (parse_material_hex(v.as_string(), id)) out.push_back(MaterialUse{id, 0u});
    } else if (v.type() == core::json::Type::Array) {
        for (const core::json::Value& e : v.as_array()) collect_material_value(e, out);
    }
}

void sort_unique_materials(std::vector<MaterialUse>& list) {
    std::sort(list.begin(), list.end(), [](const MaterialUse& a, const MaterialUse& b) { return std::tie(a.material_id, a.layout_hash) < std::tie(b.material_id, b.layout_hash); });
    list.erase(std::unique(list.begin(), list.end(), [](const MaterialUse& a, const MaterialUse& b) { return a.material_id == b.material_id && a.layout_hash == b.layout_hash; }), list.end());
}

std::string relative(std::string_view file, std::string_view dir) {
    if (file.size() > dir.size() && file.substr(0, dir.size()) == dir && file[dir.size()] == '/') return std::string(file.substr(dir.size() + 1));
    return std::string(file);
}

// A registered prefab: its files, the prefabs it holds, and what an instance of it brings into a chunk.
struct PrefabMaterials {
    core::Sha256 digest, stamps;        // of its folder, as Summary's
    bool settled = false;
    std::vector<std::string> holds;     // the prefabs its own objects name, ascending
    core::Sha256 deep;                  // the content of it and of every prefab below it
    std::vector<MaterialUse> all;
    std::vector<MaterialUse> flipped;
    std::vector<std::uint64_t> meshes;  // the meshes of its colliders and the water fields baked into the chunk
    std::vector<std::uint64_t> physics; // the physics materials of its colliders
    bool enabled = false;               // an object of it has an Enabled
    bool flows = false;                 // a Water of it names a flow field
    CsgUse csg;
};

void collect_csg(const scene::Entity& e, CsgUse& csg) {
    const auto body = e.components.find("CsgBody");
    csg.any = csg.any || body != e.components.end() || e.components.contains("CsgCombine");
    const core::json::Value* source = body != e.components.end() ? body->second.find("source") : nullptr;
    const core::json::Value* kind = source != nullptr ? source->find("kind") : nullptr;
    const core::json::Value* mesh = source != nullptr ? source->find("mesh") : nullptr;
    std::uint64_t id = 0;
    if (kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "Mesh" && mesh != nullptr && mesh->type() == core::json::Type::String && parse_material_hex(mesh->as_string(), id)) csg.meshes.push_back(id);
}
void collect_baked_assets(const scene::Entity& e, std::vector<std::uint64_t>& out, std::vector<std::uint64_t>& physics, bool& flows, CsgUse& csg) {
    collect_csg(e, csg);
    const auto collect = [&](const char* type, const char* field) {
        const auto c = e.components.find(type);
        const auto* asset = c != e.components.end() ? c->second.find(field) : nullptr;
        std::uint64_t id = 0;
        if (asset && asset->type() == core::json::Type::String && parse_material_hex(asset->as_string(), id)) out.push_back(id);
        return id != 0;
    };
    (void)collect("Collider", "mesh");
    flows = collect("Water", "flow_field") || flows;
    // read as the bake binds it
    if (const auto c = e.components.find("Collider"); c != e.components.end())
        if (const core::json::Value* m = c->second.find("material"); m != nullptr && m->type() == core::json::Type::String)
            if (const std::uint64_t id = std::strtoull(m->as_string().c_str(), nullptr, 16); id != 0) physics.push_back(id);
}
template <typename T> void sort_unique(std::vector<T>& ids) { std::sort(ids.begin(), ids.end()); ids.erase(std::unique(ids.begin(), ids.end()), ids.end()); }

struct WorldContext {
    const scene::Project* project = nullptr;
    scene::WorldGrid grid;
    std::vector<std::string> layers;
    std::map<std::string, PrefabMaterials, std::less<>> prefab_mats;  // the registered prefabs: a bake expands no other
    std::map<std::uint64_t, core::Sha256> physics;                    // each physics material of the project, by what a bake reads of it
};

Affine entity_local_affine(const scene::Entity& e) {
    if (const auto ait = e.components.find("AffineTransform"); ait != e.components.end()) {
        double m[12] = {};
        if (scene::read_affine_json(ait->second, m)) return detail::affine_from_column_major(m);
    }
    if (const auto t = e.components.find("Transform"); t != e.components.end()) return local_transform(t->second);
    return Affine{};
}

bool is_material_override_path(std::string_view path) noexcept {
    return path == "MeshRenderer/material" || path == "MeshRenderer/materials" ||
           path.ends_with("/MeshRenderer/material") || path.ends_with("/MeshRenderer/materials");
}

// Prefab documents as the bakes load them: none that project.json does not name.
scene::PrefabLoader registered_prefabs(const WorldContext& world, scene::PrefabCache& loaded) {
    return [&world, &loaded](std::string_view path) -> const scene::Document* { return world.prefab_mats.contains(path) ? loaded.get(*world.project, path) : nullptr; };
}

std::vector<std::string> held_prefabs(const scene::Document& doc) {
    std::vector<std::string> out;
    for (const scene::LocalId id : doc.all())
        if (const scene::Entity* e = doc.find(id); e != nullptr && e->prefab != nullptr && !e->prefab->path.empty()) out.push_back(e->prefab->path);
    sort_unique(out);
    return out;
}

void read_prefab_content(const WorldContext& world, scene::PrefabCache& loaded, const std::string& path, PrefabMaterials& pm) {
    const scene::Document* doc = loaded.get(*world.project, path);
    if (doc == nullptr) return;
    scene::Document expanded;
    std::vector<scene::Issue> pissues;
    (void)scene::expand_prefabs(*doc, registered_prefabs(world, loaded), expanded, pissues);
    std::map<std::uint32_t, Affine> worlds;
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        if (e == nullptr) continue;
        Affine parent;
        if (e->parent.valid()) if (const auto it = worlds.find(e->parent.value); it != worlds.end()) parent = it->second;
        const Affine m = parent * entity_local_affine(*e);
        worlds[id.value] = m;
        collect_baked_assets(*e, pm.meshes, pm.physics, pm.flows, pm.csg);
        pm.enabled = pm.enabled || e->components.contains("Enabled");
        const bool neg = m.det() < 0.0;
        if (const auto mr = e->components.find("MeshRenderer"); mr != e->components.end()) {
            if (const core::json::Value* mv = mr->second.find("material")) { collect_material_value(*mv, pm.all); if (neg) collect_material_value(*mv, pm.flipped); }
            if (const core::json::Value* ms = mr->second.find("materials")) { collect_material_value(*ms, pm.all); if (neg) collect_material_value(*ms, pm.flipped); }
        }
    }
    sort_unique_materials(pm.all);
    sort_unique_materials(pm.flipped);
    sort_unique(pm.meshes);
    sort_unique(pm.physics);
    sort_unique(pm.csg.meshes);
}

// The content of the prefabs `paths` names and of every one below them; zero for none.
core::Sha256 prefab_state(const WorldContext& world, const std::vector<std::string>& paths) {
    if (paths.empty()) return {};
    core::Sha256Stream h;
    for (const std::string& path : paths) {
        const auto it = world.prefab_mats.find(path);
        h.update(path + (it != world.prefab_mats.end() ? "\n" : "\nnot registered\n"));
        if (it != world.prefab_mats.end()) h.update(std::span<const std::uint8_t>(it->second.deep.bytes));
    }
    return h.finish();
}

// What a bake reads of the physics materials `ids`: their values, and which of them the project does not have.
core::Sha256 physics_state(const WorldContext& world, std::span<const std::uint64_t> ids) {
    core::Sha256Stream h;
    for (const std::uint64_t id : ids) {
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&id), sizeof id));
        const auto it = world.physics.find(id);
        h.update(std::span<const std::uint8_t>(it != world.physics.end() ? it->second.bytes : core::Sha256{}.bytes));
    }
    return h.finish();
}

// What the bake of a document reads of the project beside its folder and its colliders' meshes; zero when it names nothing.
core::Sha256 uses_state(const WorldContext& world, const Summary& s) {
    if (s.prefabs.empty() && s.physics.empty()) return {};
    core::Sha256Stream h;
    h.update(std::span<const std::uint8_t>(prefab_state(world, s.prefabs).bytes));
    h.update(std::span<const std::uint8_t>(physics_state(world, s.physics).bytes));
    return h.finish();
}

void read_physics_materials(WorldContext& world) {
    std::map<std::uint64_t, core::Sha256Stream> streams;
    for (const physics::ProjectMaterial& m : physics::project_materials(*world.project)) {
        const std::uint32_t parts[3] = {m.error.empty() ? 1u : 0u, std::bit_cast<std::uint32_t>(m.values.friction), std::bit_cast<std::uint32_t>(m.values.restitution)};
        streams[m.id].update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(parts), sizeof parts));
    }
    for (auto& [id, h] : streams) world.physics[id] = h.finish();
}

// Every registered prefab. One whose files' stamps are settled as last time is not opened, and one is expanded again only when it or a prefab below it changed.
void read_prefabs(WorldContext& world, const std::map<std::string, PrefabMaterials, std::less<>>& previous, unsigned workers, std::int64_t clock_ns, const std::atomic<bool>* stop) {
    JAGE_PROFILE_ZONE("streaming.prefabs", "streaming");
    const scene::Project& project = *world.project;
    for (const scene::DocumentEntry& d : project.documents()) if (d.kind == "prefab") world.prefab_mats.try_emplace(d.path);
    std::vector<std::pair<const std::string*, PrefabMaterials*>> list;
    for (auto& [path, pm] : world.prefab_mats) list.emplace_back(&path, &pm);
    const auto stopped = [stop] { return stop != nullptr && stop->load(std::memory_order_acquire); };
    scene::PrefabCache loaded;
    for_each_chunk(list.size(), workers, "jage-world-prefab", [&](std::size_t i) {
        if (stopped()) return;
        const std::string& path = *list[i].first;
        PrefabMaterials& pm = *list[i].second;
        std::string dir, why;
        if (!project.below(project.folder(), path, dir, why)) return;
        const platform::ResolvedRoot* root = project.resolved_root().get();
        std::int64_t newest = 0;
        pm.stamps = scene::directory_stamps(dir, root, newest);
        const auto it = previous.find(path);
        const bool unread = it != previous.end() && it->second.settled && it->second.stamps == pm.stamps;
        pm.digest = unread ? it->second.digest : scene::directory_digest(dir, root);
        pm.settled = unread || assets::stamp_settles(newest, clock_ns);
        if (it != previous.end() && it->second.digest == pm.digest) pm.holds = it->second.holds;
        else if (const scene::Document* doc = loaded.get(project, path)) pm.holds = held_prefabs(*doc);
    });
    for (auto& [path, pm] : world.prefab_mats) {
        std::set<std::string_view> below{path};
        std::vector<std::string_view> open{path};
        while (!open.empty()) {
            const auto it = world.prefab_mats.find(open.back());
            open.pop_back();
            if (it == world.prefab_mats.end()) continue;
            for (const std::string& held : it->second.holds) if (below.insert(held).second) open.push_back(held);
        }
        core::Sha256Stream h;
        for (const std::string_view held : below) {
            const auto it = world.prefab_mats.find(held);
            h.update(std::string(held) + (it != world.prefab_mats.end() ? "\n" : "\nnot registered\n"));
            if (it != world.prefab_mats.end()) h.update(std::span<const std::uint8_t>(it->second.digest.bytes));
        }
        pm.deep = h.finish();
    }
    for_each_chunk(list.size(), workers, "jage-world-prefab", [&](std::size_t i) {
        if (stopped()) return;
        PrefabMaterials& pm = *list[i].second;
        const auto it = previous.find(*list[i].first);
        if (it == previous.end() || !(it->second.deep == pm.deep)) { read_prefab_content(world, loaded, *list[i].first, pm); return; }
        pm.all = it->second.all;
        pm.flipped = it->second.flipped;
        pm.meshes = it->second.meshes;
        pm.physics = it->second.physics;
        pm.enabled = it->second.enabled;
        pm.flows = it->second.flows;
        pm.csg = it->second.csg;
    });
}

// what the index and the reference check need from one loaded document
void summarise(const scene::Document& doc, const WorldContext& world, bool check_outliers, Summary& s) {
    struct Placed { Affine m; bool outside = false; };
    std::map<std::uint32_t, Placed> worlds;
    bool has_prefab_overrides = false;
    const double extent_x = world.grid.origin_x + static_cast<double>(world.grid.count_x) * world.grid.cell;
    const double extent_z = world.grid.origin_z + static_cast<double>(world.grid.count_z) * world.grid.cell;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        ++s.entities;
        s.enabled = s.enabled || e->components.contains("Enabled");
        Affine parent;
        bool parent_outside = false;
        if (e->parent.valid()) if (const auto it = worlds.find(e->parent.value); it != worlds.end()) { parent = it->second.m; parent_outside = it->second.outside; }
        const Affine m = parent * entity_local_affine(*e);
        const bool neg = m.det() < 0.0;
        double centre[3] = {0, 0, 0}, half = 0;
        collect_baked_assets(*e, s.meshes, s.physics, s.flows, s.csg);
        if (const auto c = e->components.find("Collider"); c != e->components.end()) {
            ++s.shapes;
            double size[3] = {1, 1, 1};
            (void)read_numbers(c->second.find("size"), size, 3);
            (void)read_numbers(c->second.find("center"), centre, 3);
            half = 0.5 * std::sqrt(size[0] * size[0] + size[1] * size[1] + size[2] * size[2]) * m.max_scale();
        }
        double p[3];
        m.apply(centre, p);
        if (!s.has_bounds) { for (int i = 0; i < 3; ++i) { s.min[i] = p[i] - half; s.max[i] = p[i] + half; } s.has_bounds = true; }
        else for (int i = 0; i < 3; ++i) { s.min[i] = std::min(s.min[i], p[i] - half); s.max[i] = std::max(s.max[i], p[i] + half); }
        const bool inside = p[0] >= world.grid.origin_x && p[0] < extent_x && p[2] >= world.grid.origin_z && p[2] < extent_z;
        if (inside) {
            const double lo[2] = {p[0] - half, p[2] - half}, hi[2] = {p[0] + half, p[2] + half};
            for (int i = 0; i < 2; ++i) {
                s.cover_min[i] = s.has_cover ? std::min(s.cover_min[i], lo[i]) : lo[i];
                s.cover_max[i] = s.has_cover ? std::max(s.cover_max[i], hi[i]) : hi[i];
            }
            s.has_cover = true;
        }
        worlds[id.value] = Placed{m, !inside};
        // one warning per lost subtree: its topmost entity outside the grid
        if (check_outliers && !inside && !parent_outside) {
            s.flags |= flags::kOutlier;
            char where[96];
            std::snprintf(where, sizeof where, "at x %.2f z %.2f, outside the world", p[0], p[2]);
            s.issues.push_back(StoredIssue{false, "", e->name, "", "", "a position inside the grid", where, true, e->stable});
        }
        if (e->stable != 0) s.stable.emplace_back(e->stable, e->name);
        const auto check = [&](const std::string& type, const std::string& field, const std::string& text) {
            std::uint64_t stable = 0;
            if (scene::parse_stable_ref(text, stable)) { s.refs.push_back(Ref{e->name, type, field, stable, e->stable}); return; }
            const scene::LocalId local = scene::LocalId::parse(text);
            if (local.valid() && doc.find(local) != nullptr) return;
            s.gone = true;
            s.issues.push_back(StoredIssue{true, "", e->name, type, field, "an entity of this chunk, or a stable id", "references local id " + text + ", which this document does not hold; a reference into another chunk or the always-loaded set names the stable id", true, e->stable, true});
        };
        for (const auto& [type, value] : e->components) {
            if (type == "MeshRenderer") {
                if (const core::json::Value* mv = value.find("material")) { collect_material_value(*mv, s.materials); if (neg) collect_material_value(*mv, s.flipped_materials); }
                if (const core::json::Value* ms = value.find("materials")) { collect_material_value(*ms, s.materials); if (neg) collect_material_value(*ms, s.flipped_materials); }
            }
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr) { s.unknown = true; continue; }
            std::vector<std::pair<std::string, std::string>> refs;
            collect_refs(*st, value, "", refs);
            for (const auto& [field, text] : refs) check(type, field, text);
        }
        // an override's references resolve in this document as a component's do
        if (e->prefab) {
            if (!e->prefab->overrides.empty()) has_prefab_overrides = true;
            for (const scene::Override& ov : e->prefab->overrides) {
                if (is_material_override_path(ov.path)) {
                    collect_material_value(ov.value, s.materials);
                    if (neg) collect_material_value(ov.value, s.flipped_materials);
                }
                s.enabled = s.enabled || ov.path.find("Enabled/") != std::string::npos || ov.path.ends_with("Enabled");
                scene::Override copy = ov;
                each_override_ref(copy, [&](core::json::Value& cell) { check("prefab", ov.path, cell.as_string()); });
            }
            if (!e->prefab->path.empty()) {
                if (const auto pit = world.prefab_mats.find(e->prefab->path); pit != world.prefab_mats.end()) {
                    s.materials.insert(s.materials.end(), pit->second.all.begin(), pit->second.all.end());
                    s.meshes.insert(s.meshes.end(), pit->second.meshes.begin(), pit->second.meshes.end());
                    s.physics.insert(s.physics.end(), pit->second.physics.begin(), pit->second.physics.end());
                    s.enabled = s.enabled || pit->second.enabled;
                    s.flows = s.flows || pit->second.flows;
                    s.csg.any = s.csg.any || pit->second.csg.any;
                    s.csg.meshes.insert(s.csg.meshes.end(), pit->second.csg.meshes.begin(), pit->second.csg.meshes.end());
                    if (neg) s.flipped_materials.insert(s.flipped_materials.end(), pit->second.all.begin(), pit->second.all.end());
                    else s.flipped_materials.insert(s.flipped_materials.end(), pit->second.flipped.begin(), pit->second.flipped.end());
                }
            }
        }
    }
    if (has_prefab_overrides && world.project != nullptr) {
        scene::Document expanded;
        scene::PrefabCache pcache;
        std::vector<scene::Issue> pissues;
        (void)scene::expand_prefabs(doc, registered_prefabs(world, pcache), expanded, pissues);
        for (const scene::Issue& i : pissues) {
            if (!i.unknown_field) continue;
            // an instance inside a prefab is in the prefab's file, which the state names from the project's folder
            const std::string file = relative(i.file, doc.directory());
            const bool here = file != i.file;
            std::string outside, why;
            if (!here) (void)world.project->resolved_root()->relative_of(i.file, outside, why);
            s.issues.push_back(StoredIssue{false, here ? file : std::string(), i.entity, i.component, i.field, i.expected, outside.empty() ? i.message : i.message + " (" + outside + ")", true, i.stable});
            s.issues.back().unknown_field = true;
        }
        std::map<std::uint32_t, Affine> exp_worlds;
        for (const scene::LocalId id : expanded.all()) {
            const scene::Entity* e = expanded.find(id);
            if (e == nullptr) continue;
            Affine parent;
            if (e->parent.valid()) if (const auto it = exp_worlds.find(e->parent.value); it != exp_worlds.end()) parent = it->second;
            const Affine m = parent * entity_local_affine(*e);
            exp_worlds[id.value] = m;
            collect_baked_assets(*e, s.meshes, s.physics, s.flows, s.csg);
            const bool neg = m.det() < 0.0;
            if (const auto mr = e->components.find("MeshRenderer"); mr != e->components.end()) {
                if (const core::json::Value* mv = mr->second.find("material")) { collect_material_value(*mv, s.materials); if (neg) collect_material_value(*mv, s.flipped_materials); }
                if (const core::json::Value* ms = mr->second.find("materials")) { collect_material_value(*ms, s.materials); if (neg) collect_material_value(*ms, s.flipped_materials); }
            }
        }
    }
    std::sort(s.stable.begin(), s.stable.end());
    sort_unique_materials(s.materials);
    sort_unique_materials(s.flipped_materials);
    sort_unique(s.meshes);
    sort_unique(s.physics);
    sort_unique(s.csg.meshes);
    s.prefabs = held_prefabs(doc);
    s.prefab_state = prefab_state(world, s.prefabs);
}

void load_chunk(const scene::Project& project, const std::string& dir, const scene::FolderTexts& read, const WorldContext& world, bool graph, Summary& s) {
    JAGE_PROFILE_ZONE("streaming.chunk", "streaming");
    scene::Document doc;
    std::vector<scene::Issue> issues;
    std::string load_error;
    s.loaded = project.load_folder(dir, doc, issues, load_error, &read);
    for (const scene::Issue& i : issues) {
        s.issues.push_back(StoredIssue{!i.unknown_field, relative(i.file, dir), i.entity, i.component, i.field, i.expected, i.message, i.of_object, i.stable, false, i.unknown_type});
        s.issues.back().newer = i.newer;
        s.issues.back().unknown_field = i.unknown_field;
    }
    for (const char* tile : {"terrain.heights", "terrain.paint", "terrain.holes", "vegetation.cells"})
        if (std::string why; s.loaded && platform::newer_engine_file(platform::join(dir, tile), why)) {
            s.loaded = false;
            s.issues.push_back(StoredIssue{true, tile, "", "", "", "", why, false, 0});
            s.issues.back().newer = true;
        }
    s.unread = !doc.unread().empty();
    if (!s.loaded) return;
    if (doc.kind() != scene::DocumentKind::Chunk) {
        s.loaded = false;
        s.issues.push_back(StoredIssue{true, "", "", "", "kind", "chunk.json", "a directory under chunks/ holds chunk.json; this one holds a " + std::string(scene::kind_name(doc.kind()))});
        return;
    }
    if (doc.always_loaded()) s.flags |= flags::kAlwaysLoaded;
    std::uint32_t layer = 0;
    if (!doc.layer().empty()) {
        const auto it = std::find(world.layers.begin(), world.layers.end(), doc.layer());
        if (it == world.layers.end()) s.issues.push_back(StoredIssue{true, "chunk.json", "", "", "layer", "a layer of the world", "unknown layer " + doc.layer() + "; the chunk is put on " + world.layers.front()});
        else layer = static_cast<std::uint32_t>(it - world.layers.begin());
    }
    s.layers = 1u << layer;
    s.portals = doc.portals();
    summarise(doc, world, !graph, s);
    if (graph || platform::file_name(dir).find('@') != std::string_view::npos) {
        PrefabSource prefabs(project);
        std::vector<Extent> objects;
        extents(doc, {}, prefabs, {}, {}, objects);
        s.stands = reach_of(objects);
    }
    if (doc.bounds().set) {
        s.declared = true;
        for (int i = 0; i < 3; ++i) { s.declared_min[i] = doc.bounds().min[i]; s.declared_max[i] = doc.bounds().max[i]; }
        s.flags |= flags::kExplicitBounds;
        for (int i = 0; i < 3; ++i) {
            s.min[i] = s.has_bounds ? std::min(s.min[i], doc.bounds().min[i]) : doc.bounds().min[i];
            s.max[i] = s.has_bounds ? std::max(s.max[i], doc.bounds().max[i]) : doc.bounds().max[i];
        }
        for (int i = 0; i < 2; ++i) {
            const double lo = doc.bounds().min[i * 2], hi = doc.bounds().max[i * 2];
            s.cover_min[i] = s.has_cover ? std::min(s.cover_min[i], lo) : lo;
            s.cover_max[i] = s.has_cover ? std::max(s.cover_max[i], hi) : hi;
        }
        s.has_bounds = s.has_cover = true;
    }
}

// little-endian writer and reader of the state file and the index
struct Writer {
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t v) { b.push_back(v); }
    void u16(std::uint16_t v) { raw(&v, 2); }
    void u32(std::uint32_t v) { raw(&v, 4); }
    void u64(std::uint64_t v) { raw(&v, 8); }
    void f64(double v) { raw(&v, 8); }
    void str(std::string_view s) { u32(static_cast<std::uint32_t>(s.size())); raw(s.data(), s.size()); }
    void raw(const void* p, std::size_t n) { const auto* c = static_cast<const std::uint8_t*>(p); b.insert(b.end(), c, c + n); }
    void align8() { while (b.size() % 8 != 0) b.push_back(0); }
    void put32(std::size_t at, std::uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
};
using Reader = detail::CellReader;

void put_ids(Writer& w, const std::vector<std::uint64_t>& ids) { w.u32(static_cast<std::uint32_t>(ids.size())); for (const std::uint64_t id : ids) w.u64(id); }
void put_paths(Writer& w, const std::vector<std::string>& paths) { w.u32(static_cast<std::uint32_t>(paths.size())); for (const std::string& p : paths) w.str(p); }
void get_ids(Reader& r, std::vector<std::uint64_t>& ids) { const std::uint32_t n = r.u32(); for (std::uint32_t i = 0; i < n && r.ok; ++i) ids.push_back(r.u64()); }
void get_paths(Reader& r, std::vector<std::string>& paths) { const std::uint32_t n = r.u32(); for (std::uint32_t i = 0; i < n && r.ok; ++i) paths.push_back(r.str()); }

void put_summary(Writer& w, const Summary& s) {
    w.raw(s.digest.bytes.data(), 32);
    w.raw(s.stamps.bytes.data(), 32);
    w.u8(s.settled ? 1 : 0);
    w.u8(s.loaded ? 1 : 0);
    w.u32(s.flags);
    w.u32(s.layers);
    w.u8(s.has_bounds ? 1 : 0);
    w.u8(s.has_cover ? 1 : 0);
    for (int i = 0; i < 3; ++i) { w.f64(s.min[i]); w.f64(s.max[i]); }
    for (int i = 0; i < 2; ++i) { w.f64(s.cover_min[i]); w.f64(s.cover_max[i]); }
    w.u32(s.entities);
    w.u32(s.shapes);
    w.u32(static_cast<std::uint32_t>(s.stable.size()));
    for (const auto& [id, name] : s.stable) { w.u64(id); w.str(name); }
    w.u32(static_cast<std::uint32_t>(s.refs.size()));
    for (const Ref& r : s.refs) { w.str(r.entity); w.str(r.component); w.str(r.field); w.u64(r.target); w.u64(r.from); }
    w.u32(static_cast<std::uint32_t>(s.issues.size()));
    for (const StoredIssue& i : s.issues) { w.u8(i.error ? 1 : i.unknown_field ? 2 : 0); w.str(i.file); w.str(i.entity); w.str(i.component); w.str(i.field); w.str(i.expected); w.str(i.message); w.u8(i.of_object ? 1 : 0); w.u64(i.stable); }
    w.u8(s.declared ? 1 : 0);
    for (int i = 0; i < 3; ++i) { w.f64(s.declared_min[i]); w.f64(s.declared_max[i]); }
    w.u32(static_cast<std::uint32_t>(s.portals.size()));
    for (const scene::ChunkPortal& p : s.portals) {
        w.str(p.to);
        w.u8(static_cast<std::uint8_t>(p.kind));
        for (const double v : p.position) w.f64(v);
        for (const double v : p.rotation) w.f64(v);
        for (const double v : p.destination) w.f64(v);
        w.u32(static_cast<std::uint32_t>(p.aperture.size()));
        for (const auto& [u, v] : p.aperture) { w.f64(u); w.f64(v); }
    }
    w.u32(static_cast<std::uint32_t>(s.materials.size()));
    for (const MaterialUse& m : s.materials) { w.u64(m.material_id); w.u64(m.layout_hash); }
    w.u32(static_cast<std::uint32_t>(s.flipped_materials.size()));
    for (const MaterialUse& m : s.flipped_materials) { w.u64(m.material_id); w.u64(m.layout_hash); }
    w.u32(static_cast<std::uint32_t>(s.meshes.size()));
    for (const std::uint64_t m : s.meshes) w.u64(m);
    w.u8(s.enabled ? 1 : 0);
    w.u8(s.flows ? 1 : 0);
    w.u8(s.csg.any ? 1 : 0);
    put_ids(w, s.csg.meshes);
    put_ids(w, s.physics);
    put_paths(w, s.prefabs);
    w.raw(s.prefab_state.bytes.data(), 32);
    w.u8(s.stands.any ? 1 : 0);
    for (std::size_t i = 0; i < 3 && s.stands.any; ++i) { w.f64(s.stands.min[i]); w.f64(s.stands.max[i]); w.str(s.stands.low[i]); w.str(s.stands.high[i]); }
}

bool get_summary(Reader& r, Summary& s) {
    r.take(s.digest.bytes.data(), 32);
    r.take(s.stamps.bytes.data(), 32);
    s.settled = r.u8() != 0;
    s.loaded = r.u8() != 0;
    s.flags = r.u32();
    s.layers = r.u32();
    s.has_bounds = r.u8() != 0;
    s.has_cover = r.u8() != 0;
    for (int i = 0; i < 3; ++i) { s.min[i] = r.f64(); s.max[i] = r.f64(); }
    for (int i = 0; i < 2; ++i) { s.cover_min[i] = r.f64(); s.cover_max[i] = r.f64(); }
    s.entities = r.u32();
    s.shapes = r.u32();
    const std::uint32_t stable = r.u32();
    for (std::uint32_t i = 0; i < stable && r.ok; ++i) { const std::uint64_t id = r.u64(); s.stable.emplace_back(id, r.str()); }
    const std::uint32_t refs = r.u32();
    for (std::uint32_t i = 0; i < refs && r.ok; ++i) { Ref ref; ref.entity = r.str(); ref.component = r.str(); ref.field = r.str(); ref.target = r.u64(); ref.from = r.u64(); s.refs.push_back(std::move(ref)); }
    const std::uint32_t issues = r.u32();
    for (std::uint32_t i = 0; i < issues && r.ok; ++i) { StoredIssue x; const std::uint8_t kind = r.u8(); x.error = kind == 1; x.unknown_field = kind == 2; x.file = r.str(); x.entity = r.str(); x.component = r.str(); x.field = r.str(); x.expected = r.str(); x.message = r.str(); x.of_object = r.u8() != 0; x.stable = r.u64(); s.issues.push_back(std::move(x)); }
    s.declared = r.u8() != 0;
    for (int i = 0; i < 3; ++i) { s.declared_min[i] = r.f64(); s.declared_max[i] = r.f64(); }
    const std::uint32_t portals = r.u32();
    for (std::uint32_t i = 0; i < portals && r.ok; ++i) {
        scene::ChunkPortal p;
        p.to = r.str();
        p.kind = static_cast<scene::PortalKind>(r.u8());
        for (double& v : p.position) v = r.f64();
        for (double& v : p.rotation) v = r.f64();
        for (double& v : p.destination) v = r.f64();
        const std::uint32_t points = r.u32();
        for (std::uint32_t k = 0; k < points && r.ok; ++k) { const double u = r.f64(); p.aperture.emplace_back(u, r.f64()); }
        s.portals.push_back(std::move(p));
    }
    const std::uint32_t mats = r.u32();
    s.materials.reserve(mats);
    for (std::uint32_t i = 0; i < mats && r.ok; ++i) { const std::uint64_t mid = r.u64(); s.materials.push_back(MaterialUse{mid, r.u64()}); }
    const std::uint32_t fmats = r.u32();
    s.flipped_materials.reserve(fmats);
    for (std::uint32_t i = 0; i < fmats && r.ok; ++i) { const std::uint64_t mid = r.u64(); s.flipped_materials.push_back(MaterialUse{mid, r.u64()}); }
    const std::uint32_t meshes = r.u32();
    for (std::uint32_t i = 0; i < meshes && r.ok; ++i) s.meshes.push_back(r.u64());
    s.enabled = r.u8() != 0;
    s.flows = r.u8() != 0;
    s.csg.any = r.u8() != 0;
    get_ids(r, s.csg.meshes);
    get_ids(r, s.physics);
    get_paths(r, s.prefabs);
    r.take(s.prefab_state.bytes.data(), 32);
    s.stands.any = r.u8() != 0;
    for (std::size_t i = 0; i < 3 && s.stands.any; ++i) { s.stands.min[i] = r.f64(); s.stands.max[i] = r.f64(); s.stands.low[i] = r.str(); s.stands.high[i] = r.str(); }
    return r.ok;
}

void put_prefab(Writer& w, const PrefabMaterials& p) {
    w.raw(p.digest.bytes.data(), 32);
    w.raw(p.stamps.bytes.data(), 32);
    w.raw(p.deep.bytes.data(), 32);
    w.u8(static_cast<std::uint8_t>((p.settled ? 1 : 0) | (p.enabled ? 2 : 0) | (p.flows ? 4 : 0) | (p.csg.any ? 8 : 0)));
    put_paths(w, p.holds);
    for (const std::vector<MaterialUse>* list : {&p.all, &p.flipped}) {
        w.u32(static_cast<std::uint32_t>(list->size()));
        for (const MaterialUse& m : *list) { w.u64(m.material_id); w.u64(m.layout_hash); }
    }
    put_ids(w, p.meshes);
    put_ids(w, p.physics);
    put_ids(w, p.csg.meshes);
}

bool get_prefab(Reader& r, PrefabMaterials& p) {
    r.take(p.digest.bytes.data(), 32);
    r.take(p.stamps.bytes.data(), 32);
    r.take(p.deep.bytes.data(), 32);
    const std::uint8_t bits = r.u8();
    p.settled = (bits & 1) != 0;
    p.enabled = (bits & 2) != 0;
    p.flows = (bits & 4) != 0;
    p.csg.any = (bits & 8) != 0;
    get_paths(r, p.holds);
    for (std::vector<MaterialUse>* list : {&p.all, &p.flipped}) {
        const std::uint32_t n = r.u32();
        for (std::uint32_t i = 0; i < n && r.ok; ++i) { const std::uint64_t id = r.u64(); list->push_back(MaterialUse{id, r.u64()}); }
    }
    get_ids(r, p.meshes);
    get_ids(r, p.physics);
    get_ids(r, p.csg.meshes);
    return r.ok;
}

core::Sha256 context_hash(const WorldContext& w) {
    Writer c;
    c.str("jage-world-state");
    c.u32(kStateVersion);
    c.f64(w.grid.origin_x);
    c.f64(w.grid.origin_z);
    c.f64(w.grid.cell);
    c.u32(w.grid.count_x);
    c.u32(w.grid.count_z);
    c.str(w.grid.key);
    for (const std::string& l : w.layers) c.str(l);
    return core::sha256(c.b);
}

void put_sha(Writer& w, const core::Sha256& h) { w.raw(h.bytes.data(), 32); }
core::Sha256 get_sha(Reader& r) { core::Sha256 h; r.take(h.bytes.data(), 32); return h; }

void put_report(Writer& w, const terrain::ValidateReport& t) {
    w.u8(t.terrain ? 1 : 0);
    for (const std::uint32_t v : {t.chunks, t.tiles, t.paint, t.holes, t.borders_expected, t.borders_compared, t.borders_equal, t.corners_expected, t.corners_compared, t.corners_equal}) w.u32(v);
    for (const std::uint64_t v : {t.hole_quads, t.samples_compared, t.samples_differing, t.off_grid}) w.u64(v);
    w.raw(&t.min_height, 4);
    w.raw(&t.max_height, 4);
    w.u8(t.block.set ? 1 : 0);
    w.u32(t.block.samples);
    w.f64(t.block.base);
    w.f64(t.block.quantum);
    w.u32(static_cast<std::uint32_t>(t.block.layers.size()));
    for (const std::string& l : t.block.layers) w.str(l);
    w.u32(static_cast<std::uint32_t>(t.aprons.size()));
    for (const core::Sha256& a : t.aprons) put_sha(w, a);
    w.u32(static_cast<std::uint32_t>(t.files.size()));
    for (const terrain::ValidateReport::TileFiles& f : t.files) { put_sha(w, f.heights); put_sha(w, f.paint); put_sha(w, f.holes); put_sha(w, f.sculpt); put_sha(w, f.cells); put_sha(w, f.blend); }
    w.u32(static_cast<std::uint32_t>(t.errors.size()));
    for (const std::string& e : t.errors) w.str(e);
}

bool get_report(Reader& r, terrain::ValidateReport& t) {
    t.terrain = r.u8() != 0;
    for (std::uint32_t* v : {&t.chunks, &t.tiles, &t.paint, &t.holes, &t.borders_expected, &t.borders_compared, &t.borders_equal, &t.corners_expected, &t.corners_compared, &t.corners_equal}) *v = r.u32();
    for (std::uint64_t* v : {&t.hole_quads, &t.samples_compared, &t.samples_differing, &t.off_grid}) *v = r.u64();
    r.take(&t.min_height, 4);
    r.take(&t.max_height, 4);
    t.block.set = r.u8() != 0;
    t.block.samples = r.u32();
    t.block.base = r.f64();
    t.block.quantum = r.f64();
    const std::uint32_t layers = r.u32();
    for (std::uint32_t i = 0; i < layers && r.ok; ++i) t.block.layers.push_back(r.str());
    const std::uint32_t aprons = r.u32();
    for (std::uint32_t i = 0; i < aprons && r.ok; ++i) t.aprons.push_back(get_sha(r));
    const std::uint32_t files = r.u32();
    for (std::uint32_t i = 0; i < files && r.ok; ++i) { terrain::ValidateReport::TileFiles f; f.heights = get_sha(r); f.paint = get_sha(r); f.holes = get_sha(r); f.sculpt = get_sha(r); f.cells = get_sha(r); f.blend = get_sha(r); t.files.push_back(f); }
    const std::uint32_t errors = r.u32();
    for (std::uint32_t i = 0; i < errors && r.ok; ++i) t.errors.push_back(r.str());
    return r.ok;
}

// the state file: each directory's summary by name, the prefabs by path, and the terrain report under the key of what it read
struct State {
    std::map<std::string, Summary, std::less<>> chunks;
    std::map<std::string, PrefabMaterials, std::less<>> prefabs;
    core::Sha256 terrain_key;
    bool has_terrain = false;
    terrain::ValidateReport terrain;
};

State read_state(const std::string& path, const core::Sha256& context, std::vector<std::uint8_t>& bytes) {
    State state;
    auto& out = state.chunks;
    if (path.empty() || !platform::read_file(path, bytes)) return state;
    Reader r{bytes};
    char magic[8] = {};
    core::Sha256 stored;
    r.take(magic, 8);
    if (std::memcmp(magic, kStateMagic, 8) != 0 || r.u32() != kStateVersion) return state;
    r.take(stored.bytes.data(), 32);
    if (!(stored == context)) return state;
    const std::uint32_t count = r.u32();
    for (std::uint32_t i = 0; i < count && r.ok; ++i) {
        std::string name = r.str();
        Summary s;
        if (!get_summary(r, s)) break;
        out.emplace(std::move(name), std::move(s));
    }
    const std::uint32_t prefabs = r.u32();
    for (std::uint32_t i = 0; i < prefabs && r.ok; ++i) {
        std::string prefab = r.str();
        PrefabMaterials p;
        if (get_prefab(r, p)) state.prefabs.emplace(std::move(prefab), std::move(p));
    }
    if (!r.ok) { out.clear(); state.prefabs.clear(); return state; }
    if (r.u8() != 0) {
        state.terrain_key = get_sha(r);
        state.has_terrain = get_report(r, state.terrain);
    }
    if (!r.ok) state.has_terrain = false;
    return state;
}

float down(double v) { auto f = static_cast<float>(v); return static_cast<double>(f) > v ? std::nextafter(f, -INFINITY) : f; }
float up(double v) { auto f = static_cast<float>(v); return static_cast<double>(f) < v ? std::nextafter(f, INFINITY) : f; }

struct Task {
    const scene::Project* project = nullptr;
    const WorldContext* world = nullptr;
    const std::vector<std::string>* dirs = nullptr;  // chunk directory paths
    const std::vector<std::string>* keys = nullptr;
    const std::vector<std::uint8_t>* graph = nullptr;
    const std::map<std::string, Summary, std::less<>>* previous = nullptr;
    std::vector<Summary>* out = nullptr;
    std::vector<std::uint8_t>* reused = nullptr;
    std::int64_t clock_ns = 0;  // the volume's clock before the first stamp was listed, 0 without one
    const std::atomic<bool>* stop = nullptr;
    std::atomic<std::uint32_t> hashed{0};
    std::atomic<std::size_t> next{0};
};

void work(void* arg) {
    auto& t = *static_cast<Task*>(arg);
    platform::set_current_thread_name("jage-world-index");
    for (std::size_t i = t.next.fetch_add(1); i < t.dirs->size(); i = t.next.fetch_add(1)) {
        if (t.stop != nullptr && t.stop->load(std::memory_order_acquire)) return;
        Summary& s = (*t.out)[i];
        std::int64_t newest = 0;
        const core::Sha256 stamps = scene::directory_stamps((*t.dirs)[i], t.project->resolved_root().get(), newest);
        const auto it = t.previous->find((*t.keys)[i]);
        // settled stamps as last time keep the digest unread; a stamp that moved or had not settled reads the files
        const bool unread = it != t.previous->end() && it->second.settled && it->second.stamps == stamps;
        if (!unread) t.hashed.fetch_add(1, std::memory_order_relaxed);
        scene::FolderTexts read;
        const core::Sha256 digest = unread ? it->second.digest : scene::directory_digest((*t.dirs)[i], t.project->resolved_root().get(), &read);
        const bool settled = unread || assets::stamp_settles(newest, t.clock_ns);
        // an error can be the game's code not loaded (an unknown component in the editor), so a chunk with one is read again
        const auto failed = [](const Summary& x) { return !x.loaded || std::any_of(x.issues.begin(), x.issues.end(), [](const StoredIssue& is) { return is.error || is.unknown_field; }); };
        if (it != t.previous->end() && it->second.digest == digest && !failed(it->second) && it->second.prefab_state == prefab_state(*t.world, it->second.prefabs)) {
            s = it->second;
            s.stamps = stamps;
            s.settled = settled;
            (*t.reused)[i] = 1;
            continue;
        }
        load_chunk(*t.project, (*t.dirs)[i], read, *t.world, (*t.graph)[i] != 0, s);
        s.digest = digest;
        s.stamps = stamps;
        s.settled = settled;
    }
}

}  // namespace

std::string BuildIssue::text() const { return chunk + ": " + (error ? "error " : "warning ") + issue.text(); }

std::size_t BuildResult::errors() const noexcept { return static_cast<std::size_t>(std::count_if(issues.begin(), issues.end(), [](const BuildIssue& i) { return i.error; })); }
std::span<const WorldNames::At> WorldNames::of(const std::vector<At>& list, std::uint64_t stable) noexcept {
    const auto found = std::ranges::equal_range(list, stable, {}, &At::stable);
    return {found.begin(), found.end()};
}

void WorldNames::take(std::vector<Part> parts) {
    std::set<std::uint32_t> changed;
    std::vector<At> held, names;
    for (Part& p : parts) {
        const auto at = static_cast<std::uint32_t>(std::ranges::find(documents, p.document) - documents.begin());
        std::erase(partly, p.document);
        if (at == documents.size()) {
            if (!p.there) continue;
            documents.push_back(p.document);
        }
        stamps.resize(documents.size());
        stamps[at] = p.stamps;
        changed.insert(at);
        if (!p.there) continue;
        if (!p.whole) partly.push_back(p.document);
        for (const std::uint64_t id : p.objects) held.push_back({id, at});
        for (const std::uint64_t id : p.named) names.push_back({id, at});
    }
    const auto key = [](const At& a) { return std::pair(a.stable, a.document); };
    const auto put = [&](std::vector<At>& list, std::vector<At>& fresh) {
        std::erase_if(list, [&](const At& a) { return changed.contains(a.document); });
        std::ranges::sort(fresh, {}, key);
        const auto twice = std::ranges::unique(fresh, {}, key);
        fresh.erase(twice.begin(), twice.end());
        const auto old = static_cast<std::ptrdiff_t>(list.size());
        list.insert(list.end(), fresh.begin(), fresh.end());
        std::ranges::inplace_merge(list, list.begin() + old, {}, key);
    };
    put(objects, held);
    put(named, names);
}

WorldNames::Part names_in(std::string document, const scene::Document& doc) {
    WorldNames::Part p;
    p.document = std::move(document);
    p.whole = doc.unread().empty();
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* const e = doc.find(id);
        if (e->stable != 0) p.objects.push_back(e->stable);
        for (const auto& [type, value] : e->components) p.whole = p.whole && schema::find_type(type) != nullptr;
    }
    std::vector<scene::Command> unused;
    (void)scene::empty_names(doc, [&](const scene::Entity*, std::string_view target) {
        if (std::uint64_t stable = 0; scene::parse_stable_ref(target, stable)) p.named.push_back(stable);
        return false;
    }, unused);
    return p;
}

std::vector<WorldNames::Part> changed_names(const scene::Project& project, const std::string& world, const WorldNames& known, const std::string& cache_dir, const std::atomic<bool>& stop) {
    std::vector<WorldNames::Part> out;
    std::string chunks, error;
    std::vector<platform::FileInfo> folders;
    if (!project.scene_path(world, "chunks", chunks, error) || (platform::exists(chunks) && !platform::list_directory(chunks, folders))) return out;
    std::int64_t clock_ns = 0;
    if (platform::create_directories(cache_dir)) {
        if (!assets::volume_clock_ns(cache_dir, clock_ns)) clock_ns = 0;
        (void)platform::remove_file(assets::volume_clock_file(cache_dir));
    }
    std::map<std::string, core::Sha256, std::less<>> left;
    for (std::size_t i = 0; i < known.documents.size(); ++i) if (known.documents[i] != world) left.emplace(known.documents[i], i < known.stamps.size() ? known.stamps[i] : core::Sha256{});
    for (const platform::FileInfo& f : folders) {
        if (stop.load(std::memory_order_acquire)) return {};
        if (!f.directory) continue;
        const std::string name = world + "/" + std::string(f.name), folder = platform::join(chunks, f.name);
        std::int64_t newest = 0;
        const core::Sha256 stamps = scene::directory_stamps(folder, project.resolved_root().get(), newest);
        const auto was = left.extract(name);
        if (!was.empty() && was.mapped() == stamps) continue;
        const schema::ReadScope scope("streaming");
        scene::Document doc;
        std::vector<scene::Issue> issues;
        WorldNames::Part p;
        if (project.load_folder(folder, doc, issues, error)) p = names_in(name, doc);
        else { p.document = name; p.whole = false; }
        if (assets::stamp_settles(newest, clock_ns)) p.stamps = stamps;
        out.push_back(std::move(p));
    }
    for (const auto& [name, stamps] : left) {
        WorldNames::Part gone;
        gone.document = name;
        gone.there = false;
        out.push_back(std::move(gone));
    }
    return out;
}

std::size_t BuildResult::refusals() const noexcept { return static_cast<std::size_t>(std::count_if(issues.begin(), issues.end(), [](const BuildIssue& i) { return i.error && !i.issue.of_object; })); }

bool build_world_index(const scene::Project& project, std::string_view world_name, const BuildOptions& options, BuildResult& out, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.build", "streaming");
    const std::int64_t t0 = platform::monotonic_ns();
    out = BuildResult{};
    const scene::DocumentEntry* entry = project.document(world_name);
    if (options.directory.empty() && (entry == nullptr || entry->kind != "world")) { error = "no world named " + std::string(world_name) + " in project.json"; return false; }
    std::string world_dir = options.directory;
    if (options.directory.empty() && !project.scene_path(world_name, "", world_dir, error)) return false;
    if (terrain::has_pending_tile_files(world_dir)) { error = "cannot index world " + std::string(world_name) + ": terrain writes are still pending or failed"; return false; }
    scene::Document world_doc;
    std::vector<scene::Issue> world_issues;
    std::string why;
    if (!(options.directory.empty() ? project.load_document(world_name, world_doc, world_issues, why) : project.load_folder(world_dir, world_doc, world_issues, why)) || world_doc.kind() != scene::DocumentKind::World) {
        const scene::Issue* const fault = scene::first_fault(world_issues);
        error = fault == nullptr ? std::string(world_name) + " is not a world document (scene.json kind world)" : fault->text();
        return false;
    }
    WorldContext ctx;
    ctx.project = &project;
    ctx.grid = world_doc.grid();
    ctx.layers = world_doc.layers();
    if (ctx.layers.empty()) ctx.layers.push_back("base");
    const core::Sha256 context = context_hash(ctx);
    std::vector<std::uint8_t> previous_bytes;
    const State state = read_state(options.state, context, previous_bytes);
    const std::map<std::string, Summary, std::less<>>& previous = state.chunks;
    std::int64_t clock_ns = 0;
    if (const std::string state_dir(platform::parent_path(options.state)); !options.state.empty() && platform::create_directories(state_dir)) {
        if (!assets::volume_clock_ns(state_dir, clock_ns)) clock_ns = 0;
        (void)platform::remove_file(assets::volume_clock_file(state_dir));
    }
    read_physics_materials(ctx);
    read_prefabs(ctx, state.prefabs, options.workers, clock_ns, options.stop);
    if (options.stop != nullptr && options.stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
    const std::string world_label(world_name);
    for (const scene::Issue& i : world_issues) out.issues.push_back(BuildIssue{world_label, !i.unknown_field, i});
    const std::size_t terrain_issues_at = out.issues.size();
    Summary always;
    summarise(world_doc, ctx, false, always);
    for (const StoredIssue& i : always.issues) out.issues.push_back(BuildIssue{world_label, i.error, i.in(world_dir), i.names_nothing});

    // the chunk directories: grid keys, and graph chunks under any other name
    std::string chunks_dir;
    if (!project.below(world_dir, "chunks", chunks_dir, error)) return false;
    std::vector<platform::FileInfo> listing;
    if (!platform::list_if_there(chunks_dir, listing)) { error = "cannot index world " + world_label + ": cannot read the folder " + chunks_dir + " to its end"; return false; }
    std::vector<std::string> dirs, keys;
    std::vector<std::uint8_t> graph;
    std::vector<std::uint32_t> cells, dir_layer;  // dir_layer: the layer after '@', kNoChunk for a chunk's own directory
    for (const platform::FileInfo& f : listing) {
        if (!f.directory) continue;
        std::uint32_t x = 0, z = 0;
        const std::size_t at = f.name.find('@');
        const std::string_view base = std::string_view(f.name).substr(0, at);
        std::uint32_t layer = kNoChunk;
        // a listed link is indexed only when the project root accepts it (a link to another folder of the project)
        std::string dir = platform::join(chunks_dir, f.name), refused;
        if (f.link && !project.below(chunks_dir, f.name, dir, refused)) {
            out.issues.push_back(BuildIssue{world_label + "/" + std::string(f.name), true, scene::Issue{platform::join(chunks_dir, f.name), "", "", "", "a folder inside the project", refused + "; not indexed"}});
            continue;
        }
        if (at != std::string::npos) {
            const auto it = std::find(ctx.layers.begin(), ctx.layers.end(), std::string_view(f.name).substr(at + 1));
            if (it == ctx.layers.end() || base.empty()) {
                out.issues.push_back(BuildIssue{world_label + "/" + std::string(f.name), true, scene::Issue{dir, "", "", "", "<chunk>@<layer> with a layer of the world", "a layer directory of no layer of this world, not indexed"}});
                continue;
            }
            layer = static_cast<std::uint32_t>(it - ctx.layers.begin());
        }
        const bool key = ctx.grid.parse_key(base, x, z);
        std::string chunk_file;
        if (!key && !(project.below(dir, "chunk.json", chunk_file, refused) && platform::exists(chunk_file))) {
            out.issues.push_back(BuildIssue{world_label + "/" + std::string(f.name), true, scene::Issue{dir, "", "", "", "a key of the grid (" + ctx.grid.key + ", 0 to " + std::to_string(ctx.grid.count_x - 1) + " by 0 to " + std::to_string(ctx.grid.count_z - 1) + ") or a graph chunk with chunk.json", "not a chunk of this world, not indexed"}});
            continue;
        }
        dirs.push_back(dir);
        keys.emplace_back(f.name);
        graph.push_back(key ? 0 : 1);
        cells.push_back(key ? z * ctx.grid.count_x + x : kNoChunk);
        dir_layer.push_back(layer);
    }
    std::vector<Summary> summaries(dirs.size());
    std::vector<std::uint8_t> reused(dirs.size(), 0);
    unsigned workers = options.workers != 0 ? options.workers : platform::usable_threads();
    workers = static_cast<unsigned>(std::min<std::size_t>(workers, std::max<std::size_t>(1, dirs.size())));
    out.workers = workers;
    {
        Task task;
        task.project = &project;
        task.world = &ctx;
        task.dirs = &dirs;
        task.keys = &keys;
        task.graph = &graph;
        task.previous = &previous;
        task.out = &summaries;
        task.reused = &reused;
        task.clock_ns = clock_ns;
        task.stop = options.stop;
        const schema::OwnerJoin join;  // the caller waits for these threads: their schema reads need no scope
        std::vector<platform::ThreadHandle> threads(workers - 1);
        unsigned started = 0;
        for (platform::ThreadHandle& h : threads) if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &work, &task, h)) ++started;
        if (started + 1 < workers) core::emit(core::Severity::Warning, "streaming", "the world index runs on fewer threads than asked: a thread did not start");
        work(&task);
        for (platform::ThreadHandle& h : threads) if (h.joinable) platform::join_thread(h);
        out.hashed = task.hashed.load(std::memory_order_relaxed);
    }
    if (options.stop != nullptr && options.stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
    std::string first_newer;
    for (std::size_t i = 0; i < dirs.size(); ++i) {
        std::vector<StoredIssue>& found = summaries[i].issues;
        const auto newer = std::find_if(found.begin(), found.end(), [](const StoredIssue& x) { return x.newer; });
        if (newer == found.end()) continue;
        if (out.newer.empty()) first_newer = "chunks/" + keys[i] + "/" + newer->file + (newer->entity.empty() ? "" : ", object " + newer->entity) + ": " + newer->message;
        out.newer.push_back(keys[i]);
        found.clear();
    }
    if (!out.newer.empty())
        out.issues.insert(out.issues.begin(), BuildIssue{world_label, true, scene::of_newer_engine(scene::Issue{platform::join(world_dir, "chunks"), "", "", "", "",
            std::to_string(out.newer.size()) + (out.newer.size() == 1 ? " chunk holds a file" : " chunks hold files") + " of a newer engine, first " + first_newer})});
    // what the other checks say of a chunk nobody could read is no finding of its own
    const auto names_newer = [&](const std::string& text) { return std::any_of(out.newer.begin(), out.newer.end(), [&](const std::string& k) { return text.find(k) != std::string::npos; }); };
    // the tiles sit in the chunk directories: settled stamps of every one as last time keep the report without a read
    core::Sha256 terrain_key;
    bool terrain_settled = false;
    if (world_doc.terrain().set) {
        Writer k;
        k.str("jage-world-terrain");
        const scene::WorldTerrain& wt = world_doc.terrain();
        k.u32(wt.samples);
        k.f64(wt.base);
        k.f64(wt.quantum);
        for (const std::string& l : wt.layers) k.str(l);
        for (const platform::FileInfo& f : listing) { k.str(f.name); k.u8(static_cast<std::uint8_t>((f.directory ? 1 : 0) | (f.link ? 2 : 0))); }
        terrain_settled = true;
        for (std::size_t i = 0; i < dirs.size(); ++i) { k.str(keys[i]); put_sha(k, summaries[i].stamps); terrain_settled = terrain_settled && summaries[i].settled; }
        terrain_key = core::sha256(k.b);
        if (state.has_terrain && terrain_settled && state.terrain_key == terrain_key) {
            out.terrain = state.terrain;
            out.terrain.block = wt;  // the state holds no layer materials
            out.terrain_reused = true;
        } else {
            // a world without terrain pays nothing here
            terrain::KeptTiles tiles;
            if (!options.state.empty()) {
                tiles.path = options.state + ".tiles";
                tiles.stop = options.stop;
                tiles.stamps.assign(static_cast<std::size_t>(ctx.grid.count_x) * ctx.grid.count_z, core::Sha256{});
                for (std::size_t i = 0; i < dirs.size(); ++i)
                    if (cells[i] != kNoChunk && dir_layer[i] == kNoChunk && summaries[i].settled) tiles.stamps[cells[i]] = summaries[i].stamps;
            }
            terrain::validate_tiles(world_dir, world_name, wt, ctx.grid, options.workers, out.terrain, project.resolved_root().get(), options.state.empty() ? nullptr : &tiles);
            if (options.stop != nullptr && options.stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
            out.tiles_read = options.state.empty() ? out.terrain.tiles : tiles.read;
        }
        std::vector<BuildIssue> terrain_issues;
        for (const std::string& e : out.terrain.errors)
            if (!names_newer(e)) terrain_issues.push_back(BuildIssue{world_label, true, scene::Issue{platform::join(world_dir, "chunks"), "", "", "terrain", "every shared border sample and corner bit-equal (manual 42)", e}});
        out.issues.insert(out.issues.begin() + static_cast<std::ptrdiff_t>(terrain_issues_at + (out.newer.empty() ? 0 : 1)), terrain_issues.begin(), terrain_issues.end());
    }

    // graph chunks that loaded with bounds, by name after the grid
    const std::uint32_t nx = ctx.grid.count_x, nz = ctx.grid.count_z, grid_count = nx * nz;
    std::vector<std::size_t> graph_dirs;
    for (std::size_t i = 0; i < dirs.size(); ++i) {
        if (graph[i] == 0 || dir_layer[i] != kNoChunk) continue;
        const Summary& s = summaries[i];
        const std::string label = world_label + "/" + keys[i];
        for (const StoredIssue& is : s.issues) out.issues.push_back(BuildIssue{label, is.error, is.in(dirs[i]), is.names_nothing});
        if (reused[i] != 0) ++out.reused; else ++out.parsed;
        if (!s.loaded) { ++out.failed; continue; }
        if (!s.declared || !(s.declared_min[0] < s.declared_max[0] && s.declared_min[1] < s.declared_max[1] && s.declared_min[2] < s.declared_max[2])) {
            out.issues.push_back(BuildIssue{label, true, scene::Issue{platform::join(dirs[i], "chunk.json"), "", "", "bounds", "bounds {min, max} with min < max on every axis", "a graph chunk (a directory that is no key of the grid) declares its 3D bounds; not indexed"}});
            continue;
        }
        graph_dirs.push_back(i);
    }
    std::sort(graph_dirs.begin(), graph_dirs.end(), [&](std::size_t a, std::size_t b) { return keys[a] < keys[b]; });
    for (std::size_t g = 0; g < graph_dirs.size(); ++g) cells[graph_dirs[g]] = grid_count + static_cast<std::uint32_t>(g);
    const std::uint32_t count = grid_count + static_cast<std::uint32_t>(graph_dirs.size());

    // layer directories (manual 41, "Runtime layers"): <chunk>@<layer> holds that layer of the chunk named before the '@'
    std::vector<std::int64_t> present(count, -1);
    for (std::size_t i = 0; i < cells.size(); ++i) if (cells[i] != kNoChunk && dir_layer[i] == kNoChunk) present[cells[i]] = static_cast<std::int64_t>(i);
    std::vector<std::vector<std::size_t>> layer_dirs(count);
    for (std::size_t i = 0; i < dirs.size(); ++i) {
        if (dir_layer[i] == kNoChunk) continue;
        const std::string label = world_label + "/" + keys[i];
        Summary& s = summaries[i];
        for (const StoredIssue& is : s.issues) out.issues.push_back(BuildIssue{label, is.error, is.in(dirs[i]), is.names_nothing});
        if (reused[i] != 0) ++out.reused; else ++out.parsed;
        std::uint32_t k = cells[i];
        if (k == kNoChunk) {
            const std::string_view base = std::string_view(keys[i]).substr(0, keys[i].find('@'));
            for (const std::size_t g : graph_dirs) if (keys[g] == base) k = cells[g];
        }
        if (k == kNoChunk) { out.issues.push_back(BuildIssue{label, true, scene::Issue{dirs[i], "", "", "", "a grid key or an indexed graph chunk before the '@'", "a layer directory of no chunk of this world, not indexed"}}); continue; }
        if (!s.loaded) { ++out.failed; continue; }
        if (!s.portals.empty()) out.issues.push_back(BuildIssue{label, true, scene::Issue{platform::join(dirs[i], "chunk.json"), "", "", "portals", "portals in the chunk's own directory", "a layer directory declares no portals; they are left out"}});
        if (s.layers != (1u << dir_layer[i]) && s.layers != 1u) out.issues.push_back(BuildIssue{label, true, scene::Issue{platform::join(dirs[i], "chunk.json"), "", "", "layer", "the layer after the '@' or none", "chunk.json names another layer than its directory; the directory's layer holds it"}});
        s.layers = 1u << dir_layer[i];
        if (present[k] < 0 && k < grid_count) present[k] = static_cast<std::int64_t>(i);
        else layer_dirs[k].push_back(i);
    }
    // a chunk's record covers all its layers: their bounds, covers, counts and layer bits
    std::vector<Summary> merged(count);
    std::vector<std::uint8_t> has_merged(count, 0);
    for (std::uint32_t k = 0; k < count; ++k) {
        if (layer_dirs[k].empty() || present[k] < 0) continue;
        const Summary& base = summaries[static_cast<std::size_t>(present[k])];
        if (!base.loaded) continue;
        Summary m;
        m.loaded = true;
        m.flags = base.flags;
        m.layers = base.layers;
        m.has_bounds = base.has_bounds;
        m.has_cover = base.has_cover;
        std::memcpy(m.min, base.min, sizeof m.min);
        std::memcpy(m.max, base.max, sizeof m.max);
        std::memcpy(m.cover_min, base.cover_min, sizeof m.cover_min);
        std::memcpy(m.cover_max, base.cover_max, sizeof m.cover_max);
        m.entities = base.entities;
        m.shapes = base.shapes;
        m.declared = base.declared;
        std::memcpy(m.declared_min, base.declared_min, sizeof m.declared_min);
        std::memcpy(m.declared_max, base.declared_max, sizeof m.declared_max);
        std::vector<std::uint8_t> joined(base.digest.bytes.begin(), base.digest.bytes.end());
        std::vector<std::size_t> kept;
        for (const std::size_t i : layer_dirs[k]) {
            const Summary& s = summaries[i];
            if (!s.loaded) continue;
            if ((m.layers & s.layers) != 0) {
                out.issues.push_back(BuildIssue{world_label + "/" + keys[i], true, scene::Issue{dirs[i], "", "", "", "one directory per layer of a chunk", "layer " + ctx.layers[static_cast<std::size_t>(std::countr_zero(s.layers))] + " of chunk " + keys[static_cast<std::size_t>(present[k])] + " is also in another directory; not indexed"}});
                continue;
            }
            kept.push_back(i);
            m.layers |= s.layers;
            m.flags |= s.flags & (flags::kOutlier | flags::kExplicitBounds);
            m.entities += s.entities;
            m.shapes += s.shapes;
            for (int a = 0; a < 3 && s.has_bounds; ++a) { m.min[a] = m.has_bounds ? std::min(m.min[a], s.min[a]) : s.min[a]; m.max[a] = m.has_bounds ? std::max(m.max[a], s.max[a]) : s.max[a]; }
            m.has_bounds = m.has_bounds || s.has_bounds;
            for (int a = 0; a < 2 && s.has_cover; ++a) { m.cover_min[a] = m.has_cover ? std::min(m.cover_min[a], s.cover_min[a]) : s.cover_min[a]; m.cover_max[a] = m.has_cover ? std::max(m.cover_max[a], s.cover_max[a]) : s.cover_max[a]; }
            m.has_cover = m.has_cover || s.has_cover;
            joined.insert(joined.end(), s.digest.bytes.begin(), s.digest.bytes.end());
        }
        layer_dirs[k] = std::move(kept);
        m.digest = layer_dirs[k].empty() ? base.digest : core::sha256(joined);
        merged[k] = std::move(m);
        has_merged[k] = 1;
    }
    const auto summary_of = [&](std::uint32_t k) -> const Summary& { return has_merged[k] != 0 ? merged[k] : summaries[static_cast<std::size_t>(present[k])]; };
    std::vector<ChunkRecord> records(count);
    std::vector<std::string> names(count);
    const scene::WorldGrid& g = ctx.grid;
    GridLookup lookup{g.origin_x, g.origin_z, g.cell, 1.0 / g.cell, static_cast<std::int32_t>(nx), static_cast<std::int32_t>(nz)};
    const auto clamp_cell = [](std::int64_t v, std::uint32_t n) { return static_cast<std::uint16_t>(std::clamp<std::int64_t>(v, 0, static_cast<std::int64_t>(n) - 1)); };
    for (std::uint32_t k = 0; k < count; ++k) {
        ChunkRecord& r = records[k];
        if (k >= grid_count) {
            const std::size_t i = static_cast<std::size_t>(present[k]);
            const Summary& s = summary_of(k);
            names[k] = keys[i];
            r.x = r.z = kGraphCoordinate;
            r.flags = (s.flags & flags::kAlwaysLoaded) | flags::kExplicitBounds | flags::kGraph;
            r.layers = s.layers;
            r.entities = s.entities;
            r.shapes = s.shapes;
            out.entities += s.entities;
            out.shapes += s.shapes;
            std::memcpy(r.digest, s.digest.bytes.data(), 8);
            graph_space(r, lookup, s.declared_min, s.declared_max);
            std::vector<std::size_t> own{i};
            own.insert(own.end(), layer_dirs[k].begin(), layer_dirs[k].end());
            for (const std::size_t d : own)
                if (const std::string text = outside_text(summaries[d].stands, s.declared_min, s.declared_max); !text.empty())
                    out.issues.push_back(BuildIssue{world_label + "/" + keys[d], false, scene::Issue{platform::join(dirs[i], "chunk.json"), "", "", "bounds", "a box holding the chunk's objects", text}});
            ++out.graph;
            continue;
        }
        const std::uint32_t x = k % nx, z = k / nx;
        names[k] = g.key_of(x, z);
        r.x = static_cast<std::uint16_t>(x);
        r.z = static_cast<std::uint16_t>(z);
        r.cover[0] = r.cover[2] = r.x;
        r.cover[1] = r.cover[3] = r.z;
        if (present[k] < 0) { r.flags = flags::kAbsent; r.layers = 1; ++out.absent; continue; }
        const Summary& s = summary_of(k);
        std::memcpy(r.digest, s.digest.bytes.data(), 8);
        const std::string label = world_label + "/" + names[k];
        if (dir_layer[static_cast<std::size_t>(present[k])] == kNoChunk) for (const StoredIssue& i : summaries[static_cast<std::size_t>(present[k])].issues) out.issues.push_back(BuildIssue{label, i.error, i.in(dirs[static_cast<std::size_t>(present[k])]), i.names_nothing});
        if (dir_layer[static_cast<std::size_t>(present[k])] == kNoChunk) { if (reused[static_cast<std::size_t>(present[k])] != 0) ++out.reused; else ++out.parsed; }
        if (!s.loaded) { r.flags = flags::kFailed; r.layers = 1; ++out.failed; continue; }
        r.flags = s.flags;
        r.layers = s.layers;
        r.entities = s.entities;
        r.shapes = s.shapes;
        out.entities += s.entities;
        out.shapes += s.shapes;
        if (s.has_bounds) for (int i = 0; i < 3; ++i) { r.min[i] = down(s.min[i]); r.max[i] = up(s.max[i]); }
        if (s.has_cover) {
            r.cover[0] = std::min(r.cover[0], clamp_cell(lookup.unbounded(s.cover_min[0], g.origin_x), nx));
            r.cover[1] = std::min(r.cover[1], clamp_cell(lookup.unbounded(s.cover_min[1], g.origin_z), nz));
            r.cover[2] = std::max(r.cover[2], clamp_cell(lookup.unbounded(s.cover_max[0], g.origin_x), nx));
            r.cover[3] = std::max(r.cover[3], clamp_cell(lookup.unbounded(s.cover_max[1], g.origin_z), nz));
        }
        if (r.cover[0] + 1 < r.x || r.cover[2] > r.x + 1 || r.cover[1] + 1 < r.z || r.cover[3] > r.z + 1) { r.flags |= flags::kFarReaching; ++out.far_reaching; }
        if ((r.flags & flags::kOutlier) != 0) ++out.outliers;
    }
    out.chunks = count;
    // units: one per layer of a chunk once any chunk holds content outside layer 0 (version 4+), else the chunks
    bool layered = false;
    for (std::uint32_t k = 0; k < count; ++k) if (records[k].layers != 1u) layered = true;
    const std::uint32_t unit_layers = layered ? static_cast<std::uint32_t>(ctx.layers.size()) : 1u;
    const auto unit_of = [&](std::uint32_t k, std::uint32_t mask) { return layered ? static_cast<std::uint32_t>(std::countr_zero(mask)) * count + k : k; };
    out.digests.assign(static_cast<std::size_t>(count) * unit_layers, core::Sha256{});
    out.unit_dirs.assign(static_cast<std::size_t>(count) * unit_layers, std::string{});
    out.meshes.assign(static_cast<std::size_t>(count) * unit_layers, {});
    out.enabled.assign(static_cast<std::size_t>(count) * unit_layers, 0);
    out.flows.assign(static_cast<std::size_t>(count) * unit_layers, 0);
    out.uses.assign(static_cast<std::size_t>(count) * unit_layers, core::Sha256{});
    out.world_uses = uses_state(ctx, always);
    out.csg.assign(static_cast<std::size_t>(count) * unit_layers + 1, 0);
    out.csg_meshes.assign(static_cast<std::size_t>(count) * unit_layers + 1, {});
    if (always.csg.any) {
        out.csg.back() = 1;
        out.csg_meshes.back() = always.csg.meshes;
        // no package holds the shapes of the always-loaded set: its tiles' key is the one that names its colliders' meshes
        out.csg_meshes.back().insert(out.csg_meshes.back().end(), always.meshes.begin(), always.meshes.end());
        sort_unique(out.csg_meshes.back());
    }
    if (const std::vector<std::uint64_t>& ground = world_doc.terrain().layer_materials; std::any_of(ground.begin(), ground.end(), [](std::uint64_t m) { return m != 0; })) out.ground_materials = physics_state(ctx, ground);
    std::vector<std::int64_t> unit_dir(static_cast<std::size_t>(count) * unit_layers, -1);
    for (std::uint32_t k = 0; k < count; ++k) {
        if (present[k] < 0 || (records[k].flags & flags::kFailed) != 0) continue;
        const std::size_t p = static_cast<std::size_t>(present[k]);
        std::vector<std::size_t> own{p};
        own.insert(own.end(), layer_dirs[k].begin(), layer_dirs[k].end());
        for (const std::size_t i : own) {
            const std::uint32_t u = unit_of(k, summaries[i].layers);
            out.digests[u] = summaries[i].digest;
            out.unit_dirs[u] = keys[i];
            out.meshes[u] = summaries[i].meshes;
            out.enabled[u] = summaries[i].enabled ? 1 : 0;
            out.flows[u] = summaries[i].flows ? 1 : 0;
            out.csg[u] = summaries[i].csg.any ? 1 : 0;
            out.csg_meshes[u] = summaries[i].csg.meshes;
            out.uses[u] = uses_state(ctx, summaries[i]);
            unit_dir[u] = static_cast<std::int64_t>(i);
            if (u >= count) ++out.layer_units;
        }
    }
    const auto unit_label = [&](std::uint32_t u) { return u < count ? names[u] : names[u % count] + "@" + ctx.layers[u / count]; };    {
        // graph chunks' bounds name one chunk for every position
        for (std::uint32_t a = grid_count; a < count; ++a)
            for (std::uint32_t b = a + 1; b < count; ++b) {
                const ChunkRecord& ra = records[a];
                const ChunkRecord& rb = records[b];
                if (ra.min[0] < rb.max[0] && rb.min[0] < ra.max[0] && ra.min[1] < rb.max[1] && rb.min[1] < ra.max[1] && ra.min[2] < rb.max[2] && rb.min[2] < ra.max[2])
                    out.issues.push_back(BuildIssue{world_label + "/" + names[a], true, scene::Issue{dirs[static_cast<std::size_t>(present[a])], "", "", "bounds", "graph chunks whose bounds do not overlap", "the bounds of graph chunks " + names[a] + " and " + names[b] + " overlap; a position names one chunk"}});
            }
    }

    // portals: every door both sides declare with the same opening, every teleporter's destination inside its chunk
    std::vector<PortalRecord> portals;
    std::vector<float> vertices;
    {
        JAGE_PROFILE_ZONE("streaming.portals", "streaming");
        std::map<std::string, std::uint32_t, std::less<>> by_name;
        for (std::uint32_t k = 0; k < count; ++k) if (present[k] >= 0 && (k >= grid_count || (records[k].flags & flags::kFailed) == 0)) by_name.emplace(names[k], k);
        struct Declared { std::uint32_t from = 0, to = 0; const scene::ChunkPortal* portal = nullptr; std::vector<std::array<double, 3>> world; bool used = false; };
        std::vector<Declared> doors, teleporters;
        const auto world_points = [](const scene::ChunkPortal& p) {
            const double qx = p.rotation[0], qy = p.rotation[1], qz = p.rotation[2], qw = p.rotation[3];
            std::vector<std::array<double, 3>> pts;
            for (const auto& [u, v] : p.aperture) {
                // q * (u, v, 0) * q^-1, then the frame's origin
                const double tx = 2 * (qy * 0 - qz * v), ty = 2 * (qz * u - qx * 0), tz = 2 * (qx * v - qy * u);
                pts.push_back({p.position[0] + u + qw * tx + (qy * tz - qz * ty), p.position[1] + v + qw * ty + (qz * tx - qx * tz), p.position[2] + qw * tz + (qx * ty - qy * tx)});
            }
            return pts;
        };
        for (std::uint32_t k = 0; k < count; ++k) {
            if (present[k] < 0) continue;
            const Summary& s = summaries[static_cast<std::size_t>(present[k])];
            const std::string dir = dirs[static_cast<std::size_t>(present[k])];
            for (std::size_t i = 0; i < s.portals.size(); ++i) {
                const scene::ChunkPortal& p = s.portals[i];
                const auto it = by_name.find(p.to);
                const std::string field = "portals[" + std::to_string(i) + "]";
                if (it == by_name.end() && names_newer(p.to)) continue;
                if (it == by_name.end() || it->second == k) {
                    out.issues.push_back(BuildIssue{world_label + "/" + names[k], true, scene::Issue{platform::join(dir, "chunk.json"), "", "", field, "another chunk of the world", "a portal from chunk " + names[k] + " to " + p.to + ", which is no other chunk of this world"}});
                    continue;
                }
                Declared d{k, it->second, &p, world_points(p), false};
                if (p.kind == scene::PortalKind::Door) doors.push_back(std::move(d)); else teleporters.push_back(std::move(d));
            }
        }
        const auto agree = [](const Declared& a, const Declared& b) {
            if (a.world.size() != b.world.size()) return false;
            for (const auto& pa : a.world) {
                bool found = false;
                for (const auto& pb : b.world) if (std::abs(pa[0] - pb[0]) <= 1e-3 && std::abs(pa[1] - pb[1]) <= 1e-3 && std::abs(pa[2] - pb[2]) <= 1e-3) { found = true; break; }
                if (!found) return false;
            }
            return true;
        };
        const auto add = [&](std::uint32_t from, std::uint32_t to, PortalKind kind, const scene::ChunkPortal& p) {
            PortalRecord r;
            r.from = from;
            r.to = to;
            r.kind = static_cast<std::uint16_t>(kind);
            r.vertices = static_cast<std::uint16_t>(p.aperture.size());
            r.first = static_cast<std::uint32_t>(vertices.size() / 2);
            for (int a = 0; a < 3; ++a) { r.position[a] = static_cast<float>(p.position[a]); r.destination[a] = static_cast<float>(p.destination[a]); }
            for (int a = 0; a < 4; ++a) r.rotation[a] = static_cast<float>(p.rotation[a]);
            for (const auto& [u, v] : p.aperture) { vertices.push_back(static_cast<float>(u)); vertices.push_back(static_cast<float>(v)); }
            portals.push_back(r);
        };
        for (Declared& a : doors) {
            if (a.used || a.from > a.to) continue;
            Declared* match = nullptr;
            Declared* other = nullptr;
            for (Declared& b : doors) {
                if (b.used || b.from != a.to || b.to != a.from) continue;
                if (other == nullptr) other = &b;
                if (agree(a, b)) { match = &b; break; }
            }
            a.used = true;
            const bool any = other != nullptr;
            if (match == nullptr && other != nullptr) other->used = true;
            if (match == nullptr) {
                const std::string message = any ? "the two sides of the door between chunks " + names[a.from] + " and " + names[a.to] + " do not agree: their openings differ by more than 1 mm"
                                                : "the door from chunk " + names[a.from] + " to " + names[a.to] + " has no side in chunk " + names[a.to];
                out.issues.push_back(BuildIssue{world_label + "/" + names[a.from], true, scene::Issue{dirs[static_cast<std::size_t>(present[a.from])], "", "", "portals", "a door both chunks declare with the same opening", message}});
                continue;
            }
            match->used = true;
            add(a.from, a.to, PortalKind::Door, *a.portal);
        }
        for (const Declared& b : doors) {
            if (b.used) continue;
            out.issues.push_back(BuildIssue{world_label + "/" + names[b.from], true, scene::Issue{dirs[static_cast<std::size_t>(present[b.from])], "", "", "portals", "a door both chunks declare with the same opening", "the door from chunk " + names[b.from] + " to " + names[b.to] + " has no side in chunk " + names[b.to]}});
        }
        for (const Declared& t : teleporters) {
            const double* d = t.portal->destination;
            const ChunkRecord& to = records[t.to];
            const bool inside = t.to >= grid_count
                ? d[0] >= static_cast<double>(to.min[0]) && d[0] < static_cast<double>(to.max[0]) && d[1] >= static_cast<double>(to.min[1]) && d[1] < static_cast<double>(to.max[1]) && d[2] >= static_cast<double>(to.min[2]) && d[2] < static_cast<double>(to.max[2])
                : lookup.cell_of(d[0], d[2]) == t.to;
            if (!inside) {
                out.issues.push_back(BuildIssue{world_label + "/" + names[t.from], true, scene::Issue{dirs[static_cast<std::size_t>(present[t.from])], "", "", "portals", "a destination inside the chunk the teleporter names", "the teleporter from chunk " + names[t.from] + " to " + names[t.to] + " lands outside chunk " + names[t.to]}});
                continue;
            }
            add(t.from, t.to, PortalKind::Teleporter, *t.portal);
        }
        // the records ordered by their chunks, the points following
        std::vector<std::size_t> order(portals.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return std::tie(portals[a].from, portals[a].to, portals[a].kind) < std::tie(portals[b].from, portals[b].to, portals[b].kind); });
        std::vector<PortalRecord> sorted;
        std::vector<float> points;
        for (const std::size_t i : order) {
            PortalRecord r = portals[i];
            const std::size_t at = static_cast<std::size_t>(r.first) * 2;
            r.first = static_cast<std::uint32_t>(points.size() / 2);
            points.insert(points.end(), vertices.begin() + static_cast<std::ptrdiff_t>(at), vertices.begin() + static_cast<std::ptrdiff_t>(at + static_cast<std::size_t>(r.vertices) * 2));
            sorted.push_back(r);
        }
        portals = std::move(sorted);
        vertices = std::move(points);
        if (portals.size() > 0xFFFF) out.issues.push_back(BuildIssue{world_label, true, scene::Issue{world_dir, "", "", "portals", "at most 65535 explicit portals", std::to_string(portals.size()) + " portals in the world"}});
        out.portals = static_cast<std::uint32_t>(portals.size());
    }

    // who is where and who names whom, the folders that are no unit included
    std::vector<std::uint8_t> names_gone(dirs.size() + 1, 0);
    {
        WorldNames& n = out.names;
        n.whole = world_doc.unread().empty();
        n.documents.push_back(world_label);
        const auto add = [&](const Summary& s) {
            const auto document = static_cast<std::uint32_t>(n.documents.size() - 1);
            for (const auto& [id, name] : s.stable) n.objects.push_back({id, document});
            for (const Ref& r : s.refs) n.named.push_back({r.target, document});
            names_gone[document] = s.gone ? 1 : 0;
            n.whole = n.whole && !s.unread;
            if (s.unread || s.unknown || !s.loaded) n.partly.push_back(n.documents.back());
            n.stamps.push_back(s.settled && s.loaded ? s.stamps : core::Sha256{});
        };
        always.loaded = true;
        always.unread = !world_doc.unread().empty();
        add(always);
        for (std::size_t i = 0; i < dirs.size(); ++i) { n.documents.push_back(world_label + "/" + keys[i]); add(summaries[i]); n.whole = n.whole && summaries[i].loaded; }
        const auto key = [](const WorldNames::At& a) { return std::pair(a.stable, a.document); };
        std::ranges::sort(n.objects, {}, key);
        std::ranges::sort(n.named, {}, key);
        const auto twice = std::ranges::unique(n.named, {}, key);
        n.named.erase(twice.begin(), twice.end());
    }

    // references: inside the chunk, or into the always-loaded set
    {
        JAGE_PROFILE_ZONE("streaming.validate", "streaming");
        struct Owner { std::uint64_t id; std::uint32_t owner; const std::string* name; };
        std::vector<Owner> owners;
        for (const auto& [id, name] : always.stable) owners.push_back(Owner{id, kWorldOwner, &name});
        for (std::uint32_t u = 0; u < unit_dir.size(); ++u)
            if (unit_dir[u] >= 0) for (const auto& [id, name] : summaries[static_cast<std::size_t>(unit_dir[u])].stable) owners.push_back(Owner{id, u, &name});
        std::stable_sort(owners.begin(), owners.end(), [](const Owner& a, const Owner& b) { return a.id < b.id; });
        const auto owner_label = [&](std::uint32_t o) { return o == kWorldOwner ? "the always-loaded set" : "chunk " + unit_label(o); };
        for (std::size_t i = 1; i < owners.size(); ++i)
            if (owners[i].id == owners[i - 1].id)
                out.issues.push_back(BuildIssue{owners[i].owner == kWorldOwner ? world_label : world_label + "/" + unit_label(owners[i].owner), true,
                    scene::object_issue(owners[i].id, scene::Issue{"", *owners[i].name, "", "stable", "a stable id no other object of the world holds", "stable id " + scene::stable_ref_text(owners[i].id) + " is also held by " + *owners[i - 1].name + " in " + owner_label(owners[i - 1].owner)})});
        // an instance's own objects have stable ids that only its expansion holds: read for a name nothing else answers to
        std::map<std::uint32_t, std::set<std::uint64_t>> expanded_ids;
        const auto in_instance = [&](std::uint32_t owner, const std::string& dir, std::uint64_t target) {
            const auto [at, fresh] = expanded_ids.try_emplace(owner);
            if (fresh) {
                scene::Document chunk, expanded;
                std::vector<scene::Issue> unused;
                std::string why;
                scene::PrefabCache prefabs;
                if (owner != kWorldOwner && !project.load_folder(dir, chunk, unused, why)) return false;
                (void)scene::expand_prefabs(owner == kWorldOwner ? world_doc : chunk, scene::project_prefab_loader(project, prefabs), expanded, unused);
                for (const scene::LocalId id : expanded.all()) at->second.insert(expanded.find(id)->stable);
            }
            return at->second.contains(target);
        };
        const auto check = [&](std::uint32_t from, const Summary& s, const std::string& dir) {
            for (const Ref& ref : s.refs) {
                const auto it = std::lower_bound(owners.begin(), owners.end(), ref.target, [](const Owner& o, std::uint64_t id) { return o.id < id; });
                const std::string label = from == kWorldOwner ? world_label : world_label + "/" + unit_label(from);
                if (it == owners.end() || it->id != ref.target) {
                    if (!out.newer.empty()) continue;
                    if (in_instance(kWorldOwner, world_dir, ref.target) || (from != kWorldOwner && in_instance(from, dir, ref.target))) continue;
                    if (out.names.whole && WorldNames::of(out.names.objects, ref.target).empty()) names_gone[from == kWorldOwner ? 0 : static_cast<std::size_t>(unit_dir[from]) + 1] = 1;
                    out.issues.push_back(BuildIssue{label, true, scene::object_issue(ref.from, scene::Issue{dir, ref.entity, ref.component, ref.field, "an object of the world", "references " + scene::stable_ref_text(ref.target) + ", which no chunk and no always-loaded object holds"}), true});

                    continue;
                }
                if (it->owner == from || it->owner == kWorldOwner) continue;
                const std::string message = from == kWorldOwner
                    ? "the always-loaded set references " + *it->name + " in chunk " + unit_label(it->owner) + "; it may reference only itself"
                    : "references " + *it->name + " in chunk " + unit_label(it->owner) + " from chunk " + unit_label(from) + "; a reference leaves its chunk only into the always-loaded set";
                out.issues.push_back(BuildIssue{label, true, scene::object_issue(ref.from, scene::Issue{dir, ref.entity, ref.component, ref.field, "a reference inside the chunk or into the always-loaded set", message})});
            }
        };
        check(kWorldOwner, always, world_dir);
        const std::set<std::string_view> chunk_names(names.begin(), names.end());
        for (const scene::LocalId id : world_doc.all()) {
            const scene::Entity* e = world_doc.find(id);
            const auto c = e->components.find("ChunkStandIn");
            if (c == e->components.end()) continue;
            const core::json::Value* chunk = c->second.find("chunk");
            const std::string named = chunk != nullptr && chunk->type() == core::json::Type::String ? chunk->as_string() : std::string();
            if (!chunk_names.contains(named))
                out.issues.push_back(BuildIssue{world_label, true, scene::object_issue(e->stable, scene::Issue{world_dir, e->name, "ChunkStandIn", "chunk", "the name of a chunk of the world, as its folder: a grid key or a graph chunk's name",
                                                                                named.empty() ? std::string("stands in for no chunk") : "stands in for \"" + named + "\", which is no chunk of the world"})});
        }
        for (std::uint32_t u = 0; u < unit_dir.size(); ++u)
            if (unit_dir[u] >= 0) check(u, summaries[static_cast<std::size_t>(unit_dir[u])], dirs[static_cast<std::size_t>(unit_dir[u])]);
        for (std::size_t d = 0; d < names_gone.size(); ++d) if (names_gone[d] != 0) out.names.gone.push_back(out.names.documents[d]);
    }

    // an unknown field is one warning for all its objects
    std::vector<scene::Issue> unknown_fields;
    for (const BuildIssue& i : out.issues) if (i.issue.unknown_field) unknown_fields.push_back(i.issue);
    std::erase_if(out.issues, [](const BuildIssue& i) { return i.issue.unknown_field; });
    for (scene::Issue& i : scene::take_unknown_fields(unknown_fields)) out.issues.push_back(BuildIssue{world_label, false, std::move(i)});

    // the bytes
    {
        JAGE_PROFILE_ZONE("streaming.write", "streaming");
        std::vector<std::uint32_t> order(count);
        for (std::uint32_t k = 0; k < count; ++k) order[k] = k;
        std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return names[a] < names[b]; });
        std::string strings_blob;
        for (const std::uint32_t k : order) { records[k].name = static_cast<std::uint32_t>(strings_blob.size()); strings_blob += names[k]; strings_blob += '\0'; }
        const bool graph_world = count != grid_count || !portals.empty();
        std::vector<MaterialUse> world_materials = always.materials;
        std::vector<MaterialUse> world_flipped_materials = always.flipped_materials;
        for (std::uint32_t u = 0; u < unit_dir.size(); ++u) {
            if (unit_dir[u] < 0) continue;
            const Summary& us = summaries[static_cast<std::size_t>(unit_dir[u])];
            world_materials.insert(world_materials.end(), us.materials.begin(), us.materials.end());
            world_flipped_materials.insert(world_flipped_materials.end(), us.flipped_materials.begin(), us.flipped_materials.end());
        }
        sort_unique_materials(world_materials);
        sort_unique_materials(world_flipped_materials);
        std::uint32_t mat_flags = 0;
        if (world_doc.terrain().set || out.terrain.terrain) mat_flags |= material_flags::kHasTerrainCdlod;
        if (!world_flipped_materials.empty()) mat_flags |= material_flags::kHasFlipped;
        {
            const std::string hlod_dir = platform::join(world_dir, "hlod");
            std::vector<platform::FileInfo> hlod_entries;
            if (!platform::list_if_there(hlod_dir, hlod_entries)) { error = "cannot index world " + world_label + ": cannot read the folder " + hlod_dir + " to its end"; return false; }
            for (const platform::FileInfo& f : hlod_entries) {
                if (f.directory && platform::exists(platform::join(platform::join(hlod_dir, f.name), "index.json"))) {
                    mat_flags |= material_flags::kHasHlod;
                    break;
                }
            }
        }
        const std::uint32_t sections = graph_world ? 7 : 6;
        Writer w;
        w.raw(kIndexMagic, 8);
        w.u32(kIndexVersionFlippedMaterials);
        w.u32(static_cast<std::uint32_t>(graph_world ? IndexKind::Graph : IndexKind::Grid));
        w.u32(count);
        w.u32(sections);
        w.u32(nx);
        w.u32(nz);
        w.f64(g.origin_x);
        w.f64(g.origin_z);
        w.f64(g.cell);
        w.u32(static_cast<std::uint32_t>(ctx.layers.size()));
        w.u32(grid_count);
        const std::size_t table = w.b.size();
        w.b.resize(table + sections * kSectionEntryBytes, 0);
        const auto section = [&](std::uint32_t slot, Section id, std::uint32_t items, std::size_t begin) {
            const std::size_t at = table + slot * kSectionEntryBytes;
            w.put32(at, static_cast<std::uint32_t>(id));
            w.put32(at + 4, items);
            w.put32(at + 8, static_cast<std::uint32_t>(begin));
            w.put32(at + 12, static_cast<std::uint32_t>(w.b.size() - begin));
        };
        w.align8();
        std::size_t begin = w.b.size();
        w.raw(records.data(), records.size() * sizeof(ChunkRecord));
        section(0, Section::Records, count, begin);
        w.align8();
        begin = w.b.size();
        std::vector<Neighbour> neighbours;
        std::vector<std::uint32_t> offsets{0};
        for (std::uint32_t k = 0; k < count; ++k) {
            const auto edge = [&](std::uint32_t c, std::uint16_t side) { neighbours.push_back(Neighbour{c, static_cast<std::uint16_t>(PortalKind::TerrainEdge), side}); };
            if (k < grid_count) {
                const std::uint32_t x = k % nx, z = k / nx;
                if (z > 0) edge(k - nx, 2);
                if (x > 0) edge(k - 1, 0);
                if (x + 1 < nx) edge(k + 1, 1);
                if (z + 1 < nz) edge(k + nx, 3);
            }
            for (std::size_t i = 0; i < portals.size(); ++i) {
                const PortalRecord& p = portals[i];
                if (p.from == k) neighbours.push_back(Neighbour{p.to, p.kind, static_cast<std::uint16_t>(i)});
                else if (p.to == k && p.kind == static_cast<std::uint16_t>(PortalKind::Door)) neighbours.push_back(Neighbour{p.from, p.kind, static_cast<std::uint16_t>(i)});
            }
            offsets.push_back(static_cast<std::uint32_t>(neighbours.size()));
        }
        w.raw(offsets.data(), offsets.size() * 4);
        w.raw(neighbours.data(), neighbours.size() * sizeof(Neighbour));
        section(1, Section::Adjacency, static_cast<std::uint32_t>(neighbours.size()), begin);
        w.align8();
        begin = w.b.size();
        for (const std::uint32_t k : order) { w.u32(records[k].name); w.u32(k); }
        w.raw(strings_blob.data(), strings_blob.size());
        section(2, Section::Names, count, begin);
        w.align8();
        begin = w.b.size();
        std::string strings = g.key + '\0';
        for (const std::string& l : ctx.layers) { strings += l; strings += '\0'; }
        w.raw(strings.data(), strings.size());
        section(3, Section::Strings, static_cast<std::uint32_t>(ctx.layers.size() + 1), begin);
        w.align8();
        std::uint32_t next_slot = 4;
        if (graph_world) {
            begin = w.b.size();
            w.raw(portals.data(), portals.size() * sizeof(PortalRecord));
            w.raw(vertices.data(), vertices.size() * 4);
            section(next_slot++, Section::Portals, static_cast<std::uint32_t>(portals.size()), begin);
            w.align8();
        }
        begin = w.b.size();
        w.u32(mat_flags);
        w.u32(0u);
        if (!world_materials.empty()) w.raw(world_materials.data(), world_materials.size() * sizeof(MaterialUse));
        section(next_slot++, Section::Materials, static_cast<std::uint32_t>(world_materials.size()), begin);
        w.align8();
        begin = w.b.size();
        if (!world_flipped_materials.empty()) w.raw(world_flipped_materials.data(), world_flipped_materials.size() * sizeof(MaterialUse));
        section(next_slot++, Section::FlippedMaterials, static_cast<std::uint32_t>(world_flipped_materials.size()), begin);
        w.align8();
        const core::Sha256 footer = core::sha256(w.b);
        w.raw(footer.bytes.data(), 32);
        out.bytes = std::move(w.b);
    }

    if (!options.state.empty()) {
        Writer s;
        s.raw(kStateMagic, 8);
        s.u32(kStateVersion);
        s.raw(context.bytes.data(), 32);
        s.u32(static_cast<std::uint32_t>(dirs.size()));
        for (std::size_t i = 0; i < dirs.size(); ++i) { s.str(keys[i]); put_summary(s, summaries[i]); }
        s.u32(static_cast<std::uint32_t>(ctx.prefab_mats.size()));
        for (const auto& [path, p] : ctx.prefab_mats) { s.str(path); put_prefab(s, p); }
        s.u8(terrain_settled ? 1 : 0);
        if (terrain_settled) { put_sha(s, terrain_key); put_report(s, out.terrain); }
        if (s.b != previous_bytes && (!platform::create_directories(platform::parent_path(options.state)) || !platform::write_file(options.state, s.b)))
            core::emit(core::Severity::Warning, "streaming", "cannot write the world index state " + options.state + "; the next build reads every chunk");
    }
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

}  // namespace jage::streaming
