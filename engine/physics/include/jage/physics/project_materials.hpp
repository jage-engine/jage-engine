#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jage/physics/physics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets { class Manifest; }
namespace jage::scene { class Project; }

// Physics materials of a project's manifest (manual 35, "Physics materials"): jage::physics_assets, beside the collider meshes.
namespace jage::physics {

struct ProjectMaterial {
    std::uint64_t id = 0;
    std::string path;        // relative to assets/
    MaterialValues values;
    std::string surface;
    std::string error;       // why the document was refused; empty when it reads
};
// Every *.physicsmaterial.json the manifest lists, read and checked, by path.
[[nodiscard]] std::vector<ProjectMaterial> project_materials(const scene::Project& project);
// Reads the manifest's list and each document of it on any thread, so the project's next load reads none that stands unchanged.
void read_materials_ahead(const scene::Project& project);
// bind_material for each of them; `problems` names each document refused. The count bound.
std::size_t bind_project_materials(const scene::Project& project, std::vector<std::string>& problems);
// A binder for set_material_binder: the manifest's document of the id, read and bound; false when the project has none.
[[nodiscard]] std::function<bool(std::uint64_t)> project_material_binder(const scene::Project& project);
// Both for a project a process opens: every document bound, each one refused an Error, and the binder set.
void use_project_materials(const scene::Project& project);
// The values of `id` as a bake resolves them: bound already, else the project's document, else the default with `found` false.
[[nodiscard]] MaterialValues resolve_project_material(const scene::Project& project, std::uint64_t id, bool& found);

// The project migration (manual 35, "Collider migration"): one material document per distinct friction and restitution pair under its
// derived id, entries before files, every document saved at the current format; a dry run writes nothing.
struct MigratedMaterial { std::uint64_t id = 0; std::string path; float friction = 0.5f, restitution = 0; bool existed = false; };
struct MaterialMigration {
    std::vector<MigratedMaterial> materials;  // by path
    std::vector<std::string> documents;       // saved (or to be saved) at the current format
    std::vector<std::string> overrides;       // one-sided overrides resolved against their prefab: "<document> <entity> <path>"
    std::vector<std::string> issues;
};
[[nodiscard]] bool migrate_project_materials(const scene::Project& project, assets::Manifest& manifest, bool dry_run, MaterialMigration& out, std::string& error);
// Whether a document of the project still holds a Collider friction or restitution (a component or a prefab override) that the load
// ladder turns into a material in memory only: the editor offers the migration, `jage build` refuses the project. Reads every object file, false once `stop` is.
[[nodiscard]] bool project_needs_material_migration(const scene::Project& project, const std::atomic<bool>* stop = nullptr);

}  // namespace jage::physics

JAGE_FP_STRICT_END
