// Physics materials from a project's manifest (manual 35, "Physics materials").
#include "jage/physics/project_materials.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"

namespace jage::physics {
namespace {

constexpr std::string_view kEnding = ".physicsmaterial.json";
constexpr std::int64_t kSettledNs = 2'000'000'000;  // equal stamps prove nothing within two seconds of a write (manual 10, "Settled stamps")

bool read_material(const std::string& assets_dir, const assets::ManifestEntry& e, ProjectMaterial& out) {
    JAGE_PROFILE_ZONE("read-material", "physics");
    out.id = e.id.value;
    out.path = e.path;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(assets_dir + "/" + e.path, bytes)) { out.error = "cannot read assets/" + e.path; return false; }
    std::string error;
    if (!parse_physics_material(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out.values, out.surface, error)) { out.error = "assets/" + e.path + ": " + error; return false; }
    return true;
}

bool paths(const scene::Project& project, std::string& manifest, std::string& assets_dir) {
    std::string error;
    return project.below(project.folder(), "assets.manifest.json", manifest, error) && project.below(project.folder(), "assets", assets_dir, error);
}

}  // namespace

namespace {
struct Listed {
    std::mutex mutex;
    std::string file;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    bool settled = false;  // read when the stamp was old enough to prove the content
    bool ahead = false;    // read for the next load, which takes it once in any case
    std::vector<assets::ManifestEntry> entries;
    struct Document { ProjectMaterial material; std::uint64_t size = 0; std::int64_t modified_ns = 0; bool settled = false, ahead = false; };
    std::map<std::string, Document> documents;  // by file, those of the last load or read ahead
};
Listed g_listed;

// The materials a manifest lists; the last file's stay by its stamp, since a large project's manifest is long to read.
std::vector<assets::ManifestEntry> material_entries(const std::string& manifest_path, bool ahead = false) {
    platform::FileInfo there;
    if (!platform::stat(manifest_path, there)) return {};
    const bool settled = platform::wall_ns() - there.modified_ns > kSettledNs;
    {
        const std::lock_guard lock(g_listed.mutex);
        const bool same = g_listed.file == manifest_path && g_listed.size == there.size && g_listed.modified_ns == there.modified_ns;
        if (same && !ahead && std::exchange(g_listed.ahead, false)) return g_listed.entries;
        if (same && g_listed.settled) return g_listed.entries;
    }
    assets::Manifest manifest;
    if (!manifest.load(manifest_path)) return {};
    std::vector<assets::ManifestEntry> out;
    for (const assets::ManifestEntry& e : manifest.entries()) if (e.path.ends_with(kEnding)) out.push_back(e);
    if (settled || ahead) {
        const std::lock_guard lock(g_listed.mutex);
        g_listed.file = manifest_path;
        g_listed.size = there.size;
        g_listed.modified_ns = there.modified_ns;
        g_listed.settled = settled;
        g_listed.ahead = ahead;
        g_listed.entries = out;
    }
    return out;
}

// The materials in the manifest's order; a document that stands as it was read is not read again.
std::vector<ProjectMaterial> materials(const scene::Project& project, bool ahead) {
    std::vector<ProjectMaterial> out;
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return out;
    std::map<std::string, Listed::Document> before, now;
    {
        const std::lock_guard lock(g_listed.mutex);
        before.swap(g_listed.documents);
    }
    for (const assets::ManifestEntry& e : material_entries(manifest_path, ahead)) {
        const std::string file = assets_dir + "/" + e.path;
        platform::FileInfo there;
        Listed::Document d;
        const bool stands = platform::stat(file, there);
        const auto it = before.find(file);
        if (stands && it != before.end() && it->second.material.id == e.id.value && there.size == it->second.size && there.modified_ns == it->second.modified_ns && (it->second.settled || (it->second.ahead && !ahead))) {
            d = std::move(it->second);
            d.ahead = ahead;
        } else {
            d = Listed::Document{{}, there.size, there.modified_ns, platform::wall_ns() - there.modified_ns > kSettledNs, ahead};
            (void)read_material(assets_dir, e, d.material);
        }
        out.push_back(d.material);
        if (stands) now.emplace(file, std::move(d));
    }
    const std::lock_guard lock(g_listed.mutex);
    g_listed.documents = std::move(now);
    return out;
}
}  // namespace

std::vector<ProjectMaterial> project_materials(const scene::Project& project) {
    std::vector<ProjectMaterial> out = materials(project, false);
    std::sort(out.begin(), out.end(), [](const ProjectMaterial& a, const ProjectMaterial& b) { return a.path < b.path; });
    return out;
}

void read_materials_ahead(const scene::Project& project) { (void)materials(project, true); }

std::size_t bind_project_materials(const scene::Project& project, std::vector<std::string>& problems) {
    std::size_t bound = 0;
    for (const ProjectMaterial& m : project_materials(project)) {
        if (!m.error.empty()) { problems.push_back(m.error); continue; }
        bind_material(m.id, m.values);
        ++bound;
    }
    return bound;
}

std::function<bool(std::uint64_t)> project_material_binder(const scene::Project& project) {
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) return {};
    return [manifest_path, assets_dir](std::uint64_t id) {
        const std::vector<assets::ManifestEntry> entries = material_entries(manifest_path);
        const auto e = std::find_if(entries.begin(), entries.end(), [id](const assets::ManifestEntry& entry) { return entry.id.value == id; });
        ProjectMaterial m;
        if (e == entries.end() || !read_material(assets_dir, *e, m)) return false;
        bind_material(m.id, m.values);
        return true;
    };
}

void use_project_materials(const scene::Project& project) {
    std::vector<std::string> problems;
    (void)bind_project_materials(project, problems);
    for (const std::string& problem : problems) core::emit(core::Severity::Error, "physics", problem);
    set_material_binder(project_material_binder(project));
}

namespace {
// before a world's first sync, with the binder for a material that appears later (a hot reload, a streamed pack)
void load_materials(const scene::ProjectLoad& p, std::vector<std::string>&) {
    if (p.project != nullptr) use_project_materials(*p.project);
    else set_material_binder({});
}
JAGE_PROJECT_LOADER("physics.materials", std::span<const std::string_view>{}, scene::kAllHosts, "", &load_materials, nullptr);
}  // namespace

MaterialValues resolve_project_material(const scene::Project& project, std::uint64_t id, bool& found) {
    found = true;
    if (id == 0) return MaterialValues{};
    if (material_bound(id)) return material_values(id);
    if (const auto binder = project_material_binder(project); binder && binder(id)) return material_values(id);
    found = false;
    return MaterialValues{};
}

namespace {

namespace json = core::json;

// Every document of the project by its loadable name: scenes, prefabs, worlds and each world's chunks. `unread` takes a chunk folder that cannot be read to its end.
std::vector<std::pair<std::string, std::string>> project_documents(const scene::Project& project, std::string* unread = nullptr) {
    std::vector<std::pair<std::string, std::string>> out;  // name, folder
    for (const scene::DocumentEntry& e : project.documents()) {
        std::string dir, error;
        if (!project.document_path(e, "", dir, error)) continue;
        out.emplace_back(e.name, dir);
        if (e.kind != "world") continue;
        std::string chunks;
        std::vector<platform::FileInfo> keys;
        if (!project.document_path(e, "chunks", chunks, error)) continue;
        if (!platform::list_if_there(chunks, keys) && unread != nullptr) *unread = chunks;
        for (const platform::FileInfo& k : keys) if (k.directory && !k.link) out.emplace_back(e.name + "/" + k.name, platform::join(chunks, k.name));
    }
    return out;
}

double number_or(const json::Value* v, double fallback) { return v != nullptr && v->is_number() ? v->as_double() : fallback; }

const json::Value* member(const json::Value& v, std::string_view name) { return v.type() == json::Type::Object ? v.find(name) : nullptr; }

// The collider pair at an override's target as the prefab, its variants and its nested prefabs give it, each value from the place that wins.
bool prefab_pair(const scene::Project& project, scene::PrefabSources& sources, const std::string& prefab, const std::string& prefix, float& friction, float& restitution) {
    std::optional<double> f, r;
    bool material_found = true;
    const auto take = [&](const json::Value* from, const std::string& prefix_in, bool whole) {
        if (from == nullptr) return;
        if (const json::Value* v = member(*from, prefix_in + "friction"); !f && v != nullptr && v->is_number()) f = v->as_double();
        if (const json::Value* v = member(*from, prefix_in + "restitution"); !r && v != nullptr && v->is_number()) r = v->as_double();
        const json::Value* m = member(*from, prefix_in + "material");
        if ((f && r) || (m == nullptr && !whole)) return;
        std::uint64_t id = 0;
        if (m != nullptr && m->type() == json::Type::String && !m->as_string().empty()) id = std::strtoull(m->as_string().c_str(), nullptr, 16);
        const MaterialValues v = resolve_project_material(project, id, material_found);
        if (!f) f = v.friction;
        if (!r) r = v.restitution;
    };
    const scene::LocalId target = prefix.empty() ? scene::LocalId{} : scene::LocalId::parse(prefix.substr(0, prefix.size() - 1));
    const bool there = sources.visit(prefab, target, [&](const scene::PrefabSource& at) {
        take(at.overrides, at.prefix + "Collider/", false);
        if (const json::Value* components = at.entities.empty() ? nullptr : member(*at.entities.back(), "components"); components != nullptr) take(member(*components, "Collider"), "", true);
        return f && r;
    });
    friction = static_cast<float>(f.value_or(0.5));
    restitution = static_cast<float>(r.value_or(0));
    return there && material_found;
}

// One-sided Collider overrides of the entities in a raw object file, completed from their prefab; true when the file changed.
bool complete_overrides(const scene::Project& project, scene::PrefabSources& sources, const std::string& document, json::Value& entity, MaterialMigration& out) {
    if (entity.type() != json::Type::Object) return false;
    bool changed = false;
    if (json::Value* prefab = entity.find("prefab"); prefab != nullptr && prefab->type() == json::Type::Object)
        if (json::Value* ov = prefab->find("overrides"); ov != nullptr && ov->type() == json::Type::Object) {
            const json::Value* path = prefab->find("path");
            std::map<std::string, std::pair<const json::Value*, const json::Value*>> pairs;
            for (const auto& [key, value] : ov->as_object()) {
                const std::size_t at = key.rfind("Collider/");
                if (at == std::string::npos || (at > 0 && key[at - 1] != '/')) continue;
                const std::string field = key.substr(at + 9);
                if (field == "friction") pairs[key.substr(0, at)].first = &value;
                else if (field == "restitution") pairs[key.substr(0, at)].second = &value;
            }
            for (const auto& [prefix, pair] : pairs) {
                if ((pair.first == nullptr) == (pair.second == nullptr)) continue;
                float friction = 0.5f, restitution = 0;
                if (path == nullptr || path->type() != json::Type::String || !prefab_pair(project, sources, path->as_string(), prefix, friction, restitution)) {
                    out.issues.push_back(document + ": the prefab of an override of " + prefix + "Collider does not load: the default stands for its other value");
                    continue;
                }
                const json::Value* id = entity.find("id");
                out.overrides.push_back(document + " " + (id != nullptr && id->type() == json::Type::String ? id->as_string() : std::string("?")) + " " + prefix + "Collider");
                if (pair.first == nullptr) ov->set(prefix + "Collider/friction", json::Value(static_cast<double>(friction)));
                else ov->set(prefix + "Collider/restitution", json::Value(static_cast<double>(restitution)));
                changed = true;
            }
        }
    if (json::Value* children = entity.find("children"); children != nullptr && children->type() == json::Type::Array)
        for (json::Value& c : children->as_array()) changed = complete_overrides(project, sources, document, c, out) || changed;
    return changed;
}

}  // namespace

bool migrate_project_materials(const scene::Project& project, assets::Manifest& manifest, bool dry_run, MaterialMigration& out, std::string& error) {
    out = MaterialMigration{};
    std::string unread;
    const auto documents = project_documents(project, &unread);
    if (!unread.empty()) { error = "cannot read " + unread + " to its end"; return false; }
    std::set<std::uint64_t> made;
    scene::PrefabSources sources(project);
    // the raw pass: an override that names one value takes the other from its prefab, before the ladder reads it
    for (const auto& [name, dir] : documents) {
        std::string objects;
        std::vector<platform::FileInfo> files;
        if (!project.below(dir, "objects", objects, error)) { error.clear(); continue; }
        if (!platform::list_if_there(objects, files)) { error = "cannot read " + objects + " to its end"; return false; }
        for (const platform::FileInfo& f : files) {
            if (f.directory || !f.name.ends_with(".json")) continue;
            const std::string full = platform::join(objects, f.name);
            std::vector<std::uint8_t> bytes;
            json::Value v;
            json::ParseError pe;
            if (!platform::read_file(full, bytes) || !json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, pe)) continue;
            if (!complete_overrides(project, sources, name, v, out) || dry_run) continue;
            if (!platform::write_text(full, json::write(v) + "\n")) { error = "cannot write " + full; return false; }
        }
    }
    // every document through the ladder: a non-default pair binds its derived material in memory
    std::vector<scene::Document> loaded(documents.size());
    for (std::size_t i = 0; i < documents.size(); ++i) {
        std::vector<scene::Issue> issues;
        std::string why;
        if (!project.load_document(documents[i].first, loaded[i], issues, why)) { out.issues.push_back(documents[i].first + ": " + why); continue; }
        if (const auto lost = std::find_if(issues.begin(), issues.end(), [](const scene::Issue& x) { return x.dropped; }); lost != issues.end()) {
            out.issues.push_back(documents[i].first + " stays as it is, a save would lose what does not load: " + lost->text());
            loaded[i] = scene::Document();
            continue;
        }
        for (const scene::LocalId id : loaded[i].all()) {
            const scene::Entity* e = loaded[i].find(id);
            if (e == nullptr) continue;
            if (const auto c = e->components.find("Collider"); c != e->components.end())
                if (const json::Value* m = c->second.find("material"); m != nullptr && m->type() == json::Type::String && !m->as_string().empty()) made.insert(std::strtoull(m->as_string().c_str(), nullptr, 16));
            if (e->prefab != nullptr)
                for (const scene::Override& o : e->prefab->overrides)
                    if (o.path.ends_with("Collider/material") && o.value.type() == json::Type::String && !o.value.as_string().empty()) made.insert(std::strtoull(o.value.as_string().c_str(), nullptr, 16));
        }
        out.documents.push_back(documents[i].first);
    }
    const std::vector<std::uint64_t> in_memory = migrated_materials();
    std::vector<std::pair<MigratedMaterial, std::string>> writes;
    for (const std::uint64_t id : made) {
        const bool ladder = std::find(in_memory.begin(), in_memory.end(), id) != in_memory.end();
        // an earlier run or another project bound the same pair already: without a document here it still needs one
        if (!ladder && (!material_bound(id) || manifest.find(assets::AssetId{id}) != nullptr)) continue;
        const MaterialValues v = material_values(id);
        if (!ladder && derived_material_id(v.friction, v.restitution) != id) continue;
        MigratedMaterial m;
        m.id = id;
        m.path = derived_material_path(v.friction, v.restitution);
        m.friction = v.friction;
        m.restitution = v.restitution;
        m.existed = manifest.find(assets::AssetId{id}) != nullptr;
        if (const assets::ManifestEntry* taken = manifest.find_path(m.path); !m.existed && taken != nullptr) { out.issues.push_back("assets/" + m.path + " holds another asset: the material stays in memory"); continue; }
        if (!m.existed) writes.emplace_back(m, physics_material_json(v, {}));
        out.materials.push_back(m);
    }
    std::sort(out.materials.begin(), out.materials.end(), [](const MigratedMaterial& a, const MigratedMaterial& b) { return a.path < b.path; });
    if (dry_run) return true;
    // the entries first, so a scan between the writes finds the derived ids
    for (const auto& [m, text] : writes) {
        assets::ManifestEntry e;
        e.id = assets::AssetId{m.id};
        e.path = m.path;
        e.licence = std::string(manifest.default_licence());
        manifest.add(std::move(e));
    }
    if (!writes.empty() && !manifest.save()) { error = "the asset manifest does not save"; return false; }
    std::string assets_dir;
    if (!project.below(project.folder(), "assets", assets_dir, error)) return false;
    for (const auto& [m, text] : writes) {
        const std::string full = assets_dir + "/" + m.path;
        (void)platform::create_directories(platform::parent_path(full));
        if (!platform::write_text(full, text)) { error = "cannot write " + full; return false; }
    }
    for (const MigratedMaterial& m : out.materials) {
        MaterialValues v;
        v.friction = m.friction;
        v.restitution = m.restitution;
        bind_material(m.id, v);
    }
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        std::vector<scene::Issue> issues;
        if (loaded[i].directory().empty()) continue;
        loaded[i].rewrite_every_object();
        if (!loaded[i].save(issues)) out.issues.push_back(documents[i].first + ": " + (issues.empty() ? std::string("does not save") : issues.front().text()));
        else if (const std::string kept = loaded[i].kept_text(); !kept.empty()) core::emit(core::Severity::Warning, "physics", documents[i].first + ": " + kept);
    }
    return true;
}

namespace {

// jage physics materials migrate <project> [--dry-run]: the migration without a window, its report as JSON
int cmd_materials(std::span<const std::string_view> args) {
    if (args.size() < 2 || args[0] != "migrate") { std::printf("usage: jage physics materials migrate <project> [--dry-run]\n"); return 2; }
    const bool dry_run = std::find(args.begin(), args.end(), std::string_view("--dry-run")) != args.end();
    scene::Project project;
    std::string error;
    if (!project.open(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (!dry_run && !platform::check_project_engine_pin(args[1], "physics materials migrate", error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::string manifest_path, assets_dir;
    if (!paths(project, manifest_path, assets_dir)) { std::printf("the project's asset manifest is outside it\n"); return 1; }
    assets::Manifest manifest;
    if (platform::exists(manifest_path) && !manifest.load(manifest_path)) { std::printf("%s does not load\n", manifest_path.c_str()); return 1; }
    MaterialMigration m;
    if (!migrate_project_materials(project, manifest, dry_run, m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    json::Array materials, documents, overrides, issues;
    for (const MigratedMaterial& x : m.materials) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(x.id));
        materials.emplace_back(json::Object{{"id", json::Value(std::string(id))}, {"path", json::Value("assets/" + x.path)}, {"friction", json::Value(static_cast<double>(x.friction))},
                                            {"restitution", json::Value(static_cast<double>(x.restitution))}, {"existed", json::Value(x.existed)}});
    }
    for (const std::string& d : m.documents) documents.emplace_back(d);
    for (const std::string& o : m.overrides) overrides.emplace_back(o);
    for (const std::string& i : m.issues) issues.emplace_back(i);
    const json::Value out(json::Object{{"dry_run", json::Value(dry_run)}, {"materials", json::Value(std::move(materials))}, {"documents", json::Value(std::move(documents))},
                                       {"overrides", json::Value(std::move(overrides))}, {"issues", json::Value(std::move(issues))}});
    std::printf("%s\n", json::write(out).c_str());
    return m.issues.empty() ? 0 : 1;
}

[[maybe_unused]] const bool kMaterialsCommand = (set_materials_command(&cmd_materials), true);

}  // namespace

namespace {
// A raw entity (with its children) whose Collider or Collider overrides still hold a friction or restitution the ladder would turn into a material.
bool legacy_pair(const json::Value& entity) {
    if (entity.type() != json::Type::Object) return false;
    if (const json::Value* comps = entity.find("components"); comps != nullptr && comps->type() == json::Type::Object)
        if (const json::Value* c = comps->find("Collider"); c != nullptr && c->type() == json::Type::Object)
            if (static_cast<float>(number_or(c->find("friction"), 0.5)) != 0.5f || static_cast<float>(number_or(c->find("restitution"), 0)) != 0) return true;
    if (const json::Value* prefab = entity.find("prefab"); prefab != nullptr && prefab->type() == json::Type::Object)
        if (const json::Value* ov = prefab->find("overrides"); ov != nullptr && ov->type() == json::Type::Object)
            for (const auto& [key, value] : ov->as_object()) {
                (void)value;
                if (key.ends_with("Collider/friction") || key.ends_with("Collider/restitution")) return true;
            }
    if (const json::Value* children = entity.find("children"); children != nullptr && children->type() == json::Type::Array)
        for (const json::Value& c : children->as_array()) if (legacy_pair(c)) return true;
    return false;
}
}  // namespace

bool project_needs_material_migration(const scene::Project& project, const std::atomic<bool>* stop) {
    JAGE_PROFILE_ZONE("material-check", "physics");
    // a document on disk the ladder still gives a material in memory
    for (const auto& [name, dir] : project_documents(project)) {
        (void)name;
        std::string objects, error;
        std::vector<platform::FileInfo> files;
        if (!project.below(dir, "objects", objects, error) || !platform::list_directory(objects, files)) continue;
        for (const platform::FileInfo& f : files) {
            if (stop != nullptr && stop->load(std::memory_order_acquire)) return false;
            if (f.directory || !f.name.ends_with(".json")) continue;
            std::vector<std::uint8_t> bytes;
            json::Value v;
            json::ParseError pe;
            if (!platform::read_file(platform::join(objects, f.name), bytes)) continue;
            const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (text.find("friction") == std::string_view::npos && text.find("restitution") == std::string_view::npos) continue;
            if (json::parse(text, v, pe) && legacy_pair(v)) return true;
        }
    }
    return false;
}

}  // namespace jage::physics
