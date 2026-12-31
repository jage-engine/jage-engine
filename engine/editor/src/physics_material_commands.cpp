// Physics materials in the editor (manual 35, "Physics materials"): the documents written and removed as undoable file steps, the
// project's list, the material under a point or along a ray, and the project migration of the colliders' old friction and restitution.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "held_prefabs.hpp"
#include "document_world.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/types.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace ph = jage::physics;

constexpr std::string_view kEnding = ".physicsmaterial.json";

std::string hex_id(std::uint64_t id) {
    char text[17] = {};
    if (id != 0) std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
    return text;
}

// The document's path below the project: `path` as given, else assets/physics/materials/<name>.physicsmaterial.json.
bool material_path(const CommandArgs& a, std::string& rel, std::string& error) {
    rel = a.str("path");
    if (rel.empty() && !a.str("name").empty()) rel = "assets/physics/materials/" + a.str("name") + std::string(kEnding);
    if (rel.empty()) { error = "path (assets/.../<name>.physicsmaterial.json) or name is required"; return false; }
    if (!rel.starts_with("assets/") || !rel.ends_with(kEnding) || rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos) {
        error = "a physics material lives below assets/ and ends in .physicsmaterial.json: " + rel;
        return false;
    }
    return true;
}

std::uint64_t id_of(Session& s, const std::string& rel) {
    const auto rec = s.assets() != nullptr ? s.assets()->find_path(rel.substr(7)) : nullptr;
    return rec != nullptr ? rec->id.value : 0;
}

Value material_value(std::uint64_t id, const std::string& path, const ph::MaterialValues& v, std::string_view surface) {
    return Value(Object{{"id", Value(hex_id(id))}, {"path", Value(path)}, {"surface", Value(std::string(surface))}, {"friction", Value(static_cast<double>(v.friction))},
                        {"restitution", Value(static_cast<double>(v.restitution))}});
}

// A running world takes the values a step writes, and the earlier ones back on its undo; none: the document is not there.
struct Binding {
    std::uint64_t id = 0;
    std::optional<ph::MaterialValues> before, after;
};
class MaterialParticipant final : public FileParticipant {
public:
    explicit MaterialParticipant(std::shared_ptr<Binding> b) : b_(std::move(b)) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool forward, OnChange, std::string&) override {
        if (b_->id == 0) return true;
        if (const std::optional<ph::MaterialValues>& v = forward ? b_->after : b_->before) ph::bind_material(b_->id, *v);
        else ph::unbind_material(b_->id);
        return true;
    }
private:
    std::shared_ptr<Binding> b_;
};

bool read_number(const CommandArgs& a, const char* key, float& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (!v->is_number()) { error = std::string(key) + " is not a number"; return false; }
    out = static_cast<float>(v->as_double());
    return true;
}

// Writes or rewrites a physics material document, keeping what the call leaves out; a running world binds the values at once.
CommandResult material_define(Session& s, const CommandArgs& a) {
    std::string rel, error;
    if (!material_path(a, rel, error)) return CommandResult::fail(error);
    std::string full;
    if (!project_path(s, "path", rel, full, error)) return CommandResult::fail(error);
    ph::MaterialValues values;
    std::string surface;
    std::optional<core::ContentHash> read_as;
    auto binding = std::make_shared<Binding>();
    if (std::vector<std::uint8_t> bytes; platform::exists(full) && platform::read_file(full, bytes)) {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!ph::parse_physics_material(text, values, surface, error)) return CommandResult::fail(rel + ": " + error);
        read_as = core::content_hash(text);
        binding->before = values;
    }
    if (const Value* sv = a.get("surface"); sv != nullptr) {
        if (sv->type() != Type::String) return CommandResult::fail("surface is a name, for example metal");
        surface = sv->as_string();
    }
    if (!read_number(a, "friction", values.friction, error) || !read_number(a, "restitution", values.restitution, error) || !ph::check_material_values(values.friction, values.restitution, error))
        return CommandResult::fail(error);
    values.surface = surface.empty() ? schema::StringId{} : schema::intern(surface);
    binding->after = values;
    binding->id = id_of(s, rel);
    FilePlan plan("Physics Material " + rel);
    plan.write(rel, ph::physics_material_json(values, surface), read_as);
    plan.with(scanned_state(s, plan));
    plan.with(std::make_shared<MaterialParticipant>(binding));
    return files_first(s, "physics.material.define", a, std::move(plan), [binding, rel, values, surface](Session& to, const scene::Result& step) {
        if (!step.ok) return CommandResult::fail(step.reason);
        // a new document has its id after the scan: the running world takes it now
        if (binding->id == 0) {
            binding->id = id_of(to, rel);
            if (binding->id != 0) ph::bind_material(binding->id, values);
        }
        to.touch("assets");
        Value out = material_value(binding->id, rel, values, surface);
        out.set("undo", Value(true));
        return CommandResult::success(std::move(out));
    });
}

// Removes a physics material document; a collider that still names it collides with the default material and says so.
CommandResult material_remove(Session& s, const CommandArgs& a) {
    std::string rel, error;
    if (!material_path(a, rel, error)) return CommandResult::fail(error);
    std::string full;
    if (!project_path(s, "path", rel, full, error)) return CommandResult::fail(error);
    if (!platform::exists(full)) return CommandResult::fail("no physics material " + rel);
    const std::uint64_t id = id_of(s, rel);
    auto binding = std::make_shared<Binding>();
    binding->id = id;
    ph::MaterialValues values;
    std::string surface, text;
    if (platform::read_text(full, text) && ph::parse_physics_material(text, values, surface, error)) binding->before = values;
    FilePlan plan("Remove Physics Material " + rel);
    plan.remove(rel);
    plan.with(scanned_state(s, plan));
    plan.with(std::make_shared<MaterialParticipant>(binding));
    return files_first(s, "physics.material.remove", a, std::move(plan), [rel, id](Session& to, const scene::Result& step) {
        if (!step.ok) return CommandResult::fail(step.reason);
        to.touch("assets");
        return CommandResult::success(Value(Object{{"path", Value(rel)}, {"id", Value(hex_id(id))}, {"removed", Value(true)}, {"undo", Value(true)}}));
    });
}

CommandResult material_list(Session& s, const CommandArgs&) {
    Array list;
    for (const ph::ProjectMaterial& m : ph::project_materials(*s.project())) {
        Value v = material_value(m.id, "assets/" + m.path, m.values, m.surface);
        if (!m.error.empty()) v.set("error", Value(m.error));
        list.push_back(std::move(v));
    }
    return CommandResult::success(Value(Object{{"materials", Value(std::move(list))}}));
}

bool read_v3(const Value* v, schema::Vec3& out) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() != 3) return false;
    for (const Value& c : v->as_array()) if (!c.is_number() || !std::isfinite(c.as_double())) return false;
    out = {static_cast<float>(v->as_array()[0].as_double()), static_cast<float>(v->as_array()[1].as_double()), static_cast<float>(v->as_array()[2].as_double())};
    return true;
}

std::string path_of(Session& s, std::uint64_t id) {
    if (id == 0 || s.assets() == nullptr) return {};
    const auto manifest = s.assets()->manifest_snapshot();
    const assets::ManifestEntry* e = manifest != nullptr ? manifest->find(assets::AssetId{id}) : nullptr;
    return e != nullptr ? "assets/" + e->path : std::string();
}

// The material under a point (a ray straight down from it) or along a ray, in the scene as physics sees it.
CommandResult material_at(Session& s, const CommandArgs& a) {
    schema::Vec3 origin{}, direction{0, -1, 0};
    const bool ray = a.get("origin") != nullptr;
    if (ray ? !read_v3(a.get("origin"), origin) || !read_v3(a.get("direction"), direction) : !read_v3(a.get("point"), origin))
        return CommandResult::fail("point [x, y, z], or origin and direction [x, y, z]");
    if (!ray) origin.y += 0.01f;
    DocumentWorld bake;
    std::string error;
    if (!bake.build(s, error)) return CommandResult::fail(error);
    ph::sync(bake.world);
    ph::Hit h;
    if (!ph::raycast(bake.world, origin, direction, static_cast<float>(a.num("distance", 1000)), h)) return CommandResult::success(Value(Object{{"hit", Value(false)}}));
    const ph::MaterialAt m = ph::material_of(bake.world, h);
    const std::string surface(schema::intern_text(m.values.surface));
    Value out = material_value(m.material, path_of(s, m.material), m.values, surface);
    out.set("hit", Value(true));
    out.set("entity", Value(bake.local(h.entity)));
    out.set("point", Value(Array{Value(static_cast<double>(h.point.x)), Value(static_cast<double>(h.point.y)), Value(static_cast<double>(h.point.z))}));
    if (ph::is_terrain_hit(bake.world, h)) {
        const ph::TerrainMaterials t = ph::terrain_materials(bake.world, static_cast<double>(h.point.x), static_cast<double>(h.point.z));
        Array blend;
        for (std::uint32_t i = 0; i < t.count; ++i) {
            const ph::MaterialValues v = ph::material_values(t.material[i]);
            Value b = material_value(t.material[i], path_of(s, t.material[i]), v, schema::intern_text(v.surface));
            b.set("weight", Value(static_cast<double>(t.weight[i])));
            blend.push_back(std::move(b));
        }
        out.set("terrain", Value(std::move(blend)));
    }
    return CommandResult::success(std::move(out));
}

struct Migration { ph::MaterialMigration made; std::string error; };

CommandResult migration_value(const ph::MaterialMigration& m, bool dry_run) {
    Array materials, documents, overrides, issues;
    for (const ph::MigratedMaterial& x : m.materials)
        materials.push_back(Value(Object{{"id", Value(hex_id(x.id))}, {"path", Value("assets/" + x.path)}, {"friction", Value(static_cast<double>(x.friction))},
                                         {"restitution", Value(static_cast<double>(x.restitution))}, {"existed", Value(x.existed)}}));
    for (const std::string& d : m.documents) documents.emplace_back(d);
    for (const std::string& o : m.overrides) overrides.emplace_back(o);
    for (const std::string& i : m.issues) issues.emplace_back(i);
    return CommandResult::success(Value(Object{{"dry_run", Value(dry_run)}, {"materials", Value(std::move(materials))}, {"documents", Value(std::move(documents))},
                                               {"overrides", Value(std::move(overrides))}, {"issues", Value(std::move(issues))}}));
}

// What the migration did, once the open scenes are read again from the files it wrote.
CommandResult migrated(Session& s, const CommandArgs& a, const std::shared_ptr<Migration>& run, bool dry_run) {
    if (!run->error.empty()) return CommandResult::fail(run->error);
    if (dry_run) return migration_value(run->made, true);
    std::vector<std::string> open;
    for (const auto& d : s.documents()) {
        if (d->dirty) run->made.issues.push_back(d->name + ": edited while the migration ran, so its open version stays: its save asks which one to keep");
        else open.push_back(d->name);
    }
    return reloaded_first(s, "physics.material.migrate", a, std::move(open), [run](Session& to, const ReloadsRefused& refused) {
        for (const auto& [name, why] : refused) run->made.issues.push_back(name + ": " + why);
        to.material_migration_offered = false;
        to.touch("assets");
        return migration_value(run->made, false);
    });
}

// The project migration: one document per distinct friction and restitution pair under the id the load ladder derived, every
// document saved at the current format; the open scenes are read again from the files it wrote.
CommandResult material_migrate(Session& s, const CommandArgs& a) {
    const bool dry_run = a.flag("dry_run");
    if (!dry_run)
        for (const auto& d : s.documents())
            if (d->dirty) return CommandResult::fail(d->name + " has unsaved changes: save or revert it before the migration");
    const auto run = std::make_shared<Migration>();
    const auto look = [run, dry_run, root = s.project()->resolved_root(), &s] {
        std::string& error = run->error;
        scene::Project own;
        assets::Database* const db = s.assets();
        assets::Manifest manifest;
        std::string path;
        if (!own.open(root, error)) return;
        if (db != nullptr) manifest = *db->manifest_snapshot();
        else if (!own.below(own.folder(), "assets.manifest.json", path, error)) return;
        else if (platform::exists(path) && !manifest.load(path)) { error = path + " does not load"; return; }
        if (!ph::migrate_project_materials(own, manifest, dry_run, run->made, error) || dry_run || db == nullptr) return;
        std::vector<assets::ManifestEntry> fresh;
        for (const ph::MigratedMaterial& x : run->made.materials) if (const assets::ManifestEntry* const e = manifest.find(assets::AssetId{x.id}); !x.existed && e != nullptr) fresh.push_back(*e);
        { const auto hold = s.asset_lock(); db->put_entries(fresh); }
        (void)settle_files(s, true, error);
    };
    return looked_first(s, "physics.material.migrate", a, "Migrate the physics materials", look, [run, dry_run, a](Session& to) { return migrated(to, a, run, dry_run); });
}

constexpr CommandParam kDefine[] = {{"path", "string", "the document under the project (assets/.../<name>.physicsmaterial.json)", false},
                                    {"name", "string", "without a path: assets/physics/materials/<name>.physicsmaterial.json", false},
                                    {"surface", "string", "the surface name the surface table plays (metal, wood, grass ...); empty: the table's default", false},
                                    {"friction", "number", "0 to 10, combined as the square root of the product (a new document: 0.5)", false},
                                    {"restitution", "number", "0 to 1, the larger of the two applies (a new document: 0)", false}};
constexpr CommandParam kRemove[] = {{"path", "string", "the document under the project", false}, {"name", "string", "without a path: assets/physics/materials/<name>.physicsmaterial.json", false}};
constexpr CommandParam kAt[] = {{"point", "array", "[x, y, z]: the material straight below it", false}, {"origin", "array", "[x, y, z] of a ray", false},
                                {"direction", "array", "[x, y, z] of the ray", false}, {"distance", "number", "the ray's length (default 1000)", false}};
constexpr CommandParam kMigrate[] = {{"dry_run", "bool", "lists what it would write and writes nothing", false}};

}  // namespace

void link_physics_material_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("physics.material.define", "Define Physics Material", "Physics", "", "writes a physics material document (surface, friction, restitution), keeping what the call leaves out; a running world binds it at once", kDefine, &material_define, true, false, true, None);
JAGE_EDITOR_COMMAND("physics.material.remove", "Remove Physics Material", "Physics", "", "removes a physics material document; colliders that name it collide with the default material", kRemove, &material_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("physics.material.list", "Physics Materials", "Physics", "", "the project's physics materials: id, path, surface, friction, restitution and the reason a document is refused", {}, &material_list, true, false, false, None);
JAGE_EDITOR_COMMAND("physics.material.at", "Physics Material At", "Physics", "", "the physics material and surface under a point or along a ray in the scene as physics sees it, with the terrain's blend on terrain", kAt, &material_at, true, true, false, None);
JAGE_EDITOR_COMMAND("physics.material.migrate", "Migrate Physics Materials", "Physics", "", "writes one physics material per distinct friction and restitution pair the colliders had, under the id the scene format 4 step derived, and saves every document at the current format (dry_run lists it)", kMigrate, &material_migrate, true, false, false, None);
