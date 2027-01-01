#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/mesh.hpp"

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"

namespace jage::streaming { class WorldIndex; }

namespace jage::renderer {

// Binds a sprite, an atlas id or a Single texture's id with its page and every sprite of it (sprite_assets.hpp): a built client's
// from its sprite table, a project's derived for `profile` (empty: sprite_bind_profile); the id for `owner`, the rest for the scenes.
[[nodiscard]] bool bind_sprite_asset(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, std::string_view profile = {}, Renderer::AssetOwner owner = Renderer::AssetOwner::Caller);

// Procedural meshes with normals, tangents, uvs and colours
[[nodiscard]] assets::MeshPrimitive make_cube(float size);
[[nodiscard]] assets::MeshPrimitive make_sphere(float radius, std::uint32_t segments, std::uint32_t rings);
[[nodiscard]] assets::MeshPrimitive make_plane(float size, std::uint32_t subdivisions);
[[nodiscard]] std::vector<std::uint8_t> make_checker(std::uint32_t size, std::uint32_t cells);  // RGBA8

// two RGBA8 images: mean absolute difference over the colour channels, the largest, and the share over `threshold`
struct ImageDifference { double mean = 0; std::uint32_t max = 0; double over = 0; };
[[nodiscard]] ImageDifference image_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t threshold);
// the pixels of the error colour, magenta (sRGB 255, 0, 255 within five levels)
[[nodiscard]] std::size_t count_magenta(std::span<const std::uint8_t> rgba);

// Loads a volume profile (a .volume.json file), adds a global Volume entity using it and turns post-processing on for every camera.
[[nodiscard]] bool add_global_volume(Renderer& renderer, ecs::World& world, std::string_view path, std::string& error);

// What a binding reads on the calling thread: everything, nothing where the renderer's awaiter reads it off the frame (LeaveAwaited), or
// what a playing world's ticks read, its effects and their shapes (LeaveDrawn); manual 15, "Assets code names".
enum class BindReads : std::uint8_t { All, LeaveAwaited, LeaveDrawn };
struct DrawBindings {
    bool loaded = false;
    std::vector<std::string> missing;
};
[[nodiscard]] bool bind_project_assets(Renderer& renderer, const scene::Project& project, const scene::Document& doc, std::string& error, const RenderSettings* settings = nullptr, Renderer::AssetOwner owner = Renderer::AssetOwner::Caller, assets::AssetRequester requester = {}, BindReads reads = BindReads::All, DrawBindings* draws = nullptr);
// The same from an open asset database (the editor's, with imports not yet saved to the index on disk).
[[nodiscard]] bool bind_project_assets(Renderer& renderer, const scene::Project& project, assets::Database& db, const scene::Document& doc, std::string& error, const RenderSettings* settings = nullptr, Renderer::AssetOwner owner = Renderer::AssetOwner::Caller, assets::AssetRequester requester = {}, BindReads reads = BindReads::All, DrawBindings* draws = nullptr);
// Total bind_project_assets calls in this process (tests pin one bind per scene activation).
[[nodiscard]] std::uint64_t project_asset_bind_count() noexcept;
// Subsystems whose own assets a document names (the VFX particle assets): bind_project_assets hands each the document, and binds the
// renderer assets of the documents it returns (an asset's emitters, `label` its path) in the same call. False names a failure in `error`.
struct SinkDocument {
    std::string label;
    scene::Document document;
    std::vector<std::uint64_t> textures;         // asset ids bound by id (bind_asset_texture), owned by owner_asset with the binding's owner
    std::vector<std::uint64_t> linear_textures;  // asset ids bound linear when their import leaves sRGB unset (normal and six-way maps)
    std::uint64_t owner_asset = 0;
};
using DocumentAssetSink = bool (*)(assets::Database& db, const scene::Document& doc, std::vector<SinkDocument>& bind_too, std::string& error);
// The same sink for a document read beside the frame; the assets of `bind_too` follow on the frame thread.
struct DocumentSinkBeside {
    bool (*names)(std::string_view component) = nullptr;  // whether a component of that type can name the sink's assets
    // On the frame thread: the word that what `doc` names comes, kept until its read ended; it holds while `asker` does not rest.
    std::shared_ptr<const void> (*expect)(const scene::Document& doc, const std::shared_ptr<const DocumentAsker>& asker) = nullptr;
    // On any thread: the sink itself, with the same word in `expected` for what it finds.
    bool (*read)(assets::Database& db, const scene::Document& doc, std::vector<SinkDocument>& bind_too, const std::shared_ptr<const DocumentAsker>& asker,
                 std::vector<std::shared_ptr<const void>>& expected, std::string& error) = nullptr;
};
void register_document_asset_sink(DocumentAssetSink sink, DocumentSinkBeside beside = {});  // static initialisation
[[nodiscard]] std::vector<DocumentSinkBeside> document_sinks_beside();
// The components of `src` with an asset no row asks for: cloth, volumes, probes, camera targets and impostors, with `shapes` the
// particle shapes, with `sinks` what the document sinks read; without entities when it has none.
[[nodiscard]] std::shared_ptr<scene::Document> extra_document(const scene::Document& src, bool shapes, bool sinks);
// Binds every material asset and volume profile of the project, referenced by a scene or not (jage build's shader census), less those the build leaves out; false names the materials that did not bind.
[[nodiscard]] bool bind_material_assets(Renderer& renderer, scene::Project& project, std::string& error, std::string_view profile_name = {}, const scene::LeftOutFiles& left_out = {}, bool only_reads = false);  // only_reads: nothing below the project is written
// Sorted canonical 16-hex material keys from a v6 WorldIndex Section 8 (FlippedMaterials).
[[nodiscard]] std::vector<std::string> world_index_flipped_materials(const streaming::WorldIndex& index);
// The cells and doors of a world index: each graph chunk's bounds a cell, each door between them a portal, a door to a grid cell
// one to the outside, portal k the index's k-th door (manual 15, "Cells and portals"); a renderer takes it with set_occlusion_graph.
[[nodiscard]] OcclusionGraph world_index_occlusion_graph(const streaming::WorldIndex& index);
// Sorted canonical 16-hex material keys drawn under det < 0 in a single document, its prefabs from `prefabs` or else from the project's files.
[[nodiscard]] std::vector<std::string> collect_document_flipped_materials(scene::Project& project, const scene::Document& doc, const scene::PrefabLoader* prefabs = nullptr);
// Project keys drawn under det < 0, including the fallback for a missing world material.
// `go_on` is asked before each document; false ends the walk with what it has.
[[nodiscard]] std::vector<std::string> collect_project_flipped_materials(scene::Project& project, assets::Database& db, std::string_view profile_name = {}, std::vector<std::string>* warnings = nullptr,
                                                                         const std::function<bool()>& go_on = {});
// The same beside everything else: one background job with a project and a database of its own, which outlives its owner.
class FlippedScan {
public:
    [[nodiscard]] static std::shared_ptr<FlippedScan> start(std::string folder, std::string profile = {});
    [[nodiscard]] const std::string& folder() const noexcept { return folder_; }
    [[nodiscard]] bool done() const noexcept { return done_.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::string> take() { return std::move(keys_); }  // once done
    void stop() noexcept { stopped_.store(true, std::memory_order_release); }     // ends before the next document
    static void hold_for_test(bool on) noexcept;  // a test's fault: while on, a scan waits before each document

private:
    void run();
    std::string folder_, profile_;
    std::vector<std::string> keys_;
    std::atomic<bool> done_{false}, stopped_{false};
};
// project.json build.shader_census as the renderer's census takes it: the keyword sets; members it does not read are the build's.
[[nodiscard]] ShaderCensus shader_census_from_json(const core::json::Value& project_settings);
// The census components the content holds (manual 28, "Sets the content does not hold"); content it cannot read makes it unknown, with the reason.
// `left_out`: what the build leaves out and the scan passes over. `assemblies`, `modules`: the code the run loads; a native module is unknown always.
void scan_census_content(scene::Project& project, ShaderCensus& census, const scene::LeftOutFiles& left_out = {}, std::span<const std::string> assemblies = {},
                         std::span<const std::string> engine_code_roots = {}, std::span<const std::string> modules = {});
// The census of a machine that compiles as it plays: where a tier has the clipmap and the content can have dynamic GI, the forms of its scenes without it too; every light form down to the leanest.
std::size_t census_every_scene(Renderer& renderer, const RenderSettings& settings, ShaderCensus census);
// An engine C# facade that adds census components a game's source need not name.
struct CensusFacade {
    std::string_view facade;
    std::vector<std::string_view> components;
};
[[nodiscard]] const std::vector<CensusFacade>& census_facades();
// Loads a texture asset of the project by its id into the texture store under its path, where a global or a runtime
// material samples it; the path, empty with `error` when it did not load.
[[nodiscard]] std::string bind_texture_asset(Renderer& renderer, const std::string& project_folder, std::uint64_t id, std::string& error, assets::AssetRequester requester = {});
// pin false: the texture is the caller's to own (own_asset_textures), freed with that asset; true: never released
[[nodiscard]] std::string bind_texture_asset(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, assets::AssetRequester requester = {}, bool pin = true, bool default_linear = false, bool* by_path_refused = nullptr);
// Project texture loaders backed by an open assets::Database (path, AssetId, guid:, model textures, .texture assets, import settings).
struct ProjectTextureLoaders {
    MaterialTextureLoader load;
    MaterialTextureAssetLoader load_asset;
    MaterialTextureImportLoader load_import;
};
[[nodiscard]] ProjectTextureLoaders project_texture_loaders(assets::Database& db, Renderer& renderer);
[[nodiscard]] ProjectTextureLoaders project_texture_loaders(assets::Database& db);  // any thread: no render texture's alias resolves

}  // namespace jage::renderer
