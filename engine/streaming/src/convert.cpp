// Convert to World: the roots of scenes placed by position into chunk and layer directories, references kept, terrain cut into tiles.
#include "jage/streaming/convert.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <unordered_map>

#include "placement.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/parallel.hpp"

namespace jage::streaming {
namespace {

using detail::Affine;
using detail::local_transform;

constexpr std::uint32_t kAlwaysLoaded = 0xFFFFFFFFu;

bool matches(std::string_view pattern, std::string_view name) {
    std::size_t p = 0, n = 0, star = std::string_view::npos, mark = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == '*') { star = p++; mark = n; }
        else if (p < pattern.size() && pattern[p] == name[n]) { ++p; ++n; }
        else if (star != std::string_view::npos) { p = star + 1; n = ++mark; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

double seconds_since(std::int64_t t0) { return static_cast<double>(platform::monotonic_ns() - t0) * 1e-9; }

void run_parallel(std::size_t n, unsigned workers, const std::function<void(std::size_t)>& fn) { for_each_chunk(n, workers, "jage-convert", fn); }

struct Terrain {
    scene::HeightsHead head;
    std::vector<float> heights;
    std::vector<std::uint8_t> paint, cut;  // per quad; empty when the source has none
    std::vector<std::uint16_t> blend;
    std::int64_t kx = 0, kz = 0;            // the corner's world sample
};

struct Source {
    std::string name, dir;
    std::uint32_t layer = 0;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    bool loaded = false;
    std::unique_ptr<Terrain> terrain;
    std::string terrain_error;
};

struct Root {
    std::uint32_t source = 0;
    scene::LocalId id;
    std::uint32_t cell = 0;                 // grid cell, or kAlwaysLoaded
    Placement placement = Placement::Position;
    double x = std::numeric_limits<double>::quiet_NaN(), z = std::numeric_limits<double>::quiet_NaN();
    std::uint32_t entities = 0;
};

bool read_terrain(const scene::Project& project, Source& s) {
    // each file of the scene's terrain checked below the project at its read
    std::string heights_file, paint_file, holes_file, blend_file;
    if (!project.below(s.dir, scene::kBlendFile, blend_file, s.terrain_error)) return false;
    if (!project.below(s.dir, scene::kTerrainFile, heights_file, s.terrain_error) || !project.below(s.dir, scene::kPaintFile, paint_file, s.terrain_error) || !project.below(s.dir, scene::kHolesFile, holes_file, s.terrain_error)) return false;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(heights_file, bytes)) return true;
    auto t = std::make_unique<Terrain>();
    std::string e;
    if (!scene::check_heights(bytes, t->head, e)) { s.terrain_error = std::string(scene::kTerrainFile) + ": " + e; return false; }
    const std::size_t count = static_cast<std::size_t>(t->head.samples) * t->head.samples;
    t->heights.resize(count);
    std::memcpy(t->heights.data(), bytes.data() + sizeof(scene::HeightsHead), count * sizeof(float));
    const std::uint32_t q = t->head.samples - 1;
    std::vector<std::uint8_t> file;
    if (terrain::read_tile_file(paint_file, file)) {
        std::span<const std::uint8_t> indices;
        if (!scene::check_paint(file, q, 0, indices, e)) { s.terrain_error = std::string(scene::kPaintFile) + ": " + e; return false; }
        t->paint.assign(indices.begin(), indices.end());
    }
    if (terrain::read_tile_file(holes_file, file)) {
        std::uint32_t cut = 0;
        if (!scene::check_holes(file, q, t->cut, cut, e)) { s.terrain_error = std::string(scene::kHolesFile) + ": " + e; return false; }
    }
    if (terrain::read_tile_file(blend_file, file) && !scene::check_blend(file, q, 0, t->blend, e)) { s.terrain_error = std::string(scene::kBlendFile) + ": " + e; return false; }
    s.terrain = std::move(t);
    return true;
}

// the field an override path names: "<prefab id>/<component>/<field>" or "<component>/<field>", nested fields dotted
const schema::Field* override_field(std::string_view path) {
    const std::size_t last = path.rfind('/');
    if (last == std::string_view::npos) return nullptr;
    const std::string_view head = path.substr(0, last);
    const std::size_t prev = head.rfind('/');
    const schema::Type* type = schema::find_type(std::string(prev == std::string_view::npos ? head : head.substr(prev + 1)));
    std::string_view field = path.substr(last + 1);
    const schema::Field* found = nullptr;
    while (type != nullptr && !field.empty()) {
        const std::size_t dot = field.find('.');
        const std::string_view name = field.substr(0, dot);
        found = nullptr;
        for (const schema::Field& f : type->fields) if (f.name == name) found = &f;
        if (found == nullptr || dot == std::string_view::npos) break;
        type = found->kind == schema::Kind::Struct ? schema::find_type(found->type) : nullptr;
        field = field.substr(dot + 1);
    }
    return found;
}

std::uint64_t terrain_stable(std::string_view world, std::string_view key) {
    const std::string id = std::string(world) + "/" + std::string(key) + "/terrain";
    return core::xxh64(id.data(), id.size(), 0) | (std::uint64_t{1} << 62);
}

void directory_size(const std::string& dir, std::uint64_t& bytes, std::uint64_t& files) {
    std::vector<platform::FileInfo> list;
    if (!platform::list_directory(dir, list)) return;
    for (const platform::FileInfo& f : list) {
        if (f.link) continue;  // a listed link is not followed
        if (f.directory) directory_size(platform::join(dir, f.name), bytes, files);
        else { bytes += f.size; ++files; }
    }
}

constinit thread_local ecs::World* t_hash_world = nullptr;
std::string hash_entity_text(std::uint64_t id) {
    if (id == 0 || t_hash_world == nullptr) return {};
    const ecs::Entity e = ecs::Entity::from_id(id);
    if (!t_hash_world->alive(e)) return "dead";
    const ecs::StableId* s = t_hash_world->get_read<ecs::StableId>(e);
    return s != nullptr ? scene::stable_ref_text(s->value) : "unstable";
}
const schema::RefCodec& hash_codec() {
    static const schema::RefCodec codec = [] {
        schema::RefCodec c = schema::default_ref_codec();
        c.entity_to_text = &hash_entity_text;
        return c;
    }();
    return codec;
}

bool expand(PrefabSource& prefabs, const scene::Document& doc, scene::Document& out, std::vector<scene::Issue>& issues) {
    const scene::PrefabLoader loader = [&](std::string_view path) -> const scene::Document* { return prefabs.get(path); };
    return scene::expand_prefabs(doc, loader, out, issues, prefabs.cache());
}

// the slot a dotted field path names inside a component value
core::json::Value* field_slot(core::json::Value& v, std::string_view path) {
    core::json::Value* cur = &v;
    for (std::size_t i = 0; cur != nullptr && i <= path.size();) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        cur = cur->find(key);
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}

bool merged_at(PrefabSource& prefabs, const scene::Entity& e, std::string_view type, core::json::Value& out, int depth) {
    bool have = false;
    if (const auto it = e.components.find(std::string(type)); it != e.components.end()) { out = it->second; have = true; }
    if (e.prefab == nullptr) return have;
    // the instance root is the prefab's first root: "<that id>/<component>/<field>" names it as "<component>/<field>" does
    const scene::Document* p = depth < 16 ? prefabs.get(e.prefab->path) : nullptr;
    const scene::Entity* first = p != nullptr && !p->roots().empty() ? p->find(p->roots().front()) : nullptr;
    if (!have && first != nullptr) have = merged_at(prefabs, *first, type, out, depth + 1);
    const std::string root_id = first != nullptr ? first->id.str() : std::string();
    for (const scene::Override& ov : e.prefab->overrides) {
        const std::size_t a = ov.path.find('/');
        if (a == std::string::npos) continue;
        const std::size_t b = ov.path.find('/', a + 1);
        std::string_view comp, field;
        if (b == std::string::npos) { comp = std::string_view(ov.path).substr(0, a); field = std::string_view(ov.path).substr(a + 1); }
        else if (ov.path.compare(0, a, root_id) == 0 && !root_id.empty() && ov.path.find('/', b + 1) == std::string::npos) { comp = std::string_view(ov.path).substr(a + 1, b - a - 1); field = std::string_view(ov.path).substr(b + 1); }
        else continue;
        if (comp != type) continue;
        if (!have) {
            const schema::Type* st = schema::find_type(std::string(type));
            if (st == nullptr) continue;
            out = scene::override_base(*st);
            have = true;
        }
        if (core::json::Value* slot = field_slot(out, field)) *slot = ov.value;
    }
    return have;
}

bool lock_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error) { return streaming_cache_path(project, world, "convert.lock", path, error); }

bool lock_conversion(const scene::Project& project, std::string_view world, platform::FileLock& lock, std::string& error) {
    std::string path;
    if (!lock_path(project, world, path, error)) return false;
    if (!platform::create_directories(std::string(platform::parent_path(path)))) { error = "cannot create " + std::string(platform::parent_path(path)); return false; }
    bool busy = false;
    if (lock.acquire(path, &busy)) return true;
    error = busy ? "another conversion of world " + std::string(world) + " runs" : "cannot lock " + path;
    return false;
}

bool world_name_ok(std::string_view w) {
    std::string folded, why;
    return platform::fold_relative(w, folded, why) && folded == w && w.find_first_of("/@\\") == std::string_view::npos && w[0] != '.' && !w.ends_with(".replaced") && !w.ends_with(".converting");
}

bool is_world_directory(const std::string& dir) {
    std::string text;
    core::json::Value v;
    core::json::ParseError pe;
    if (!platform::read_text(platform::join(dir, "scene.json"), text) || !core::json::parse(text, v, pe)) return false;
    const core::json::Value* kind = v.find("kind");
    return kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "world";
}

// A world's folder and its two siblings, `<world>.converting` and `<world>.replaced`, each checked below the project now.
bool world_paths(const scene::Project& project, std::string_view world, std::string& dir, std::string& stage, std::string& old, std::string& error) {
    std::string rel;
    if (!project.scene_relative(world, rel, error) || project.resolved_root() == nullptr) return false;
    return project.resolved_root()->inside(rel, dir, error) && project.resolved_root()->inside(rel + ".converting", stage, error) && project.resolved_root()->inside(rel + ".replaced", old, error);
}

// with the conversion lock held: a staging directory is never the truth, `<world>.replaced` is while `<world>` is missing
bool recover_locked(scene::Project& project, std::string_view world, std::vector<std::string>& notes, std::string& error) {
    std::string dir, stage, old;
    if (!world_paths(project, world, dir, stage, old, error)) return false;
    if (platform::exists(stage)) {
        if (!platform::remove_directory(stage)) { error = "cannot remove " + stage + ", left by an interrupted conversion"; return false; }
        notes.push_back("removed " + stage + ", the staging directory of an interrupted conversion");
    }
    if (platform::exists(old)) {
        if (is_world_directory(dir)) {
            if (!platform::remove_directory(old)) { error = "cannot remove " + old + ", left by an interrupted conversion"; return false; }
            notes.push_back("removed " + old + ", the world an interrupted conversion had replaced");
        } else if (platform::exists(dir)) {
            error = dir + " is no world and " + old + " holds the world an interrupted conversion moved aside: move one of them away";
            return false;
        } else {
            if (!platform::rename(old, dir)) { error = "cannot move " + old + " back to " + dir; return false; }
            notes.push_back("moved " + old + " back to " + dir + ": the conversion that moved it aside did not finish");
        }
    }
    if (project.document(world) == nullptr && is_world_directory(dir)) {
        if (!project.add_document(world, "world", false, false, &error)) return false;
        if (!project.save(error)) return false;
        notes.push_back("registered world " + std::string(world) + ", which an interrupted conversion had moved into place");
    }
    return true;
}

std::string first_error(const BuildResult& r) {
    for (const BuildIssue& i : r.issues) if (i.error) return i.text();
    return {};
}

// every entity of `src` into `dst` with fresh local ids; a local reference `src` does not resolve stays unresolved
void merge_into(const scene::Document& src, scene::Document& dst) {
    std::unordered_map<std::uint32_t, scene::LocalId> map;
    for (const scene::LocalId r : src.roots())
        for (const scene::LocalId id : src.subtree(r)) {
            const scene::Entity* e = src.find(id);
            map.emplace(id.value, dst.create(e->name, e->parent.valid() ? map.at(e->parent.value) : scene::LocalId{}, {}, e->stable).id);
        }
    for (const auto& [from, to] : map) {
        scene::Entity* n = dst.find(to);
        for (const auto& [type, value] : src.find(scene::LocalId{from})->components) {
            core::json::Value v = value;
            if (const schema::Type* st = schema::find_type(type))
                each_ref(*st, v, [&](core::json::Value& cell) {
                    const scene::LocalId l = scene::LocalId::parse(cell.as_string());
                    if (!l.valid()) return;
                    const auto it = map.find(l.value);
                    cell = core::json::Value(it != map.end() ? it->second.str() : "!" + cell.as_string());
                });
            n->components.emplace(type, std::move(v));
        }
    }
}

// what the ECS does not hold: names, components it skips, unresolved references and the singletons
std::string document_text(const scene::Document& doc, const std::vector<scene::Issue>& issues, const std::map<std::string, std::string>& singletons) {
    std::vector<std::pair<std::uint64_t, std::string>> rows;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        std::string row = e->name;
        for (const auto& [type, value] : e->components) {
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr || !st->is_component) row += "|" + type + "=" + core::json::write(value);
        }
        rows.emplace_back(e->stable, std::move(row));
    }
    std::sort(rows.begin(), rows.end());
    std::vector<std::string> lines;
    for (const scene::Issue& i : issues) lines.push_back(i.entity + "|" + i.component + "|" + i.field + "|" + i.message);
    std::sort(lines.begin(), lines.end());
    std::string text;
    for (const auto& [stable, row] : rows) text += scene::stable_ref_text(stable) + ":" + row + "\n";
    for (const std::string& l : lines) text += "issue:" + l + "\n";
    for (const auto& [type, json] : singletons) text += "singleton:" + type + "=" + json + "\n";
    return text;
}

}  // namespace

const char* placement_name(Placement p) noexcept {
    switch (p) {
        case Placement::Position: return "position";
        case Placement::Outlier: return "outlier";
        case Placement::NoTransform: return "no-transform";
        case Placement::NotFinite: return "not-finite";
        case Placement::Referenced: return "referenced";
        case Placement::Origin: return "origin";
    }
    return "position";
}

bool world_lock_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error) { return lock_path(project, world, path, error); }
std::string world_lock_path(const scene::Project& project, std::string_view world) {
    std::string path, error;
    return lock_path(project, world, path, error) ? path : std::string();
}

bool recover_world_swap(scene::Project& project, std::string_view world, std::vector<std::string>& notes, std::string& error) {
    if (!world_name_ok(world)) { error = "no world name: " + std::string(world); return false; }
    platform::FileLock lock;
    std::string path;
    if (!lock_path(project, world, path, error)) return false;
    bool busy = false;
    if (!platform::create_directories(std::string(platform::parent_path(path))) || !lock.acquire(path, &busy)) {
        if (busy) return true;
        error = "cannot lock " + path;
        return false;
    }
    return recover_locked(project, world, notes, error);
}

const scene::Document* PrefabSource::get(std::string_view path) { return live_ ? live_(path) : cache_.get(*project_, path); }

bool earth_frame_of(PrefabSource& prefabs, const scene::Document& doc, EarthFrame& out) {
    if (doc.space() == scene::WorldSpace::Flat) {
        out.set = true;
        out.flat = true;
        return true;
    }
    const auto flat = [](const core::json::Value& v) { return scene::said_space(v) == scene::WorldSpace::Flat; };
    bool flat_config = false;
    for (const scene::LocalId id : doc.all()) {
        core::json::Value origin;
        if (!merged_component(prefabs, *doc.find(id), "WorldOrigin", origin)) {
            flat_config = flat_config || (merged_component(prefabs, *doc.find(id), "WorldSpaceConfig", origin) && flat(origin));
            continue;
        }
        if (flat(origin)) {
            out.set = out.flat = true;
            return true;
        }
        double frame[3] = {0, 0, 0};
        const core::json::Value* authored = origin.find("frame_ecef");
        if (authored == nullptr || !detail::read_numbers(authored, frame, 3) || (frame[0] == 0 && frame[1] == 0 && frame[2] == 0)) return false;
        out.set = true;
        out.flat = false;
        out.frame = core::geo::enu_frame_at(core::Vec3d{frame[0], frame[1], frame[2]});
        return true;
    }
    if (flat_config) out.set = out.flat = true;
    return flat_config;
}

bool merged_component(PrefabSource& prefabs, const scene::Entity& e, std::string_view type, core::json::Value& out) { return merged_at(prefabs, e, type, out, 0); }

RootPosition root_position(PrefabSource& prefabs, const scene::Entity& root, const EarthFrame& earth, double& x, double& z) {
    core::json::Value v;
    if (merged_component(prefabs, root, "WorldPosition", v)) {
        if (!earth.set) return RootPosition::Unframed;
        if (earth.flat) {
            double ecef[3] = {0.0, 0.0, 0.0};
            if (const core::json::Value* f = v.find("ecef"); f != nullptr && !detail::read_numbers(f, ecef, 3)) return RootPosition::NotFinite;
            x = ecef[0];
            z = ecef[2];
            return std::isfinite(x) && std::isfinite(z) ? RootPosition::Finite : RootPosition::NotFinite;
        }
        double ecef[3] = {0, 0, 0};
        if (const core::json::Value* f = v.find("ecef"); f != nullptr && !detail::read_numbers(f, ecef, 3)) return RootPosition::NotFinite;
        // the float the floating origin writes into Transform.position
        const core::Vec3d l = core::geo::to_local(earth.frame, core::Vec3d{ecef[0], ecef[1], ecef[2]});
        x = static_cast<double>(static_cast<float>(l.x));
        z = static_cast<double>(static_cast<float>(l.z));
        return std::isfinite(x) && std::isfinite(z) ? RootPosition::Finite : RootPosition::NotFinite;
    }
    if (merged_component(prefabs, root, "AffineTransform", v)) {
        double a[12];
        if (!scene::read_affine_json(v, a)) return RootPosition::NotFinite;
        x = a[9];
        z = a[11];
        return std::isfinite(x) && std::isfinite(z) ? RootPosition::Finite : RootPosition::NotFinite;
    }
    if (!merged_component(prefabs, root, "Transform", v)) return RootPosition::None;
    if (const core::json::Value* pos = v.find("position")) {
        double p[3];
        if (!detail::read_numbers(pos, p, 3)) return RootPosition::NotFinite;
    }
    const detail::Affine m = detail::local_transform(v);
    x = m.m[3];
    z = m.m[11];
    return std::isfinite(x) && std::isfinite(z) ? RootPosition::Finite : RootPosition::NotFinite;
}

GridLookup grid_lookup(const scene::WorldGrid& grid) noexcept {
    GridLookup g;
    g.origin_x = grid.origin_x;
    g.origin_z = grid.origin_z;
    g.cell = grid.cell;
    g.inv_cell = 1.0 / grid.cell;
    g.nx = static_cast<std::int32_t>(grid.count_x);
    g.nz = static_cast<std::int32_t>(grid.count_z);
    return g;
}

std::uint32_t owning_cell(const GridLookup& grid, double x, double z, bool& outlier) noexcept {
    outlier = false;
    if (!std::isfinite(x) || !std::isfinite(z) || grid.nx <= 0 || grid.nz <= 0) return kNoChunk;
    const std::uint32_t c = grid.cell_of(x, z);
    if (c != kNoChunk) return c;
    outlier = true;
    const std::int64_t cx = std::clamp<std::int64_t>(grid.unbounded(x, grid.origin_x), 0, grid.nx - 1);
    const std::int64_t cz = std::clamp<std::int64_t>(grid.unbounded(z, grid.origin_z), 0, grid.nz - 1);
    return static_cast<std::uint32_t>(cz) * static_cast<std::uint32_t>(grid.nx) + static_cast<std::uint32_t>(cx);
}

void each_ref(const schema::Type& type, core::json::Value& value, const std::function<void(core::json::Value&)>& fn) {
    for (const schema::Field& f : type.fields) {
        core::json::Value* v = value.find(std::string(f.name));
        if (v == nullptr) continue;
        const auto one = [&](core::json::Value& cell, schema::Kind kind, std::uint64_t nested) {
            if (kind == schema::Kind::EntityRef) { if (cell.type() == core::json::Type::String && !cell.as_string().empty()) fn(cell); }
            else if (kind == schema::Kind::Struct) { if (const schema::Type* n = schema::find_type(nested)) each_ref(*n, cell, fn); }
        };
        if ((f.kind == schema::Kind::Buffer || f.count > 1) && v->type() == core::json::Type::Array) {
            for (core::json::Value& e : v->as_array()) one(e, f.kind == schema::Kind::Buffer ? f.element : f.kind, f.type);
        } else {
            one(*v, f.kind, f.type);
        }
    }
}

void each_override_ref(scene::Override& override_, const std::function<void(core::json::Value&)>& fn) {
    const schema::Field* f = override_field(override_.path);
    if (f == nullptr) return;
    const schema::Kind kind = f->kind == schema::Kind::Buffer ? f->element : f->kind;
    const auto one = [&](core::json::Value& cell) {
        if (kind == schema::Kind::EntityRef) { if (cell.type() == core::json::Type::String && !cell.as_string().empty()) fn(cell); }
        else if (kind == schema::Kind::Struct) { if (const schema::Type* n = schema::find_type(f->type)) each_ref(*n, cell, fn); }
    };
    if ((f->kind == schema::Kind::Buffer || f->count > 1) && override_.value.type() == core::json::Type::Array) {
        for (core::json::Value& c : override_.value.as_array()) one(c);
    } else {
        one(override_.value);
    }
}

core::Sha256 stable_content_hash(ecs::World& w) {
    std::vector<std::pair<std::uint64_t, ecs::Entity>> all;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, true});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.get_read<ecs::StableId>();
        const auto es = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) all.emplace_back(ids[i].value, es[i]);
    });
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    ecs::World* const previous = t_hash_world;
    t_hash_world = &w;
    const ecs::TypeId owner = ecs::type_id<scene::SceneOwner>();
    core::Sha256Stream h;
    std::vector<std::pair<std::string, std::string>> parts;
    for (const auto& [stable, e] : all) {
        parts.clear();
        const ecs::Archetype* a = w.archetype_of(e);
        for (const ecs::Archetype::Column& col : a->columns()) {
            if (col.schema == nullptr || !col.schema->is_component || col.type == owner) continue;
            const void* data = w.get_read(e, col.type);
            if (data == nullptr) continue;
            core::json::Value v = schema::to_json(*col.schema, data, hash_codec());
            if (v.type() == core::json::Type::Object) std::erase_if(v.as_object(), [](const auto& kv) { return kv.first == "$v"; });
            parts.emplace_back(std::string(col.schema->name), core::json::write(v));
        }
        std::sort(parts.begin(), parts.end());
        std::string text = scene::stable_ref_text(stable) + (w.enabled(e) ? "+" : "-");
        for (const auto& [name, json] : parts) text += name + "=" + json + ";";
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }
    t_hash_world = previous;
    return h.finish();
}

bool convert_to_world(scene::Project& project, const ConvertOptions& o, ConvertResult& out, std::string& error) {
    JAGE_PROFILE_ZONE("streaming.convert", "streaming");
    const std::int64_t t0 = platform::monotonic_ns();
    out = ConvertResult{};
    scene::link_builtin_components();
    if (!world_name_ok(o.world)) { error = "the world needs a directory name, not ending in .replaced or .converting: " + o.world; return false; }
    if (!(o.cell >= 1.0 && o.cell <= 65536.0)) { error = "the cell is 1 to 65536 metres"; return false; }
    if (o.fill_set && !(std::fabs(o.fill) <= static_cast<double>(std::numeric_limits<float>::max()))) { error = "the terrain fill height is not a finite 32-bit float"; return false; }
    // one conversion of a world at a time; what an interrupted one left is repaired first
    platform::FileLock running;
    if (!lock_conversion(project, o.world, running, error)) return false;
    scene::FileStepSnapshot file_step_snap;
    if (!scene::begin_project_read(project.folder(), file_step_snap, error)) return false;  // wait for a living save; refuse a killed save
    {
        std::vector<std::string> notes;
        if (!recover_locked(project, o.world, notes, error)) return false;
        for (const std::string& n : notes) out.warnings.push_back(n);
    }
    if (const scene::DocumentEntry* d = project.document(o.world); d != nullptr && (!o.replace || d->kind != "world")) {
        error = d->kind != "world" ? "the name " + o.world + " is a registered " + d->kind : "world " + o.world + " exists; --replace writes it anew";
        return false;
    }
    std::string world_dir, stage_dir, old_dir;
    if (!world_paths(project, o.world, world_dir, stage_dir, old_dir, error)) return false;
    if (platform::exists(world_dir) && !o.replace) { error = world_dir + " exists; --replace writes it anew"; return false; }

    // the sources, by layer and then by name
    out.layers = {o.base_layer.empty() ? std::string("base") : o.base_layer};
    std::vector<std::pair<std::uint32_t, std::string>> wanted;
    const auto add = [&](std::string_view pattern, std::uint32_t layer) {
        std::size_t found = 0;
        for (const scene::DocumentEntry& d : project.documents()) {
            if (d.kind != "scene" || !matches(pattern, d.name)) continue;
            ++found;
            if (std::any_of(wanted.begin(), wanted.end(), [&](const auto& w) { return w.second == d.name; })) { error = "scene " + d.name + " is named twice"; return false; }
            wanted.emplace_back(layer, d.name);
        }
        if (found == 0) { error = "no scene of the project matches " + std::string(pattern); return false; }
        return true;
    };
    for (const std::string& s : o.scenes) if (!add(s, 0)) return false;
    for (const auto& [layer, pattern] : o.layer_scenes) {
        if (layer.empty() || layer.find_first_of("/@\\") != std::string::npos) { error = "a layer needs a name without / and @: " + layer; return false; }
        auto it = std::find(out.layers.begin(), out.layers.end(), layer);
        if (it == out.layers.end()) { out.layers.push_back(layer); it = out.layers.end() - 1; }
        if (!add(pattern, static_cast<std::uint32_t>(it - out.layers.begin()))) return false;
    }
    if (wanted.empty()) { error = "no source scene named"; return false; }
    if (out.layers.size() > 32) { error = "a world holds at most 32 layers"; return false; }
    std::sort(wanted.begin(), wanted.end());

    // load
    std::vector<Source> sources(wanted.size());
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        sources[i].layer = wanted[i].first;
        sources[i].name = wanted[i].second;
        if (!project.scene_path(wanted[i].second, "", sources[i].dir, error)) return false;
        out.sources.push_back(wanted[i].second);
    }
    std::int64_t t = platform::monotonic_ns();
    run_parallel(sources.size(), o.workers, [&](std::size_t i) {
        Source& s = sources[i];
        std::string why;
        s.loaded = project.load_document(s.name, s.doc, s.issues, why);
        if (s.loaded) (void)read_terrain(project, s);
    });
    out.load_seconds = seconds_since(t);
    for (Source& s : sources) {
        if (!s.loaded) { error = "scene " + s.name + " does not load: " + (scene::first_fault(s.issues) == nullptr ? std::string("no scene.json") : scene::first_fault(s.issues)->text()); return false; }
        if (!s.terrain_error.empty()) { error = "scene " + s.name + ": " + s.terrain_error; return false; }
        for (scene::Issue& i : scene::take_unknown_fields(s.issues)) out.warnings.push_back(s.name + ": " + i.text());
        for (const scene::Issue& i : s.issues) out.warnings.push_back(s.name + ": " + i.text());
        s.doc.take_read_forms(s.issues);  // the world is new files: what does not read goes in as it reads, the scene keeps its text
    }

    {
        std::vector<std::string> step_changed;
        if (!scene::end_project_read(file_step_snap, step_changed, error)) return false;
    }

    // roots and their positions
    t = platform::monotonic_ns();
    PrefabSource prefabs(project);
    EarthFrame earth;
    const Source* framed = nullptr;
    std::uint32_t origins = 0;
    for (const Source& s : sources) {
        if (!earth.set && earth_frame_of(prefabs, s.doc, earth)) framed = &s;
        core::json::Value ignored;
        for (const scene::LocalId id : s.doc.all()) if (merged_component(prefabs, *s.doc.find(id), "WorldOrigin", ignored)) ++origins;
    }
    if (origins > 1) out.warnings.push_back(std::to_string(origins) + " entities hold a WorldOrigin; the first in source order frames the positions on the Earth");
    std::vector<Root> roots;
    std::vector<std::unordered_map<std::uint32_t, std::uint32_t>> root_of(sources.size());  // per source, local id -> root index
    for (std::uint32_t si = 0; si < sources.size(); ++si) {
        const scene::Document& doc = sources[si].doc;
        root_of[si].reserve(doc.entity_count());
        for (const scene::LocalId r : doc.roots()) {
            Root root;
            root.source = si;
            root.id = r;
            const std::vector<scene::LocalId> sub = doc.subtree(r);
            root.entities = static_cast<std::uint32_t>(sub.size());
            for (const scene::LocalId id : sub) root_of[si][id.value] = static_cast<std::uint32_t>(roots.size());
            double x = 0, z = 0;
            const RootPosition at = root_position(prefabs, *doc.find(r), earth, x, z);
            if (at == RootPosition::Unframed) { error = "scene " + sources[si].name + ": " + doc.find(r)->name + " has a WorldPosition and no source holds a WorldOrigin with an authored frame_ecef, whose level frame places it"; return false; }
            core::json::Value origin;
            if (std::any_of(sub.begin(), sub.end(), [&](scene::LocalId id) { return merged_component(prefabs, *doc.find(id), "WorldOrigin", origin); })) { root.placement = Placement::Origin; root.cell = kAlwaysLoaded; }
            else if (at == RootPosition::None) { root.placement = Placement::NoTransform; root.cell = kAlwaysLoaded; }
            else if (at == RootPosition::NotFinite) { root.placement = Placement::NotFinite; root.cell = kAlwaysLoaded; }
            else { root.x = x; root.z = z; }
            roots.push_back(root);
        }
    }

    // the grid: given, or the cells around every placed root and every terrain sample
    scene::WorldGrid grid;
    grid.cell = o.cell;
    grid.key = o.key;
    if (o.grid_set) {
        grid.origin_x = o.origin_x;
        grid.origin_z = o.origin_z;
        grid.count_x = o.count_x;
        grid.count_z = o.count_z;
    } else {
        constexpr double inf = std::numeric_limits<double>::infinity();
        double lo[2] = {inf, inf}, hi[2] = {-inf, -inf};
        const auto grow = [&](double x, double z) { lo[0] = std::min(lo[0], x); lo[1] = std::min(lo[1], z); hi[0] = std::max(hi[0], x); hi[1] = std::max(hi[1], z); };
        for (const Root& r : roots) if (r.placement == Placement::Position) grow(r.x, r.z);
        for (const Source& s : sources)
            if (s.terrain) {
                const double span = static_cast<double>(s.terrain->head.spacing) * static_cast<double>(s.terrain->head.samples - 1);
                grow(s.terrain->head.corner[0], s.terrain->head.corner[2]);
                // the far edge belongs to the cell below it: a tile's last sample is the next tile's first
                grow(std::nextafter(s.terrain->head.corner[0] + span, -inf), std::nextafter(s.terrain->head.corner[2] + span, -inf));
            }
        if (lo[0] > hi[0]) { lo[0] = lo[1] = 0; hi[0] = hi[1] = 0; }
        // the cell arithmetic of the index: a position on a border belongs to the cell above it on every path
        GridLookup at_zero = grid_lookup(scene::WorldGrid{});
        at_zero.cell = o.cell;
        at_zero.inv_cell = 1.0 / o.cell;
        grid.origin_x = static_cast<double>(at_zero.unbounded(lo[0], 0.0)) * o.cell;
        grid.origin_z = static_cast<double>(at_zero.unbounded(lo[1], 0.0)) * o.cell;
        const double nx = static_cast<double>(at_zero.unbounded(hi[0], grid.origin_x)) + 1, nz = static_cast<double>(at_zero.unbounded(hi[1], grid.origin_z)) + 1;
        if (!(nx <= scene::kMaxGridCount && nz <= scene::kMaxGridCount)) { error = "the content spans more than " + std::to_string(scene::kMaxGridCount) + " cells of " + std::to_string(o.cell) + " m on an axis"; return false; }
        grid.count_x = static_cast<std::uint32_t>(nx);
        grid.count_z = static_cast<std::uint32_t>(nz);
    }
    if (!grid.valid(error)) { error = "grid: " + error; return false; }
    out.grid = grid;
    const GridLookup lookup = grid_lookup(grid);
    const std::uint32_t cells = grid.count_x * grid.count_z;
    for (Root& r : roots) {
        if (r.placement != Placement::Position) continue;
        bool outlier = false;
        r.cell = owning_cell(lookup, r.x, r.z, outlier);
        if (outlier) r.placement = Placement::Outlier;
    }

    // references: one that would leave its unit pulls its target's root into the always-loaded set, and so does one from that set
    std::unordered_map<std::uint64_t, std::uint32_t> by_stable;
    for (std::uint32_t si = 0; si < sources.size(); ++si)
        for (const scene::LocalId id : sources[si].doc.all())
            if (const scene::Entity* e = sources[si].doc.find(id); e != nullptr && e->stable != 0) by_stable.emplace(e->stable, root_of[si][id.value]);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    std::vector<std::uint32_t> pinned;  // roots a singleton references: the world document holds the singletons
    struct MissingLocal { scene::LocalId id; std::string where; };
    std::unordered_map<std::uint32_t, std::vector<MissingLocal>> missing;
    const auto target_of = [&](std::uint32_t si, const std::string& text) {
        std::uint64_t stable = 0;
        if (scene::parse_stable_ref(text, stable)) { const auto it = by_stable.find(stable); return it != by_stable.end() ? it->second : kAlwaysLoaded; }
        const scene::LocalId l = scene::LocalId::parse(text);
        const auto it = root_of[si].find(l.value);
        return it != root_of[si].end() ? it->second : kAlwaysLoaded;
    };
    for (std::uint32_t si = 0; si < sources.size(); ++si) {
        const scene::Document& doc = sources[si].doc;
        for (const scene::LocalId id : doc.all()) {
            const scene::Entity* e = doc.find(id);
            const std::uint32_t from = root_of[si][id.value];
            const auto edge = [&](const std::string& what, const std::string& text) {
                const std::uint32_t to = target_of(si, text);
                if (to == kAlwaysLoaded) {
                    const std::string where = sources[si].name + ": " + e->name + " " + what + " references " + text;
                    const auto local = scene::LocalId::parse(text);
                    if (local.valid()) missing[from].push_back({local, where});
                    out.warnings.push_back(where + ", which no source holds");
                    return;
                }
                if (to != from) edges.emplace_back(from, to);
            };
            for (const auto& [type, value] : e->components) {
                const schema::Type* st = schema::find_type(type);
                if (st == nullptr) continue;
                std::vector<std::pair<std::string, std::string>> refs;
                detail::collect_refs(*st, value, "", refs);
                for (const auto& [field, text] : refs) edge(type + "." + field, text);
            }
            if (e->prefab)
                for (const scene::Override& ov : e->prefab->overrides) {
                    scene::Override copy = ov;
                    each_override_ref(copy, [&](core::json::Value& cell) { edge(ov.path, cell.as_string()); });
                }
        }
        for (const auto& [type, value] : doc.singletons()) {
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr) continue;
            std::vector<std::pair<std::string, std::string>> refs;
            detail::collect_refs(*st, value, "", refs);
            for (const auto& [field, text] : refs) if (const std::uint32_t to = target_of(si, text); to != kAlwaysLoaded) pinned.push_back(to);
        }
    }
    for (const std::uint32_t r : pinned) if (roots[r].cell != kAlwaysLoaded) { roots[r].cell = kAlwaysLoaded; roots[r].placement = Placement::Referenced; }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    const auto unit_of = [&](const Root& r) { return r.cell == kAlwaysLoaded ? kAlwaysLoaded : sources[r.source].layer * cells + r.cell; };
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& [a, b] : edges) {
            Root& to = roots[b];
            if (to.cell == kAlwaysLoaded || unit_of(roots[a]) == unit_of(to)) continue;
            to.cell = kAlwaysLoaded;
            to.placement = Placement::Referenced;
            changed = true;
        }
    }

    // the units and what each holds, in source and root order
    if (static_cast<std::uint64_t>(cells) * out.layers.size() > (std::uint64_t{1} << 24)) { error = "the grid's cells times its layers exceed 16777216 units"; return false; }
    const std::uint32_t units = cells * static_cast<std::uint32_t>(out.layers.size());
    std::vector<std::vector<std::uint32_t>> held(units);
    std::vector<std::uint32_t> always;
    for (std::uint32_t i = 0; i < roots.size(); ++i) {
        const Root& r = roots[i];
        const std::uint32_t u = unit_of(r);
        if (u == kAlwaysLoaded) always.push_back(i); else held[u].push_back(i);
        out.entities += r.entities;
        ++out.roots;
        if (r.placement == Placement::Outlier) { ++out.outliers; out.warnings.push_back(sources[r.source].name + ": " + sources[r.source].doc.find(r.id)->name + " lies outside the grid and goes to the nearest cell"); }
        if (r.placement == Placement::NotFinite) { ++out.unplaced; out.warnings.push_back(sources[r.source].name + ": " + sources[r.source].doc.find(r.id)->name + " has no finite position and goes to the always-loaded set"); }
        if (r.placement == Placement::Referenced) ++out.referenced;
    }
    out.always_loaded = always.size();
    const bool has_terrain = std::any_of(sources.begin(), sources.end(), [](const Source& s) { return s.terrain != nullptr; });
    // a cell with layer content or terrain needs its own chunk directory
    std::vector<std::uint8_t> base_needed(cells, has_terrain ? 1 : 0);
    for (std::uint32_t u = 0; u < units; ++u) if (!held[u].empty()) base_needed[u % cells] = 1;
    const auto key_of = [&](std::uint32_t c) { return grid.key_of(c % grid.count_x, c / grid.count_x); };
    const auto unit_name = [&](std::uint32_t u) { const std::uint32_t l = u / cells; return key_of(u % cells) + (l == 0 ? std::string() : "@" + out.layers[l]); };
    out.place_seconds = seconds_since(t);

    // terrain: every source on one sample lattice; the first source in order that covers a world sample gives it, the others must agree
    float spacing = 0;
    std::uint32_t samples = 0;
    std::vector<std::uint32_t> with_terrain;
    for (std::uint32_t si = 0; si < sources.size(); ++si) {
        Terrain* tr = sources[si].terrain.get();
        if (tr == nullptr) continue;
        if (with_terrain.empty()) {
            spacing = tr->head.spacing;
            const double steps = o.cell / static_cast<double>(spacing);
            const double whole = std::round(steps);
            if (!(std::fabs(steps - whole) < 1e-6 * whole && whole + 1 >= scene::kMinHeightSamples && whole + 1 <= scene::kMaxHeightSamples)) {
                error = "terrain of scene " + sources[si].name + ": a cell of " + std::to_string(o.cell) + " m is no whole number of its " + std::to_string(spacing) + " m spacing between 3 and 4096";
                return false;
            }
            samples = static_cast<std::uint32_t>(whole) + 1;
            if (static_cast<float>(grid.cell) / static_cast<float>(samples - 1) != spacing) { error = "terrain of scene " + sources[si].name + ": the tiles' spacing cell / (samples - 1) in f32 is not the source's " + std::to_string(spacing) + " m"; return false; }
        } else if (tr->head.spacing != spacing) {
            error = "terrain of scene " + sources[si].name + " has a spacing of " + std::to_string(tr->head.spacing) + " m, scene " + sources[with_terrain.front()].name + " " + std::to_string(spacing) + " m";
            return false;
        }
        for (int a = 0; a < 2; ++a) {
            const double corner = tr->head.corner[a * 2], origin = a == 0 ? grid.origin_x : grid.origin_z;
            const double k = std::round((corner - origin) / static_cast<double>(spacing));
            if (std::fabs(origin + k * static_cast<double>(spacing) - corner) > 1e-6 * std::max(1.0, std::fabs(corner))) {
                error = "terrain of scene " + sources[si].name + ": its corner is not on the grid's sample lattice of " + std::to_string(spacing) + " m";
                return false;
            }
            (a == 0 ? tr->kx : tr->kz) = static_cast<std::int64_t>(k);
        }
        with_terrain.push_back(si);
        {
            // samples outside the grid are dropped: said once per source
            const std::int64_t n = tr->head.samples, gx = static_cast<std::int64_t>(grid.count_x) * (samples - 1), gz = static_cast<std::int64_t>(grid.count_z) * (samples - 1);
            const std::int64_t ix = std::max<std::int64_t>(0, std::min(tr->kx + n, gx + 1) - std::max<std::int64_t>(tr->kx, 0)), iz = std::max<std::int64_t>(0, std::min(tr->kz + n, gz + 1) - std::max<std::int64_t>(tr->kz, 0));
            if (ix * iz < n * n) out.warnings.push_back("terrain of scene " + sources[si].name + ": " + std::to_string(n * n - ix * iz) + " samples lie outside the grid and are dropped");
        }
    }
    const bool paint = std::any_of(with_terrain.begin(), with_terrain.end(), [&](std::uint32_t si) { return !sources[si].terrain->paint.empty(); });
    std::uint32_t paint_layers = 0;
    for (const std::uint32_t si : with_terrain) for (const std::uint8_t v : sources[si].terrain->paint) paint_layers = std::max<std::uint32_t>(paint_layers, v + 1u);
    for (const std::uint32_t si : with_terrain)
        for (const std::uint16_t v : sources[si].terrain->blend) if ((v >> 8) != 0) paint_layers = std::max<std::uint32_t>(paint_layers, (v & 0xFFu) + 1u);
    if (paint) paint_layers = std::max<std::uint32_t>(paint_layers, 1);

    // write: the units on threads, each cutting its tile, then the world document
    t = platform::monotonic_ns();
    // written beside the world and swapped in once complete: a refused conversion leaves the old world as it was
    struct Staging { std::string dir; bool kept = false; ~Staging() { if (!kept) (void)platform::remove_directory(dir); } } staging{stage_dir};
    const std::string& stage = staging.dir;
    (void)platform::remove_directory(stage);
    if (!platform::create_directories(platform::join(stage, "chunks"))) { error = "cannot create " + stage; return false; }
    std::vector<std::uint32_t> jobs;
    for (std::uint32_t u = 0; u < units; ++u) if (!held[u].empty() || (u < cells && base_needed[u])) jobs.push_back(u);
    std::mutex lock;
    std::vector<std::string> failures;
    std::vector<float> lows(cells, INFINITY), highs(cells, -INFINITY);
    std::atomic<std::uint64_t> filled{0};
    std::atomic<std::uint32_t> tiles{0}, kept{0};
    std::vector<std::string> conflicts;
    // a reference leaving its document names the target's stable id, which must lie where a reference can name it
    const auto stable_text = [&](const std::string& scene_name, const scene::Entity& target) {
        if (target.stable < scene::kFirstStableRef) {
            const std::lock_guard<std::mutex> l(lock);
            failures.push_back("scene " + scene_name + ": " + target.name + " is referenced from another chunk and its stable id " + scene::stable_ref_text(target.stable) + " lies below 2^30, which a reference cannot name");
        }
        return core::json::Value(scene::stable_ref_text(target.stable));
    };
    // copies roots into `doc`: original local ids where free, references inside the document remapped, the rest by stable id
    const auto copy_roots = [&](scene::Document& doc, const std::vector<std::uint32_t>& list) {
        std::unordered_map<std::uint64_t, scene::LocalId> map;
        const auto mkey = [](std::uint32_t si, scene::LocalId id) { return (static_cast<std::uint64_t>(si) << 32) | id.value; };
        std::vector<std::pair<std::uint32_t, scene::LocalId>> made;
        for (const std::uint32_t ri : list) {
            const Root& r = roots[ri];
            const scene::Document& src = sources[r.source].doc;
            for (const scene::LocalId id : src.subtree(r.id)) {
                const scene::Entity* e = src.find(id);
                const scene::LocalId parent = id == r.id ? scene::LocalId{} : map.at(mkey(r.source, e->parent));
                scene::Entity& n = doc.create(e->name, parent, doc.find(id) == nullptr ? id : scene::LocalId{}, e->stable);
                map.emplace(mkey(r.source, id), n.id);
                made.emplace_back(r.source, id);
            }
        }
        const auto check_local = [&](std::uint32_t ri) {
            const auto& unresolved = std::as_const(missing);
            const auto it = unresolved.find(ri);
            if (it == unresolved.end()) return;
            for (const auto& ref : it->second) {
                if (!doc.find(ref.id)) continue;
                const std::lock_guard<std::mutex> guard(lock);
                failures.push_back(ref.where + ", a missing local id taken by another entity in this unit");
            }
        };
        if (!missing.empty()) {
            for (const auto ri : list) check_local(ri);
        }
        for (const auto& [si, id] : made) {
            const scene::Document& src = sources[si].doc;
            const scene::Entity* e = src.find(id);
            scene::Entity* n = doc.find(map.at(mkey(si, id)));
            const auto remap = [&](core::json::Value& cell) {
                const scene::LocalId l = scene::LocalId::parse(cell.as_string());
                if (!l.valid()) return;
                if (const auto it = map.find(mkey(si, l)); it != map.end()) cell = core::json::Value(it->second.str());
                else if (const scene::Entity* target = src.find(l)) cell = stable_text(sources[si].name, *target);
            };
            for (const auto& [type, value] : e->components) {
                core::json::Value v = value;
                if (const schema::Type* st = schema::find_type(type)) each_ref(*st, v, remap);
                n->components.emplace(type, std::move(v));
            }
            if (e->prefab) {
                n->prefab = std::make_unique<scene::PrefabInstance>(*e->prefab);
                for (scene::Override& ov : n->prefab->overrides) each_override_ref(ov, remap);
            }
        }
    };
    // a cell's tile from the sources: heights, paint and holes; true when a source tile matched it exactly (its head kept)
    const auto cut_tile = [&](std::uint32_t c, const std::string& dir) {
        const std::uint32_t cx = c % grid.count_x, cz = c / grid.count_x, m = samples, q = samples - 1;
        const std::int64_t x0 = static_cast<std::int64_t>(cx) * q, z0 = static_cast<std::int64_t>(cz) * q;
        std::vector<float> heights(static_cast<std::size_t>(m) * m, 0.0f);
        std::vector<std::uint32_t> from(heights.size(), kAlwaysLoaded);
        std::vector<std::uint8_t> pnt(static_cast<std::size_t>(q) * q, 0), cut(static_cast<std::size_t>(q) * q, 0), quad_set(pnt.size(), 0);
        std::vector<std::uint32_t> quad_from(pnt.size(), 0);
        std::vector<std::uint16_t> blend(pnt.size(), 0);
        std::uint64_t conflict = 0;
        std::string conflict_with;
        scene::HeightsHead head;
        bool exact = false;
        for (const std::uint32_t si : with_terrain) {
            const Terrain& tr = *sources[si].terrain;
            const std::int64_t n = tr.head.samples;
            const std::int64_t xa = std::max(x0, tr.kx), xb = std::min(x0 + m - 1, tr.kx + n - 1);
            const std::int64_t za = std::max(z0, tr.kz), zb = std::min(z0 + m - 1, tr.kz + n - 1);
            if (xa > xb || za > zb) continue;
            if (tr.kx == x0 && tr.kz == z0 && n == m) { exact = true; head = tr.head; }
            for (std::int64_t wz = za; wz <= zb; ++wz)
                for (std::int64_t wx = xa; wx <= xb; ++wx) {
                    const std::size_t d = static_cast<std::size_t>((wz - z0) * m + (wx - x0));
                    const float h = static_cast<float>(tr.head.corner[1] + static_cast<double>(tr.heights[static_cast<std::size_t>((wz - tr.kz) * n + (wx - tr.kx))]));
                    if (from[d] == kAlwaysLoaded) { heights[d] = h; from[d] = si; }
                    else if (std::memcmp(&heights[d], &h, sizeof h) != 0) { if (conflict++ == 0) conflict_with = sources[from[d]].name + " and " + sources[si].name; }
                }
            for (std::int64_t wz = za; wz < zb; ++wz)
                for (std::int64_t wx = xa; wx < xb; ++wx) {
                    const std::size_t d = static_cast<std::size_t>((wz - z0) * q + (wx - x0));
                    const std::size_t s = static_cast<std::size_t>((wz - tr.kz) * (n - 1) + (wx - tr.kx));
                    const std::uint8_t pv = tr.paint.empty() ? 0 : tr.paint[s], cv = tr.cut.empty() ? 0 : tr.cut[s];
                    const std::uint16_t bv = tr.blend.empty() ? std::uint16_t{0} : tr.blend[s];
                    if (quad_set[d] == 0) { pnt[d] = pv; cut[d] = cv; blend[d] = bv; quad_set[d] = 1; quad_from[d] = si; }
                    else if (pnt[d] != pv || cut[d] != cv || blend[d] != bv) { if (conflict++ == 0) conflict_with = sources[quad_from[d]].name + " and " + sources[si].name + " (paint or holes)"; }
                }
        }
        std::uint64_t fills = 0;
        for (std::size_t d = 0; d < heights.size(); ++d) if (from[d] == kAlwaysLoaded) { heights[d] = static_cast<float>(o.fill); ++fills; }
        const std::string key = key_of(c);
        if (conflict != 0) { const std::lock_guard<std::mutex> l(lock); conflicts.push_back("tile " + key + ": " + std::to_string(conflict) + " samples or quads differ between scenes " + conflict_with); }
        if (fills != 0 && !o.fill_set) { const std::lock_guard<std::mutex> l(lock); failures.push_back("tile " + key + ": " + std::to_string(fills) + " samples no source terrain covers; --terrain-fill gives them a height"); return; }
        filled += fills;
        if (exact && fills == 0) ++kept;
        else {
            const std::uint32_t si = from[0] != kAlwaysLoaded ? from[0] : (with_terrain.empty() ? 0 : with_terrain.front());
            if (!with_terrain.empty()) head = sources[si].terrain->head;
            head.stable = terrain_stable(o.world, key);
        }
        head.samples = m;
        head.spacing = static_cast<float>(grid.cell) / static_cast<float>(q);
        head.corner[0] = grid.origin_x + static_cast<double>(cx) * grid.cell;
        head.corner[1] = 0;
        head.corner[2] = grid.origin_z + static_cast<double>(cz) * grid.cell;
        float lo = INFINITY, hi = -INFINITY;
        for (const float h : heights) { lo = std::min(lo, h); hi = std::max(hi, h); }
        lows[c] = lo;
        highs[c] = hi;
        bool ok = platform::write_file(platform::join(dir, std::string(scene::kTerrainFile)), scene::heights_bytes(head, heights));
        if (ok && paint) ok = platform::write_file(platform::join(dir, std::string(scene::kPaintFile)), scene::paint_bytes(q, pnt));
        if (ok && std::any_of(cut.begin(), cut.end(), [](std::uint8_t v) { return v != 0; })) ok = platform::write_file(platform::join(dir, std::string(scene::kHolesFile)), scene::holes_bytes(q, cut));
        if (ok && std::any_of(blend.begin(), blend.end(), [](std::uint16_t v) { return v != 0; })) ok = platform::write_file(platform::join(dir, std::string(scene::kBlendFile)), scene::blend_bytes(q, blend));
        if (!ok) { const std::lock_guard<std::mutex> l(lock); failures.push_back("cannot write the terrain of " + key); return; }
        ++tiles;
    };
    run_parallel(jobs.size(), o.workers, [&](std::size_t j) {
        const std::uint32_t u = jobs[j];
        const std::uint32_t layer = u / cells;
        const std::string name = unit_name(u);
        const std::string dir = platform::join(platform::join(stage, "chunks"), name);
        scene::Document doc;
        doc.set_kind(scene::DocumentKind::Chunk);
        doc.set_name(o.world + "/" + name);
        if (layer != 0) doc.set_layer(out.layers[layer]);
        copy_roots(doc, held[u]);
        std::vector<scene::Issue> issues;
        if (!doc.save(dir, issues, false)) { const std::lock_guard<std::mutex> l(lock); failures.push_back("cannot write " + dir + (issues.empty() ? std::string() : ": " + issues.front().text())); return; }
        if (layer == 0 && !with_terrain.empty()) cut_tile(u, dir);
    });
    if (!conflicts.empty()) { std::sort(conflicts.begin(), conflicts.end()); error = conflicts.front() + (conflicts.size() > 1 ? " (and " + std::to_string(conflicts.size() - 1) + " more tiles)" : ""); return false; }
    if (!failures.empty()) { std::sort(failures.begin(), failures.end()); error = failures.front() + (failures.size() > 1 ? " (and " + std::to_string(failures.size() - 1) + " more)" : ""); return false; }
    out.units = static_cast<std::uint32_t>(jobs.size());
    out.tiles = tiles;
    out.tiles_kept = kept;
    out.filled = filled;

    scene::Document world;
    world.set_kind(scene::DocumentKind::World);
    world.set_name(o.world);
    world.set_grid(grid);
    world.set_layers(out.layers);
    // the scene that places the roots on the Earth, else the first that names a space; one that says nothing fits into any
    const auto says = [](const Source& s) { return s.doc.names_space() || s.doc.space() != scene::WorldSpace::Local; };
    const Source* spaced = framed != nullptr && says(*framed) ? framed : nullptr;
    for (const Source& s : sources) if (spaced == nullptr && says(s)) spaced = &s;
    if (spaced != nullptr && spaced->doc.names_space()) world.set_space(spaced->doc.space());
    for (const Source& s : sources)
        if (says(s) && s.doc.space() != spaced->doc.space())
            out.warnings.push_back(s.name + ": its space " + std::string(scene::world_space_name(s.doc.space())) + " differs from the space " +
                                   std::string(scene::world_space_name(spaced->doc.space())) + " of " + spaced->name + ", which the world keeps");
    if (!with_terrain.empty()) {
        scene::WorldTerrain tb;
        tb.set = true;
        tb.samples = samples;
        float lo = INFINITY, hi = -INFINITY;
        for (std::uint32_t c = 0; c < cells; ++c) { lo = std::min(lo, lows[c]); hi = std::max(hi, highs[c]); }
        if (o.grid_heights_set) { tb.base = o.base; tb.quantum = o.quantum; }
        else {
            tb.base = std::floor(static_cast<double>(lo));
            const double range = static_cast<double>(hi) - tb.base;
            tb.quantum = range <= 63.0 ? 1.0 / 1024.0 : range / 65535.0;
        }
        for (std::uint32_t i = 0; i < paint_layers; ++i) { char n[16]; std::snprintf(n, sizeof n, "layer-%03u", i); tb.layers.emplace_back(n); }
        if (!tb.valid(error)) { error = "terrain block: " + error; return false; }
        world.set_terrain(std::move(tb));
    }
    copy_roots(world, always);
    for (const Source& s : sources)
        for (const auto& [type, original] : s.doc.singletons()) {
            core::json::Value value = original;
            // the world document holds the targets' roots now, by stable id
            if (const schema::Type* st = schema::find_type(type))
                each_ref(*st, value, [&](core::json::Value& cell) { if (const scene::Entity* target = s.doc.find(scene::LocalId::parse(cell.as_string()))) cell = stable_text(s.name, *target); });
            const auto it = world.singletons().find(type);
            if (it == world.singletons().end()) {
                if (const auto* st = schema::find_type(type)) {
                    std::vector<std::pair<std::string, std::string>> refs;
                    detail::collect_refs(*st, value, "", refs);
                    for (const auto& [field, text] : refs)
                        if (const auto local = scene::LocalId::parse(text); local.valid() && world.find(local))
                            failures.push_back(s.name + ": singleton " + type + "." + field + " references missing local id " + text + " taken by another entity");
                }
                world.singletons().emplace(type, value);
            }
            else if (core::json::write(it->second) != core::json::write(value)) out.warnings.push_back(s.name + ": singleton " + type + " differs from an earlier scene's; the earlier one is kept");
        }
    if (!failures.empty()) { std::sort(failures.begin(), failures.end()); error = failures.front() + (failures.size() > 1 ? " (and " + std::to_string(failures.size() - 1) + " more)" : ""); return false; }
    {
        std::vector<scene::Issue> issues;
        if (!world.save(stage, issues, false)) { error = "cannot write " + stage + (issues.empty() ? std::string() : ": " + issues.front().text()); return false; }
    }

    out.write_seconds = seconds_since(t);
    const auto fault = [&](ConvertStep step) { return o.fault ? o.fault(step) : ConvertFault::None; };
    const auto crash = [&] { staging.kept = true; error = "a crash was injected"; return false; };
    if (fault(ConvertStep::Written) == ConvertFault::Crash) return crash();

    // the round trip: the sources and the staged world, each merged into one document and instantiated, hash alike
    const auto verify = [&]() -> bool {
        JAGE_PROFILE_ZONE("streaming.convert-verify", "streaming");
        const std::int64_t tv = platform::monotonic_ns();
        std::vector<scene::Issue> ignored;
        scene::Document from_sources, from_world;
        std::map<std::string, std::string> singletons_a, singletons_b;
        for (const Source& s : sources) {
            scene::Document expanded;
            if (!expand(prefabs, s.doc, expanded, ignored)) { error = "verify: scene " + s.name + " does not expand"; return false; }
            merge_into(expanded, from_sources);
            for (const auto& [type, original] : s.doc.singletons()) {
                if (singletons_a.contains(type)) continue;
                core::json::Value value = original;
                if (const schema::Type* st = schema::find_type(type))
                    each_ref(*st, value, [&](core::json::Value& cell) { if (const scene::Entity* target = s.doc.find(scene::LocalId::parse(cell.as_string()))) cell = core::json::Value(scene::stable_ref_text(target->stable)); });
                singletons_a.emplace(type, core::json::write(value));
            }
        }
        const auto load_into = [&](const std::string& dir, bool is_world) {
            scene::Document doc, expanded;
            std::string load_error;
            if (!project.load_folder(dir, doc, ignored, load_error) || !expand(prefabs, doc, expanded, ignored)) return false;
            merge_into(expanded, from_world);
            if (is_world) for (const auto& [type, value] : doc.singletons()) singletons_b.emplace(type, core::json::write(value));
            return true;
        };
        if (!load_into(stage, true)) { error = "verify: the converted world does not load"; return false; }
        for (const std::string& d : out.index.unit_dirs)
            if (!d.empty() && !load_into(platform::join(platform::join(stage, "chunks"), d), false)) { error = "verify: chunk " + d + " does not load"; return false; }
        ecs::World a, b;
        const scene::Instantiated ia = scene::instantiate(from_sources, a);
        const scene::Instantiated ib = scene::instantiate(from_world, b);
        out.source_entities = ia.order.size();
        out.world_entities = ib.order.size();
        scene::TransformSystem ta, tb;
        (void)ta.update(a);
        (void)tb.update(b);
        const auto combined = [](ecs::World& w, const std::string& text) {
            core::Sha256Stream h;
            const core::Sha256 ecs_part = stable_content_hash(w);
            h.update(std::span<const std::uint8_t>(ecs_part.bytes.data(), ecs_part.bytes.size()));
            h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
            return h.finish();
        };
        out.source_hash = combined(a, document_text(from_sources, ia.issues, singletons_a));
        out.world_hash = combined(b, document_text(from_world, ib.issues, singletons_b));
        // the tiles on disk hold every source sample and quad, and the fill where no source reaches
        std::atomic<std::uint64_t> checked{0}, wrong{0};
        if (!with_terrain.empty())
            run_parallel(cells, o.workers, [&](std::size_t ci) {
                const auto c = static_cast<std::uint32_t>(ci);
                const std::string chunk = "chunks/" + key_of(c) + "/";
                std::string heights_path, paint_path, holes_path, blend_path, refused;
                if (!project.below(stage, chunk + std::string(scene::kTerrainFile), heights_path, refused) || !project.below(stage, chunk + std::string(scene::kPaintFile), paint_path, refused) || !project.below(stage, chunk + std::string(scene::kHolesFile), holes_path, refused) || !project.below(stage, chunk + std::string(scene::kBlendFile), blend_path, refused)) { ++wrong; return; }
                const std::uint32_t cx = c % grid.count_x, cz = c / grid.count_x, m = samples, q = samples - 1;
                const std::int64_t x0 = static_cast<std::int64_t>(cx) * q, z0 = static_cast<std::int64_t>(cz) * q;
                std::vector<std::uint8_t> bytes, pfile, hfile, bfile;
                std::vector<std::uint16_t> second;
                scene::HeightsHead head;
                std::string e;
                if (!platform::read_file(heights_path, bytes) || !scene::check_heights(bytes, head, e) || head.samples != m) { ++wrong; return; }
                const auto* h = reinterpret_cast<const float*>(bytes.data() + sizeof(scene::HeightsHead));
                std::span<const std::uint8_t> pnt;
                std::vector<std::uint8_t> cut(static_cast<std::size_t>(q) * q, 0);
                std::uint32_t holes = 0;
                const bool has_paint = platform::read_file(paint_path, pfile) && scene::check_paint(pfile, q, 0, pnt, e);
                if (platform::read_file(holes_path, hfile) && !scene::check_holes(hfile, q, cut, holes, e)) { ++wrong; return; }
                if (platform::read_file(blend_path, bfile) && !scene::check_blend(bfile, q, paint_layers, second, e)) { ++wrong; return; }
                std::vector<std::uint8_t> covered(static_cast<std::size_t>(m) * m, 0);
                std::uint64_t n_checked = 0, n_wrong = 0;
                for (const std::uint32_t si : with_terrain) {
                    const Terrain& tr = *sources[si].terrain;
                    const std::int64_t n = tr.head.samples;
                    const std::int64_t xa = std::max(x0, tr.kx), xb = std::min(x0 + m - 1, tr.kx + n - 1);
                    const std::int64_t za = std::max(z0, tr.kz), zb = std::min(z0 + m - 1, tr.kz + n - 1);
                    for (std::int64_t wz = za; wz <= zb; ++wz)
                        for (std::int64_t wx = xa; wx <= xb; ++wx) {
                            const std::size_t d = static_cast<std::size_t>((wz - z0) * m + (wx - x0));
                            const float want = static_cast<float>(tr.head.corner[1] + static_cast<double>(tr.heights[static_cast<std::size_t>((wz - tr.kz) * n + (wx - tr.kx))]));
                            covered[d] = 1;
                            ++n_checked;
                            if (std::memcmp(&h[d], &want, sizeof want) != 0) ++n_wrong;
                        }
                    for (std::int64_t wz = za; wz < zb; ++wz)
                        for (std::int64_t wx = xa; wx < xb; ++wx) {
                            const std::size_t d = static_cast<std::size_t>((wz - z0) * q + (wx - x0));
                            const std::size_t sq = static_cast<std::size_t>((wz - tr.kz) * (n - 1) + (wx - tr.kx));
                            const std::uint8_t pv = tr.paint.empty() ? 0 : tr.paint[sq], cv = tr.cut.empty() ? 0 : tr.cut[sq];
                            const std::uint16_t bv = tr.blend.empty() ? std::uint16_t{0} : tr.blend[sq];
                            ++n_checked;
                            if ((has_paint ? pnt[d] : 0) != pv || cut[d] != cv || (second.empty() ? std::uint16_t{0} : second[d]) != bv) ++n_wrong;
                        }
                }
                const float fill = static_cast<float>(o.fill);
                for (std::size_t d = 0; d < covered.size(); ++d)
                    if (covered[d] == 0) { ++n_checked; if (std::memcmp(&h[d], &fill, sizeof fill) != 0) ++n_wrong; }
                checked += n_checked;
                wrong += n_wrong;
            });
        out.terrain_checked = checked;
        out.terrain_wrong = wrong;
        out.verified = true;
        out.verify_seconds = seconds_since(tv);
        if (!(out.source_hash == out.world_hash)) { error = "verify: the converted world's content hash " + out.world_hash.hex() + " is not its sources' " + out.source_hash.hex() + "; the old world stays"; return false; }
        if (out.terrain_wrong != 0) { error = "verify: " + std::to_string(out.terrain_wrong) + " terrain samples or quads of the tiles differ from their sources; the old world stays"; return false; }
        return true;
    };

    // the index and the round trip run on the staged world: one that fails them never replaces the old
    BuildOptions bo;
    bo.workers = o.workers;
    bo.directory = stage;
    std::string index_path;
    if (!default_index_path(project, o.world, index_path, error)) return false;
    // the staged world's state replaces the old world's only at the swap
    bo.state = index_path + ".state.staged";
    (void)platform::remove_file(bo.state);
    if (!build_world_index(project, o.world, bo, out.index, error)) return false;
    for (BuildIssue& i : out.index.issues)
        if (i.issue.file.starts_with(stage)) i.issue.file = world_dir + i.issue.file.substr(stage.size());
    if (const std::size_t errors = out.index.errors(); errors != 0) {
        error = "the converted world has " + std::to_string(errors) + " validation errors, the first: " + first_error(out.index) + "; the old world stays";
        (void)platform::remove_file(bo.state);
        return false;
    }
    if (o.verify && !verify()) { (void)platform::remove_file(bo.state); return false; }

    // the swap: `<world>` is the truth whenever it exists, `<world>.replaced` while it does not (recover_locked)

    if (fault(ConvertStep::Staged) == ConvertFault::Crash) return crash();
    const bool had_old = platform::exists(world_dir);
    if (had_old) {
        const ConvertFault f = fault(ConvertStep::OldMoved);
        if (f == ConvertFault::Fail || !platform::rename(world_dir, old_dir)) { error = "cannot move " + world_dir + " aside; the old world stays"; return false; }
        if (f == ConvertFault::Crash) return crash();
    }
    std::vector<std::uint8_t> old_index;
    const bool had_index = platform::read_file(index_path, old_index);
    (void)platform::remove_file(index_path);
    {
        const ConvertFault f = fault(ConvertStep::NewMoved);
        if (f == ConvertFault::Fail || !platform::rename(stage, world_dir)) {
            error = "cannot move " + stage + " to " + world_dir;
            if (had_old && !platform::rename(old_dir, world_dir)) error += "; the old world waits in " + old_dir + ", which the next conversion or world.open moves back";
            else if (had_old) error += "; the old world stays";
            if (had_index && !platform::exists(old_dir)) (void)platform::write_file(index_path, old_index);
            (void)platform::remove_file(bo.state);
            return false;
        }
        (void)platform::replace_file(bo.state, index_path + ".state");
        staging.kept = true;
        if (f == ConvertFault::Crash) return crash();
        (void)platform::sync_directory(platform::parent_path(world_dir));
    }
    {
        const ConvertFault f = fault(ConvertStep::Registered);
        if (project.document(o.world) == nullptr && !project.add_document(o.world, "world", false, false, &error)) return false;
        if (f == ConvertFault::Fail || !project.save(error)) {
            error = "the world is in place and project.json was not written (" + (error.empty() ? std::string("injected") : error) + "); the next conversion or world.open registers it";
            return false;
        }
        if (f == ConvertFault::Crash) return crash();
    }
    if (had_old) {
        const ConvertFault f = fault(ConvertStep::OldRemoved);
        if (f == ConvertFault::Fail || !platform::remove_directory(old_dir)) out.warnings.push_back("cannot remove " + old_dir + "; the next conversion or world.open removes it");
        if (f == ConvertFault::Crash) return crash();
    }
    if (!platform::create_directories(std::string(platform::parent_path(index_path))) || !platform::write_file(index_path, out.index.bytes)) { error = "the world is in place; cannot write its index " + index_path; return false; }
    directory_size(world_dir, out.bytes, out.files);
    for (const std::uint32_t ri : always) {
        const Root& r = roots[ri];
        out.moves.push_back(ConvertMove{sources[r.source].doc.find(r.id)->stable, sources[r.source].doc.find(r.id)->name, sources[r.source].name, {}, r.placement, r.x, r.z, r.entities});
    }
    for (std::uint32_t u = 0; u < units; ++u)
        for (const std::uint32_t ri : held[u]) {
            const Root& r = roots[ri];
            out.moves.push_back(ConvertMove{sources[r.source].doc.find(r.id)->stable, sources[r.source].doc.find(r.id)->name, sources[r.source].name, unit_name(u), r.placement, r.x, r.z, r.entities});
        }
    out.seconds = seconds_since(t0);
    return true;
}

}  // namespace jage::streaming
