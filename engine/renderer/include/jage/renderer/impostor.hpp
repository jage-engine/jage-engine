#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

// Impostors in projects and tests (manual chapter 15, "Impostors"): bake inputs, scene derivation, test scene.
namespace jage::renderer {

// What the bake reads of a material record: Lit's inputs and maps as RGBA8 images (null: none).
struct ImpostorMaps {
    const assets::Image* base = nullptr;
    const assets::Image* metallic_gloss = nullptr;  // _MetallicGlossMap, or _SpecGlossMap for the specular workflow and Simple Lit
    const assets::Image* occlusion = nullptr;
    const assets::Image* normal = nullptr;
    const assets::Image* parallax = nullptr;
    const assets::Image* emission = nullptr;
    const assets::Image* detail_albedo = nullptr;
    const assets::Image* detail_normal = nullptr;
    const assets::Image* detail_mask = nullptr;
    // each map's colour space from its import settings (1 sRGB, 0 linear, -1 the map's rule), in map order
    std::int8_t srgb[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
    // each map's sampler state (its texture's import settings; the importer's defaults otherwise)
    assets::SamplerSettings base_sampler, metallic_gloss_sampler, occlusion_sampler, normal_sampler, parallax_sampler, emission_sampler, detail_albedo_sampler, detail_normal_sampler, detail_mask_sampler;
    assets::MipSettings mips[9];  // each map's mip chain from the same settings, in map order
};
[[nodiscard]] assets::ImpostorSurface impostor_surface(const GpuMaterial& record, bool double_sided, const ImpostorMaps& maps, std::vector<std::string>* issues = nullptr);
// The same from a material asset; false for particles, terrain, other large-world shaders or a failed texture.
[[nodiscard]] bool impostor_surface(const MaterialAsset& asset, const MaterialTextureLoader& load, assets::ImpostorSurface& out, std::vector<std::string>& issues, std::string& error, const MaterialTextureImportLoader& load_import = {});

// The bake settings of an Impostor component under the profile's settings; supersampling is 2.
[[nodiscard]] assets::ImpostorSettings impostor_settings(const Impostor& component, const RenderSettings& settings) noexcept;

// The bakes' inputs (impostors, far-field proxies): a renderer slot's material asset (0: Lit, a model's own material too) with its
// text as a source, and the texture and import loaders that hash what they read into `sources`. A refusal names the material in `reason`.
[[nodiscard]] bool read_bake_material(assets::Database& db, std::uint64_t material, MaterialAsset& asset, std::string& text, std::vector<std::shared_ptr<const assets::Model>>& held_models,
                                      std::string* source, std::string& reason, bool* graph_source = nullptr);
// The assets below assets/ a bake input names: a texture, or a model's texture's model and external image.
[[nodiscard]] std::vector<std::string> bake_reference_sources(assets::Database& db, const std::string& reference);
[[nodiscard]] MaterialTextureLoader bake_texture_loader(assets::Database& db, core::Sha256Stream& sources, const assets::TextureTable* table = nullptr);
// The bake's two halves: each texture's identity into `sources` (a 1x1 placeholder image, nothing decoded), and the decode alone (`table`: build-time derived texture table).
[[nodiscard]] MaterialTextureLoader bake_texture_identities(assets::Database& db, core::Sha256Stream& sources, const assets::TextureTable* table = nullptr);
[[nodiscard]] MaterialTextureLoader bake_texture_loader(assets::Database& db, const assets::TextureTable* table = nullptr);
// Active material slot while impostor/HLOD bakes select a derived blob for a stripped texture without by_path.
struct BakeTextureSlot {
    MaterialFamily family = MaterialFamily::Surface;
    std::string property;
    std::optional<bool> explicit_srgb;
    bool is_graph = false;
    shadergraph::TextureDefault graph_default = shadergraph::TextureDefault::White;
    bool graph_linear = false;
};
[[nodiscard]] const BakeTextureSlot* active_bake_texture_slot() noexcept;
const BakeTextureSlot* set_active_bake_texture_slot(const BakeTextureSlot* slot) noexcept;
struct BakeTextureSlotScope {
    const BakeTextureSlot* prev = nullptr;
    BakeTextureSlot slot;
    explicit BakeTextureSlotScope(BakeTextureSlot s) noexcept : slot(std::move(s)) { prev = set_active_bake_texture_slot(&slot); }
    ~BakeTextureSlotScope() { (void)set_active_bake_texture_slot(prev); }
    BakeTextureSlotScope(const BakeTextureSlotScope&) = delete;
    BakeTextureSlotScope& operator=(const BakeTextureSlotScope&) = delete;
};

[[nodiscard]] MaterialTextureImportLoader bake_import_loader(assets::Database& db, core::Sha256Stream& sources);

// One renderer of those a whole LOD group's impostor is made from.
struct ImpostorRequestPart {
    std::string name;
    MeshRenderer renderer;
    std::uint64_t place = 0, hash = 0;  // impostor_place up to the group, impostor_part_hash
    Mat4 to_group;
};
// One impostor a document asks for, for every entity of its key.
struct ImpostorRequest {
    scene::LocalId entity;
    std::string document, name;        // the document and the first entity of the key
    std::vector<std::string> repeats;  // the other entities of the key
    std::uint64_t key = 0;             // impostor_key (extract.hpp)
    std::string mesh, material;        // the MeshRenderer's references as the scene writes them
    Impostor component;
    MeshRenderer renderer;
    assets::ImpostorSettings settings;
    bool overrides = false;            // the entity, or a part, carries a MaterialOverride
    std::vector<ImpostorRequestPart> parts;  // of a whole LOD group, by their hashes; empty: `renderer` alone. The first is `renderer`
    std::uint32_t level = 0;                 // the group's level they draw in
};
// One derived impostor: its request, bake, GPU encoding, whether this call produced them, issues.
struct ProjectImpostor : ImpostorRequest {
    assets::ImpostorBlob blob;
    assets::ImpostorTextures textures;
    GpuMaterial source;                // the record of the material it was baked from
    core::Sha256 derivation;           // the bake's cache key
    core::Sha256 texture_derivation;   // the encoding's cache key (packed JAGEIMT2 key when packed)
    core::Sha256 packed_derivation;    // the packed JAGEIMT2 derivation key
    bool baked = false, encoded = false, packed_hit = false, captured = false;
    bool written = false;              // this call wrote its capture file
    std::string capture_path;
    double bake_ms = 0, encode_ms = 0;
    std::vector<std::string> issues;
    std::vector<std::string> sources;  // the assets below assets/ whose data the bake carries besides its mesh: materials, textures, models; sorted
};
// One impostor that could not be made, for every entity of its key; `mesh` and `material` as the scene writes them.
struct ImpostorFailure {
    std::string entity;     // the first entity of the key
    std::uint64_t key = 0;  // 0: the entity's components do not read
    std::string mesh, material, reason;
    std::size_t entities = 1;
    // what its sources say, ImpostorPace said stop, a person pressed Cancel, or the graphics device failed
    enum class Cause : std::uint8_t { Sources, Stopped, Cancelled, Device } cause = Cause::Sources;
};
// One impostor the cache lacks, and the derivation it would have.
struct ImpostorCold { std::uint64_t key = 0; core::Sha256 packed; };
// One drawn submesh part for GPU impostor capture (shader graph or Lit-family material).
struct ImpostorCapturePart {
    assets::MeshPrimitive mesh;
    std::uint32_t material = 0xFFFFFFFFu;
    bool double_sided = false;
    bool has_position_block = false;
    bool has_globals = false;
    bool has_scene_depth = false;
    bool has_scene_color = false;
    std::string label;
};

// How a bake or a capture shares the machine with frames drawn beside it; empty: it runs through.
struct ImpostorPace {
    std::function<bool(double ms)> go_on;                       // between two views or steps, with the time the last view took on the graphics device; false stops
    std::function<void(const std::function<void()>& work)> cpu;  // runs the steps that spread over the job workers
    void run(const std::function<void()>& work) const { if (cpu) cpu(work); else work(); }
};
// Whether work on a device failed since the watch began: a lost device, a failed buffer or a refused submit leaves pixels nobody drew.
struct DeviceWatch {
    explicit DeviceWatch(const rhi::Device& d) : device(d), errors(d.gpu_errors()), refused(d.refused_submits()) {}
    [[nodiscard]] std::string failure() const;  // empty: none; exact after wait_idle
    const rhi::Device& device;
    std::uint64_t errors, refused;
};
// The graphics device captures are made on beside a program's own, opened at the first capture.
class ImpostorCaptureDevice {
public:
    ImpostorCaptureDevice();
    ~ImpostorCaptureDevice();
    // One capture's renderer, so that its textures go with it: the memory of the capture before is free when this returns, and a device
    // whose work failed is opened anew. Null with `error` on a machine without a graphics device.
    [[nodiscard]] std::unique_ptr<Renderer> renderer(std::string& error);
    [[nodiscard]] const rhi::Device* device() const noexcept { return device_.get(); }  // null while none is open
    [[nodiscard]] bool failed() const { return watch_ && !watch_->failure().empty(); }  // since it was opened
    void close() noexcept;
private:
    std::unique_ptr<rhi::Device> device_;
    std::optional<DeviceWatch> watch_;
    bool lost_ = false;  // one of its devices failed
};
// How a derivation answers what the cache lacks; the defaults make everything now.
struct ImpostorDerivation {
    const assets::TextureTable* texture_table = nullptr;                          // a build's derived textures
    const std::map<std::uint64_t, core::Sha256>* model_hash_overrides = nullptr;  // a build's stripped models
    bool need_raw_atlases = false;
    bool warm_only = false;       // nothing is made: what the cache lacks goes to `cold`
    bool capture = true;          // a shader graph's missing capture is made on a graphics device, never below a read-only cache
    bool write_captures = false;  // every capture lies in its file under assets/impostors afterwards
    bool* wrote_capture = nullptr;  // set once one was written, also of an impostor refused after it: the manifest does not list it yet
    std::vector<ImpostorCold>* cold = nullptr;
    std::vector<ImpostorFailure>* failures = nullptr;
    Renderer* renderer = nullptr;              // captures here, else on `device`, else on a device of the call's own
    ImpostorCaptureDevice* device = nullptr;
    ImpostorPace pace = {};
};
// Whether missing captures may be made for a run of `renderer`: not on the null device or OpenGL ES, whose runs open no other device.
[[nodiscard]] bool may_capture(Renderer& renderer) noexcept;
// The impostors `doc` asks for, each key once; false when a component does not read. `entity_filter`: only entities of that name.
[[nodiscard]] bool impostor_requests(const scene::Document& doc, const RenderSettings& settings, std::vector<ImpostorRequest>& out, std::string& error,
                                     std::vector<ImpostorFailure>* failures = nullptr, std::string_view entity_filter = {});
// Derives them through the derivation cache (JAGEIMT4); a shader graph's comes from its capture file, the cached capture or the graphics device.
[[nodiscard]] bool derive_impostors(assets::Database& db, std::span<const ImpostorRequest> requests, std::string_view profile, std::vector<ProjectImpostor>& out, std::string& error, const ImpostorDerivation& how = {});
[[nodiscard]] bool derive_project_impostors(scene::Project& project, assets::Database& db, const scene::Document& doc, const RenderSettings& settings, std::string_view profile, std::vector<ProjectImpostor>& out, std::string& error,
                                            const ImpostorDerivation& how = {});
// Captures shader-graph impostors on the GPU anew; when `write_files` is true, writes assets/impostors/<bake key>.impcap and updates assets.manifest.json.
[[nodiscard]] bool capture_project_impostors(Renderer* renderer, scene::Project& project, assets::Database& db, const scene::Document& doc, const RenderSettings& settings,
                                             std::string_view entity_filter, bool write_files, std::vector<ProjectImpostor>& out, std::string& error);
// Process-wide counters of impostor bakes and JAGEIMT2 cache hits inside derive_project_impostors (for Host tests over built games).
[[nodiscard]] std::uint64_t impostor_bake_count() noexcept;
[[nodiscard]] std::uint64_t impostor_packed_hit_count() noexcept;
// Texture files read whole for the hash an impostor's key takes: none while the asset index vouches for them.
[[nodiscard]] std::uint64_t impostor_files_hashed() noexcept;

}  // namespace jage::renderer
