#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/hlod.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

// Far-field proxies in projects and tests (manual chapter 15, "Far-field proxies"): the scene bake, its files, the test scene.
namespace jage::renderer {

[[nodiscard]] assets::HlodSettings hlod_settings(const RenderSettings& settings) noexcept;

// A member part of the bake: its source (a distinct lowest LOD with its material), world matrix and flags.
struct HlodPart {
    std::uint32_t source = 0;
    assets::Mat4 world;
    std::uint32_t layers = 1;
    bool casts = true, geometry = true, receive_shadows = true;
    std::uint64_t stable = 0;  // its entity's stable id (0: none): the runtime finds the member by it
};
// A cell to bake: its address, its member parts in canonical order (indices into the parts) and their digest.
struct HlodCellPlan {
    std::int32_t x = 0, z = 0;
    std::vector<std::uint32_t> parts;
    core::Sha256 digest;
};
// The cells of the parts, ordered by x then z, each digest over the version, the settings and every member's source digest,
// matrix, flags and stable id, so that the order the parts come in does not matter.
[[nodiscard]] std::vector<HlodCellPlan> plan_hlod_cells(std::span<const HlodPart> parts, std::span<const core::Sha256> source_digests, const assets::HlodSettings& settings);
// Bakes the plans on the job system (sources sampled once each, cells in parallel); `out` in plan order, `ms` each cell's time.
[[nodiscard]] bool bake_hlod_plans(std::span<const assets::ImpostorPart> sources, std::span<const HlodPart> parts, std::span<const HlodCellPlan> plans, const assets::HlodSettings& settings, std::vector<assets::HlodProxy>& out, std::vector<double>& ms, std::string& error);

// One cell of a scene bake and the bake: what it read, what it baked, what it kept from the last bake and removed.
struct ProjectHlodCell {
    std::int32_t x = 0, z = 0;
    core::Sha256 digest;
    std::uint32_t members = 0, triangles = 0;
    std::uint64_t source_triangles = 0;
    float max_error = 0;
    bool baked = false;  // false: the file of the last bake has this digest and stays
    double bake_ms = 0;
};
struct ProjectHlodBake {
    std::string folder;  // scenes/<scene>/hlod
    assets::HlodSettings settings;
    std::vector<ProjectHlodCell> cells;
    std::uint32_t static_parts = 0, kept_sources = 0, sources = 0, removed = 0;  // member parts, static parts whose material no proxy takes, distinct sources, files of cells no longer there
    double read_ms = 0, bake_ms = 0;
    std::vector<std::string> issues;
};
// The scene's folder of baked proxies: <scene directory>/hlod (index.json and c<x>_<z>.jagehlod), checked below the project now.
[[nodiscard]] bool hlod_folder(const scene::Project& project, std::string_view scene, std::string& folder, std::string& error);
// Bakes the static renderers of a document (prefabs expanded) into `folder`, rebaking only cells whose digest changed; a failed bake
// writes nothing. With `root` (the folder's project) the kept cells are read through it.
[[nodiscard]] bool bake_scene_hlod(assets::Database& db, const scene::Document& expanded, std::string_view folder, const RenderSettings& settings, ProjectHlodBake& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// A world's bake (manual 15, "Streamed far-field sets"): per chunk its static renderers into <world>/hlod/<chunk>/, each index.json
// naming the chunk directory's SHA-256 it was baked from; sources and decoded maps shared by every chunk.
struct WorldHlodBake {
    std::string folder;  // <world directory>/hlod
    assets::HlodSettings settings;
    std::uint32_t chunks = 0, chunks_written = 0, cells = 0, cells_baked = 0, removed = 0, static_parts = 0, kept_sources = 0, sources = 0;
    std::uint64_t triangles = 0, source_triangles = 0, bytes = 0;
    double read_ms = 0, sample_ms = 0, bake_ms = 0, write_ms = 0;
    std::vector<std::string> issues;
};
[[nodiscard]] bool bake_world_hlod(assets::Database& db, const scene::Project& project, std::string_view world, const RenderSettings& settings, WorldHlodBake& out, std::string& error);
// Bakes plans whose sources are sampled already (assets::prepare_hlod_source); `out` in plan order, `ms` each cell's time.
[[nodiscard]] bool bake_prepared_hlod_plans(std::span<const assets::HlodSource> sources, std::span<const HlodPart> parts, std::span<const HlodCellPlan> plans, const assets::HlodSettings& settings, std::vector<assets::HlodProxy>& out, std::vector<double>& ms, std::string& error);
// Reads a scene's baked proxies (the index, then each cell file against its index entry); an absent index is no proxies.
// With `root` (the folder's project) the index and each cell are read through it.
[[nodiscard]] bool load_scene_hlod(std::string_view folder, std::vector<assets::HlodProxy>& out, std::string& error, const platform::ResolvedRoot* root = nullptr);

}  // namespace jage::renderer
