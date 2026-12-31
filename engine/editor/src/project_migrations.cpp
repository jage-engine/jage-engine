// The migrations `jage project update` runs on a staged copy of the project (manual 28, "Checking and updating a project").
#include "project_migrations.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>

#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/file_format.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kManifest = "assets.manifest.json";

const Value* object_member(const Value& v, std::string_view name) {
    const Value* m = v.type() == Type::Object ? v.find(name) : nullptr;
    return m != nullptr && m->type() == Type::Object ? m : nullptr;
}
std::string text_member(const Value& v, std::string_view name) {
    const Value* m = v.type() == Type::Object ? v.find(name) : nullptr;
    return m != nullptr && m->type() == Type::String ? m->as_string() : std::string();
}
double number_or(const Value* v, double fallback) { return v != nullptr && v->is_number() ? v->as_double() : fallback; }

bool read_object(const std::string& file, Value& out, std::string& error) {
    std::string text;
    core::json::ParseError perr;
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    if (!core::json::parse(platform::without_utf8_bom(text), out, perr) || out.type() != Type::Object) {
        error = file + ": malformed JSON" + (perr.message.empty() ? "" : ": " + perr.message);
        return false;
    }
    return true;
}

bool write_staged(const std::string& file, std::string_view text, std::string& error) {
    if (platform::create_directories(platform::parent_path(file)) && platform::write_text(file, text)) return true;
    error = "cannot write staged " + file;
    return false;
}

bool json_files(const std::string& dir, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    out.clear();
    if (!platform::list_if_there(dir, entries)) { error = "cannot read " + dir + " to its end"; return false; }
    for (const platform::FileInfo& e : entries)
        if (!e.directory && platform::extension(e.name) == ".json") out.push_back(e.name);
    std::sort(out.begin(), out.end());
    return true;
}

std::string document_file(const std::string& dir) {
    for (const char* name : {"scene.json", "chunk.json"})
        if (platform::exists(platform::join(dir, name))) return name;
    return {};
}

std::uint32_t document_version(const Value& document) {
    const Value* v = document.find("version");
    return v != nullptr && v->is_number() && v->as_int() >= 0 ? static_cast<std::uint32_t>(v->as_int()) : 1u;
}

// How a document's versions stand to this engine's: an older one needs the ladders, a newer one names itself in `newer`.
struct DocumentAge { bool older = false; std::string newer; };

void age_components(const Value& components, DocumentAge& age) {
    if (components.type() != Type::Object) return;
    for (const auto& [name, value] : components.as_object()) {
        const schema::Type* type = schema::find_type(name);
        if (type == nullptr || value.type() != Type::Object) continue;
        const Value* v = value.find("$v");
        const std::uint32_t version = v != nullptr && v->is_number() && v->as_int() >= 0 ? static_cast<std::uint32_t>(v->as_int()) : 1u;
        if (version < type->version) age.older = true;
        if (version > type->version && age.newer.empty()) age.newer = core::newer_format_text("component " + name, version, type->version);
    }
}

void age_entity(const Value& entity, DocumentAge& age) {
    if (entity.type() != Type::Object) return;
    if (const Value* c = object_member(entity, "components"); c != nullptr) age_components(*c, age);
    if (const Value* children = entity.find("children"); children != nullptr && children->type() == Type::Array)
        for (const Value& child : children->as_array()) age_entity(child, age);
}

bool document_needs_migration(const std::string& dir, const std::string& rel, bool& needs, std::string& error) {
    DocumentAge age;
    Value document;
    if (!read_object(platform::join(dir, document_file(dir)), document, error)) return false;
    const std::uint32_t version = document_version(document);
    age.older = version < scene::kSceneFormatVersion;
    if (version > scene::kSceneFormatVersion) age.newer = core::newer_format_text("jage-scene", version, scene::kSceneFormatVersion);
    if (const Value* s = object_member(document, "singletons"); s != nullptr) age_components(*s, age);
    const std::string objects = platform::join(dir, "objects");
    std::vector<std::string> names;
    if (!json_files(objects, names, error)) return false;
    for (const std::string& name : names) {
        Value entity;
        if (!read_object(platform::join(objects, name), entity, error)) return false;
        age_entity(entity, age);
    }
    if (!age.newer.empty()) { error = "document " + rel + ": " + age.newer; return false; }
    needs = age.older;
    return true;
}

bool collect_document_dirs(const std::string& root, const std::string& rel, std::set<std::string>& out, std::string& error) {
    const std::string dir = platform::join(root, rel);
    if (!platform::is_directory(dir)) return true;
    if (!document_file(dir).empty()) out.insert(rel);
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(dir, entries)) { error = "cannot read " + dir + " to its end"; return false; }
    for (const platform::FileInfo& e : entries)
        if (e.directory && !e.link && e.name != "objects" && e.name != "cache" && e.name != "builds" && e.name != ".git" && !collect_document_dirs(root, rel + "/" + e.name, out, error)) return false;
    return true;
}

// the folder at or above `project` that holds .git, "" without one
std::string repository_of(std::string_view project) {
    for (std::string at = platform::normalize(project); !at.empty();) {
        if (platform::exists(platform::join(at, ".git"))) return at;
        std::string up(platform::parent_path(at));
        if (up == at) break;
        at = std::move(up);
    }
    return {};
}

// A document's folder as the project resolves it: a link that leaves the project is refused, not followed.
bool project_folder(const scene::Project& project, const std::string& rel, std::string& full, std::string& error) {
    if (project.below(project.folder(), rel, full, error)) return true;
    error = "document " + rel + ": " + error;
    return false;
}

using ReadHashes = std::map<std::string, core::ContentHash>;  // by path below the project

bool copy_document(const std::string& from, const std::string& to, const std::string& rel, ReadHashes& read, std::string& error) {
    const auto copy = [&](const std::string& name) {
        std::string text;
        if (!platform::read_text(platform::join(from, name), text)) { error = "cannot read " + platform::join(from, name); return false; }
        read[rel + "/" + name] = core::content_hash(text);
        return write_staged(platform::join(to, name), platform::without_utf8_bom(text), error);
    };
    std::vector<std::string> names;
    if (!copy(document_file(from)) || !json_files(platform::join(from, "objects"), names, error)) return false;
    return std::ranges::all_of(names, [&](const std::string& name) { return copy("objects/" + name); });
}

// project.json of the copy: every document folder is a document of it, listed in the project or not
bool stage_project_file(const Value& project_json, const std::set<std::string>& dirs, const std::map<std::string, std::string>& places, const std::string& copy, std::string& error) {
    Array documents;
    std::set<std::string> listed, worlds;
    const auto world_chunk = [&](const std::string& rel) {
        const std::size_t at = rel.rfind("/chunks/");
        return at != std::string::npos && worlds.contains(rel.substr(0, at)) && rel.find('/', at + 8) == std::string::npos;
    };
    if (const Value* rows = project_json.find("documents"); rows != nullptr && rows->type() == Type::Array)
        for (const Value& row : rows->as_array()) {
            const auto place = places.find(text_member(row, "path"));
            if (place == places.end() || !dirs.contains(place->second) || listed.contains(place->second)) continue;
            const std::string& path = place->second;
            documents.push_back(row);
            documents.back().set("path", Value(path));
            listed.insert(path);
            if (text_member(row, "kind") == "world") worlds.insert(path);
        }
    for (const std::string& rel : dirs) {
        if (listed.contains(rel) || world_chunk(rel)) continue;
        Value document;
        if (!read_object(platform::join(platform::join(copy, rel), document_file(platform::join(copy, rel))), document, error)) return false;
        std::string kind = text_member(document, "kind");
        if (kind != "prefab" && kind != "world") kind = "scene";
        if (kind == "world") worlds.insert(rel);
        documents.push_back(Value(Object{{"name", Value("unlisted-" + std::to_string(documents.size()))}, {"kind", Value(kind)}, {"path", Value(rel)}}));
    }
    return write_staged(platform::join(copy, "project.json"),
                        core::json::write(Value(Object{{"format", Value("jage-project")}, {"version", Value(std::int64_t{1})}, {"name", Value("update")}, {"documents", Value(std::move(documents))}})) + "\n", error);
}

double largest_scale(const Value& entity) {
    const Value* components = object_member(entity, "components");
    const Value* transform = components != nullptr ? object_member(*components, "Transform") : nullptr;
    const Value* scale = transform != nullptr ? transform->find("scale") : nullptr;
    double m = 0;
    if (scale == nullptr || scale->type() != Type::Array || scale->as_array().size() != 3) return 1;
    for (const Value& c : scale->as_array()) m = std::max(m, std::fabs(number_or(&c, 1)));
    return m > 0 ? m : 1;
}

struct ZoneDistances { double full = 10, silent = 15; };

// The zone at an override's target as the prefab, its variants and its nested prefabs give it, each distance from the place that wins.
std::optional<ZoneDistances> prefab_zone(scene::PrefabSources& sources, const std::string& prefab, const std::string& prefix) {
    std::optional<double> full, silent, blend;
    bool zone = false;
    const auto number = [](const Value* from, const std::string& name) -> std::optional<double> {
        const Value* v = from != nullptr && from->type() == Type::Object ? from->find(name) : nullptr;
        return v != nullptr && v->is_number() ? std::optional(v->as_double()) : std::nullopt;
    };
    const auto take = [&](std::optional<double>& out, std::optional<double> v) { if (!out) out = v; };
    const scene::LocalId target = prefix.empty() ? scene::LocalId{} : scene::LocalId::parse(prefix.substr(0, prefix.size() - 1));
    (void)sources.visit(prefab, target, [&](const scene::PrefabSource& at) {
        take(full, number(at.overrides, at.prefix + "ReverbZone/min_distance"));
        take(silent, number(at.overrides, at.prefix + "ReverbZone/max_distance"));
        take(silent, number(at.overrides, at.prefix + "AudioZone/radius"));
        if (!full) take(blend, number(at.overrides, at.prefix + "AudioZone/blend"));
        const Value* components = at.entities.empty() ? nullptr : object_member(*at.entities.back(), "components");
        if (components == nullptr) return false;
        if (const Value* z = object_member(*components, "ReverbZone")) {
            zone = true;
            take(full, number_or(z->find("min_distance"), 10));
            take(silent, number_or(z->find("max_distance"), 15));
        } else if (const Value* a = object_member(*components, "AudioZone")) {
            double scale = 1;
            for (const Value* e : at.entities) scale *= largest_scale(*e);
            zone = true;
            take(silent, number_or(a->find("radius"), 5) * scale);
            if (!full) take(blend, number_or(a->find("blend"), 1));
        }
        return zone;
    });
    if (!zone) return std::nullopt;
    return ZoneDistances{full ? *full : *silent - blend.value_or(0), *silent};
}

// Scene format 2 to 3 drops the one distance an override names alone: the prefab gives the other before the ladder reads it.
bool complete_zone_overrides(scene::PrefabSources& sources, const std::string& document, Value& entity, bool& changed, std::vector<std::string>& notes, std::string& error) {
    if (entity.type() != Type::Object) return true;
    if (Value* prefab = entity.find("prefab"); prefab != nullptr && prefab->type() == Type::Object)
        if (Value* overrides = prefab->find("overrides"); overrides != nullptr && overrides->type() == Type::Object) {
            constexpr std::string_view kZone = "ReverbZone/";
            std::map<std::string, std::pair<bool, bool>> named;
            for (const auto& [key, value] : overrides->as_object()) {
                const std::size_t at = key.rfind(kZone);
                if (at == std::string::npos || (at > 0 && key[at - 1] != '/')) continue;
                const std::string field = key.substr(at + kZone.size());
                if (field == "min_distance") named[key.substr(0, at)].first = true;
                else if (field == "max_distance") named[key.substr(0, at)].second = true;
            }
            for (const auto& [prefix, given] : named) {
                const std::string who = document + " entity " + text_member(entity, "id") + ": the override of " + prefix + "ReverbZone";
                if (given.first != given.second) {
                    const std::string path = text_member(*prefab, "path");
                    const auto zone = path.empty() ? std::nullopt : prefab_zone(sources, path, prefix);
                    if (!zone) {
                        error = who + " names only its " + (given.first ? "min_distance" : "max_distance") + ", and the prefab " + path + " has no zone to take the other from: name both in the engine the project comes from";
                        return false;
                    }
                    if (given.first) overrides->set(prefix + "ReverbZone/max_distance", Value(zone->silent));
                    else overrides->set(prefix + "ReverbZone/min_distance", Value(zone->full));
                    changed = true;
                }
                notes.push_back(who + " became AudioZone radius and blend without the prefab's scale: check the zone's size");
            }
        }
    if (Value* children = entity.find("children"); children != nullptr && children->type() == Type::Array)
        for (Value& child : children->as_array())
            if (!complete_zone_overrides(sources, document, child, changed, notes, error)) return false;
    return true;
}

bool complete_zones(scene::PrefabSources& sources, const std::string& copy, const std::string& rel, std::vector<std::string>& notes, std::string& error) {
    const std::string dir = platform::join(copy, rel), objects = platform::join(dir, "objects");
    Value document;
    if (!read_object(platform::join(dir, document_file(dir)), document, error)) return false;
    if (document_version(document) >= 3) return true;
    std::vector<std::string> names;
    if (!json_files(objects, names, error)) return false;
    for (const std::string& name : names) {
        Value entity;
        bool changed = false;
        if (!read_object(platform::join(objects, name), entity, error) || !complete_zone_overrides(sources, rel, entity, changed, notes, error)) return false;
        if (changed && !write_staged(platform::join(objects, name), core::json::write(entity) + "\n", error)) return false;
    }
    return true;
}

// Loads a staged document through the ladders; what a save would lose stops the update.
bool load_staged(const std::string& dir, const std::string& rel, scene::Document& doc, std::vector<std::string>* notes, std::string& error) {
    std::vector<scene::Issue> issues;
    if (!doc.load(dir, issues)) { error = "document " + rel + ": " + (issues.empty() ? "failed to load" : issues.front().message); return false; }
    for (const scene::Issue& i : issues) {
        const std::string where = rel + (i.entity.empty() ? "" : " entity " + i.entity) + (i.component.empty() ? "" : " component " + i.component) + (i.field.empty() ? "" : " field " + i.field);
        const bool ladder = i.message.starts_with("no migration from version") || i.message.starts_with("migration from version") || i.message.starts_with("written by a newer version");
        if (ladder || i.dropped) { error = "migration failed in document " + where + ": " + i.message; return false; }
        if (notes != nullptr && !i.unknown_type && !i.unknown_field && i.field != "stable") notes->push_back(where + ": " + i.message);
    }
    return true;
}

bool stage_manifest(const scene::Project& project, const std::string& copy, ReadHashes& read, bool& upgraded, std::string& error) {
    upgraded = false;
    std::string file;
    if (!project.below(project.folder(), "assets.manifest.json", file, error)) return false;
    if (!platform::exists(file)) return true;
    Value manifest;
    if (!read_object(file, manifest, error)) return false;
    const Value* v = manifest.find("version");
    upgraded = v == nullptr || !v->is_number() || v->as_int() < 1;
    std::string text;
    if (!platform::read_text(file, text)) { error = "cannot read " + file; return false; }
    read[std::string(kManifest)] = core::content_hash(text);
    if (upgraded) manifest.set("version", Value(std::int64_t{1}));
    const std::string staged = platform::join(copy, "assets.manifest.json");
    if (!write_staged(staged, upgraded ? core::json::write(manifest) + "\n" : text, error)) return false;
    if (assets::Manifest check; upgraded && !check.load(staged)) { error = "cannot migrate " + file; return false; }
    return true;
}

void add_manifest(const std::string& copy, const ReadHashes& read, ProjectMigrations& out) {
    const auto was = read.find(std::string(kManifest));
    out.files.push_back({platform::join(copy, kManifest), std::string(kManifest), was != read.end() ? std::optional(was->second) : std::nullopt});
    out.migrated.emplace_back(kManifest);
}

// One physics material document per pair a collider or an override holds, by the migration `jage physics materials migrate` runs.
bool stage_materials(const scene::Project& project, const std::string& copy, const ReadHashes& read, ProjectMigrations& out, std::string& error) {
    scene::Project staged;
    if (!staged.open(copy, error)) return false;
    if (!physics::project_needs_material_migration(staged)) return true;
    std::vector<std::string> problems;
    (void)physics::bind_project_materials(project, problems);  // what a prefab of the copy names lies in the project
    assets::Manifest manifest;
    physics::MaterialMigration m;
    if (!manifest.load(platform::join(copy, "assets.manifest.json"))) { error = "assets.manifest.json does not load"; return false; }
    if (!physics::migrate_project_materials(staged, manifest, false, m, error)) return false;
    problems.insert(problems.end(), m.issues.begin(), m.issues.end());
    if (!problems.empty()) {
        error = "the project's collider materials do not all migrate: " + problems.front() + (problems.size() > 1 ? " (and " + std::to_string(problems.size() - 1) + " more)" : "") +
                "; jage physics materials migrate " + std::string(project.folder()) + " --dry-run lists them";
        return false;
    }
    for (const std::string& o : m.overrides) out.notes.push_back(o + ": its other value comes from the prefab");
    if (std::any_of(m.materials.begin(), m.materials.end(), [](const auto& x) { return !x.existed; })) add_manifest(copy, read, out);
    for (const physics::MigratedMaterial& x : m.materials) {
        if (x.existed) continue;
        const std::string rel = "assets/" + x.path, from = platform::join(copy, rel);
        std::string made, there, target;
        if (!project.below(project.folder(), rel, target, error)) return false;
        if (!platform::read_text(from, made)) { error = "cannot read staged " + from; return false; }
        const bool stands = platform::read_text(target, there);
        if (stands && there != made) { error = rel + " is in the way of the material the migration writes there: move or remove it"; return false; }
        if (!stands) out.files.push_back({from, rel, std::nullopt});
        out.materials.push_back(rel);
    }
    return true;
}

}  // namespace

bool stage_project_migrations(const scene::Project& project, const Value& project_json, const std::string& staging, ProjectMigrations& out, std::string& error) {
    out = ProjectMigrations{};
    const std::string root(project.folder()), copy = platform::join(staging, "project");
    assets::ProjectPackages packages;
    if (std::string ignored; assets::read_project_packages(root, packages, ignored) && packages.mode == assets::ProjectPackages::Mode::Legacy && packages.rows.type() == Type::Array &&
                             !packages.rows.as_array().empty()) {
        error = "project.json declares packages rows: jage package migrate --project " + root + " turns them into dependencies first";
        return false;
    }

    std::set<std::string> dirs;
    std::map<std::string, std::string> places;  // a listed path as written, and the folder as the disk names it: two spellings are one document
    ListedNames names;
    for (const scene::DocumentEntry& e : project.documents()) {
        const std::string place = places.emplace(e.path, names.as_listed(root, platform::normalize(e.path))).first->second;
        if (!collect_document_dirs(root, place, dirs, error)) return false;
    }
    for (const char* folder : {"scenes", "prefabs", "worlds"}) if (!collect_document_dirs(root, names.as_listed(root, folder), dirs, error)) return false;
    std::map<std::string, std::string> folders, due;
    for (const std::string& rel : dirs) {
        std::string full;
        bool needs = false;
        if (!project_folder(project, rel, full, error) || !document_needs_migration(full, rel, needs, error)) return false;
        folders.emplace(rel, full);
        if (needs) due.emplace(rel, full);
    }

    bool manifest_upgraded = false;
    ReadHashes read;
    if (!stage_manifest(project, copy, read, manifest_upgraded, error)) return false;
    if (!due.empty()) {
        for (const auto& [rel, full] : folders)
            if (!copy_document(full, platform::join(copy, rel), rel, read, error)) return false;
        if (!stage_project_file(project_json, dirs, places, copy, error)) return false;
        scene::Project as_it_was;
        if (!as_it_was.open(copy, error)) return false;
        scene::PrefabSources sources(as_it_was);
        for (const auto& [rel, folder] : due) {
            (void)folder;
            scene::Document doc;
            if (!complete_zones(sources, copy, rel, out.notes, error) || !load_staged(platform::join(copy, rel), rel, doc, &out.notes, error)) return false;
        }
        if (!stage_materials(project, copy, read, out, error)) return false;
    }
    if (manifest_upgraded && std::ranges::find(out.files, kManifest, &StagedFile::path) == out.files.end()) add_manifest(copy, read, out);

    for (const auto& [rel, folder] : due) {
        (void)folder;
        const std::string staged = platform::join(copy, rel);
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!load_staged(staged, rel, doc, nullptr, error)) return false;
        doc.rewrite_every_object();
        if (!doc.save(staged, issues, false)) { error = "cannot stage migrated document " + rel + (issues.empty() ? "" : ": " + issues.front().text()); return false; }
        std::vector<std::string> now = {document_file(staged)}, objects_now;
        if (!json_files(platform::join(staged, "objects"), objects_now, error)) return false;
        for (const std::string& name : objects_now) now.push_back("objects/" + name);
        bool changed = false;
        for (const std::string& name : now) {
            const std::string from = platform::join(staged, name), path = rel + "/" + name;
            std::string made;
            if (!platform::read_text(from, made)) { error = "cannot read staged " + from; return false; }
            const auto was = read.find(path);
            if (was != read.end() && was->second == core::content_hash(made)) continue;
            out.files.push_back({from, path, was != read.end() ? std::optional(was->second) : std::nullopt});
            changed = true;
        }
        const std::string objects = rel + "/objects/";
        for (auto was = read.lower_bound(objects); was != read.end() && was->first.starts_with(objects); ++was)
            if (std::ranges::find(now, was->first.substr(rel.size() + 1)) == now.end()) {
                out.removals.emplace_back(was->first, was->second);
                changed = true;
            }
        if (changed) out.migrated.push_back(rel);
    }
    return true;
}

std::vector<std::string> workflows_of_other_engines(std::string_view project, std::string_view commit) {
    std::vector<std::string> out;
    std::string repository = repository_of(project);
    if (repository.empty()) repository = platform::normalize(project);
    for (const char* folder : {".forgejo/workflows", ".gitea/workflows", ".github/workflows"}) {
        std::vector<platform::FileInfo> files;
        if (!platform::list_directory(platform::join(repository, folder), files)) continue;
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        for (const platform::FileInfo& f : files) {
            std::string text;
            if (f.directory || !(f.name.ends_with(".yml") || f.name.ends_with(".yaml")) || !platform::read_text(platform::join(platform::join(repository, folder), f.name), text)) continue;
            constexpr std::string_view kName = "ENGINE_COMMIT";
            for (std::size_t at = text.find(kName); at != std::string::npos; at = text.find(kName, at + 1)) {
                const std::size_t value = text.find_first_not_of(" \t:=\"'", at + kName.size());
                if (value == std::string::npos) break;
                const std::string named = text.substr(value, text.find_first_not_of("0123456789abcdef-m", value) - value);
                if (!core::engine_pin_commit_ok(named) || core::engine_pin_commit_matches(named, commit)) continue;
                out.push_back(std::string(folder) + "/" + f.name + " installs the engine " + named +
                              " by an ENGINE_COMMIT of its own, which refuses the updated project: name " + std::string(commit) + " there, or take the workflow of a new project, which reads project.json (manual 39)");
                break;
            }
        }
    }
    return out;
}

}  // namespace jage::editor
