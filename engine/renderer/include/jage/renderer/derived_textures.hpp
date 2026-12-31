#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/sha256.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/scene/document.hpp"
#include "jage/shadergraph/graph.hpp"

// Material textures at bind from the project's derivations (manual 10, "Textures at bind").
namespace jage::renderer {

// One plan/bind role, colour-space and channel resolver shared by every planner and every binder (manual 10).
struct MaterialTextureSpec {
    assets::TextureRole role = assets::TextureRole::Color;
    bool srgb = true;
    bool rgb_normal = false;
    bool narrow_height = false;
    int min_channels = 4;
};
[[nodiscard]] MaterialTextureSpec resolve_material_texture_spec(
    MaterialFamily family,
    std::string_view property,
    const MaterialTextureImport* imp,
    std::optional<bool> explicit_srgb = std::nullopt,
    bool is_graph = false,
    shadergraph::TextureDefault graph_default = shadergraph::TextureDefault::White,
    bool graph_linear = false) noexcept;

// The form a binding reads a texture in (Normal, Height or Color): the build plans it and every bind asks for it (manual 10).
struct TextureBinding {
    assets::TextureRole role = assets::TextureRole::Color;
    bool rgb_normal = false;
};
[[nodiscard]] TextureBinding texture_binding(assets::TextureRole import_role, bool rgb_normal, bool narrow_height = false) noexcept;
[[nodiscard]] TextureBinding texture_binding(const MaterialTextureSpec& spec) noexcept;

// The default texture profile whose format rows a desktop bind takes.
inline constexpr const char* kBindTextureProfile = "desktop";

// True when `profile` has a decided block-compressed texture format: desktop, low, mobile-astc and mobile-etc2.
[[nodiscard]] bool profile_has_block_format(std::string_view profile) noexcept;
// The first listed texture format the device samples; with none the first listed and `decodes` (manual 28, "Texture packs").
struct TexturePackChoice {
    std::string format, table;
    bool decodes = false;
};
[[nodiscard]] TexturePackChoice choose_texture_pack(const assets::TexturePacks& packs, const rhi::Device& device);
// The texture profile of a build or runtime from its profile name and platform family.
[[nodiscard]] std::string_view bind_texture_profile(std::string_view profile, std::string_view family = "desktop") noexcept;
// Total calls to plan_derived_texture across the process (for join-frame plan-reuse measurements and tests).
[[nodiscard]] std::uint64_t derived_texture_plan_calls() noexcept;

// One material texture's derivation: where its image comes from, the key and the target.
struct DerivedTexturePlan {
    std::string reference;
    std::string asset_path;       // resolved project-relative path below assets/ (model path for model textures)
    std::string image_path;       // the import's intermediate, or the source when the import is stale or missing
    bool from_source = false;     // image_path is the source, decoded with the manifest's settings
    bool is_model_texture = false;  // true for "<model_path>#<role>:<image>"
    assets::ModelTextureRole model_role = assets::ModelTextureRole::Color;
    std::string model_file;       // the external image selected by the import, empty for embedded media
    std::string model_image;      // "<image>" or "<image>@<mq>,<rq>[,gray]"
    std::string assets_dir;       // project assets dir for thread-safe model image reads on jobs
    std::shared_ptr<const assets::Model> model;  // held model intermediate so derivation jobs never re-read it
    assets::AlphaSource alpha = assets::AlphaSource::Input;  // the source's alpha source (an intermediate has it applied)
    core::Sha256 input, key;      // the image's key (content hash, profile, importer version, settings, role) as a relaxed key, the derivation's key
    assets::TextureRole role = assets::TextureRole::Color;
    bool srgb = true;
    bool rgb_normal = false;
    assets::TextureTarget target;
    std::uint32_t width = 0, height = 0;
    std::uint64_t work_bytes = 0;  // what deriving it holds at most: the image, the float levels, the encoded chain
    [[nodiscard]] std::optional<core::Sha256> packed_key(const assets::TextureTableEntry& entry) const;
};
// The plan of a reference below the assets folder, an asset id (aliases followed), a legacy guid, or a model map ("<model>#<role>:<image>"); false for a texture file, an unknown asset or a profile without block formats.
// `rgb_normal`: a normal map read as three channels keeps z (BC7 read linear) instead of the row's two-channel BC5.
[[nodiscard]] bool plan_derived_texture(assets::Database& db, const std::string& reference, assets::TextureRole role, bool srgb, DerivedTexturePlan& out, bool rgb_normal = false, std::string_view profile = kBindTextureProfile);
// Reads the plan's image and derives through the cache (stored there); no database access, so it runs on any thread.
[[nodiscard]] bool derive_planned_texture(assets::DerivationCache& cache, const DerivedTexturePlan& plan, assets::TextureBlob& out, std::string& error);
// The profile a bind plans with: a built client's table's (empty when it has none or it does not read), else kBindTextureProfile.
[[nodiscard]] std::string built_texture_profile(assets::Database& db);
// The texture store's source over a project: the cache's derivation, or one derived now; a built client's comes from its table.
[[nodiscard]] TextureStore::DerivedSource project_derived_source(assets::Database& db, TextureStore& store, std::string_view profile = kBindTextureProfile);
// Releases any in-memory blobs held across a bind after an unwritable derivation cache warned.
void clear_unwritten_derived_blobs(TextureStore& store) noexcept;

// Diagnostics collected while planning a material's textures (unresolved references and referenced texture count).
struct MaterialTexturePlanDiagnostics {
    std::size_t texture_references = 0;
    std::vector<std::string> unresolved;
};

// The plans of the textures one material asset binds (Lit, Unlit, Particles, the large-world game, Decal and ShaderGraph).
[[nodiscard]] std::vector<DerivedTexturePlan> material_asset_texture_plans(assets::Database& db, std::string_view material_path, std::string_view profile = kBindTextureProfile, MaterialTexturePlanDiagnostics* diagnostics = nullptr);
// The plans of every material texture owned by a model (optional `material_name` filters to one material).
[[nodiscard]] std::vector<DerivedTexturePlan> model_material_texture_plans(assets::Database& db, const assets::AssetRecord& model_rec, std::string_view profile = kBindTextureProfile, std::string_view material_name = {});
// The plans of the textures a document's unbound materials bind, one per reference in the bind's order; caches per material on `store` when given.
[[nodiscard]] std::vector<DerivedTexturePlan> document_texture_plans(assets::Database& db, const scene::Document& doc, std::string_view profile = kBindTextureProfile, TextureStore* store = nullptr, const std::function<bool(std::string_view)>& material_bound = {});
struct PrederiveResult {
    std::uint32_t planned = 0, missing = 0, derived = 0, failed = 0;
    std::uint64_t peak_work_bytes = 0;  // the most work bytes in flight at once
    std::int64_t ns = 0;
    std::vector<std::string> errors;    // sorted "<asset_path>: <reason>" for every failure
};
struct PrederiveDesc {
    TextureStore* store = nullptr;  // keeps what the cache did not take
    LoadRoom* room = nullptr;       // bounds the work bytes in flight, one plan alone passes it; null: the memory that is free
    std::function<bool(std::size_t begun, std::size_t missing, std::string_view asset)> go_on = {};  // asked before each plan, one at a time on any thread; false ends the batch
};
// Derives every plan the cache lacks on the job system, each worker the next one as soon as its memory is there; nothing for a
// read-only cache, which keeps no derivation for the bind, and inline inside a job, where top-level jobs cannot run.
[[nodiscard]] PrederiveResult prederive_textures(assets::DerivationCache& cache, std::span<const DerivedTexturePlan> plans, const PrederiveDesc& desc = {});

// Uncompressed per-slice derivation for TerrainLit Texture2DArray bindings (exact byte-for-byte parity with TextureStore::add_array).
struct TerrainSlicePlan {
    std::string material_path;
    std::string array_kind;  // "splat", "normal", "mask", "control", "holes"
    std::uint32_t slice_index = 0;
    std::string reference;
    std::string asset_path;
    std::string image_path;
    bool from_source = false;
    bool is_solid = false;
    std::uint8_t solid_rgba[4]{};
    assets::AlphaSource alpha = assets::AlphaSource::Input;
    std::uint8_t channels = 4;
    std::uint32_t array_w = 0, array_h = 0;
    rhi::Format array_format = rhi::Format::RGBA8Unorm;
    bool srgb = false;
    assets::TextureRole load_role = assets::TextureRole::Color;
    assets::TextureRole mip_role = assets::TextureRole::Color;
    bool narrow_height = false;
    MaterialTextureImport import;
    assets::MipSettings mips;
    core::Sha256 key;
    std::uint64_t work_bytes = 0;
};
struct TerrainArrayPlan {
    std::string kind;
    std::uint32_t width = 0, height = 0;
    rhi::Format format = rhi::Format::RGBA8Unorm;
    std::vector<TerrainSlicePlan> slices;
};
struct TerrainMaterialPlan {
    std::string material_path;
    std::vector<TerrainArrayPlan> arrays;
    std::vector<std::string> source_paths;  // texture paths below assets/ consumed by these arrays
};
// Plans every TerrainLit array slice (and optional holes texture) of `material_path` on any profile (desktop, low, mobile).
[[nodiscard]] bool plan_terrain_material_arrays(assets::Database& db, std::string_view material_path, TerrainMaterialPlan& out, std::string& error, MaterialTexturePlanDiagnostics* diagnostics = nullptr);
// Derives one TerrainLit array slice byte-for-byte identical to TextureStore::add_array and stores it in `cache`.
[[nodiscard]] bool derive_terrain_slice(assets::DerivationCache& cache, const TerrainSlicePlan& plan, assets::TextureBlob& out, std::string& error);
// Derives missing TerrainLit slices as prederive_textures does its plans.
[[nodiscard]] PrederiveResult prederive_terrain_slices(assets::DerivationCache& cache, std::span<const TerrainSlicePlan> plans, const PrederiveDesc& desc = {});
// Sync binder source for TerrainLit arrays: reads pre-derived JAGETEX3 slices from TextureTable::terrain_arrays.
[[nodiscard]] TextureStore::TerrainArraySource project_terrain_array_source(assets::Database& db, TextureStore& store);

}  // namespace jage::renderer
