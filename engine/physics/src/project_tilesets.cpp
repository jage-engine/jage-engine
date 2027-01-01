// Project tilesets (*.tileset.json) from assets.manifest.json, mirroring project_materials.cpp.
#include "jage/physics/project_tilesets.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"

namespace jage::physics {
namespace {

constexpr std::string_view kEnding = ".tileset.json";
std::atomic<std::uint64_t> g_file_reads{0};

struct Stamp {
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    bool valid = false;
    bool operator==(const Stamp& o) const noexcept { return valid && o.valid && size == o.size && modified_ns == o.modified_ns; }
};

Stamp stat_file(const std::string& path) {
    platform::FileInfo info;
    if (!platform::stat(path, info)) return {};
    return Stamp{info.size, info.modified_ns, true};
}

struct CachedDoc {
    ProjectTileSet ts;
    Stamp stamp;
};

struct Cache {
    std::mutex mutex;
    std::string manifest_file;
    Stamp manifest_stamp;
    std::vector<assets::ManifestEntry> entries;
    std::unordered_set<std::uint64_t> missing_ids;
    std::map<std::string, CachedDoc> docs;
};
Cache& cache() { static auto* c = new Cache(); return *c; }

std::uint64_t parse_hex16(std::string_view text) noexcept {
    if (text.size() != 16) return 0;
    std::uint64_t v = 0;
    for (const char c : text) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | static_cast<std::uint64_t>(d);
    }
    return v;
}

std::uint64_t hash_document(const scene::Document& doc) {
    std::uint64_t h = 14695981039346656037ull;
    const auto mix_u = [&](std::uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        mix_u(id.value);
        mix_u(e->parent.value);
        mix_u(e->stable);
        mix_u(core::fnv1a64(e->name));
        for (const auto& [type, val] : e->components) {
            mix_u(core::fnv1a64(type));
            mix_u(core::fnv1a64(core::json::write_line(val)));
        }
    }
    return h != 0 ? h : 1;
}

std::uint64_t first_sprite_of(const scene::Document& doc) {
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        const auto it = e->components.find("SpriteRenderer");
        if (it == e->components.end()) continue;
        const core::json::Value* sv = it->second.find("sprite");
        if (sv == nullptr || sv->type() != core::json::Type::String) continue;
        if (const std::uint64_t sid = parse_hex16(sv->as_string()); sid != 0) return sid;
    }
    return 0;
}

std::string resolve_prefab_path(const scene::Project& project, const TileDef& td, const assets::Manifest* manifest) {
    if (!td.prefab_path.empty()) {
        for (const scene::DocumentEntry& d : project.documents()) {
            if (d.kind == "prefab" && (d.name == td.prefab_path || d.path == td.prefab_path)) return d.path;
        }
        return td.prefab_path;
    }
    if (td.prefab != 0) {
        if (manifest != nullptr) {
            if (const assets::ManifestEntry* e = manifest->find(assets::AssetId{td.prefab}); e != nullptr) {
                if (e->path.starts_with("prefabs/")) return e->path;
                return "assets/" + e->path;
            }
        }
        for (const scene::DocumentEntry& d : project.documents()) {
            if (d.kind != "prefab") continue;
            if (core::fnv1a64(d.path) == td.prefab || core::fnv1a64(d.name) == td.prefab) return d.path;
        }
    }
    return {};
}

bool paths(const scene::Project& project, std::string& manifest, std::string& assets_dir) {
    std::string error;
    return project.below(project.folder(), "assets.manifest.json", manifest, error) &&
           project.below(project.folder(), "assets", assets_dir, error);
}

std::vector<assets::ManifestEntry> tileset_entries(const std::string& manifest_path) {
    const Stamp st = stat_file(manifest_path);
    {
        Cache& c = cache();
        const std::lock_guard lock(c.mutex);
        if (c.manifest_file == manifest_path && c.manifest_stamp == st) return c.entries;
    }
    assets::Manifest manifest;
    if (!manifest.load(manifest_path)) return {};
    g_file_reads.fetch_add(1, std::memory_order_relaxed);
    std::vector<assets::ManifestEntry> out;
    for (const assets::ManifestEntry& e : manifest.entries()) if (e.path.ends_with(kEnding)) out.push_back(e);
    Cache& c = cache();
    const std::lock_guard lock(c.mutex);
    c.manifest_file = manifest_path;
    c.manifest_stamp = st;
    c.entries = out;
    c.missing_ids.clear();
    return out;
}

bool read_tileset_file(const scene::Project& project, const std::string& manifest_path, const std::string& assets_dir,
                       const assets::ManifestEntry& e, ProjectTileSet& out) {
    JAGE_PROFILE_ZONE("read-tileset", "physics");
    const std::string full = assets_dir + "/" + e.path;
    const Stamp st = stat_file(full);
    {
        Cache& c = cache();
        const std::lock_guard lock(c.mutex);
        if (const auto it = c.docs.find(full); it != c.docs.end() && it->second.stamp == st && it->second.ts.id == e.id.value) {
            out = it->second.ts;
            return out.error.empty() && out.data != nullptr;
        }
    }
    out = ProjectTileSet{};
    out.id = e.id.value;
    out.path = e.path;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(full, bytes)) { out.error = "cannot read assets/" + e.path; return false; }
    g_file_reads.fetch_add(1, std::memory_order_relaxed);
    auto parsed = std::make_shared<TileSetData>();
    std::string error;
    if (!parse_tileset(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), *parsed, error)) {
        out.error = "assets/" + e.path + ": " + error;
        return false;
    }
    resolve_tileset_prefabs(project, *parsed, manifest_path);
    out.data = std::move(parsed);
    {
        Cache& c = cache();
        const std::lock_guard lock(c.mutex);
        c.docs[full] = CachedDoc{out, st};
    }
    return true;
}

}  // namespace

void resolve_tileset_prefabs(const scene::Project& project, TileSetData& data, std::string_view manifest_path) {
    bool needs_prefab = false;
    for (const TileDef& td : data.tiles) if (td.prefab != 0 || !td.prefab_path.empty()) { needs_prefab = true; break; }
    if (!needs_prefab) return;
    assets::Manifest manifest;
    const assets::Manifest* man_ptr = nullptr;
    if (!manifest_path.empty() && manifest.load(std::string(manifest_path))) man_ptr = &manifest;
    else {
        std::string mp, ad;
        if (paths(project, mp, ad) && manifest.load(mp)) man_ptr = &manifest;
    }
    scene::PrefabCache pcache;
    for (TileDef& td : data.tiles) {
        td.prefab_doc.reset();
        td.prefab_preview_sprite = 0;
        td.prefab_hash = 0;
        td.prefab_error.clear();
        if (td.prefab == 0 && td.prefab_path.empty()) continue;
        const std::string resolved = resolve_prefab_path(project, td, man_ptr);
        const std::string label = !td.prefab_path.empty() ? td.prefab_path : assets::AssetId{td.prefab}.str();
        if (resolved.empty()) {
            td.prefab_error = "missing prefab " + label + " on tile " + std::to_string(td.id);
            continue;
        }
        const scene::Document* raw = pcache.get(project, resolved);
        if (raw == nullptr) {
            const std::string why = pcache.issue(resolved);
            td.prefab_error = "missing prefab " + label + " on tile " + std::to_string(td.id) + (why.empty() ? "" : ": " + why);
            continue;
        }
        scene::Document expanded;
        std::vector<scene::Issue> issues;
        (void)scene::expand_prefabs(*raw, scene::project_prefab_loader(project, pcache), expanded, issues, pcache);
        expanded.singletons().clear();
        if (expanded.all().empty()) {
            td.prefab_error = "prefab " + label + " on tile " + std::to_string(td.id) + " has no entities";
            continue;
        }
        td.prefab_preview_sprite = first_sprite_of(expanded);
        td.prefab_hash = hash_document(expanded);
        td.prefab_doc = std::make_shared<const scene::Document>(std::move(expanded));
    }
}

std::uint64_t tileset_file_reads() noexcept {
    return g_file_reads.load(std::memory_order_relaxed);
}

std::vector<ProjectTileSet> project_tilesets(const scene::Project& project) {
    std::vector<ProjectTileSet> out;
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return out;
    for (const assets::ManifestEntry& e : tileset_entries(manifest_path)) {
        ProjectTileSet ts;
        (void)read_tileset_file(project, manifest_path, assets_dir, e, ts);
        out.push_back(std::move(ts));
    }
    std::sort(out.begin(), out.end(), [](const ProjectTileSet& a, const ProjectTileSet& b) { return a.path < b.path; });
    return out;
}

std::size_t bind_project_tilesets(const scene::Project& project, std::vector<std::string>& problems) {
    std::size_t bound = 0;
    for (const ProjectTileSet& ts : project_tilesets(project)) {
        if (!ts.error.empty() || !ts.data) { problems.push_back(ts.error); continue; }
        bind_tileset(ts.id, ts.data);
        ++bound;
    }
    return bound;
}

std::function<bool(std::uint64_t)> project_tileset_binder(const scene::Project& project) {
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return {};
    const std::string folder(project.folder());
    return [folder, manifest_path, assets_dir](std::uint64_t id) {
        const Stamp st = stat_file(manifest_path);
        {
            Cache& c = cache();
            const std::lock_guard lock(c.mutex);
            if (c.manifest_file == manifest_path && c.manifest_stamp == st && c.missing_ids.contains(id)) return false;
        }
        const std::vector<assets::ManifestEntry> entries = tileset_entries(manifest_path);
        const auto e = std::find_if(entries.begin(), entries.end(), [id](const assets::ManifestEntry& entry) { return entry.id.value == id; });
        if (e == entries.end()) {
            Cache& c = cache();
            const std::lock_guard lock(c.mutex);
            if (c.manifest_file == manifest_path) c.missing_ids.insert(id);
            return false;
        }
        scene::Project proj;
        std::string perr;
        if (!proj.open(folder, perr)) return false;
        ProjectTileSet ts;
        if (!read_tileset_file(proj, manifest_path, assets_dir, *e, ts) || !ts.data) {
            Cache& c = cache();
            const std::lock_guard lock(c.mutex);
            if (c.manifest_file == manifest_path) c.missing_ids.insert(id);
            return false;
        }
        bind_tileset(ts.id, ts.data);
        return true;
    };
}

void use_project_tilesets(const scene::Project& project) {
    clear_bound_tilesets();
    std::vector<std::string> problems;
    (void)bind_project_tilesets(project, problems);
    for (const std::string& problem : problems) core::emit(core::Severity::Error, "physics", problem);
    set_tileset_binder(project_tileset_binder(project));
}

namespace {
void load_tilesets(const scene::ProjectLoad& p, std::vector<std::string>&) {
    if (p.project != nullptr) {
        use_project_tilesets(*p.project);
    } else {
        clear_bound_tilesets();
        set_tileset_binder({});
    }
}
JAGE_PROJECT_LOADER("physics.tilesets", std::span<const std::string_view>{}, scene::kAllHosts, "", &load_tilesets, nullptr);
}  // namespace

}  // namespace jage::physics
