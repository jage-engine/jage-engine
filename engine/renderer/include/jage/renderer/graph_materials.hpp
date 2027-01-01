#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/material.hpp"

// Shader graph materials (manual chapter 21, "Graph materials"): shader name "ShaderGraph:<source hash>".
namespace jage::assets { class Manifest; }

namespace jage::renderer {

// The record of a graph material: the flags and render state of its surface options.
[[nodiscard]] GpuMaterial graph_material_record(const shadergraph::MaterialOptions& o);

// A terrain surface material's graph, loaded and generated for one domain on any thread; `options.keywords` are the values it holds for.
struct PreparedTerrainGraph {
    std::string reference;
    shadergraph::Graph graph;
    shadergraph::GenerateOptions options;
    shadergraph::GeneratedShader generated;
    std::string generated_path;  // empty: not written, the material's call writes it
};

// `material` is the asset JSON; `load_import` gives 2D textures their import settings; `issues` names fallbacks. `prepared` spares the
// generation while its keywords are the ones the material gets.
[[nodiscard]] std::uint32_t add_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const shadergraph::Graph& graph, std::string_view graph_reference,
                                               const core::json::Value& material, const MaterialTextureLoader& load, const shadergraph::GenerateOptions& options, std::vector<std::string>& issues,
                                               const MaterialTextureImportLoader& load_import = {}, GraphMaterialLayout* layout = nullptr, const MaterialAssetMissing& on_missing = {},
                                               const GpuMaterial* base_record = nullptr, std::span<const GpuTerrainLayer> terrain_layers = {}, std::uint32_t window_hint = MaterialStore::kAnyWindow, const MaterialTextureAssetLoader& load_asset = {},
                                               const PreparedTerrainGraph* prepared = nullptr);

// Maps the id (16 hex) and legacy_id of each manifest entry to its file path under `assets_dir` for guid: graph references. Without the
// entries whose file name says picture, model, sound, film or font: no graph and no shader text.
[[nodiscard]] GraphGuidMap graph_guid_map(const assets::Manifest& manifest, std::string_view assets_dir);
// The picture a graph's material names by `reference`, from `file`, with the pixels its import makes.
[[nodiscard]] bool read_graph_picture(const GraphGuidMap& project, std::string_view reference, const std::string& file, assets::Image& out, std::string& error);
// The map of the assets.manifest.json beside `assets_dir` (in its parent folder), empty when none exists. One for the process, any thread:
// the manifest is read again only once its file changed, or each time where the file's times cannot show that (platform::read_holds).
[[nodiscard]] std::shared_ptr<const GraphGuidMap> project_graph_guids(std::string_view assets_dir);
[[nodiscard]] std::uint64_t project_graph_guids_read() noexcept;  // tests: how many manifests it read
[[nodiscard]] std::uint64_t graph_guid_maps_built() noexcept;  // tests: includes snapshot builds
// As the scene loaders read it: "graph" names a file below `assets_dir`; the default material when it does not load.
[[nodiscard]] std::uint32_t load_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const core::json::Value& material, std::string_view assets_dir, const MaterialTextureLoader& load, std::vector<std::string>& issues,
                                                const MaterialTextureImportLoader& load_import = {}, GraphMaterialLayout* layout = nullptr, const MaterialAssetMissing& on_missing = {}, std::uint32_t window_hint = MaterialStore::kAnyWindow, const MaterialTextureAssetLoader& load_asset = {},
                                                std::shared_ptr<const GraphGuidMap> guids = {});
// Any thread: the graph of a terrain surface hook material for `domain` (Terrain or TerrainHoles), with MaterialStore::global_keywords as the
// frame thread read them. False when the material or its graph does not load; a graph that does not generate is the material's call to report.
[[nodiscard]] bool prepare_terrain_graph(const core::json::Value& material, std::string_view assets_dir, shadergraph::ShaderDomain domain, const std::map<std::string, int, std::less<>>& global_keywords,
                                         std::shared_ptr<const GraphGuidMap> guids, PreparedTerrainGraph& out, std::string& error);
// The material over it, merging `base_record` and `terrain_layers`: reads no graph.
[[nodiscard]] bool load_terrain_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const core::json::Value& material, const PreparedTerrainGraph& prepared, std::string_view assets_dir,
                                               const MaterialTextureLoader& load, const GpuMaterial& base_record, std::span<const GpuTerrainLayer> terrain_layers, std::uint32_t& out_index, std::string& error,
                                               const MaterialTextureImportLoader& load_import = {});
// Both at once.
[[nodiscard]] bool load_terrain_graph_material(MaterialStore& materials, TextureStore& textures, std::string_view key, const core::json::Value& material, std::string_view assets_dir,
                                               const MaterialTextureLoader& load, shadergraph::ShaderDomain domain, const GpuMaterial& base_record, std::span<const GpuTerrainLayer> terrain_layers,
                                               std::uint32_t& out_index, std::string& error, const MaterialTextureImportLoader& load_import = {}, std::shared_ptr<const GraphGuidMap> guids = {});
// Writes the values and tilings of `material` into the block of the record at `index`, recorded with `layout`: no graph load, no generation.
bool update_graph_material_values(MaterialStore& materials, std::uint32_t index, const shadergraph::Graph& graph, const core::json::Value& material, const GraphMaterialLayout& layout);
// The files a graph material reads as 2D textures: its own entries, else the properties' defaults. What a job decodes ahead of the frame.
[[nodiscard]] std::vector<std::string> graph_texture_references(const shadergraph::Graph& graph, const core::json::Value& material);
// true when a material asset JSON is a shader graph material (shader "ShaderGraph")
[[nodiscard]] bool is_graph_material(const core::json::Value& material);
// What a material asset's JSON is, the one rule of the scene bind and the streamed reader: a shader graph material by its
// shader alone (a "format" member is not asked for), else a plain material by its "format" "jage-material", else none.
enum class MaterialJsonKind : std::uint8_t { None, Graph, Plain };
[[nodiscard]] MaterialJsonKind material_json_kind(const core::json::Value& material);
struct GraphTextureBinding {
    std::string reference;
    bool srgb = true;
    bool srgb_given = false;
    shadergraph::TextureDefault texture_default = shadergraph::TextureDefault::White;
    bool linear = false;
};
// Non-global 2D texture references of a shader graph material in bind order, with the graph's default colour space.
[[nodiscard]] std::vector<GraphTextureBinding> graph_material_textures(const core::json::Value& material, std::string_view assets_dir);
// A refused graph reference reads as a missing file.
[[nodiscard]] bool resolve_material_graph_path(std::string_view assets_dir, std::string_view reference, std::string& path, std::string& error);

// Two-phase off-frame shader graph preparation (manual 21, "Graph materials"): load and generate off the frame, commit on the render thread.
struct PreparedGraphTextureSlot {
    std::string property;
    std::string reference;
    bool srgb = true;
    bool srgb_given = false;
    shadergraph::TextureDefault texture_default = shadergraph::TextureDefault::White;
    bool linear = false;
    shadergraph::PropertyType type = shadergraph::PropertyType::Texture2D;
};
struct PreparedGraphMaterial {
    std::string key;
    std::string graph_reference;
    std::string assets_dir;
    core::json::Value material;
    std::shared_ptr<GraphMaterialSource> source;
    shadergraph::GenerateOptions options;
    shadergraph::GeneratedShader generated;
    std::string generated_path;
    std::vector<std::string> global_keywords;
    std::vector<MaterialStore::KeywordDomain> domains;
    std::vector<PreparedGraphTextureSlot> textures;
    std::vector<std::string> issues;
    std::vector<std::string> files;  // the graph, its sub-graphs and includes, below the assets folder
    bool ok = false;
    core::MemoryShare held = core::MemoryShare(graph_material_bytes());  // the material's text and the generated shader
};
[[nodiscard]] bool prepare_graph_material(
    std::string_view key,
    const core::json::Value& material,
    std::string_view assets_dir,
    const std::function<int(std::string_view, int)>& global_keyword,
    PreparedGraphMaterial& out,
    const MaterialAssetMissing& on_missing = {},
    std::shared_ptr<const GraphGuidMap> guids = {},
    const GraphMaterialSource* known = nullptr);
[[nodiscard]] std::uint32_t commit_graph_material(
    MaterialStore& materials,
    TextureStore& textures,
    const PreparedGraphMaterial& prepared,
    const MaterialTextureLoader& load,
    std::vector<std::string>& issues,
    const MaterialTextureImportLoader& load_import = {},
    GraphMaterialLayout* layout = nullptr,
    const MaterialAssetMissing& on_missing = {},
    const MaterialTextureAssetLoader& load_asset = {});

// A shader by the name code finds it (Shader.Find) or by its library name. `name` is the name it goes by: the one code finds it by where it has one.
struct ShaderByName {
    std::string_view name;
    std::string_view library;  // the library shader
};
[[nodiscard]] bool find_shader(std::string_view name, ShaderByName& out);

// The menu name and the asset path stay separate. The table is read before script entry.
[[nodiscard]] std::string graph_menu_name(const shadergraph::Graph& graph);
struct ProjectShaders {
    struct Entry {
        std::string reference;
        std::shared_ptr<const GraphMaterialSource> source;
        bool included = true;
    };
    std::map<std::string, Entry, std::less<>> graphs;
    std::map<std::string, std::string, std::less<>> omitted;
    [[nodiscard]] const Entry* find(std::string_view name) const noexcept JAGE_LIFETIMEBOUND {
        const auto it = graphs.find(name);
        return it == graphs.end() ? nullptr : &it->second;
    }
    [[nodiscard]] std::string warning(std::string_view name) const;
};

}  // namespace jage::renderer
