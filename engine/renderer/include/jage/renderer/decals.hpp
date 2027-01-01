#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/window_registry.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"

// Decals (manual chapter 15, "Decals").
namespace jage::renderer {

// The Decal Renderer Feature's settings.
struct DecalSettings {
    enum class Technique : std::uint8_t { Automatic = 0, DBuffer = 1, ScreenSpace = 2 };
    enum class SurfaceData : std::uint8_t { Albedo = 0, AlbedoNormal = 1, AlbedoNormalMAOS = 2 };
    enum class NormalBlend : std::uint8_t { Low = 0, Medium = 1, High = 2 };
    Technique technique = Technique::Automatic;
    float max_draw_distance = 1000;  // caps every projector's draw distance
    bool decal_layers = false;       // Use Rendering Layers
    SurfaceData surface_data = SurfaceData::AlbedoNormalMAOS;
    NormalBlend normal_blend = NormalBlend::Low;
};
enum class DecalTechnique : std::uint8_t { DBuffer, ScreenSpace };
// Idle frames without DBuffer decals before the decal buffers are released (60: one second at 60 Hz).
constexpr std::uint32_t kDecalBufferIdleFrames = 60;
// Automatic: Screen Space in the low shader profile, DBuffer elsewhere.
[[nodiscard]] DecalTechnique decal_technique(const DecalSettings& s, bool low_profile) noexcept;
// The bits of decal_screen_space_variant that number an entry, and the straight shadow edges' search, a define of its fragment
constexpr std::uint32_t kDecalEntryBits = 7u, kDecalStraightEdges = 8u;
// The variant of the Screen Space entries: the shadow kernel radius fixed where the frame's is 0 or 1, the probe blending.
[[nodiscard]] std::uint32_t decal_screen_space_variant(const RenderSettings& settings) noexcept;
// Renderer settings accept enum names and integers.
[[nodiscard]] bool decal_settings_from_json(const core::json::Value& v, DecalSettings& out, std::string& error);
[[nodiscard]] core::json::Value decal_settings_to_json(const DecalSettings& s);

// The renderer feature "Decal": DBuffer runs at AfterRenderingPrePasses, Screen Space at AfterRenderingOpaques.
class DecalFeature final : public RendererFeature {
public:
    static constexpr std::string_view kName = "Decal";
    explicit DecalFeature(DecalSettings s);
    [[nodiscard]] std::string_view name() const noexcept override { return kName; }
    [[nodiscard]] bool wanted_by(const RenderSettings& settings) const noexcept override { return settings.effects.decals; }
    [[nodiscard]] bool needs_renderers() const noexcept override { return true; }
    [[nodiscard]] RenderPassEvent event() const noexcept override;
    [[nodiscard]] bool requires_depth_normals() const noexcept override;
    [[nodiscard]] bool writes_camera_color() const noexcept override;
    [[nodiscard]] bool requires_rendering_layers() const noexcept override { return settings_.decal_layers; }  // the decal layers test
    [[nodiscard]] bool requires_prepass_depth() const noexcept override { return meshes_; }  // decal meshes test against it (this frame's)
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return screen_space_; }  // the Screen Space pass reads the linear depth
    void prepare(Renderer& renderer, const RenderSettings& settings) override;
    void record(FeatureFrame& frame) override;
    void census(Renderer& renderer, const RenderSettings& settings, FeatureCensus& scene) override;
    [[nodiscard]] DecalSettings& settings() noexcept JAGE_LIFETIMEBOUND { return settings_; }
    [[nodiscard]] DecalTechnique technique() const noexcept;
private:
    DecalSettings settings_;
    bool meshes_ = false;        // the frame has decal meshes in view (set by prepare)
    bool screen_space_ = false;  // the frame draws decals with the Screen Space technique (set by prepare)
    bool low_forms_ = false;     // Automatic is Screen Space: the renderer's low forms of the frame (set by prepare and census)
};

// ---- queued decals: decals without an entity (particle impacts), always Screen Space -------------

// Draws the renderer's decal queue in Screen Space, active only in a frame with queued decals (manual 15, "Queued decals")
class QueuedDecalFeature final : public RendererFeature {
public:
    static constexpr std::string_view kName = "Queued Decals";
    QueuedDecalFeature() { active = false; }
    [[nodiscard]] std::string_view name() const noexcept override { return kName; }
    [[nodiscard]] bool needs_renderers() const noexcept override { return true; }
    [[nodiscard]] bool wanted_by(const RenderSettings& settings) const noexcept override { return settings.effects.decals; }
    [[nodiscard]] RenderPassEvent event() const noexcept override { return RenderPassEvent::AfterRenderingOpaques; }
    [[nodiscard]] int event_offset() const noexcept override { return 1; }  // over the entity decals of the same event
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return drawing_; }  // the linear depth
    void prepare(Renderer& renderer, const RenderSettings& settings) override;
    void record(FeatureFrame& frame) override;
private:
    bool drawing_ = false;  // the frame draws a queued decal (set by prepare)
};

// ---- placement and fades (CPU; the shaders take the results) -------------------------------------

// A projector's box in the world; box coordinates in [-0.5, 0.5]^3 map to the world through `box_to_world`.
struct DecalBox {
    Mat4 box_to_world, world_to_box;
    schema::Vec3 centre{};
    float radius = 0;
};
[[nodiscard]] DecalBox decal_box(const DecalProjector& p, const Mat4& world) noexcept;
// The distance from the eye to the box centre sets one linear fade for the whole decal.
[[nodiscard]] float decal_distance_fade(float camera_distance, const DecalProjector& p, float max_draw_distance = std::numeric_limits<float>::max()) noexcept;
// Callers that supply a culling radius get the same fade for every box size.
[[nodiscard]] float decal_distance_fade(const DecalProjector& p, float radius, float camera_distance, float max_draw_distance = std::numeric_limits<float>::max()) noexcept;
// The shader smooths the fraction of the angular interval left. A zero inverse disables the fade.
struct DecalAngleFade { float end_radians = 0, inverse_range = 0; };
[[nodiscard]] DecalAngleFade decal_angle_fade(float start_degrees, float end_degrees) noexcept;
[[nodiscard]] float decal_angle_fade_factor(const DecalAngleFade& f, float cos_theta) noexcept;

// ---- GPU records ------------------------------------------------------------------------------------

constexpr std::uint32_t kNoDecalBuffer = 0xFFFFFFFFu;  // the camera block's decal buffer index when Lit reads none (common.slang)

// One decal of a draw (decal.slang's DecalInstance): a projector's box or a decal mesh's world matrix.
struct GpuDecal {
    float box_to_world[12];   // rows 0 to 2 of the box (projector) or object (mesh) to world matrix
    float world_to_box[12];   // rows 0 to 2 of its inverse
    float uv[4];              // projector: uv scale xy, bias zw
    float fade = 1;           // opacity times the distance fade (meshes: 1)
    DecalAngleFade angle;
    std::uint32_t layers = 0xFFFFFFFFu;  // rendering layers (all with the feature's decal layers off)
};
static_assert(sizeof(GpuDecal) == 128, "GpuDecal mirrors DecalInstance in decal.slang");
// The rows of a queued decal's box-to-world and world-to-box matrices relative to `origin` (no inverse: the frame is orthonormal).
void queued_decal_record(const QueuedDecal& d, const schema::Vec3& origin, GpuDecal& out) noexcept;

// decal.slang's DecalMaterial, bound per draw from a constant buffer at kStride bytes per material.
enum DecalMaterialFlags : std::uint32_t {
    kDecalAlbedo = 1, kDecalNormal = 2, kDecalNormalBlend = 4, kDecalMAOS = 8, kDecalEmission = 16, kDecalAngleFade = 32, kDecalViewBias = 64,
    kDecalBaseMapPremultiplied = 128, kDecalEmissionMapPremultiplied = 256,
    kDecalNoSnow = 512,  // the material's lying_snow is false: the decal lies over the snow
};
struct GpuDecalMaterial {
    float base_color[4] = {1, 1, 1, 1};
    float emission[4] = {0, 0, 0, 0};
    float normal_blend = 0.5f, normal_scale = 1, metallic = 0, occlusion = 1;
    float smoothness = kDefaultSmoothness, maos_opacity = 1, depth_bias = 0, view_bias = 0;
    std::uint32_t base_map = 0, normal_map = 0, mask_map = 0, emission_map = 0;
    // each map's bindless sampler (manual chapter 15, "Texture samplers")
    std::uint32_t base_sampler = 0, normal_sampler = 0, mask_sampler = 0, emission_sampler = 0;
    std::uint32_t flags = 0;
    std::int32_t draw_order = 0;
    std::uint32_t pad[2] = {0, 0};
};
static_assert(sizeof(GpuDecalMaterial) == 112, "GpuDecalMaterial mirrors DecalMaterial in decal.slang");
[[nodiscard]] GpuDecalMaterial decal_material_record(const DecalMaterialProperties& p) noexcept;

// Decal material records in a constant buffer (one slot per material), textures in one bindless window each.
class DecalMaterialStore {
public:
    static constexpr std::uint32_t kStride = 256;  // D3D12's and the console's constant-buffer offset alignment
    explicit DecalMaterialStore(rhi::Device& device) : device_(device), registry_(std::make_shared<WindowRegistry>(device)) {}
    ~DecalMaterialStore();
    // The registry the windows come from: the renderer passes the material store's, so decals share windows with materials and texture draws.
    void set_window_registry(std::shared_ptr<WindowRegistry> registry) noexcept { registry_ = std::move(registry); }
    // A handle is a slot and its generation, as MaterialStore's (manual 15, "Material handles"): a removed material's handles name nothing.
    static constexpr std::uint32_t kSlotBits = 20, kSlotMask = (1u << kSlotBits) - 1u, kGenerations = 1u << (32u - kSlotBits);
    static constexpr std::uint32_t kNoMaterial = 0xFFFFFFFFu;
    [[nodiscard]] static constexpr std::uint32_t gpu_index(std::uint32_t handle) noexcept { return handle & kSlotMask; }  // the record's slot in the constant buffer
    // Adds or replaces the material under `key`; returns its handle.
    [[nodiscard]] std::uint32_t add(std::string_view key, const GpuDecalMaterial& record);
    [[nodiscard]] std::uint32_t find(std::string_view key) const noexcept;  // kNoMaterial when unknown
    bool remove(std::string_view key);  // its record names no texture, its handles name nothing, its slot goes to the next new key
    [[nodiscard]] std::size_t live_count() const noexcept;
    [[nodiscard]] const GpuDecalMaterial* record(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND { const std::uint32_t s = slot_of(handle); return s < records_.size() ? &records_[s] : nullptr; }
    [[nodiscard]] std::string_view key(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND { const std::uint32_t s = slot_of(handle); return s < keys_.size() ? std::string_view(keys_[s]) : std::string_view{}; }
    [[nodiscard]] std::uint32_t window(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < windows_.size() ? windows_[s] : 0u; }
    [[nodiscard]] std::size_t count() const noexcept { return records_.size(); }  // slots
    [[nodiscard]] std::uint32_t handle_at(std::uint32_t slot) const noexcept { return slot < generations_.size() && static_cast<std::uint32_t>(generations_[slot]) < kGenerations ? slot | (static_cast<std::uint32_t>(generations_[slot]) << kSlotBits) : kNoMaterial; }
    [[nodiscard]] bool live(std::uint32_t handle) const noexcept { return live_slot(handle) != kNoMaterial; }
    [[nodiscard]] std::uint64_t stale_lookups() const noexcept { return stale_lookups_.load(std::memory_order_relaxed); }  // lookups with a removed material's handle
    [[nodiscard]] std::size_t retired_count() const noexcept { return retired_; }  // slots whose generations ran out: never taken again
    [[nodiscard]] rhi::BufferHandle constant_buffer();  // uploaded when the records changed
    // The sampler indices the records use, and a sampler rule change's moves (as MaterialStore's)
    [[nodiscard]] std::vector<std::uint32_t> sampler_indices() const;
    void remap_samplers(std::span<const std::array<std::uint32_t, 2>> remap);
    struct TextureRefs { std::string base, normal, mask, emission; };
    void set_texture_refs(std::uint32_t index, TextureRefs refs);
    void refresh_texture(std::string_view key, TextureStore& textures);
private:
    [[nodiscard]] std::uint32_t live_slot(std::uint32_t handle) const noexcept {
        const std::uint32_t s = handle & kSlotMask;
        return s < generations_.size() && static_cast<std::uint32_t>(generations_[s]) == (handle >> kSlotBits) ? s : kNoMaterial;
    }
    [[nodiscard]] std::uint32_t slot_of(std::uint32_t handle) const noexcept {  // counts a removed material's handle
        const std::uint32_t s = live_slot(handle);
        if (s == kNoMaterial && (handle & kSlotMask) < generations_.size()) stale_lookups_.fetch_add(1, std::memory_order_relaxed);
        return s;
    }
    std::vector<std::uint16_t> generations_;  // per slot; kGenerations: retired
    mutable std::atomic<std::uint64_t> stale_lookups_{0};
    std::size_t retired_ = 0;
    rhi::Device& device_;
    std::shared_ptr<WindowRegistry> registry_;
    std::vector<GpuDecalMaterial> records_;
    std::vector<std::uint32_t> windows_;
    std::vector<std::uint32_t> held_;  // per material: the window it holds in the registry, kAnyWindow none
    std::vector<std::string> keys_;
    std::vector<TextureRefs> texture_refs_;
    rhi::BufferHandle buffer_;
    bool dirty_ = true;
};
// Base_Map and Emission_Map load sRGB, Normal_Map and Mask_Map linear; a texture that fails is named in `issues`.
[[nodiscard]] std::uint32_t add_decal_material_asset(DecalMaterialStore& materials, TextureStore& textures, std::string_view key, const MaterialAsset& asset, const MaterialTextureLoader& load, std::vector<std::string>& issues, const MaterialTextureImportLoader& load_import = {}, const MaterialAssetMissing& on_missing = {});

// Draw order of a frame's decals: draw order ascending, then material key, then entity id; returns the permutation.
struct DecalSortKey { std::int32_t draw_order = 0; std::string_view material; std::uint64_t entity = 0; };
[[nodiscard]] std::vector<std::uint32_t> decal_draw_order(std::span<const DecalSortKey> keys);

[[nodiscard]] core::json::Value decal_projector_to_json(const DecalProjector& p);

}  // namespace jage::renderer

