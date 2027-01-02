#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>
#include <limits>
#include <initializer_list>
#include <optional>
#include <set>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <memory>
#include <optional>
#include <mutex>
#include <source_location>
#include <array>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "jage/assets/hlod.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/origin.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/contact_shadows.hpp"
#include "jage/renderer/reflections.hpp"
#include "jage/renderer/shadow_penumbra.hpp"
#include "jage/renderer/fog_lights.hpp"
#include "jage/renderer/ground_patch.hpp"
#include "jage/renderer/light_shafts.hpp"
#include "jage/renderer/planar_reflections.hpp"
#include "jage/renderer/depth_pyramid.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/metered_exposure.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/reflection_probes.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/upscaler.hpp"
#include "jage/renderer/triangle_budget.hpp"
#include "jage/renderer/view_work.hpp"
#include "jage/renderer/texture_draw.hpp"
#include "jage/renderer/tool_textures.hpp"

// The forward renderer: Forward+ clustered lighting, MSAA, batched indirect draws, every pass a render graph pass.
namespace jage::renderer {
struct FsrInputs;
struct XessContext;

struct DecalSettings;
class DecalMaterialStore;
class LoaderThreads;
enum class DecalTechnique : std::uint8_t;
// One decal of the frame's queue (Renderer::queue_decal; decals.hpp draws the queue), in the world: the box is centred on the surface point.
struct QueuedDecal {
    schema::Vec3 position{};        // the point on the surface
    schema::Vec3 normal{0, 1, 0};   // the box's z axis, out of the surface
    schema::Vec3 tangent{1, 0, 0};  // the box's x axis (the texture's u), perpendicular to the normal
    float size = 1, depth = 0.2f;   // metres across, and through the surface
    float opacity = 1;
    float draw_distance = 60;       // the projector's distance fade with its default start fade of 0.9
    std::uint32_t material = 0;     // DecalMaterialStore index
};

// Where the ambient probe (SH) is evaluated
enum class ShEvaluation : std::uint8_t { Auto, PerPixel, PerVertex, Mixed };
// How the additional lights shade: per pixel, per vertex or not (every light but the main one)
enum class AdditionalLights : std::uint8_t { PerPixel, PerVertex, Disabled };
// The sun's shadow: the levels of the settings, or every tier's floor: kSunShadowFloorLevels levels of kSunShadowFloorTexels, the narrow filter, fading over kSunShadowFloorFade.
enum class SunShadows : std::uint8_t { Floor, Levels };
inline constexpr std::uint32_t kSunShadowFloorLevels = 2, kSunShadowFloorTexels = 512;
inline constexpr float kSunShadowFloorFade = 0.1f;
// The nearest automatic sun level around a perspective camera (manual 15, "Shadow levels").
inline constexpr float kShadowLevelRadius = 8.0f;
struct ShadowLevelEnds {
    std::array<double, 3> inner{};  // increasing metres or shares of shadow_distance, zero padded; all zero selects automatic levels
    bool shares = false;
    bool operator==(const ShadowLevelEnds&) const = default;
};
// The smallest tile a sun's level shrinks to (or a quarter of a smaller atlas) when the suns exceed half the atlas (manual 15, "Shadow levels").
inline constexpr std::uint32_t kShadowLevelFloorTexels = 128;
// The receiver's bias toward the light in texels of its view at the receiver's depth (manual 15, "Receiver bias").
inline constexpr float kShadowReceiverBiasTexels = 1.0f;
// The filter of a scaled scene's upscale (manual 15, "Render scale"): one bilinear tap, or Catmull-Rom from five bilinear taps.
enum class RenderScaleFilter : std::uint8_t { Bilinear, Bicubic };
// A bake spread over frames records at most this much a frame and no bake a larger pass: texture reads, kEnvironmentSkyWork a sky texel, kEnvironmentPassWork a pass (manual 15)
inline constexpr std::uint64_t kEnvironmentFrameWork = 400000, kEnvironmentPassWork = 32000, kEnvironmentSkyWork = 4;
inline constexpr std::uint32_t kEnvironmentFadeFrames = 16;  // a presented sky's spread bake takes over from the one before it in as many even steps
inline constexpr float kRenderScaleMin = 0.5f;
inline constexpr float kMipBiasMin = -2.0f, kMipBiasAuto = 1.0f;  // mip_bias: its range's end, and the value that derives it from the scale and the anti-aliasing
inline constexpr std::uint32_t kTextureMipLimitMax = 4;
// Empty when the extract's chunk spans lie in order inside `instances` instances, else the named mismatch.
[[nodiscard]] std::string extract_spans_mismatch(std::span<const Extractor::Span> spans, std::size_t instances);
// The water and weather tier (manual 37, "Quality tiers and the sampled sea"): the reflection, the ocean grid and cascades, the clouds' resolution
enum class WaterWeatherTier : std::uint8_t { Auto = 0, Low = 1, Medium = 2, High = 3 };
// The water surface's detail (manual 37, "Surface detail"): Low reads the flow at the vertices and the wake as one level, apart from the tier's reflection
enum class WaterSurfaceDetail : std::uint8_t { Auto = 0, Low = 1, Full = 2 };
// Point and spot lights in the fog (manual 15, "Lights in the fog"): Auto in the Weather's volumetric fog only, On in every fog
enum class FogLightsMode : std::uint8_t { Auto = 0, Off = 1, On = 2 };
// Mesh shader graph terrain sampling mode (manual 42, "Sampling the surface from a mesh graph").
enum class TerrainSample : std::uint8_t { Off = 0, Colour = 1, Full = 2 };
// The forward pass's targets beside the colour (manual 15, "Depth"): Auto as the frame's readers ask, Depth or Motion at least that much
enum class ForwardTargets : std::uint8_t { Auto, Depth, Motion };
// The forward pass in two (opaques, transparents): Auto when a pass between them asks for it, Always in every frame
enum class FinalGather : std::uint8_t { Off, Medium, High };
[[nodiscard]] constexpr std::string_view final_gather_name(FinalGather tier) noexcept {
    return tier == FinalGather::High ? "high" : tier == FinalGather::Medium ? "medium" : "off";
}
enum class ForwardSplit : std::uint8_t { Auto, Always };
// Multisampled linear depth resolve (manual 15, "Depth"): nearest sample, farthest sample or sample 0
enum class LinearDepthResolve : std::uint8_t { Nearest, Farthest, Sample0 };
// The ambient occlusion's form (manual 15, "Ambient occlusion"): none, at half the prepass resolution, at its full resolution.
enum class AmbientOcclusionForm : std::uint8_t { Off = 0, Half = 1, Full = 2 };
inline constexpr float kAoThickness = 0.15f;  // metres at 3 m, manual 15 "Ambient occlusion"
[[nodiscard]] bool parse_water_weather_tier(std::string_view name, WaterWeatherTier& out) noexcept;
[[nodiscard]] std::string_view water_weather_tier_name(WaterWeatherTier tier) noexcept;
[[nodiscard]] bool parse_water_surface_detail(std::string_view name, WaterSurfaceDetail& out) noexcept;
[[nodiscard]] std::string_view water_surface_detail_name(WaterSurfaceDetail detail) noexcept;
[[nodiscard]] bool parse_fog_lights_mode(std::string_view name, FogLightsMode& out) noexcept;
[[nodiscard]] std::string_view fog_lights_mode_name(FogLightsMode mode) noexcept;
[[nodiscard]] bool parse_terrain_sample(std::string_view name, TerrainSample& out) noexcept;
[[nodiscard]] std::string_view terrain_sample_name(TerrainSample mode) noexcept;

// Where the camera's and the shadow views' lists are made (manual 15, "Cull stage"): Auto takes the CPU stage, Gpu the compute stage.
enum class CullStage : std::uint8_t { Auto, Cpu, Gpu };
// Where the vegetation cells grow and cull (manual 48, "GPU stage"): Auto the GPU stage where the device's compute writes buffers that draws read.
enum class VegetationStage : std::uint8_t { Auto, Cpu, Gpu };
// Two-phase occlusion of the camera's draws (manual 15, "Occlusion culling"): off by default; Auto from kOcclusionAutoRecords parts, paused where it hides little.
enum class Occlusion : std::uint8_t { Auto, On, Off };
// Portal culling of the camera's draws through cells and their open portals (manual 15, "Cells and portals"): On walks wherever the world has cells.
enum class Portals : std::uint8_t { On, Off };
// Cells and portals the walk reads, in world space (manual 15, "Cells and portals"): streaming's graph chunks and doors, or a caller's own.
struct OcclusionGraph {
    static constexpr std::uint32_t kOutside = 0xFFFFFFFFu;  // a portal side in no cell
    static constexpr std::uint32_t kMaxPoints = 8;
    struct Cell { std::uint64_t id = 0; schema::Vec3 lo{}, hi{}; };
    struct Portal { std::uint32_t a = kOutside, b = kOutside; std::uint32_t count = 0; std::array<schema::Vec3, kMaxPoints> points{}; bool open = true, sunlight_passes = true; };
    std::vector<Cell> cells;
    std::vector<Portal> portals;
};
// Auto exposure's metering form (manual 15, "Auto exposure"): compute luminance histogram or fragment log-luminance mean.
enum class ExposureMeteringMode : std::uint8_t { Histogram = 0, Mean = 1 };
// The anti-aliasing method beside multisampling (manual 15, "Temporal anti-aliasing"): FXAA after the uber pass, or the jittered frame.
enum class AaMethod : std::uint8_t { None, Fxaa, Temporal };
// The temporal resolve's form (manual 15, "The resolve"): low takes the five taps of a cross for its window and has no depth test.
enum class AaTemporalQuality : std::uint8_t { Low, High };
// Specular anti-aliasing (manual 15): twice the variance of the pixel's filter, and the most it adds to a squared roughness.
inline constexpr float kSpecularAaVariance = 0.5f, kSpecularAaLimit = 0.18f;
// What a view leaves out of the scene's picture, each for itself (manual 15, "What a view leaves out"); the light on the surfaces stays but for the shadow maps.
struct ViewEffects {
    bool clouds = true, fog = true, particles = true;
    bool precipitation = true;  // the rain, and whatever else falls
    bool motion = true;         // false: the time that sways plants, moves water and runs through materials stands at 0
    bool shadows = true;        // false: no light has a shadow map; RenderSettings::shadows switches them off for every camera
    bool decals = true;
    bool operator==(const ViewEffects&) const = default;
};

inline constexpr float kReflectionProbeFadeSeconds = 0.4f;  // what the editor's views and the player set as RenderSettings::reflection_probe_fade

// A shadow texel in the same 1080-line measure as the camera. Perspective views scale this square by distance squared.
[[nodiscard]] inline float shadow_lod_span2(float texel, float threshold) noexcept {
    const float half = 540.0f * threshold * texel;
    return half * half;
}
[[nodiscard]] inline std::uint32_t shadow_mesh_level(std::uint32_t camera, std::uint32_t levels, float radius2, float span2, const auto& fraction) noexcept {
    while (camera + 1 < levels) {
        const float x = fraction(camera + 1);
        if (x <= 0 || radius2 >= (x * x) * span2) break;
        ++camera;
    }
    return camera;
}

inline constexpr float kNeutralHeight = 50;  // degrees: where the neutral light's key stands unless a caller moves it

struct RenderSettings {
    std::uint32_t width = 1280, height = 720;
    std::uint32_t msaa = 4;             // capped by the camera's msaa and the device
    std::uint32_t cluster_x = 16, cluster_y = 9, cluster_z = 24;
    bool frustum_culling = true;
    bool indirect = true;
    CullStage cull_stage = CullStage::Auto;
    bool draw_count = true;                    // the GPU stage draws runs of keys with one draw-count command each where the device has them (manual 15, "Draw runs")
    bool freeze_culling = false;               // the frame camera culls and picks LODs from where it stood when this turned on (manual 15, "Frozen culling")
    Occlusion occlusion = Occlusion::Off;      // the camera's draws hidden behind occluders are left out; a camera's occlusion_culling false turns it off for that camera
    Occlusion occlusion_shadows = Occlusion::Auto;        // with occlusion on: casters that shade no point the camera sees leave the shadow views drawn every frame (manual 15, "Shadow views")
    Occlusion occlusion_depth_normals = Occlusion::Auto;  // with occlusion on: the depth-normals prepass draws what the occlusion test left (manual 15, "Depth-normals prepass")
    std::uint32_t occlusion_view_level = 0;    // the pyramid level debug view 13 shows
    Portals portals = Portals::On;             // the camera's draws in cells no open portal shows are left out (manual 15, "Cells and portals")
    std::uint64_t store_upload_budget = 0;     // record bytes the instance store uploads a frame for entering renderers, 0 unbounded (manual 15, "Entering and leaving")
    float lod_bias = 0;                        // the LOD groups' screen heights in powers of two; mesh levels leave it out (manual 15, "When a level switches")
    std::uint32_t triangle_budget = 0;         // all views of a frame, including shadow tiles drawn; 0 leaves levels alone
    float mesh_lod_threshold = 1;              // the error in pixels of the view a mesh level may show
    float shadow_lod_threshold = 1;            // the error in texels of its own a shadow view's mesh level may show, 0: every shadow view draws the camera's levels
    bool shadow_lod_groups = false;            // a shadow view picks among a LOD group's levels too, by the heights their author stated; their error is not known
    // shadows: the suns' R32F atlas, their levels in at most half of it; spot and point faces in an atlas of their own (local_shadow_*)
    bool shadows = true;                // a debug switch: off, the sun lights closed rooms and lamps reach through walls
    SunShadows sun_shadows = SunShadows::Levels;
    // spot and point lights: an atlas of their own whose tiles are drawn again only when something in range changes (manual 15, "Local light shadows")
    std::uint32_t local_shadow_resolution = 1024;     // the largest face; a light's size on screen picks a power of two from 64 up to it
    std::uint32_t local_shadow_atlas = 2048;          // the cap of the local atlas's side: past it faces shrink, the smallest on screen first; 0 no tile, every light folds
    std::uint32_t local_shadow_update_texels = 8388608;  // texels redrawn a frame for lights whose casters changed (new tiles always draw)
    bool local_shadow_cache = true;                   // false: every spot and point tile draws every frame (a debug and comparison switch)
    bool sun_shadow_cache = true;                     // false: every sun level draws every frame over the camera's view (a debug and comparison switch; manual 15, "Sun shadow cache")
    std::uint32_t local_shadow_moving_interval = 1;   // the moving layers draw every n-th frame (low: 2)
    std::uint32_t sun_shadow_update = 1;              // sun level k (0 to 3) draws its moving tile every max(1, n >> (3 - k)) frames (1, 2, 4 or 8; medium 4, low 8)
    std::uint32_t shadow_atlas = 4096;
    std::uint32_t shadow_levels = 4;    // the most shadow levels a directional light takes, 1..4 (manual 15, "Shadow levels")
    std::uint32_t shadow_level_resolution = 2048;  // the tile side each level asks for, a power of two; the suns' half of the atlas halves the largest first
    ShadowLevelEnds shadow_level_ends{};
    float shadow_distance = 100;        // the last level ends at the scene's farthest renderer when that is nearer (manual 15, "Shadow levels")
    float shadow_fade = 0;              // the share of the shadow distance over which the sun's shadow fades out toward its end
    std::uint32_t shadow_filter = 3;    // the shadow softness: 0 hard, 1 narrow (four taps), 2 medium (5x5 tent), 3 wide (7x7 tent); a light's own quality wins, a hard light takes narrow
    bool shadow_straight_edges = false;  // from the 5x5 tent up a penumbra follows the straight edge through the shadow map's texel staircase, in variants of their own (manual 15, "Straight shadow edges")
    bool post = true;                   // the volume stack and its grading (a debug switch: off, the present pass clamps the HDR frame)
    bool post_effects = true;           // depth of field, motion blur, Panini, bloom, lens flare and film grain; exposure, tonemap and grading stay
    AaMethod aa_method = AaMethod::None;  // fxaa: post-process anti-aliasing after the uber pass; temporal: every screen camera at one sample, jittered
    AaTemporalQuality aa_temporal_quality = AaTemporalQuality::High;  // the resolve of the temporal method
    bool aa_temporal_floor = false;     // the resolve without its clip and rejections: the floor the scenes' ripple is judged against
    float world_panel_scale = 1;
    bool world_panel_mips = true;
    std::uint32_t world_label_budget = 1024, world_occlusion_rays = 64;
    float world_text_min_pixels = 6;  // a letter fades from 1.5 times this em height
    float aa_sharpness = 0.15f;         // 0 to 1, the temporal method's sharpening after the stack (pass aa-sharpen); 0 records no pass
    bool specular_aa = false;           // lit surfaces widen their roughness by the normal's change over a pixel (manual 15, "Specular anti-aliasing")
    bool grading_hdr = true;            // the grading LUT in HDR (LogC, the tonemapper inside); false: in LDR, after the tonemapper
    rhi::OutputMode output_mode = rhi::OutputMode::SDR;
    float paper_white = 203.0f;
    bool encoded_float_target = false;  // the presenter encodes the linear frame into a float target
    float output_headroom = 1.0f;  // supplied by the presenter, never persisted
    std::uint32_t lut_size = 32;        // samples on a side of the colour grading table
    float post_time = 0;                // seconds within 64 s (post_time_of): the grain hash's seed (float bits) and the dithering's frame offset
    // exposure and the display transform (manual 15, "Auto exposure", "Display transform")
    bool auto_exposure = true;                     // false: a camera in Auto renders at its own ev100 and no histogram runs
    bool exposure_at_once = false;                 // true: this frame's metering is taken as it is, not adapted to: a cut, or a picture that is read back
    double exposure_seconds = -1;                  // real time an automatic exposure adapts over in a view whose time stands; below 0 time_seconds does
    MeteredExposure exposure_known;                // where an exposure that starts from nothing at that place begins, not at the camera's own ev100
    double exposure_since = 0;                     // the exposure_seconds what the view shows last changed at: the exposure rests a bounded time after it (manual 15, "Auto exposure")
    ExposureMeteringMode exposure_metering = ExposureMeteringMode::Histogram;  // histogram (compute) or mean (fragment log-luminance)
    std::uint32_t exposure_metering_stride = 2;    // the histogram reads every n-th pixel along x and y (the low profile 4)
    bool scene_hdr = true;                         // true: RGBA16Float scene target; false: RGBA8Srgb LDR forward form
    TonemappingMode display_transform = TonemappingMode::Neutral;  // the tonemapper of a post-processed frame whose volumes set none; None: values clip
    bool exposure_debug = false;                   // the frame in false colour by stops from middle grey (manual 15, "Debug views")
    bool lod_arrival_fade = false;
    bool lod_cross_fade = true;         // an LOD change fades between the two levels
    bool lod_dither_blue_noise = true;  // the fade's pattern: blue noise (default) or the 8x8 Bayer matrix
    float lod_cross_fade_duration = 0.5f;  // seconds of an animated cross-fade
    std::uint64_t sim_step = 0;        // completed steps of the drawn world at the frame: the clock of the water, the sky and the weather
    std::uint32_t sim_base_hz = 0;     // zero for a preview without a simulation
    double sim_alpha = 1;              // share from the previous step to sim_step, 1 for a picture of the completed step
    double time_seconds = 0;            // the frame's time (the simulated seconds, exact after days): cross-fades, exposure, the shader clock; the water's and the sky's without a step
    double shader_time_period = 3600;   // _Time wraps at these seconds (manual 07, "Shader clock"); a project picks a multiple of its loops' periods
    bool environment_amortised = false;  // an environment change after the first bake records kEnvironmentFrameWork a frame and switches frames_in_flight frames after its last pass, with no wait for the GPU
    bool environment_beside = false;     // no frame waits for a bake's probe (manual 15, "The ambient probe beside the frames"); not for a frame whose pixels are read at once (not a quality key)
    bool reflection_probes_beside = false;  // no frame waits for a Realtime probe's capture or a Baked or Custom probe's cube (manual 15, "Captures beside the frames"); not for a frame whose pixels are read at once (not a quality key)
    float reflection_probe_fade = 0;         // seconds in which a probe's first content takes over from the sky, where a frame was shown without it; 0 at once (manual 15, "Captures beside the frames"; not a quality key)
    bool reflection_probes_follow = false;   // an On Awake probe that was moved since its capture is captured again: the Scene view outside Play, while no drag runs (not a quality key)
    bool lighting_catch_up = false;      // the player covers this frame, spend the catch-up budget on the scene clipmap
    bool fixed_frames = false;           // a fixed-rate run: what builds beside the frames shows a set number of frames after it was asked, whatever the workers did (not a quality key)
    bool procedural_overdraw = false;  // the overdraw pass counts only procedural draws in the effect measurement scene
    std::uint32_t debug_view = 0;       // 0 lit, else one of the debug views of manual chapter 15, "Debug views"
    bool wireframe_barycentric = false; // unroll the triangles even where the device fills lines or its fragments know their barycentric coordinates
    // reflection probes (manual chapter 15, "Reflection probes"): what a lookup does, then the caps per profile
    bool reflection_probe_blending = false;        // URP m_ReflectionProbeBlending (default off): the Forward+ cluster loop; off: one probe per renderer
    bool reflection_probe_box_projection = false;  // URP m_ReflectionProbeBoxProjection (default off)
    bool reflection_probe_rotation = true;         // URPReflectionProbeSettings.UseReflectionProbeRotation (default on)
    std::uint32_t planar_probes = 2;               // the placed mirrors drawn a frame, 0 to 4 (manual 15, "Planar reflection probes")
    std::uint32_t planar_probe_max_resolution = 2048;  // caps a mirror's picture side
    std::uint32_t max_reflection_probes = 64;      // the probes a frame's shaders see, at most 64
    std::uint32_t reflection_probe_max_resolution = 2048;  // caps a probe's face size (16 to 2048)
    std::uint32_t reflection_probe_atlas_max = 0;  // the atlas's largest side; 0: the device's largest texture
    bool reflection_probe_atlas_rgba16f = false;   // true: RGBA16F; false: RG11B10Float, RGBA16F only when the device cannot render it
    bool reflection_probe_every_frame = true;      // false: an EveryFrame realtime probe refreshes OnAwake (with a warning)
    // URP's camera textures for transparents; m_OpaqueDownsampling 0 none, 1 2x bilinear (default), 2 4x box, 3 4x bilinear
    bool requires_depth_texture = false;           // URP m_RequireDepthTexture (default off)
    bool requires_opaque_texture = false;          // URP m_RequireOpaqueTexture (default off)
    bool stencil = false;                          // project-fixed D32FloatS8 scene depth-stencil (not a quality key)
    ForwardTargets forward_targets = ForwardTargets::Auto;  // the velocity and linear depth targets: by their readers, or forced for a cost measurement
    ForwardSplit forward_split = ForwardSplit::Auto;        // the split forward pass: by the passes between, or forced for a cost measurement
    LinearDepthResolve linear_depth_resolve = LinearDepthResolve::Nearest;  // multisampled linear depth resolve: nearest, farthest or sample 0
    std::uint32_t opaque_downsampling = 0;
    // Lighting forms (manual chapter 15, "Low-profile lit path"): any form but per pixel uses Lit's specialised variants.
    ShEvaluation sh_evaluation = ShEvaluation::Auto;  // Auto: per vertex in the low profile, per pixel elsewhere
    AdditionalLights additional_lights = AdditionalLights::PerPixel;
    std::uint32_t max_lights_per_cluster = 64;  // 1..64 (kMaxLightsPerCluster): a cluster over the cap keeps its most important lights (light_before in cluster_cull.slang)
    bool light_fold = true;  // a light the cluster drops (cap, Disabled, no atlas tile) folds into the cluster's ambient term; false only for checks
    // density and memory levers (manual 15, "Density and memory levers")
    float rain_density = 1;           // the share of the rain's drops drawn, 0.25 to 1
    bool rain_drops = true;           // the drops of the rain; off leaves the rain's haze
    bool rain_impacts = true;         // where they end: splashes, decals and rings on water (manual 38, "Rain impacts")
    bool rain_decals = true;          // of these the decals: ripples and wet spots on dry ground
    bool rain_wetness = true;         // the wet surfaces and the puddles a Wetness of the world leaves (manual 38, "Wetness")
    bool overhead_map = true;         // the depth map from above that keeps rain and lying snow off covered places (manual 15, "The map from above")
    float vegetation_density = 1;     // the share of the vegetation cells' places drawn past 24 m, by the rank of each, 0.25 to 1
    // the vegetation cells (manual 48, "Quality keys"): drawn, every plant's reach scaled, the caster list, the stage that grows and culls
    bool vegetation_cells = true;
    float vegetation_reach = 1;       // 0.25 to 1
    float vegetation_shadow_sway = 1; // texels of a sun level a swaying plant's tip may stand from its kept shadow, 1 to 8
    bool vegetation_shadows = true;
    VegetationStage vegetation_stage = VegetationStage::Auto;
    std::uint32_t texture_mip_limit = 0;  // top mips a texture bound from now on leaves out, 0 to kTextureMipLimitMax
    // render scale (manual 15, "Render scale"): the frame camera's targets at this share of its rect, upscaled in the last pass
    float render_scale = 1;           // kRenderScaleMin to 1
    RenderScaleFilter render_scale_filter = RenderScaleFilter::Bicubic;
    float mip_bias = kMipBiasAuto;    // levels the materials' texture reads lose, kMipBiasMin to 0, or kMipBiasAuto (manual 15, "Mip bias")
    // The temporal upscaler replaces the TAA resolve.
    UpscalerBackend upscaler = UpscalerBackend::None;
    UpscalerMode upscaler_mode = UpscalerMode::Quality;
    std::uint32_t display_width = 0, display_height = 0;  // set by render for a scaled frame: the rect before the scale (aspect, LOD pick)
    // Impostors (manual chapter 15, "Impostors"): the runtime forms and the profile's bake settings
    bool impostors = true;                    // false: the last mesh LOD draws where an impostor would
    bool impostor_blend = true;               // three frames blended by the view direction; false: the nearest frame
    bool impostor_parallax = true;            // one parallax step through the baked depth (when impostor_march_steps is 0)
    std::uint32_t impostor_march_steps = 24;  // depth texels a ray walks through at most (0 to 32; 0 takes the single parallax step)
    bool impostor_transmission = true;        // thin-surface translucency on impostors with captured transmission
    bool impostor_wind = true;                // wind sway on impostors whose source material sets _WindSway
    bool impostor_cross_fade = true;          // the last mesh LOD cross-fades into the impostor (with lod_cross_fade and the renderer's lod_fade_width or lod_fade_animate)
    std::uint32_t impostor_frames = 12;       // bake: frames per side of the view grid where the component leaves 0
    std::uint32_t impostor_frame_size = 128;  // bake: texels per frame side where the component leaves 0
    // Far-field proxies (manual chapter 15, "Far-field proxies"): the runtime switch, then the bake's grid and budget
    bool hlod = true;                           // false: every cell draws its sources
    bool sky_night = true;                      // the physical sky's stars and Milky Way (manual 38, "The night sky"); false: the moon alone
    bool sky_gpu_tables = true;                 // the sky-view tables (the weather's, the authored physical sky's) on the GPU where the device writes RGBA32F (manual 38); false: on the CPU
    bool sky_table_prefetch = true;             // a weather transition's next stairs' atmosphere tables built on a worker ahead of them (manual 38)
    float hlod_switch_distance = 512;           // metres from the camera to a cell's proxy box beyond which the proxy draws
    float hlod_fade_width = 0.1f;               // the share of the switch distance past it over which source and proxy cross-fade (with lod_cross_fade)
    float hlod_cell_size = 256;                 // bake: the side of a cell of the XZ grid, metres
    std::uint32_t hlod_triangle_budget = 8192;  // bake: triangles per cell
    // QualitySettings.anisotropicFiltering over every material texture's Aniso Level (manual 15, "Texture samplers")
    assets::AnisotropicFiltering anisotropic_filtering = assets::AnisotropicFiltering::Enable;
    // Every material sampler reads mip 0 without anisotropy (derivative-free references); not a project setting.
    bool material_samplers_mip0 = false;
    // false: material samplers without their mip bias, as a GPU without the sampler LOD bias samples
    bool material_samplers_lod_bias = true;
    // Metal: guard derivative-using fragment stages with [[barycentric_coord]] for per-triangle quads (chapter 08, "Flat values"); off by default in players and the editor.
    bool metal_quad_guard = false;
    float reference_fsr_scale = 0;  // FSR scene measurement only, zero uses the mode
    // A reference frame under this fixed sub-pixel offset (pixels, right and down) at fade phase 0: it reads the camera's history and advances none.
    bool reference_offset = false;
    float reference_offset_pixels[2] = {0, 0};
    std::uint64_t frame_camera = 0;     // the camera entity (Entity::id) that renders the frame; 0: the highest priority screen camera
    // 255 preserves the component; other values override its rendered state without changing simulation data.
    std::uint8_t quality_weather_tier = 255, quality_ocean_tier = 255, quality_clouds = 255;
    WaterWeatherTier water_weather_tier = WaterWeatherTier::Auto;  // the profile's water and weather tier (manual 37, "Quality tiers and the sampled sea")
    float ao_thickness = kAoThickness;
    AmbientOcclusionForm ambient_occlusion = AmbientOcclusionForm::Full;  // the AmbientOcclusion feature's form at most (manual 15, "Ambient occlusion"); off in low and deck
    SceneClipmapTier scene_clipmap = SceneClipmapTier::High;  // the scene clipmap and the sky light it shadows (manual 15, "Scene clipmap"); low in low and deck
    FinalGather final_gather = FinalGather::Off;
    float final_gather_distance = 16.0f;
    float final_gather_thickness = 0.25f;
    bool final_gather_temporal = true;
    bool final_gather_split = true;
    std::uint32_t final_gather_samples = 8;
    bool sky_visibility = false, local_visibility = false;  // share sky and local shadow reads at one sample
    GiBounce gi_bounce = GiBounce::Off;  // the clipmap's cell light field (manual 15, "Scene clipmap"): vertex or pixel reads the cells, off runs no light passes
    ReflectionsTier reflections = ReflectionsTier::Off;  // traced reflections (manual 15, "Traced reflections"): off, half or full; the presets set half in medium and full in high
    bool reflections_world = true;                        // a ray the screen loses goes on through the scene clipmap, whose cells then carry light
    bool reflections_transparent = true;                  // the nearest transparent surface traces too, and the water's lost rays go on through the scene clipmap
    float reflections_roughness = 0.6f;                   // the roughest lobe a ray is traced for; the last quarter fades to the probes
    float reflections_strength = 1;                       // the traced light's share over the probes and the sky
    float reflections_distance = 100;                     // the longest ray on the screen in metres
    float reflections_thickness = 0.25f;                  // how thick a surface on the screen counts in metres
    bool prepass_depth = true;                                // the prepass writes the scene's depth where both hold one sample; false: its own buffer, for a cost measurement (manual 15, "Depth")
    bool depth_equal = true;                                  // cutouts and solids shade once, against a depth written before them (manual 15, "Cutouts shaded once"); false: in draw order
    bool depth_normals_prepass = true;                        // the depth-normals prepass default on in medium and high, off in low (manual 15, "Depth")
    bool sun_visibility = false;                              // true: the main light's shadow resolved once per pixel behind the prepass (manual 15, "Sun visibility"); false: every fragment searches it
    ShadowPenumbraTier shadow_penumbra = ShadowPenumbraTier::High;  // variable shadow penumbra from light source angle and radius (manual 15, "Shadow penumbra"): off in low, medium, high
    ContactShadowsTier contact_shadows = ContactShadowsTier::High;  // screen-space contact shadows (manual 15, "Contact shadows"): off in low, medium sun only, high sun plus up to four local lights
    SkinScatterTier skin_scatter = SkinScatterTier::High;           // skin scattering form (manual 15, "Skin shading"): lookup in low/deck/mobile, medium 8 taps (1 sample), high 16 taps
    float contact_shadow_length = 0.25f;                      // contact shadow ray march reach in metres near the camera
    float contact_shadow_thickness = 0.04f;                   // thickness tolerance in metres so thin objects do not cast long false shadows
    bool contact_shadows_temporal = true;                     // temporal reprojection and neighbourhood clamping of jittered contact shadows
    bool dynamic_gi = false;  // explicit opt-in for the scene clipmap without Environment::dynamic_gi (CLI and tests; manual 15, "Scene clipmap")
    // The low tier's automatic forms (manual 15, "Quality tiers"): SH per vertex, screen-space decals and water at Low where Auto, no built-in soft-particle copy.
    bool low_forms = false;
    std::uint32_t cloud_march_divisor = 0;  // the volumetric clouds' march: pixels per march texel along each axis, 2, 4 or 8; 0 the tier's (manual 38)
    std::uint32_t cloud_march_steps = 0;    // the most steps a cloud march ray takes, 8 to 128; 0 the tier's 128, 96 or 64 (manual 38, "The march")
    std::uint32_t cloud_history_divisor = 0;  // the clouds' history: pixels per history texel along each axis, 1 or 2; 0 the default 1 (manual 38)
    bool water_wet_banks = true;  // lakes, rivers and the sea wet what touches them (manual 37, "Wet banks"); false: a tier's census lists no wet form for them
    WaterSurfaceDetail water_surface_detail = WaterSurfaceDetail::Auto;  // the water surface's detail (manual 37, "Surface detail"); Auto: Low at tier Low, else Full
    bool clouds_full_resolution = false;  // the volumetric clouds march every pixel (captures; manual 38, "Quality tiers")
    bool light_shafts = true;  // the Weather's fog takes cloud and scene shadows from a froxel volume at Medium and High (manual 38, "Light shafts")
    FogLightsMode fog_lights = FogLightsMode::Auto;  // point and spot lights shine in the fog through a froxel volume at Medium and High (manual 15, "Lights in the fog")
    bool cloud_detail = true;     // the volumetric clouds' detail erosion at Medium and High (manual 38, "Switches")
    bool cloud_near = true;       // the volumetric clouds' near span while the camera is near the shell (manual 38, "Switches")
    bool cloud_alto = true;       // the volumetric clouds' alto shell at Medium and High (manual 38, "Switches")
    bool cloud_cirrus = true;     // the cirrus as a volume at High; off: the sky's 2D cirrus (manual 38, "Switches")
    bool cloud_far_deck = true;   // the volumetric clouds' far deck past the march's fade (manual 38, "Switches")
    bool cloud_shadows = true;    // the clouds' shadow map over the main light, the volumetric clouds' sky deck in the bake at Medium and High (manual 38, "Cloud shadows")
    const ExtractedCamera* view = nullptr;  // the frame's camera instead of the world's (the editor viewport's); not owned
    std::uint64_t parallax_camera_2d = 0;   // Camera2D entity whose pixel grid and parallax apply to view (editor Game Pixels)
    bool neutral_light = false;  // a fixed key and fill and a flat ambient in place of the world's lights, ambient, reflections and probes (manual 15, "Neutral light")
    float neutral_turn = 0;                 // that light turned around the up axis, in degrees, counter-clockwise from above
    float neutral_height = kNeutralHeight;  // and how high its key stands over the horizon, in degrees
    ViewEffects effects;         // the Scene view's switches; a camera's own choice joins them (settings_of_camera)
    // The world terrain (manual 15, "Terrain"): false draws none; terrain_lod false draws every chunk whole at its coarsest level
    bool terrain = true;
    bool terrain_lod = true;
    bool terrain_shadows = true;         // false: the terrain receives shadows and casts none
    float terrain_lod_distance = 96;     // metres the finest level reaches; each level reaches twice the one before
    bool terrain_layers = true;          // false: the colour map near too (or the material's one colour), no layer read
    bool terrain_normal_maps = true;     // false: the layers' normal maps are not read (the low profile compiles none)
    bool terrain_mask_maps = true;       // false: no mask array, the layers' constants and the bilinear blend (the low profile compiles none)
    bool terrain_stochastic = true;      // false: plain layer tiling, no stochastic cells variant (the low and deck tiers)
    bool terrain_relief = false;         // the layers' depths and the ground patches move the ground near the camera; false: it lies flat, the patches on it (the low profile and texture slots draw neither)
    float terrain_relief_distance = 48;  // metres where the relief has faded into the flat ground
    std::uint32_t terrain_relief_detail = 1;  // steps a pixel takes through the ground's heights finer than its points, near the camera; 1: none, the layers join by their heights; 0: neither
    float terrain_relief_step = 0.016f;  // metres between the relief's points at the camera, each ring around it twice as wide
    float terrain_colour_distance = 1200;  // metres where the colour map has replaced the layers (the blend starts at three quarters)
    std::uint32_t terrain_layer_size = 0;  // the layer arrays' texels at most when a terrain is created (top mips dropped); 0: the layers' own
    TerrainSample terrain_sample = TerrainSample::Full;  // mesh shader graph terrain sampling: off, colour map only, or full layer blend
    bool operator==(const RenderSettings&) const = default;
    bool view_work = false, opaque_overdraw = false;  // diagnostics for a measured frame
};
namespace detail {
[[nodiscard]] double picture_seconds(const RenderSettings& settings) noexcept;
}
// Debug view 17: the light of the scene clipmap's cells, an overlay pass over the lit frame (manual 15, "Debug views"); it forces the prepass.
inline constexpr std::uint32_t kClipmapLightDebugView = 17;
// The debug view the material shaders draw: the clipmap's 17 and the occlusion views 18 and 19 draw the lit image and lay their view over it, 23 to 26 replace it after the stack.
// Scene view draw mode debug views (manual 15, "Debug views"): 3 and 30..35, 39 in material shaders; 36..38 in the view mode overlay pass.
inline constexpr std::uint32_t kShadowCascadesDebugView = 3;
inline constexpr std::uint32_t kUnlitDebugView = 30;
inline constexpr std::uint32_t kLightingDebugView = 31;
inline constexpr std::uint32_t kRoughnessDebugView = 32;
inline constexpr std::uint32_t kMetallicDebugView = 33;
inline constexpr std::uint32_t kLodDebugView = 34;
inline constexpr std::uint32_t kMipDebugView = 35;
inline constexpr std::uint32_t kWireframeDebugView = 36;
inline constexpr std::uint32_t kShadedWireframeDebugView = 37;
inline constexpr std::uint32_t kOverdrawDebugView = 38;
inline constexpr std::uint32_t kTexelDensityDebugView = 39;
[[nodiscard]] constexpr bool is_view_mode_overlay(std::uint32_t view) noexcept { return view == kWireframeDebugView || view == kShadedWireframeDebugView || view == kOverdrawDebugView; }
// The cells by the walk's state and the portals open or closed over the lit image (manual 15, "Cells and portals").
inline constexpr std::uint32_t kPortalsDebugView = 41;
[[nodiscard]] constexpr std::uint32_t shader_debug_view(const RenderSettings& s) noexcept { return (s.debug_view >= 42 && s.debug_view <= 44) || s.debug_view == kClipmapLightDebugView || s.debug_view == 18 || s.debug_view == 19 || s.debug_view == kPortalsDebugView || is_reflection_view(s.debug_view) || s.debug_view == 23 || s.debug_view == 24 || s.debug_view == 25 || s.debug_view == 26 || s.debug_view == kSkinDebugView || is_view_mode_overlay(s.debug_view) ? 0u : s.debug_view; }
// The view in words, as the Scene view's Draw Mode menu names it: "wireframe", "normals", else "debug view 12".
[[nodiscard]] std::string debug_view_name(std::uint32_t view);
// Debug view 49: green where the forward pass takes the resolved sun shadow, red where a fragment searches the atlas (manual 15, "Sun visibility").
inline constexpr std::uint32_t kSunVisibilityDebugView = 49;
// Compile-time debug view groups (JAGE_DEBUG_GROUP 0..6 in lighting.slang, manual 15 "Debug views").
inline constexpr std::uint8_t kDebugViewGroupCount = 7;
// The forms of a surface's forward stages: the debug view's group in the low bits, the kinds below above it.
using StageGroup = std::uint16_t;
// Beside the debug view's group in Bucket::debug_group: a blended surface, whose forward fragments compile with JAGE_BLENDED (manual 38, "Mist")
inline constexpr StageGroup kBlendedStages = 0x80;
// The same for a forward pass of several samples a pixel, whose programs compile with JAGE_COVERED_INPUTS (manual 07, "Centroid inputs")
inline constexpr StageGroup kCoveredStages = 0x40;
// The same for a frame without a scene clipmap, whose forward fragments compile with JAGE_NO_CLIPMAP (manual 15, "The form without a clipmap")
inline constexpr StageGroup kNoClipmapStages = 0x20;
// The same for a world without traced reflections, planar probes, cookies and light profiles (JAGE_PLAIN_LIGHTS; manual 15, "The light forms")
inline constexpr StageGroup kPlainLightStages = 0x100;
// The same where no directional light throws a shadow either (JAGE_NO_SUN_SHADOW): only with kPlainLightStages
inline constexpr StageGroup kNoSunShadowStages = 0x200;
// The same for settings without variable penumbra (JAGE_NO_PENUMBRA)
inline constexpr StageGroup kNoPenumbraStages = 0x400;
inline constexpr StageGroup kLightStages = kPlainLightStages | kNoSunShadowStages;
// In place of a group, for a pass that does not light: whichever of the forms' stages are there, its own are alike in all.
inline constexpr StageGroup kPassStages = 0xFFFF;
[[nodiscard]] constexpr std::uint8_t debug_view_group(std::uint32_t debug_view) noexcept {
    if (debug_view == 10u || debug_view == 15u || debug_view == 16u || debug_view == 45u) return 1u;
    if (debug_view == 3u || debug_view == 20u || debug_view == 22u) return 2u;
    if (debug_view == 1u || (debug_view >= 5u && debug_view <= 8u)) return 3u;
    if (debug_view == 21u || debug_view == kSunVisibilityDebugView) return 4u;
    if (debug_view == 28u) return 5u;
    if (debug_view == 31u) return 6u;
    return 0u;
}
// Debug view 23: the forward pass's motion target, a still pixel mid grey (manual 15, "Debug views"); it forces the motion form.
inline constexpr std::uint32_t kMotionDebugView = 23;
// Debug view 24: the motion target's reactive channel as grey, black in a multisampled frame, which has none; it forces the motion form.
inline constexpr std::uint32_t kReactiveDebugView = 24;
// Debug views 25 and 26: the history's share of each pixel as grey, and why the resolve gave its history up; the lit image without the method.
inline constexpr std::uint32_t kHistoryWeightDebugView = 25, kHistoryRejectionDebugView = 26;
// The temporal method's sizes: the frame it renders, the frame it resolves to (the same until an upscaling resolve).
struct FrameSizes { std::uint32_t render_width, render_height, output_width, output_height; };
// A frame's sub-pixel offset: pixels moves the image right and down by them; ndc is what with_jitter adds.
struct Jitter { float pixels[2]; float ndc[2]; std::uint32_t phase, phases; };
// Centered Halton(2, 3) samples start at index 1. Zero phases selects the TAA cycle.
[[nodiscard]] Jitter temporal_jitter(std::uint32_t frames_since_reset, const FrameSizes& sizes, std::uint32_t phases = 0) noexcept;
// A fixed offset in pixels as a Jitter of one phase.
[[nodiscard]] Jitter fixed_jitter(float pixels_x, float pixels_y, std::uint32_t width, std::uint32_t height) noexcept;
// row 0 += ndc[0] * row 3, row 1 += ndc[1] * row 3: clip.xy += ndc * clip.w for perspective, orthographic and off-axis projections alike
[[nodiscard]] Mat4 with_jitter(const Mat4& projection, const float ndc[2]) noexcept;
// The fade stipple's turn of a phase, the same in the prepass and the forward pass: (the phase's bit reversal + 0.5) / phases; 0 at one phase.
[[nodiscard]] float temporal_fade_phase(const Jitter& jitter) noexcept;
// The projection that decides what to draw under jitter: the four side planes out by `pad` pixels, diag(w / (w + 2 pad), h / (h + 2 pad), 1, 1) * projection.
[[nodiscard]] Mat4 padded_projection(const Mat4& projection, std::uint32_t width, std::uint32_t height, float pad) noexcept;
// Whether a frame with these settings may carry jitter: every debug view but 23 to 26 and the exposure debug view are diagnostic frames without it.
// The backends whose prepass may fill the scene's depth: a bucket's two pipelines are proven to agree on every vertex's depth there (manual 15, "Depth").
[[nodiscard]] constexpr bool prepass_depth_proven(rhi::Backend backend) noexcept { return backend == rhi::Backend::Metal || backend == rhi::Backend::D3D12; }
[[nodiscard]] constexpr bool jitter_allowed(const RenderSettings& s) noexcept { return !s.exposure_debug && (s.debug_view == 0 || (s.debug_view >= 23 && s.debug_view <= 26)); }
struct LocalShadowState;
// Debug view 20: each surface in the colour of the face of the first shadowed spot or point light in range (manual 15, "Debug views").
inline constexpr std::uint32_t kLocalShadowDebugView = 20;
// The colour of a local shadow face in the debug view and the atlas map: 16 texels dark red up to 1024 violet, 2048 pink, 4096 and more white.
void local_shadow_face_colour(std::uint32_t face, float rgb[3]) noexcept;
// The local atlas as an RGBA8 map (at most `max_side` square): depths in grey, each tile framed in its face's colour, full where it drew this
// frame and at 40 percent where it kept its depths, moving-layer tiles framed in magenta; free texels near black.
void local_shadow_atlas_map(const LocalShadowState& state, std::span<const float> depths, std::uint32_t side, std::uint32_t max_side, std::vector<std::uint8_t>& rgba, std::uint32_t& out_side);
struct SunShadowState;
// Debug view 22: each surface in the colour of what the first shadowed sun's level holding it did this frame (manual 15, "Debug views").
inline constexpr std::uint32_t kSunCacheDebugView = 22;
// What a sun level's static tile did in a frame: kept its depths, drew whole, or scrolled them by whole texels and drew the entering strips.
enum class SunLevelDraw : std::uint8_t { Kept, Drawn, Scrolled };
[[nodiscard]] const char* sun_level_draw_name(SunLevelDraw draw) noexcept;
// The colour of a sun level in debug view 22: drawn red, scrolled yellow, kept blue, each level 15 percent darker than the one inside it.
void sun_cache_level_colour(SunLevelDraw draw, std::uint32_t level, float rgb[3]) noexcept;
// Debug view 22's stripes over a level with a moving tile: magenta, at 40 percent where the tile kept its depths for its interval.
void sun_cache_moving_colour(bool drawn, float rgb[3]) noexcept;
// A scaled frame's rect before the scale: the projection's aspect reads it (manual 15, "Render scale").
[[nodiscard]] inline std::uint32_t unscaled_width(const RenderSettings& s) noexcept { return s.display_width != 0 ? s.display_width : s.width; }
[[nodiscard]] inline std::uint32_t unscaled_height(const RenderSettings& s) noexcept { return s.display_height != 0 ? s.display_height : s.height; }
// The view's height in thresholds against the 1080 the levels' screen fractions are made for: 1 at 1080 lines and one pixel.
[[nodiscard]] float mesh_lod_scale(const RenderSettings& s, std::uint32_t lines) noexcept;
[[nodiscard]] float mesh_lod_scale(const RenderSettings& s) noexcept;
// What an impostor's screen_fraction is multiplied with, so that it stays a share of the view's height; a threshold over one pixel brings it nearer.
[[nodiscard]] float impostor_lod_scale(const RenderSettings& s) noexcept;
// The size the frame camera renders at for a rect: each side times render_scale, rounded, at least 1.
[[nodiscard]] std::array<std::uint32_t, 2> render_scale_size(const RenderSettings& s, std::uint32_t width, std::uint32_t height) noexcept;
// The levels a camera's materials add to every texture read (manual 15, "Mip bias"): `s` at the camera's render size, whether its frame is
// jittered over a history, and the upscaler that resolves it.
inline constexpr float kTemporalMipBias = -0.5f;
[[nodiscard]] float mip_bias_of(const RenderSettings& s, bool temporal, UpscalerBackend upscaler) noexcept;
// A component's tier over the settings' (Auto on both: Low with the low forms, High elsewhere); never Auto.
[[nodiscard]] WaterWeatherTier resolve_water_weather_tier(WaterWeatherTier component, const RenderSettings& s);
// What a camera draws with: `settings` without the effects its Camera::effects leave out.
[[nodiscard]] RenderSettings settings_of_camera(const RenderSettings& settings, const CameraEffects& effects);
// The settings' surface detail at a resolved tier: its own when set, else Low at tier Low and Full above it; never Auto.
[[nodiscard]] WaterSurfaceDetail resolve_water_surface_detail(WaterWeatherTier tier, const RenderSettings& s) noexcept;
// The variant of an impostor bucket (ImpostorVariant and LitVariant bits).
[[nodiscard]] std::uint32_t impostor_variant(const RenderSettings& s, const GpuMaterial& impostor, bool fading, bool low_profile) noexcept;
// The variant of a far-field proxy bucket (LitVariant bits).
// kLitBounce with gi.bounce and a scene clipmap, else 0
[[nodiscard]] std::uint32_t bounce_bit(const RenderSettings& s) noexcept;
[[nodiscard]] std::uint32_t graph_opaque_bit(std::uint32_t program, const GpuMaterial& rec, bool fading) noexcept;
[[nodiscard]] std::uint32_t hlod_variant(const RenderSettings& s, const GpuMaterial& proxy, bool fading, bool low_profile) noexcept;
// The frame bits of Lit's reduced specialised variants (LitVariant); 0 where Lit draws its full lighting through the specialised entries
[[nodiscard]] std::uint32_t lit_frame_bits(const RenderSettings& s, bool low_profile) noexcept;

// _Time's wrap without a valid setting: 3600 s holds every loop of 1 to 6, 8, 9, 10, 12, 15 and 16 s.
inline constexpr double kShaderTimePeriod = 3600.0;
// The period of the split clock (shader_clock.slang): whole periods and the seconds within one.
inline constexpr double kShaderClockPeriod = 256.0;
// The camera block's _Time (wrapped at `period`), _SinTime, _CosTime, unity_DeltaTime and split clock.
struct ShaderTime { float time[4], sin_time[4], cos_time[4], delta_time[4], clock[4]; };
[[nodiscard]] ShaderTime shader_time(double seconds, double delta, double period = kShaderTimePeriod) noexcept;
// The camera block's clock: the delta is the step since the last frame with another time, both kept in double; 0 when the time went back.
struct ShaderClock {
    double last = 0, delta = 0;
    bool started = false;
    [[nodiscard]] ShaderTime advance(double seconds, double period = kShaderTimePeriod) noexcept;
};
// Whole 256 s periods in three bytes (wrapping after 2^32 s) and the seconds within one; below zero and not finite: zero.
void shader_clock_split(double seconds, float (&out)[4]) noexcept;
// Whole cycles modulo 2^32 and the fraction of a rate times a split clock.
struct ClockCycles { std::uint32_t whole = 0; float fraction = 0; };
// clock_cycles of shader_clock.slang, operation for operation; |rate| below 2^24, else (and for a bad clock) zero.
[[nodiscard]] ClockCycles clock_cycles(const float (&clock)[4], float rate) noexcept;
// value modulo period in [0, period), reduced in double and narrowed last.
[[nodiscard]] float wrap_phase(double value, double period) noexcept;
// A drift at a rate that may change (clouds along the wind), integrated in double (manual 07, "Shader clock").
struct PhaseClock {
    double value = 0;    // modulo the period of the last advance
    double seconds = 0;  // of the last advance
    double step = 0;     // what the last advance added: rate * dt, 0 after a placement
    bool started = false;
    // Steps of at most max_step seconds either way integrate; a first call or a larger jump places at rate * seconds.
    [[nodiscard]] float advance(double seconds, double rate, double period, double max_step = 1.0) noexcept;
    // value / cell as whole cells modulo 2^32 and their fraction; a lattice that does not repeat advances with period cell * 2^32.
    [[nodiscard]] ClockCycles cells(double cell) const noexcept;
};
// RenderSettings::post_time of a frame: its seconds within a 64 s period (below zero too), which the grain and dithering hashes resolve after days.
[[nodiscard]] float post_time_of(double seconds) noexcept;

// Frames without a shadow view of a smaller size before the shadow atlas shrinks to it: a light that flickers does not rebuild a 64 MiB texture every frame.
inline constexpr std::uint32_t kShadowAtlasShrinkFrames = 60;
// Count and flags, 64 indices, folded RGB, the cutoff at the centre, the first omitted score (manual 15).
inline constexpr std::uint32_t kClusterStride = 70;
inline constexpr std::uint32_t kClusterShareBit = 0x40000000u;
inline constexpr std::uint32_t kClusterFoldBit = 0x80000000u;
// Occlusion::Auto tests a camera's draws from this many live renderer parts in the instance store on.
inline constexpr std::uint32_t kOcclusionAutoRecords = 4096;
// Occlusion::Auto pauses a camera for kOcclusionAutoPause frames when a measured frame culled fewer triangles than this.
inline constexpr std::uint64_t kOcclusionAutoTriangles = 1000000;
inline constexpr std::uint32_t kOcclusionAutoPause = 64;
// The shadow views' occlusion test: the light cluster grid's froxels, the receivers' tile side, the views it takes at most.
inline constexpr std::uint32_t kOcclusionFroxelsX = 32, kOcclusionFroxelsY = 18, kOcclusionFroxelsZ = 24, kOcclusionReceiverTile = 128, kOcclusionShadowViews = 16;
inline constexpr std::uint32_t kOcclusionFroxelChunk = 8;  // slices of a froxel column one receiver quad covers

// What a frame drew a material with: its own programs, or, while one of them is in the making, a plain surface or nothing. The larger one counts over all its draws.
enum class MaterialPrograms : std::uint8_t { NotDrawn = 0, Made = 1, Failed = 2, Making = 3 };

struct RenderStats {
    std::uint32_t instances = 0, visible = 0, buckets = 0, draws = 0, lights = 0, transparent_draws = 0, outline_draws = 0;
    std::uint32_t sprites = 0, sprite_draws = 0;
    // Of the frame whose fence completed last (manual 15, "Binding counts"): on texture slots the device's texture binds on draw units and
    // its slot-map and record-map writes; on table devices 0 binds and the window switches.
    std::uint64_t texture_binds = 0, table_writes = 0;
    std::uint64_t camera_triangles_asked = 0, camera_triangles_drawn = 0;
    std::uint64_t shadow_triangles_asked = 0, shadow_triangles_drawn = 0, triangle_excess = 0;
    std::uint32_t triangle_budget = 0;
    float triangle_error = 1;
    std::uint64_t triangles = 0, vertices = 0;  // the camera draws' triangles and vertices, instances counted
    std::uint32_t box_culled = 0;  // instances whose sphere meets the camera frustum but whose world box does not
    std::uint32_t range_culled = 0, range_cells = 0, range_cells_out = 0;  // slots past their LOD group's range, decided by no pass; the range cells and those out (manual 15, "Range cells")
    std::uint32_t shadow_views = 0, shadow_draws = 0, shadow_casters = 0, shadow_casters_culled = 0, shadow_depth_draws = 0;  // depth draws: casters through the stage without clips
    std::uint32_t shadow_atlas = 0;  // the atlas texture's side this frame: the smallest power of two the views fit in, up to the setting's cap
    bool gpu_cull = false;           // the cull stage ran on the GPU this frame: the opaque lists and their counts stayed on the device
    bool gpu_shadow_cull = false;    // the shadow views were culled on the GPU this frame (at most cull::kMaxViews views)
    std::uint32_t cull_rebuilds = 0; // the cull stage's slot tables made whole so far (store reset, window or key inputs changed)
    double cull_rebuild_ms = 0;      // the last of them
    std::uint32_t cull_placed = 0;   // the renderers put into those tables so far: all of them when the tables are made, else the changed ones
    std::uint32_t lod_group_picks = 0, lod_fallback_searches = 0, lod_groups_checked = 0;
    std::uint32_t cull_compared = 0; // the instances the frame's cameras compared with their cull records so far: a still frame compares only its draws and far-field proxies
    std::uint32_t casters_visited = 0;       // the casters the frame camera's shadows looked at: the changed ones and those in motion, none in a still frame
    std::uint32_t shadow_picks_decided = 0;  // the casters whose shadow pick was made again: the changed ones, and those with levels, a group or a cell when the camera moved
    std::uint32_t shadow_casters_decided = 0;  // the casters the CPU stage's shadow lists read: those in motion where moving tiles alone draw, none where every tile is kept
    std::uint32_t sun_boxes_made = 0;          // the instances whose box was made again for the depths under the sun's moving casters
    std::uint32_t cull_words = 0;    // the GPU stage's bit words this frame: the camera's positions, and each shadow view's where it culls them
    std::uint32_t draw_runs = 0, run_keys = 0;  // draw-count runs of the camera and the shadow views this frame, and the keys they hold
    std::uint32_t run_draws = 0;     // the draws the GPU issued in them (the late counts' frame)
    std::uint32_t run_commands = 0;  // draw-count commands the passes recorded: render_to_image's frame, else the frame before
    bool cluster_cull = false;       // the light culling ran on the GPU this frame (a local light or a reflection probe); else the lists were written on the CPU
    bool cluster_fold = false;       // the culling's fold variant ran: a light may be dropped this frame
    bool cluster_cpu = false;        // the light culling's lists were made on the job system: a device without compute_buffers, or set_cpu_cluster_lists
    std::uint32_t lights_folded = 0;  // shadowed lights the atlas held no room for, folded instead of drawn unshadowed
    std::uint32_t light_functions = 0;  // lights that read a cookie or an IES profile this frame: each has a second record behind the table's lights
    std::uint32_t light_functions_plain = 0;  // lights whose cookie or profile found no layer this frame (manual 15, "Light cookies")
    std::uint32_t light_layers_drawn = 0;     // cookies and profiles drawn into their arrays this frame
    // the local shadow cache this frame: lights with a tile, their views drawn, kept and waiting for the update budget, lights below their screen size
    std::uint32_t local_shadow_lights = 0, local_shadow_views_rendered = 0, local_shadow_views_cached = 0, local_shadow_views_deferred = 0, local_shadow_lights_shrunk = 0;
    std::uint32_t local_shadow_views_moving = 0;   // moving-layer views drawn this frame (the casters that move, over the static tiles)
    std::uint32_t shadow_penumbra_records = 0;  // light and shadow view records that carry a variable penumbra tier (manual 15, "Shadow penumbra")
    std::uint32_t shadow_penumbra_guards = 0;   // point lights whose cube faces widen their guard for the penumbra
    std::uint32_t local_shadow_atlas = 0;          // the local atlas's side
    std::uint64_t local_shadow_texels_rendered = 0;
    // the sun's cached levels this frame: static tiles drawn and kept, moving tiles drawn, caster draws of every sun view (manual 15, "Sun shadow cache")
    std::uint32_t sun_shadow_views_rendered = 0, sun_shadow_views_cached = 0, sun_shadow_views_moving = 0, sun_shadow_draws = 0;
    std::uint32_t sun_shadow_views_scrolled = 0, sun_shadow_strips = 0;  // levels whose kept depths moved by whole texels, and the strips drawn where they entered
    std::uint32_t sun_shadow_rects = 0;                                  // dirty rects drawn where a caster at rest changed
    std::uint32_t sun_shadow_picks = 0;                                  // casters at rest whose shadow pick the sun's kept levels hold
    std::uint64_t sun_shadow_texels_rendered = 0;                        // texels of the sun's tiles drawn this frame: whole levels, strips, rects and moving tiles
    std::uint32_t sun_shadow_views_moving_kept = 0;                      // moving tiles kept for their interval
    std::uint32_t sun_shadow_turns = 0;                                  // suns whose levels took the light's new direction this frame (past the turn threshold)
    std::uint32_t sun_blend_direct = 0, sun_blend_grids_built = 0, sun_blend_grids_kept = 0;  // blend tests settled by a moving box, new depths or kept depths
    double sun_shadow_cache_ms = 0;                                      // CPU time of the sun cache's work: the turn threshold, the levels' plan with the changed picks, and the procedural digests
    bool motion_depth = false;       // the linear depth was written beside the colour this frame (a pass reads it)
    bool velocity = false;           // and the velocity with it (motion blur, a feature that reads it)
    FinalGather final_gather = FinalGather::Off;
    std::string_view final_gather_reason = "off";
    std::uint32_t gi_trace_width = 0, gi_trace_height = 0;
    std::uint64_t gi_trace_texels = 0, gi_rays = 0, gi_gpu_bytes = 0;
    bool gi_history_used = false;
    bool forward_split = false;      // the forward pass split at the opaques
    std::uint32_t forward_passes = 0;  // the forward family's passes: clear, opaques, sky, transparents
    std::uint32_t kept_forms = 0;      // draws in a form made earlier while the worker makes the frame's
    bool held_settings = false;        // drew with the settings before a change whose pipelines the worker still makes
    std::uint64_t shadow_triangles = 0;  // the shadow draws' triangles, instances counted
    std::uint32_t post_passes = 0, feature_passes = 0;
    // The frame camera's temporal method (manual 15, "The resolve"): the AaMethod drawn, its phase, resets, whether a history was read, its bytes.
    std::uint32_t aa_method = 0, jitter_phase = 0, history_resets = 0;
    float texture_lod_bias = 0;  // the frame camera's (Renderer::texture_lod_bias)
    bool history_valid = false;
    std::uint64_t aa_bytes = 0;
    UpscalerBackend upscaler = UpscalerBackend::None;  // the upscaler that resolved the frame camera's frame in the method's place (manual 15, "Upscalers")
    bool depth_normals = false;  // the depth-normals prepass ran
    std::uint32_t depth_normals_draws = 0;  // the buckets it drew
    bool prepass_layers = false;   // the prepass also wrote the rendering layers target (a feature asked: decal layers)
    bool prepass_plane = false;    // the prepass also wrote the receiver's plane, for the sun shadow resolved once per pixel
    bool prepass_zbuffer = false;  // the prepass kept its depth buffer (a feature asked: decal meshes)
    bool prepass_fills_depth = false;  // the prepass wrote the scene's depth and the forward passes loaded it
    std::uint32_t depth_equal_draws = 0, coverage_draws = 0;  // cutout buckets shaded against a depth written before them, and those whose depth a coverage draw wrote
    std::uint32_t solid_depth_draws = 0;  // solid buckets shaded against the depth the forward pass drew first (manual 15, "Solids shaded once")
    std::uint32_t view_waiting = 0;    // pipelines the frame's debug view still waits for: their draws come in later frames (manual 15, "Debug views")
    bool plain_surfaces = false;       // the prepass's surfaces stand under a debug view that cannot draw every bucket yet
    std::uint32_t stand_in_draws = 0;    // buckets a stand-in surface drew in place of a program in the making (manual 15, "Stand-in surfaces")
    std::uint32_t stand_in_waiting = 0;  // of the buckets that take one, those whose stand-in is itself in the making: undrawn
    std::uint32_t lod_fading = 0;  // instances drawn twice in a cross-fade
    std::uint32_t hlod_proxy_draws = 0, hlod_shadow_draws = 0, hlod_culled_sources = 0, hlod_fading_cells = 0, hlod_stale_cells = 0;  // far-field proxies drawn by the camera and the shadow views, source renderers a proxy stands in for, cells cross-fading, cells whose members differ from the bake
    std::uint64_t hlod_proxy_triangles = 0;  // the camera's proxy draws' triangles
    std::uint32_t hlod_streamed_sets = 0, hlod_streamed_shown = 0;  // streamed far-field sets resident, those whose proxies draw this frame
    std::uint64_t hlod_streamed_bytes = 0;    // GPU bytes of the streamed sets' proxy meshes
    std::int64_t hlod_ns = 0;                 // wall time of the frame's far-field bookkeeping: states applied, member count, proxies appended
    std::uint32_t impostors = 0, impostor_draws = 0, impostor_shadow_draws = 0, impostor_prepass_reuse_draws = 0;  // instances on their impostor LOD (a cross-fade's impostor half included), camera and shadow draws of impostor buckets
    bool environment_baked = false;  // the environment bake ran this frame (sky, reflection chain, ambient probe), or a part of a spread one
    std::uint64_t environment_bake_work = 0;  // what the frame's bake or part recorded, in the units of kEnvironmentFrameWork
    std::uint32_t environment_bake_passes = 0;  // the passes of it
    std::uint64_t environment_bake_texels = 0;  // and the texels they write
    std::uint32_t environment_bake_left = 0;  // passes a bake spread over frames has not recorded yet after this frame
    bool environment_bake_started = false;  // the frame recorded a bake's first pass
    bool environment_switched = false;  // a bake spread over frames became the frames' environment this frame
    bool ambient_probe_pending = false;  // the ambient probe's read-back was not in when the camera block took it: the frame shaded with the probe before it
    bool skybox = false;           // the skybox pass drew this frame
    bool sky_with_opaques = false;  // the sky was drawn at the end of the opaques' pass instead of in a pass of its own
    bool opaque_resolved_in_pass = false;  // the opaque copy was resolved at the end of the opaques' pass, no camera-opaque-resolve pass
    std::uint32_t over_water = 0;  // draws features recorded into forward-transparent right after its last water draw
    std::uint32_t folded_resolves = 0;     // render_to_image: resolve-only passes the graph folded into the pass before them
    std::uint32_t dropped_loads = 0;       // render_to_image: attachments loaded after the pass before dropped them (FrameData::dropped_loads); 0 in a right frame
    bool sky_map_baked = false;    // the low tier's sky map was baked this frame (its inputs changed)
    std::uint32_t physical_table_builds = 0, physical_table_gpu_builds = 0;  // the authored physical sky's table built this frame on the CPU, on the GPU
    bool physical_table_gpu = false;  // the authored physical sky drew the GPU's table
    bool depth_texture = false;    // the camera depth texture was copied for this frame's transparents
    bool opaque_texture = false;   // the camera opaque texture was copied for this frame's transparents
    std::uint32_t basemap_bakes = 0;  // terrain base maps baked this frame
    std::uint64_t refused_samplers = 0;  // material sampler states the device refused so far (TextureStore::refused_samplers; each reads the engine's sampler)
    std::uint64_t stale_mesh_lookups = 0;  // lookups of freed or outdated MeshStore handles so far (MeshStore::stale_lookups)
    std::uint32_t material_samplers = 0;  // material sampler states in the texture store's cache
    std::uint32_t water_draws = 0;          // camera draws of JAGE/Water
    // vegetation cells (manual 48, "Drawing"): the commands recorded (counted when recorded: render_to_image's frame, else the frame before)
    std::uint32_t vegetation_draws = 0, vegetation_shadow_draws = 0;   // camera and caster buckets of this frame
    std::uint32_t vegetation_commands = 0;                             // count draws, keys drawn one by one, instanced key draws
    std::uint32_t drawn_instances = 0;      // instances of draws without entities this frame (Renderer::draw_mesh, draw_mesh_instanced)
    std::uint32_t indirect_draws = 0;       // camera draws of draw_mesh_indirect commands
    std::uint32_t indirect_shadow_draws = 0;  // their draws in the shadow views
    std::uint32_t decals = 0;                   // decal projectors drawn this frame (after the distance fade and the frustum)
    std::uint32_t decal_meshes = 0;             // decal meshes drawn this frame
    std::uint32_t decal_draws = 0;              // instanced decal draws this frame (every pass)
    bool dbuffer = false;                       // the decal buffers were written and Lit read them this frame
    bool decal_screen_space = false;            // the screen space decal pass ran this frame
    std::uint32_t queued_decals = 0;            // queued decals drawn this frame (after the frustum and the distance fade)
    std::int64_t queued_decal_cpu_ns = 0;       // CPU time of their culling, records and draw list this frame
    std::uint32_t reflection_probes = 0;        // probe records the shaders see this frame
    std::uint32_t reflection_probes_visible = 0;  // probes in the camera's culling result (capped)
    std::uint32_t reflection_probe_stand_ins = 0;  // visible probes past the cap drawn with the nearest kept probe's capture
    std::uint32_t cameras = 0;                  // cameras rendered this frame: target cameras, lower screen cameras and the frame camera
    std::uint32_t derived_materials = 0;        // materials made from a property block for the instances drawn this frame
    std::uint64_t stale_material_lookups = 0;   // lookups the material and decal material stores refused for a removed material's handle, since they were made
    std::uint32_t probe_faces = 0;              // cube faces captured this frame
    std::uint32_t planar_probes = 0;            // placed mirrors the frame shows (manual 15, "Planar reflection probes")
    std::uint32_t probe_chains = 0;             // probe chain passes (raster, source, convolution, copy) this frame
    std::uint64_t probe_filter_texels = 0;      // texels of the rough mips, each with 256 samples
    std::uint32_t probe_blits = 0;              // atlas mips written this frame
    bool probe_atlas_grew = false;
    VolumeStackStats volumes;
    // exposure (manual 15, "Auto exposure"): the frame camera's EV100, the metering that reached it and what it cost
    float exposure_ev100 = 15;          // the EV100 the frame rendered at, compensation included
    float exposure_target_ev100 = 15;   // where Auto adapts to: the metered mean within the limits, less the compensation
    float exposure_metered_ev100 = 15;  // the histogram's mean over its percentile window, before the limits
    bool exposure_auto = false;         // the frame camera meters (Auto mode with auto_exposure on)
    bool exposure_settles = false;      // on exposure_seconds: the exposure has not come to rest, a view that stands draws on for it
    bool exposure_waits = false;        // the exposure started again and no metering of a whole picture has reached it yet
    bool exposure_unmetered = false;    // and none at all: the frame stands at the camera's own ev100, which nobody should see
    bool exposure_known = false;        // it began at RenderSettings::exposure_known and holds that until a whole picture is metered
    MeteredExposure exposure_place;     // what the last whole picture was metered at, and from where; valid once there was one
    bool exposure_histogram = false;    // the histogram pass ran this frame
    bool exposure_mean = false;         // the fragment log-luminance mean pass ran this frame
    std::uint32_t exposure_latency = 0;  // frames between the histogram a frame reads and the frame itself
    std::uint32_t exposure_samples = 0;  // pixels the histogram read
    std::int64_t exposure_cpu_ns = 0;    // the CPU time of metering and adaptation this frame
    bool depth_pyramid = false;              // the depth pyramid was built this frame (manual 15, "Depth pyramid")
    bool depth_pyramid_texture = false;      // true when the fragment mip-chain texture form ran
    rhi::Format depth_pyramid_format = rhi::Format::Unknown;
    rhi::Format shadow_atlas_format = rhi::Format::R32Float;
    rhi::Format probe_atlas_format = rhi::Format::Unknown;
    bool scene_hdr = true;
    std::uint32_t depth_pyramid_levels = 0;
    std::uint64_t depth_pyramid_bytes = 0;
    AmbientOcclusionForm ambient_occlusion = AmbientOcclusionForm::Off;  // the form the forward pass read this frame
    ContactShadowsTier contact_shadows = ContactShadowsTier::Off;        // the contact shadows tier that ran this frame
    ReflectionStats reflections;                                         // the traced reflections of this frame's last camera (manual 15, "Traced reflections")
    bool sky_visibility = false, local_visibility = false;
    std::uint64_t visibility_bytes = 0;
    bool sun_visibility = false;                                         // the main light's shadow was resolved once per pixel before the forward pass
    std::uint32_t contact_shadow_lights = 0;                             // local lights marched by contact shadows this frame (0 in off/medium, up to 4 in high)
    SkinScatterTier skin_scatter = SkinScatterTier::Lookup;              // effective skin scattering form this frame
    bool forward_skin_pass = false;                                      // forward-skin split pass ran this frame
    bool skin_scatter_pass = false;                                      // screen-space skin-scatter pass ran this frame
    std::uint64_t skin_target_bytes = 0;                                 // GPU bytes allocated for split skin targets this frame
    SceneClipmapTier scene_clipmap = SceneClipmapTier::Off;  // the clipmap's tier this frame after the capability gate (Renderer::scene_clipmap has the rest)
    LightShaftsGrid light_shafts;  // the light shafts' froxel grid the frame camera's fog read; slices 0 without one (manual 38, "Light shafts")
    std::uint32_t light_shafts_atlases = 0;  // the light shafts' atlases made so far: one while the tier and the switch stay
    FogLightsGrid fog_lights;  // the froxel grid of the lamps' light in the fog the camera read; slices 0 without one (manual 15, "Lights in the fog")
    std::uint32_t fog_lights_standing = 0;  // the lamps at rest in it, which blend with the last frame
    ExtractStats extract;
    std::vector<std::uint32_t> lod_histogram;  // instances per LOD level
    std::uint32_t store_records = 0;            // records the instance store holds for the extracted renderers (manual 15, "Instance store")
    std::uint32_t store_written = 0;            // of them written this frame: new, moved, settled or rebound
    std::uint64_t store_bytes = 0;              // bytes of those records uploaded this frame
    std::uint32_t store_frame_records = 0;      // records of this frame's draws without a renderer (procedural and indirect draws)
    std::uint64_t visible_bytes = 0;            // bytes of this camera's visible lists
    std::uint32_t store_built = 0;              // records the store built this frame: rebuilt or presented chunks, the tail, probe picks
    std::uint32_t store_unreachable = 0;        // list entries whose record lies outside its storage binding
    std::uint64_t store_bytes_peak = 0;         // the most record bytes one frame uploaded since the renderer started
    std::uint32_t store_entered = 0;            // records that started drawing this frame (their batch's records are all on the GPU)
    std::uint32_t store_left = 0;               // records that stopped drawing this frame: their renderers left (a held record leaving counts in neither)
    std::uint32_t store_carried = 0;            // records the device copied from the old buffer into a new one this frame (not uploaded)
    bool store_remade = false;                  // the device buffer was made anew this frame (growth, shrink, compaction)
    bool store_compacted = false;               // the live records moved down this frame
    std::uint32_t store_waiting = 0;            // records of entered renderers the budget holds back; they and their frame's records draw once all are uploaded
    bool culling_frozen = false;                // the frame camera's lists come from its frozen view
    // occlusion culling (manual 15, "Occlusion culling"): this frame's state, and the counts of a frame the GPU finished (the frames in flight late)
    bool occlusion = false;                     // the camera's draws went through the occlusion lists this frame
    std::uint32_t camera_cuts = 0;             // frame camera frames drawn as a camera cut since the renderer started
    bool occlusion_cut = false;                 // phase A drew every occluder: no history (a cut, a first frame, a moved store)
    bool occlusion_paused = false;              // Auto paused the camera: its last measured frame culled fewer than kOcclusionAutoTriangles
    std::uint32_t occlusion_buckets = 0;        // camera draws whose lists were tested
    std::uint32_t occlusion_prepass_draws = 0;  // commands the occlusion prepass recorded
    std::uint32_t occlusion_pyramid_levels = 0;
    std::uint32_t occlusion_tested = 0;         // list entries tested (frustum survivors of the tested draws)
    std::uint32_t occlusion_culled = 0;         // of them hidden behind occluders
    std::uint32_t occlusion_phase_one = 0;      // entries the prepass drew (occluders of size the camera drew last frame)
    std::uint32_t occlusion_phase_two = 0;      // entries drawn that the prepass left out
    std::uint64_t occlusion_tested_triangles = 0, occlusion_culled_triangles = 0, occlusion_phase_one_triangles = 0;
    // cells and portals (manual 15, "Cells and portals"): this camera's walk; the culled count is the GPU stage's late one there
    std::uint32_t portal_cells = 0;             // cells of the walk's graph
    std::uint32_t portal_cells_visible = 0;     // of them reached by the walk, whole or through an aperture
    std::uint32_t portal_portals = 0, portal_portals_open = 0;  // portals of the graph and of them open
    std::uint32_t portal_instances_culled = 0;  // store slots in the camera's frustum left out because no open portal shows their cell
    std::uint32_t portal_walk_steps = 0;        // portals the walk went through
    bool portal_walk_overflow = false;          // the walk passed its depth or arena: every cell was shown whole
    bool portal_sun_skipped = false;           // all seen cells sealed against direct sunlight
    bool sun_contact = false;                  // the directional contact march ran
    double portal_sun_us = 0;                  // outside flood and decision, CPU
    double portal_walk_us = 0;                  // the walk's CPU time
    bool occlusion_shadows = false;                 // shadow views were tested against the receivers the camera sees this frame
    bool occlusion_shadows_paused = false;          // Auto paused the shadow test: its last measured frame culled fewer than kOcclusionAutoTriangles
    std::uint32_t occlusion_shadow_views = 0;       // shadow views tested
    std::uint32_t occlusion_shadow_buckets = 0;     // shadow draws whose lists were tested
    std::uint32_t occlusion_shadow_froxels = 0;     // froxels the camera reaches past its occluders
    std::uint32_t occlusion_shadow_casters_tested = 0, occlusion_shadow_casters_culled = 0;
    std::uint64_t occlusion_shadow_tested_triangles = 0, occlusion_shadow_culled_triangles = 0;
    bool occlusion_depth_normals = false;           // the depth-normals prepass drew the occlusion test's lists
    bool occlusion_depth_normals_own = false;       // with a test of its own at one sample (the forward pass multisamples)
    std::uint32_t occlusion_depth_normals_culled = 0;
    std::uint64_t occlusion_depth_normals_culled_triangles = 0;
};

// A visible-list entry's bits above the store index (manual 15, "Instance store"); the second word is the draw's LOD fade.
inline constexpr std::uint32_t kVisibleOutline = 0x80000000u, kVisibleNoMotion = 0x40000000u, kVisibleNoProbe = 0x20000000u, kVisibleIndex = 0x1FFFFFFFu;
// GpuInstance::flags bits of the renderer's per-instance switches (occluder, occludee, receive_shadows false, negative det)
inline constexpr std::uint32_t kInstanceNoOccluder = 0x10u, kInstanceNoOccludee = 0x20u, kInstanceNoReceiveShadows = 0x40u, kInstanceNegativeDet = 0x80u;
// a sprite's record: words 16 to 31 hold its sprite words, no inverse transpose (manual 46, "Sprite words")
inline constexpr std::uint32_t kInstanceSprite = 0x08u;
// a procedural draw's record: bounds_max[3] is ProceduralDraw::color_scale (common.slang instance_color)
inline constexpr std::uint32_t kInstanceColorScale = 0x04u;
inline constexpr std::uint32_t kInstanceNoSnow = 0x01u;  // a skinned mesh or cloth: the lying snow leaves it bare (manual 38)
// a procedural draw's bit: the water renderer's own lake, whose marked vertices take the wake's height (manual 37, "Wakes")
inline constexpr std::uint32_t kInstanceWaterPatch = 0x100000u;
inline constexpr std::uint32_t kInstanceWaterWindow = 0x200000u;  // ocean seen from below before the underwater views can draw
static_assert((kInstanceWaterWindow & (kInstanceWaterPatch | 0xFFFFFu)) == 0);
// 0x02 stays the outline bit instance_at sets; the probe index sits from bit 8, the level of detail from 16 to 19
static_assert(((kInstanceSprite | kInstanceColorScale | kInstanceNoSnow) & (kInstanceNoOccluder | kInstanceNoOccludee | kInstanceNoReceiveShadows | kInstanceNegativeDet | 0x02u)) == 0 && kInstanceSprite != kInstanceColorScale && kInstanceNoSnow != kInstanceColorScale && kInstanceSprite < 0x100u && kInstanceNegativeDet < 0x100u && (kInstanceWaterPatch & 0xFFFFFu) == 0, "instance flag bits");
[[nodiscard]] inline float mat4_det3x3(const Mat4& w) noexcept {
    return w.m[0] * (w.m[5] * w.m[10] - w.m[9] * w.m[6]) - w.m[4] * (w.m[1] * w.m[10] - w.m[9] * w.m[2]) + w.m[8] * (w.m[1] * w.m[6] - w.m[5] * w.m[2]);
}
// A single binding's entry in 16-byte steps, with the empty record as a guard for invalid slots.
[[nodiscard]] std::uint32_t store_device_entry(std::uint32_t entry, std::uint64_t record_offset, std::uint64_t reach) noexcept;

enum class ReflectionProbeStatus : std::uint32_t { Refused, Pending, Finished };

// A probe's state after the last frame (tests, `jage probe bake`): its prefiltered octahedral chain (RGBA16F bits).
struct ReflectionProbeReadback {
    bool has_content = false;
    std::uint32_t update_count = 0;
    ProbeChainLayout layout;
    float inverse_scale = 1;  // multiply stored RGB to get scene units
    std::vector<std::uint16_t> chain;          // layout.width x layout.height RGBA16F
};
struct ProbeAtlasReadback {
    std::uint32_t width = 0, height = 0;
    rhi::Format format = rhi::Format::Unknown;
    std::vector<float> rgb;                    // width x height x 3, decoded
    std::vector<GpuReflectionProbe> records;   // CPU records with importance
    std::vector<float> inverse_scales;          // one decode factor per record, negated for a placed mirror
    std::vector<std::uint64_t> ids;            // their probes' entities
};

struct GpuInstance {
    float world[16];
    float world_inverse_transpose[16];
    float prev_world[16];
    std::uint32_t material, layers, flags;
    union {
        std::uint32_t ambient = 0;  // stored: one-based ambient source and eight bits of weight
        float lod_fade;             // drawn_record substitutes the visible list's signed LOD fade
    };
    float bounds_min[4], bounds_max[4];  // renderer world bounds (xyz; Object node); bounds_min[3] bit-casts 1-based ShaderGraph per-instance override slot (0 = material block)
};
static_assert(sizeof(GpuInstance) == 240 && offsetof(GpuInstance, ambient) == 204, "GpuInstance layout");

struct Bucket {
    std::uint32_t mesh = 0, lod = 0, material = 0;
    std::string shader;
    std::uint32_t program = 0;       // the material program (Renderer::program_of): 0 lit, 1 particles, 2 terrain, 3 impostors, 4 the splat ground, 5 water
    std::uint64_t program_order = 0, mesh_order = 0, material_order = 0;  // the opaque order's keys from names (Renderer::order_bucket)
    std::uint32_t render_state = 0;  // the material's packed render state (material_render_state)
    std::uint32_t stencil_state = 0; // packed stencil pipeline state (0: disabled)
    std::uint8_t stencil_ref = 0;    // dynamic stencil reference value
    std::uint32_t variant = 0;       // the material's program variant (JAGE/Water's) or Lit's specialised variant (LitVariant)
    StageGroup debug_group = 0;    // JAGE_DEBUG_GROUP when kLitDebug is set, else 0; with kBlendedStages and the forms after it
    std::uint32_t queue = 2000;      // draw order: opaques by queue, then window and depth; transparents by queue, then back to front
    std::uint32_t record = 0xFFFFFFFFu;  // a water material's record offset in the extension buffer (the push block carries it)
    bool procedural = false;         // a vegetation draw: its instances are the stage's list from first_instance
    std::uint32_t vegetation = 0xFFFFFFFFu;  // a vegetation draw (procedural, instance base 0): its index in the frame's camera or caster draws
    bool transparent = false, double_sided = false, outline = false, flipped = false;
    bool fading = false;  // its instances cross-fade: the opaque order's last key, so a fading and a still bucket keep one order
    bool glass = false;              // the traced reflections' prepass of the transparents draws it
    bool depth_normals = false;      // the depth-normals prepass draws it: opaque, a shader with the pass, a material that did not leave it
    std::uint32_t prepass_variant = 0;  // the variant whose depth-normals stage draws it (Renderer::prepass_variant)
    bool skin_split = false;         // draws in forward-skin with split diffuse and coverage targets
    bool color_only = false;         // draws in the colour form on a device without independent blend
    bool depth_equal = false;        // shades against a depth written before it (manual 15, "Cutouts shaded once", "Solids shaded once")
    bool solid_depth = false;        // with depth_equal: no fragment cuts it, so its vertex stage alone draws that depth
    std::uint8_t form = 0;           // the targets of the pass that draws it (Renderer::kFormColor and its like)
    std::uint32_t stands_for = 0xFFFFFFFFu;  // the program in the making whose place a stand-in surface takes (Renderer::set_stand_in_surfaces)
    bool shared_graph_shadow = false;  // Lit stages with the graph's depth test
    bool undrawn = false;            // its program is in the making and nothing stands for it: the frame shows what lies behind
    std::uint32_t shadow_cull = 2;   // shadow buckets: Unity's Cull of the ShadowCaster pass (0 off, 1 front, 2 back)
    std::uint32_t first_instance = 0, instance_count = 0;
    std::uint64_t store_offset = 0;  // byte offset of the bound instance window
    std::uint32_t store_first = 0, store_list = 0xFFFFFFFFu, store_count = 0;  // first slot and local list range
    std::uint32_t index_count = 0;  // a procedural draw's indices; 0: the mesh LOD's
    float depth = 0;  // transparents: mean view depth for sorting
    std::uint32_t window = 0;  // the bindless window of the material's textures (set_bindless_window before the draw)
    std::uint32_t layout = 0;  // the mesh's vertex layout (MeshStore::layout; 0: JAGE's vertex)
    std::uint32_t first_index = 0, base_vertex = 0;  // an indirect draw's command
    rhi::BufferHandle draw_buffer;                   // an indirect draw's buffer, read by its shader graph
    std::uint32_t draw_base = 0xFFFFFFFFu, draw_stride = 0;  // the first element of the draw in it and an element's size in words
    std::uint32_t cull_key = 0xFFFFFFFFu;  // a store instance bucket: its key in the cull stage
    std::uint32_t gpu_arg = 0xFFFFFFFFu;   // its list and draw arguments come from the GPU cull stage: its 20-byte argument
    rhi::BufferHandle count_args;          // a procedural draw whose source wrote its arguments (ProceduralDraw::count_args)
    std::uint64_t count_args_offset = 0;   // their byte offset in it
    // transparents (manual 46, "The transparent order"): the sorting layer id, order and group entity
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    std::uint64_t sorting_group = 0;
    std::uint8_t sort_class = 0;        // 0 store bucket, 1 procedural draw, 2 indirect draw, 3 sprite run
    std::uint32_t sort_index = 0;       // its index in that class
    std::uint32_t transparent_seq = 0;  // the place order_transparents gave it
    std::uint8_t sprite_stencil = 0;    // its stencil is a sprite mask's: 1 a push, 2 a pop, 3 an interaction run
    bool id_skip = false;               // the editor's id pass draws no id for it (a mask's events: their stencil only)
    std::uint32_t terrain_range = 0xFFFFFFFFu;
    bool outside_camera = false;
};
// The camera's draw order: render queues, opaques by state and their cull key, transparents in the order order_transparents gave them.
[[nodiscard]] bool bucket_draws_before(const Bucket& a, const Bucket& b) noexcept;
// One transparent unit's place (manual 46, "The transparent order"): compared field by field, depth larger first; (cls, event,
// value) is unique within a list, so any sort gives one order.
struct TransparentKey {
    std::uint8_t rank = 0;        // the sorting layer's rank (an unknown id: Default's)
    std::uint16_t order = 32768;  // order_in_layer + 32768
    std::uint8_t phase = 1;       // 0 a group's head, 1 units, 2 range events after the units of this rank and order, 3 a group's tail
    std::uint8_t event = 1;       // 0 push, 1 drawn unit, 2 pop
    std::uint16_t queue = 3000;
    std::uint32_t depth = 0;      // depth_order_bits of the sort depth, larger first
    std::uint64_t material = 0, atlas = 0, mesh = 0;  // a sprite's material, page and mesh ids; 0 for 3D units
    std::uint8_t stencil = 0;     // the sprite's mask interaction
    std::uint8_t cls = 0;         // 0 store bucket, 1 procedural draw, 2 indirect draw, 3 entity unit
    std::uint64_t value = 0;      // cls 0: the key's place (the first slot that draws it, its level); 1: procedural index; 2: indirect index; 3: entity id
};
[[nodiscard]] bool transparent_before(const TransparentKey& a, const TransparentKey& b) noexcept;
// A float's bits in an unsigned order that matches the float order; -0 and +0 alike.
[[nodiscard]] std::uint32_t depth_order_bits(float depth) noexcept;
// A sprite unit's depth: d rounded to steps of 2^-10 units.
[[nodiscard]] float quantised_sort_depth(float depth) noexcept;
// Sprite masks own stencil bits 0x0F (manual 46, "Sprite masks"): a push (event 0) or pop (2), an interaction (1 inside, 2 outside)
// and its reference, and a material's state with its read and write masks cut to 0xF0.
[[nodiscard]] std::uint32_t sprite_mask_stencil(std::uint8_t event) noexcept;
[[nodiscard]] std::uint32_t sprite_interaction_stencil(std::uint8_t interaction) noexcept;
[[nodiscard]] constexpr std::uint8_t sprite_interaction_ref(std::uint8_t interaction) noexcept { return static_cast<std::uint8_t>(interaction == 1 ? 1u : 0u); }
[[nodiscard]] std::uint32_t stencil_outside_sprite_masks(std::uint32_t packed) noexcept;
// Runs of sprites break where these change besides material, page, mesh and stencil (per-layer passes ask for Rank).
enum class SpriteRunBreak : std::uint8_t { None = 0, Rank = 1 };
// Texture slots: opaques by queue, the pipeline's fields, then window, mesh, LOD and material (manual 15, "Draw order on texture slots").
[[nodiscard]] bool bucket_draws_before_slots(const Bucket& a, const Bucket& b) noexcept;
using BucketOrder = bool (*)(const Bucket&, const Bucket&) noexcept;
[[nodiscard]] inline BucketOrder bucket_order(const rhi::Capabilities& caps) noexcept { return caps.binding == rhi::BindingModel::TextureSlots ? &bucket_draws_before_slots : &bucket_draws_before; }
// The device runs the GPU cull stage: compute, groups of 128 threads with 7280 bytes of shared memory, 128 MiB storage bindings.
[[nodiscard]] bool gpu_cull_capable(const rhi::Capabilities& caps) noexcept;
// The device runs occlusion culling: compute that writes buffers draws read, groups of 128 threads.
[[nodiscard]] bool occlusion_capable(const rhi::Capabilities& caps) noexcept;
// The device runs the scene clipmap: compute, storage textures, and draws that read it (texture slots leave its 3D textures no unit).
[[nodiscard]] bool scene_clipmap_capable(const rhi::Capabilities& caps) noexcept;
[[nodiscard]] bool msaa_depth_resolve_capable(const rhi::Capabilities& caps) noexcept;
// The device runs the temporal method: a blend state and write mask per colour target, and RGBA16Float render targets.
[[nodiscard]] bool temporal_capable(const rhi::Capabilities& caps) noexcept;
// The line a renderer logs once when the device refuses culling.occlusion, culling.stage gpu, gi.scene_clipmap or aa.method temporal; empty where it runs it.
[[nodiscard]] std::string feature_refusal(const rhi::Capabilities& caps, std::string_view key);

// A draw without an entity (manual 15, "Draws without entities"): queued by game code, drawn by the frame that follows.
struct DrawParams {
    std::uint64_t mesh = 0;      // a runtime or an asset mesh
    std::uint32_t submesh = 0;
    std::uint64_t material = 0;
    std::uint32_t layers = 1;
    ShadowCastingMode shadow_casting_mode = ShadowCastingMode::On;
    std::uint64_t property_block = 0;
    bool has_bounds = false;     // world bounds that cull the draw whole instead of each instance's mesh bounds
    schema::Vec3 bounds_min{}, bounds_max{};
    std::uint32_t sorting_layer = 0;  // transparent materials: the sorting layer id and order (manual 46, "The transparent order")
    std::int16_t order_in_layer = 0;
};
// World bounds of one command of an indirect draw: the command is culled by them on its own.
struct DrawBounds { schema::Vec3 min{}, max{}; };
// One mesh drawn with a material into a texture (Renderer::draw_mesh_into): JAGE's clip space (depth 0 to 1), the destination cleared first or kept.
struct MeshIntoParams {
    std::uint64_t mesh = 0;      // a runtime or a bound asset mesh
    std::uint32_t submesh = 0;
    std::uint64_t material = 0;  // a runtime or a bound asset material
    Mat4 world, view_projection;
    bool clear = false;
    schema::Color clear_color{0, 0, 0, 0};
};
// One command of an indirect draw (Unity's IndirectDrawIndexedArgs); index_count 0 draws the submesh's.
struct IndirectCommand { std::uint32_t index_count = 0, instance_count = 0, first_index = 0, base_vertex = 0, first_instance = 0; };

inline constexpr std::uint32_t kOverheadView = 3;  // ShadowView::kind of the map from above, which has a texture of its own
inline constexpr std::uint32_t kMovingCells = 48;  // a moving tile's cells a side
using MovingCells = std::array<std::uint32_t, 2 * kMovingCells>;  // a bit a cell, two whole numbers of 24 bits a row, which a float of a record holds (common.slang)
struct ShadowView {
    Mat4 view_projection;                  // of a position relative to sphere_centre, the view's anchor (exact far from the origin)
    std::uint32_t x = 0, y = 0, size = 0;  // atlas tile in texels
    std::uint32_t kind = 0;                // 0 directional level, 1 point face, 2 spot, kOverheadView
    schema::Vec3 forward{0, 0, -1};        // the view's forward direction (world): what a graph's shadow pass reads as the view direction
    std::uint32_t light = 0;               // index into the light records
    std::uint32_t level = 0;               // a directional light's level, 0 the nearest
    float texel_world = 0;                 // world size of one texel (per unit distance for perspective views)
    bool camera_levels = false;            // it draws the camera's mesh levels, whatever its texels allow
    schema::Vec3 sphere_centre{};          // relative to the render origin; levels: the snapped centre of the level's sphere, spots and point faces: the light
    float sphere_radius = 0;
    std::uint32_t filter = 0;              // the light's shadow filter: 0 hard, 1 to 3 the soft filters, low to high
    std::uint32_t penumbra_guard = 0;      // cube-face guard texels required by point-light penumbra (0 when off)
    float reach = 0;                       // texels past a caster's edge a receiver's filter reads: the kernel and its bias, with straight edges the step search
    float depth_bias = 0;                  // the receiver's bias toward the light, one texel of the view: a level's in world units, a spot's and a point face's per metre of the receiver's depth (manual 15, "Receiver bias")
    float blend_end = 0;                   // levels: the camera distance where the blend into the next level ends, the filter's clamp margin and one texel inside the sphere
    std::uint32_t first_bucket = 0, bucket_count = 0;
    std::uint32_t first_arg = 0;           // first indirect record
    // levels: the camera frustum out to the level's sphere relative to the anchor, its receivers; casters outside its extrusion toward the light are culled
    schema::Vec3 receivers[8]{};
    bool has_receivers = false;
    bool render = true;                    // its tile draws this frame (else its atlas keeps it)
    std::uint32_t layer = 0;               // 0 every caster, 1 the light's casters at rest, 2 its moving casters
    bool layered = false;                  // a static view (a spot's, a point face's or a sun level's) with a moving tile at moving_x, moving_y
    std::uint32_t moving_x = 0, moving_y = 0;
    float moving_half = 0;                 // a sun level's moving tile: half the side of the square it holds
    bool shared = false;                  // a moving tile that is not drawn: the next level's holds the same casters on the same square, and both levels read that
    float moving_soft = 0;                 // the radius of its widest penumbra in metres, 0 for a hard sun
    MovingCells moving_cells{};            // and the square's cells a moving caster lies near
    std::uint32_t moving_view = 0;         // a sun level's: the index of its moving tile's own view and record
    // sun levels: the level's place on the light's world texel grid across the light and on its coarse depth grid along it (manual 15, "Sun shadow cache")
    std::int64_t grid_x = 0, grid_y = 0, grid_depth = 0;
    float depth_centre = 0, depth_half = 0;  // the cached level's receivers along the light: the depth grid's cell around its origin, relative to sphere_centre
    schema::Vec3 select_eye{};             // where terrain selects this level's nodes from, on a grid of a quarter of its radius, so its strips fit what it keeps
    bool kept = false;                     // the frame camera's level whose atlas tile outlives the frame, with its strips, rects and moving tile
    bool strip = false;                    // a strip of a scrolled level or a dirty rect: it draws into the level's tile inside clip only
    bool rect = false;                     // a strip that is a dirty rect of a changed caster at rest
    std::uint32_t clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;  // within the tile; clip_w 0: the whole tile
    bool scroll = false;                   // a level whose kept depths move by scroll_x, scroll_y texels this frame (new texel c holds old c + scroll)
    std::int32_t scroll_x = 0, scroll_y = 0;
    bool procedural = false;               // a cached sun level with procedural draws (terrain) this frame
    [[nodiscard]] bool local() const noexcept { return kind == 1 || kind == 2; }  // a tile of the spot and point lights' atlas
    std::uint32_t work_reasons = 0;
    std::uint32_t wind_bands = 0;          // the bands its swaying plants asked for in this frame
};

// An orthographic depth of what covers the surroundings of the frame camera, along the way the weather falls (manual 15, "The map from above").
struct OverheadRequest {
    bool active = false;
    schema::Vec3 direction{0, -1, 0};  // the way the rain or the snow falls
    float half_extent = 32;            // metres from the centre to each side across the direction
    float depth = 512;                 // metres along it, half of them before the centre
    float recentre = 8;                // metres the camera moves from the centre before the map takes a new place
    std::uint32_t size = 512;          // texels a side, a power of two from 64 to 2048
    bool readback = false;             // its depths follow on the CPU a few frames later (Renderer::overhead_depths)
};
struct OverheadMap {
    bool valid = false;                // the texture holds the map of the request in force
    bool drawn = false;                // the frame camera's last render drew it
    double centre[3] = {0, 0, 0};      // the world point at its centre
    schema::Vec3 direction{0, -1, 0}, right{1, 0, 0}, up{0, 0, -1};  // its axes: right along u, up against v
    float half_extent = 0, depth = 0, recentre = 0;
    rhi::TextureHandle texture{};      // the clip depth (0 near, 1 far) of the first cover along the direction, 1 with none
    std::uint32_t size = 0, index = 0; // texels a side, the bindless index
    std::uint64_t draws = 0, places = 0;  // maps drawn and places taken since the renderer started
    // Three rows of a position relative to `origin` (w 1): its u, its v, its depth less `bias` metres.
    void rows(const schema::Vec3& origin, float bias, float out[12]) const noexcept;
};
// The map from above on the CPU: the map its depths belong to, which the renderer may have drawn again since.
struct OverheadDepths {
    OverheadMap map;
    std::vector<float> depth;          // map.size a side, the first row at v 0; empty: none read yet
    std::uint64_t reads = 0;
    // Metres from a world point back along the fall to the first cover, below 0 for a point above it; infinity in the open and off the map.
    [[nodiscard]] float cover_above(const double world[3]) const noexcept;
};

// Public pass order. Gaps leave room for additional passes without renumbering existing events.
enum class RenderPassEvent : std::uint16_t {
    BeforeRendering = 0, BeforeRenderingShadows = 50, AfterRenderingShadows = 100, BeforeRenderingPrePasses = 150, AfterRenderingPrePasses = 200,
    BeforeRenderingOpaques = 250, AfterRenderingOpaques = 300, BeforeRenderingSkybox = 350, AfterRenderingSkybox = 400, BeforeRenderingTransparents = 450,
    AfterRenderingTransparents = 500, BeforeRenderingPostProcessing = 550,
    AfterReconstruction = 560,  // the temporal resolve or the upscaler is done, motion blur, bloom and the rest follow: FeatureFrame's colour and size are the reconstructed ones
    AfterRenderingPostProcessing = 600, AfterRendering = 1000
};
[[nodiscard]] std::string_view render_pass_event_name(RenderPassEvent e) noexcept;
[[nodiscard]] bool render_pass_event_from_name(std::string_view name, RenderPassEvent& out) noexcept;

// The local shadow atlas after the last render (manual 15, "Local light shadows"): per light its face, tiles and what drew.
struct LocalShadowLightState {
    std::uint64_t entity = 0;               // the light's entity id
    LightKind kind = LightKind::Point;
    std::uint32_t face = 0, asked = 0;      // face texels; the face its size on screen asked for
    bool shrunk = false;                    // the atlas budget gave it less than it asked for
    std::uint32_t faces = 0, moving_faces = 0;  // static tiles (1 spot, 6 point), moving-layer tiles (0 without a moving caster in range)
    bool drawn = false, moving_drawn = false;   // the static tiles, the moving layer drew this frame
    std::uint32_t x[6]{}, y[6]{}, mx[6]{}, my[6]{};
};
struct LocalShadowState {
    std::uint32_t atlas = 0, atlas_cap = 0, face_cap = 0, moving_interval = 0;
    std::uint64_t update_texels = 0, texels_drawn = 0;  // the update budget a frame, texels drawn this frame
    std::uint32_t views_drawn = 0, views_cached = 0, views_deferred = 0, views_moving = 0, lights_shrunk = 0, lights_folded = 0;
    std::vector<LocalShadowLightState> lights;
};
// The sun's levels after the last render (manual 15, "Sun shadow cache: debug view, CLI and MCP"): per level what its tiles did.
struct SunShadowLevelState {
    std::uint32_t size = 0, x = 0, y = 0;       // tile texels and its place in the atlas
    float radius = 0, texel = 0;                // the level's sphere and its texel in metres
    SunLevelDraw draw = SunLevelDraw::Kept;
    std::uint32_t strips = 0;                   // strips drawn where a scroll entered
    std::uint32_t rects = 0;                    // dirty rects drawn where a caster at rest changed
    bool moving = false, moving_drawn = false;  // a moving tile this frame, and whether it drew (else kept for its interval)
};
struct SunShadowLightState {
    std::uint64_t entity = 0;  // the light's entity id
    std::vector<SunShadowLevelState> levels;
};
struct SunShadowState {
    bool cache = false;                                  // shadows.sun_cache
    std::uint32_t update = 1, atlas = 0;                 // shadows.sun_update, the atlas side
    std::uint32_t drawn = 0, kept = 0, scrolled = 0;     // levels by what their static tiles did (kept: neither drawn nor scrolled)
    std::uint32_t moving = 0, moving_kept = 0, strips = 0, casters = 0, turns = 0;  // moving tiles drawn and kept, strips, caster draws, sun turns
    std::uint32_t rects = 0;                             // dirty rects drawn
    std::uint32_t picks = 0;                             // casters at rest whose shadow pick the levels hold
    std::uint64_t texels = 0;                            // texels drawn: whole levels, strips, rects and moving tiles
    std::vector<SunShadowLightState> suns;
};

class Renderer;
class JageBorrowedProvider;
class GpuSkyTables;
namespace local_shadows {
class Cache;
struct PickDigest;
struct Box { schema::Vec3 lo{}, hi{}; };  // a caster's world box
inline constexpr std::uint32_t kPickViews = 16;  // the sun levels that pick mesh levels of their own
struct PickChange { Box box{}; std::uint32_t views = ~0u; };  // a bit per sun level that draws the box again, every bit past kPickViews for the levels past them
}
struct CullSource;
struct CullShadowKey;
struct ProceduralView;
struct ImpostorPace;
class ImpostorsBeside;
// One draw of vegetation cells (manual 48, "Drawing"): a class's keys on one geometry page in one list, recorded as one count draw.
struct VegetationKey { std::uint32_t mesh = 0, lod = 0, first = 0, count = 0, key = 0, outside = 0; };  // first and count: the key's instances where the CPU knows them
struct VegetationDraw {
    std::uint32_t material = 0;                    // the class's graph material (the vegetation domain)
    std::uint32_t mesh = 0, lod = 0;               // the first key's level: the page or the streams the draw binds
    rhi::BufferHandle buffer;                      // the class's words: head, table, frame, then the lists from `list_word`
    std::uint32_t list_word = 0, words = 0;
    rhi::BufferHandle records;                     // DrawCountRecords from `first`, `max_draws` of them, the range at `range_offset`
    std::uint32_t first = 0, max_draws = 0;
    std::uint64_t range_offset = 0;
    std::vector<VegetationKey> keys;               // in record order
    schema::Vec3 lo{}, hi{};                       // the blocks' box relative to the render origin
    bool counts_known = false;                     // the CPU stage wrote the lists: the keys' counts are the GPU's
};
inline constexpr std::uint32_t kSunTurnBands = 8;  // the bands in which a sun level draws plants that rest in it and still sway anew
// What a level of the sun takes of the cells this frame (manual 48, "Sun shadows").
struct VegetationLevel {
    std::uint64_t record = 0;                  // which plants rest in it, at which mesh levels and in which materials: a change draws it whole
    float turn = 0;                            // plants it holds at rest still sway: how many of its kSunTurnBands bands their way since the last frame asks anew
    std::vector<local_shadows::Box> resting;   // where turn is above 0 the blocks whose plants rest in it,
    std::vector<std::uint64_t> work;           // and beside each how many: the bands share them evenly
    std::vector<local_shadows::Box> changed;   // where what rests in it changed, relative to the render origin
    std::vector<local_shadows::Box> moving;    // the blocks with plants that move in it
    std::vector<std::uint64_t> moving_keys;    // beside each its place and what stands there
};
struct ProceduralShadowView;
struct VegetationOcclusion {
    rhi::BufferHandle frame;
    rendergraph::BufferId pyramid;
};
struct VegetationFeedback {
    bool active = false;
    std::uint64_t triangles = 0, hidden = 0, probe = 0;
};
// The vegetation cells' renderer (jage::vegetation_render): the renderer calls it, links nothing of it.
class VegetationSource {
public:
    virtual ~VegetationSource() = default;
    virtual bool describe_view(ViewWork&, std::string&) { return true; }
    // After the cull stage's camera lists: this camera's draws, one per class and page.
    virtual void collect(Renderer& renderer, const ProceduralView& view, std::vector<VegetationDraw>& out) = 0;
    // After collect, with shadows: the box of every block that casts, relative to the render origin.
    virtual void collect_casters(Renderer& renderer, const ProceduralView& view, std::vector<local_shadows::Box>& boxes) = 0;
    // After collect_casters: what a directional level of the frame camera takes of them.
    virtual void sun_level(const ShadowView& level, VegetationLevel& out) = 0;
    // Once the directional views that draw are known: each one's draws, of its own casters at its own mesh levels.
    virtual void collect_shadows(Renderer& renderer, std::span<const ProceduralShadowView> views, std::vector<std::vector<VegetationDraw>>& out) = 0;
    // A drawn class sways: a plant with wind under a scene wind above 0 (the prepass follows the time).
    [[nodiscard]] virtual bool sways(const Renderer& renderer) const noexcept = 0;
    // Camera lists are independent of the caster buffers. Only a matching depth prepass shares the filtered list.
    [[nodiscard]] virtual VegetationFeedback feedback() const noexcept { return {}; }
    virtual void record_camera(Renderer& renderer, rendergraph::Graph& graph, VegetationOcclusion, bool) { record(renderer, graph); }
    virtual void record(Renderer& renderer, rendergraph::Graph& graph) { (void)renderer; (void)graph; }
    // The device finished the frame (render_to_image, render_to_half): what the GPU wrote for statistics can be read.
    virtual void settle(Renderer& renderer) { (void)renderer; }
    [[nodiscard]] virtual std::uint64_t camera_triangles() const noexcept { return 0; }
    // Cells within the frame camera's reach still grow: a reflection probe captured now lacks them.
    [[nodiscard]] virtual bool grows() const noexcept { return false; }
};
// A draw a subsystem adds per camera (VFX, manual chapter 15 "Procedural draws and particle data"): world-space vertices the source writes.
// A draw's own instance record: where the mesh lies in the world, and sixteen words for its shader in place of the inverse transpose
struct ProceduralPlace { Mat4 world{}, words{}; };
struct ProceduralDraw {
    std::uint32_t mesh = 0, material = 0;     // MeshStore index, MaterialStore index
    std::uint32_t index_count = 0;            // 0: the mesh's
    schema::Vec3 bounds_min{}, bounds_max{};  // world: frustum culled, the centre's depth sorts transparents
    float sort_bias = 0;                      // added to the sort depth (Unity's sortingFudge)
    std::uint32_t layers = 1;
    std::uint64_t entity = 0;
    bool relative = false;                    // the vertices are relative to the render origin (else the world's)

    // instances placed by the shaders from `draw_buffer` (first element `draw_base`, `draw_stride` words each), one identity record
    std::uint32_t instance_count = 1;
    rhi::BufferHandle draw_buffer{};
    std::uint32_t draw_base = 0, draw_stride = 0;
    std::uint64_t content = 0;  // a shadow draw: a digest of what the buffer's elements draw (the local shadow cache redraws on a change)
    rhi::BufferHandle count_args{};  // set: the camera draw takes its 20-byte indexed arguments from this buffer, which the source's pass wrote; index_count bounds it
    std::uint64_t count_args_offset = 0;  // the arguments' byte offset in count_args, a multiple of 4
    std::uint32_t sorting_layer = 0;           // transparent materials: the sorting layer id, order and group (manual 46, "The transparent order")
    std::int16_t order_in_layer = 0;
    std::uint64_t sorting_group_entity = 0;
    bool ahead = false;  // drawn in a later frame: this one makes its pipeline and draws nothing
    float color_scale = 1;  // the shaders multiply the vertex colour by it: a source whose colours pass eight bits times a factor takes it off here
    std::uint32_t flags = 0;  // GpuInstance::flags: kInstanceWaterPatch, kInstanceWaterWindow
    const ProceduralPlace* place = nullptr;  // a camera draw's matrices, not a shadow draw's; the source keeps them until its next collect
    std::uint32_t terrain_range = 0xFFFFFFFFu;
};
struct ShadowReceiverHull;
// A shadow view as a procedural source sees it (collect_shadows): its frustum and a sun level's receiver volume, both relative to its anchor.
struct ProceduralShadowView {
    std::uint32_t index = 0;                       // in Renderer::shadow_views()
    const ShadowView* view = nullptr;
    Frustum frustum{};                             // of positions relative to view->sphere_centre
    float filter_reach = 0;                        // the filter's reach past a caster's edge, metres
    const ShadowReceiverHull* receivers = nullptr; // a sun level's receivers, else none
    bool own_eye = false;                          // a sun level: terrain selects and morphs from `eye`, ShadowView::select_eye, not the camera
    schema::Vec3 eye{};                            // relative to the render origin
    // A caster's box relative to the render origin reaches this view: inside its frustum and, for a sun level, its receivers' extrusion.
    [[nodiscard]] bool casts(const schema::Vec3& lo, const schema::Vec3& hi) const noexcept;
};
struct ProceduralView {
    ecs::World& world;
    const RenderSettings& settings;
    ExtractedCamera camera;
    Mat4 view, projection;                    // projection: the raster projection, with this frame's jitter
    std::uint32_t width = 0, height = 0;
    std::uint32_t frame = 0;                  // Renderer::frame_index
    bool primary = true;                      // the frame camera, not a target camera
    rendergraph::Graph* graph = nullptr;      // record only
    Mat4 cull_projection{};                   // what decides what to draw: no jitter, padded by a pixel while the frame is jittered
    bool cut = false;                         // the frame is a camera cut
    bool capture = false;                     // a reflection probe's face: draws what the frame camera has in, in the detail its few pixels show
};
// Whose frames take what a document brings: while they rest, nothing waits for its word.
struct DocumentAsker { std::atomic<bool> rests{false}; };

// What a scene's document names beside the ids its rows draw: cloth, volume profiles, probe pictures, camera targets, impostors, the
// scene's far-field set and the effects of the document sinks, read and bound by the document awaiter (manual 15, "Assets code names").
struct AwaitedDocument {
    std::string scene;                                  // the scene's name, empty for another document: a newer one replaces a waiting one
    std::shared_ptr<const scene::Document> document;    // the components that name such assets, nothing else (extra_document)
    bool far_field = false;                             // the scene has a baked far-field set
    bool effects = true;                                // the document sinks run beside the frame too
    std::shared_ptr<const RenderSettings> settings;     // what an impostor's derivation takes
    std::shared_ptr<const DocumentAsker> asker;         // the renderer's, for the sinks' word
    std::vector<std::shared_ptr<const void>> expected;  // the sinks' word that these assets come, kept until they are bound
    std::uint64_t profiles = 0;                         // VolumeStack::given_serial when it was asked for
    std::uint64_t serial = 0;                           // finish_awaited_document's
};
struct AwaitedDocumentEnd {
    std::uint64_t serial = 0;
    std::vector<std::shared_ptr<const void>> kept;  // what its sinks bound, let go once the renderer took the end
    std::vector<std::uint64_t> named;               // note_document_assets' ids
    bool lacking = false;                           // something it names did not load
};

// Water at rest seen from above, which the mist lies on (manual 38, "Mist"): a rectangle about its centre along its own x axis, in world metres.
struct StillWater {
    float x = 0, z = 0, half_x = 0, half_z = 0;
    float axis_x = 1, axis_z = 0;
    float level = 0;
    bool everywhere = false;  // an ocean: the rectangle is not read
};
// A place that gives off fine water (manual 38, "Mist sources"): a waterfall's spray, a geyser, a breath. World metres.
struct AirSource {
    float x = 0, y = 0, z = 0;
    float radius = 2;                 // m, where it leaves
    float amount = 1;                 // m2 per second: the extinction per metre over the cross-section, times the speed that carries it away
    float velocity[3] = {0, 1, 0};    // m/s, its own; the wind adds to it
    float life = 6;                   // seconds until it has dried up
};
class ProceduralSource {
public:
    virtual ~ProceduralSource() = default;
    // Every asset id its components of `world` name, through await_material and await_mesh (Renderer::await_world).
    virtual void await_assets(Renderer& renderer, ecs::World& world) { (void)renderer; (void)world; }
    // Once per frame before the world is extracted and the frame's runtime uploads are submitted: a source that presents the frame's sun,
    // sky and fog sets Renderer::set_frame_override here; a runtime texture it changes reaches the GPU in the same frame.
    virtual void begin_frame(Renderer& renderer, ecs::World& world, const RenderSettings& settings) { (void)renderer; (void)world; (void)settings; }
    // After extraction, before the buckets are built: this camera's draws.
    virtual void collect(Renderer& renderer, const ProceduralView& view, std::vector<ProceduralDraw>& out) = 0;
    // A reflection probe's face draws the source (the terrain): it runs `collect` and `collect_shadows` with a `capture` view, never `record`.
    [[nodiscard]] virtual bool in_probes() const noexcept { return false; }
    // Every view (the frame camera, a camera into a texture or a viewport, a reflection probe's face) before the environment reads the
    // frame override: what of it depends on where this view's camera stands (its world matrix relative to the render origin).
    virtual void prepare_view(Renderer& renderer, const ExtractedCamera& camera) { (void)renderer; (void)camera; }
    // Before the shadow passes of a frame's graph: passes whose results the source's draws of every pass read, left in ShaderRead;
    // `reads` takes those results, which the shadow views, the prepass and the forward pass then declare.
    virtual void record_ahead(Renderer& renderer, rendergraph::Graph& graph, std::vector<rendergraph::ResourceUse>& reads) { (void)renderer; (void)graph; (void)reads; }
    // Before the depth-normals prepass and the forward pass: the source's passes; `reads` takes what those passes read of what they wrote.
    virtual void record(Renderer& renderer, const ProceduralView& view, std::vector<rendergraph::ResourceUse>& reads) = 0;
    // After the opaques (the forward pass splits for it): the opaque depth for the next frame (GPU particle collision).
    [[nodiscard]] virtual bool wants_opaque_depth() const noexcept { return false; }
    virtual void after_opaques(struct FeatureFrame& frame) { (void)frame; }
    // This camera's draws read the camera depth texture whatever the pipeline asks (the particles' built-in sprites): the copy runs.
    [[nodiscard]] virtual bool wants_scene_depth() const noexcept { return false; }
    // This camera's opaque colour copy runs whatever the pipeline asks (the VFX graph's scene colour sampler): before_transparents sees it.
    [[nodiscard]] virtual bool wants_scene_color() const noexcept { return false; }
    // After the scene copies, before the transparents: passes that read them (the water's reflection); `reads` as in record.
    virtual void before_transparents(struct FeatureFrame& frame, std::vector<rendergraph::ResourceUse>& reads) { (void)frame; (void)reads; }
    // Once per camera after its shadow views are placed: the source's casters per view, `out[k]` for `views[k]`, drawn through the
    // program's own ShadowCaster stages (the terrain at the main camera's level).
    virtual void collect_shadows(Renderer& renderer, const ProceduralView& view, std::span<const ProceduralShadowView> views, std::vector<std::vector<ProceduralDraw>>& out) { (void)renderer; (void)view; (void)views; (void)out; }
    // Appends the materials its draws of `material` take under `next` where the settings choose them (the terrain without its cells):
    // a change of level asks for their programs ahead. Nothing appended: the draws keep `material`.
    virtual void next_materials(std::uint32_t material, const RenderSettings& next, std::vector<std::uint32_t>& out) const { (void)material; (void)next; (void)out; }
    // The source casts up to the shadow distance whatever the instances reach (the terrain): the sun's levels are not fitted to the instances.
    [[nodiscard]] virtual bool reaches_shadow_distance(const RenderSettings& settings) const noexcept { (void)settings; return false; }
    // Something of the source's picture is still made off the frame or fades in: a view at rest draws on until it stands.
    [[nodiscard]] virtual bool unsettled() const noexcept { return false; }
    // Nothing of the source draws in `world` (manual 15, "A camera with nothing to draw"); a source that cannot tell draws.
    [[nodiscard]] virtual bool draws_nothing(ecs::World& world) const { (void)world; return false; }
    // This graph's nearest water surface per pixel (linear view depth, R32F, 1e30 where none) once `record` drew it, else invalid.
    [[nodiscard]] virtual rendergraph::TextureId water_depth(const rendergraph::Graph& graph) const { (void)graph; return {}; }
    virtual void still_waters(ecs::World& world, std::vector<StillWater>& out) const { (void)world; (void)out; }  // appends the source's
    virtual void air_sources(ecs::World& world, std::vector<AirSource>& out) const { (void)world; (void)out; }     // likewise, at the frame's time
    virtual void rest() noexcept {}  // Renderer::rest: the source's targets of a camera's size go
};
// The terrain sample of a texture slots device (manual 42): one record buffer of the block, the layer records and the slots' texels.
struct TerrainSampleRecords {
    std::uint64_t layout = 0;   // changes with the buffer's size or regions
    std::uint32_t words = 0;    // the buffer's size; 0: nothing to sample
    struct Piece { std::uint32_t first = 0; std::vector<std::uint32_t> words; };
    std::vector<Piece> pieces;  // the words that changed since the last call, each at its first word
    // the layer array, the colour map and the unlayered image with their samplers, as table indices of any window (0 none)
    std::array<std::uint32_t, 6> textures{};
};
struct TerrainLayerMask {
    std::array<float, 4> mean{};
    float height_blend = 0;
    float depth = 0;  // the layer's relief, metres
    float level = 0;  // the mask height on the terrain's own surface
    bool valid = false, has_mask = false;
};
struct TerrainContact {
    std::array<std::uint8_t, 4> layers{};
    std::array<float, 4> weights{};
    std::uint32_t count = 0;
};

// Supplies the per-frame terrain sampling slot directory block for mesh shader graphs (manual 42).
class TerrainSampleSource {
public:
    virtual ~TerrainSampleSource() = default;
    [[nodiscard]] virtual TerrainLayerMask terrain_layer_mask(std::uint32_t) const noexcept { return {}; }
    [[nodiscard]] virtual TerrainContact terrain_contact(double x, double z) const noexcept { (void)x; (void)z; return {}; }
    // The terrain's own height there and how far the drawn ground lies over it, metres; false while it is not known on the CPU (manual 42, "Relief").
    [[nodiscard]] virtual bool terrain_relief(double x, double z, float& ground, float& height) const noexcept { (void)x; (void)z; (void)ground; (void)height; return false; }
    [[nodiscard]] virtual std::string_view key() const noexcept = 0;
    // Whether a graph that samples the block reads a layer of it through stochastic sampling's cells under these settings (manual 15, "Stochastic sampling").
    [[nodiscard]] virtual bool terrain_cells(const RenderSettings& settings) const noexcept { (void)settings; return false; }
    // Writes the frame's block as 32-bit words relative to the renderer's render origin; an empty vector means nothing to sample.
    virtual void write_terrain_sample(Renderer& renderer, const RenderSettings& settings, std::vector<std::uint32_t>& words) = 0;
    // The same for a device whose draws read no buffer by table index; `all` asks for every word, not only the changed ones.
    virtual void write_terrain_sample_records(Renderer& renderer, const RenderSettings& settings, bool all, TerrainSampleRecords& out) { (void)renderer; (void)settings; (void)all; (void)out; }
};
// Subsystems that draw through every renderer (VFX): called with true when a renderer is ready, false before it goes.
using RendererExtension = void (*)(Renderer& renderer, bool attach);
void register_renderer_extension(RendererExtension ext);  // static initialisation
// What an extension makes on the device before it is attached, on the thread that makes the renderer; attaching takes it (Renderer::take_started).
using RendererStartWork = std::shared_ptr<void> (*)(Renderer& renderer);
void register_renderer_start(RendererStartWork work);  // static initialisation
// What an extension compiles when a renderer is ready: queues its requests (Renderer::queue_census_shader) for Renderer::view_requests.
using ViewShadersFn = void (*)(Renderer& renderer);
void register_view_shaders(ViewShadersFn fn);  // static initialisation
[[nodiscard]] std::vector<RendererExtension>& renderer_extensions();
// Told about each stage a census asks, its result without the code; `next` is asked while they compile and before each listed pipeline, on any thread, false ends the census.
struct CensusReport {
    std::function<void(const shaders::CompileRequest& request, const shaders::CompileResult& result)> stage;
    shaders::BatchGoOn next;
};
// What jage build's shader census asks beyond the frames a run plays (manual 28, "Precompiled shaders").
struct ShaderCensus {
    bool temporal_unlocked = false;
    // project.json build.shader_census.keywords: each set is applied to a copy of every material; a name switches a keyword on, "!name" off
    std::vector<std::vector<std::string>> keyword_sets;
    // The components the game's content holds (`content_components`); unknown: every census set is asked and listed but a form set, which needs its component named.
    bool content_known = false;
    std::string content_unknown;  // why the content is not known
    std::set<std::string, std::less<>> content_components;
    bool camera_sky = true, camera_post = true;  // name-only callers keep both forms
    std::uint32_t camera_msaa = 8;  // the most samples a camera of the content takes
    bool dynamic_gi = true;  // an Environment of the content can switch the scene clipmap on
    bool light_effects = true;  // the content can hold a planar probe, a cookie or a light profile, or switch traced reflections on
    bool sun_shadow = true;     // a directional light of the content can throw a shadow
    bool plain_scene = false;   // known content has a scene with a light and none of it: where nothing has a sun's shadow either, a second, leaner form is packed
    bool penumbra_switch = true;  // code of the content can switch the variable penumbra on where the tier has it off
    // A built player's census: what its build's pipeline list names is held (the feature groups, kSeveralSamplesFeature, kDynamicGiFeature), whatever the scan says.
    std::optional<std::vector<std::string>> held_groups;
    const CensusReport* report = nullptr;
    bool list_only = false;  // the pipelines are listed and no driver makes them: nothing tells whether it would take them (jage build --shaders-only, jage assets derive after a Play)
    bool gives_back = false;  // nothing draws after this census: the driver's object of a listed pipeline goes back once it is made (manual 28, "What a census holds")
    std::uint64_t ceiling = 0;  // materials that ask for more pipelines end the census before it compiles a shader (manual 28, "The pipeline ceiling"); 0: any
    bool forms_only = false;    // the census ends there in any case: census_forms alone
};
// The camera image a camera draws behind its scene (manual 15, "Camera background"): AR's frame, chapter 40.
struct CameraBackground {
    void* platform_image = nullptr;            // an external frame image (Android: an AHardwareBuffer) the device imports and converts
    std::span<const std::uint8_t> luminance;   // else one byte per pixel, packed (a replay's recorded image), read before render returns
    std::uint32_t width = 0, height = 0;
    std::array<float, 8> uv{};                 // texture coordinates (origin the image's first row) of the view's top-left, top-right, bottom-left, bottom-right
    std::uint64_t image = 0;                   // changes with every new camera image: the image converts or uploads once per change
    std::uint32_t epoch = 0;                   // changes when the source let its buffers go: the device's imports go too
};
// Asked on the thread that calls render, once per camera and frame; false: the camera draws no background.
using CameraBackgroundSource = bool (*)(ecs::World& world, ecs::Entity camera, CameraBackground& out);
CameraBackgroundSource register_camera_background_source(CameraBackgroundSource source);  // static initialisation; returns prior source
// The light a camera measures (AR's light estimate, chapter 40): linear factors per channel on the main light and the ambient (manual 15, "Light scale").
struct LightScale {
    bool on = false;
    std::array<float, 3> rgb{1, 1, 1};
};
// Asked on the thread that calls render, once per frame for the frame's camera; false: the scene's light as authored.
using LightScaleSource = bool (*)(ecs::World& world, ecs::Entity camera, LightScale& out);
void register_light_scale_source(LightScaleSource source);  // static initialisation; one source
// What the camera background did (the AR run's report line).
struct BackgroundStats {
    std::uint64_t frames = 0;      // frames that drew a background
    std::uint64_t converted = 0;   // new camera-buffer images drawn
    std::uint64_t last_image = 0;  // CameraBackground::image of the last frame drawn
    std::uint64_t uploaded = 0;    // luminance images uploaded
    std::uint64_t releases = 0;    // times the device's imports were let go
    std::uint32_t width = 0, height = 0;
    rhi::ExternalImageInfo image{};  // the last imported image's
};

// The colour targets and depth of forward-transparent: a pipeline drawn in it takes them, writes target 0 alone and tests no depth.
struct PassTargets {
    std::uint32_t count = 0, samples = 1;
    rhi::Format colors[3] = {rhi::Format::Unknown, rhi::Format::Unknown, rhi::Format::Unknown};
    rhi::Format depth = rhi::Format::Unknown;
};
// A feature's draw inside forward-transparent right after the last water draw: what it reads and its commands.
struct PassDraw {
    std::vector<rendergraph::ResourceUse> reads;
    std::function<void(rendergraph::PassContext&)> draw;
};

// A subsystem's sets built on first use (the ocean, the clouds, the rain): stages whole through ask_shader, materials through census_material.
using ShaderCensusFn = void (*)(Renderer& renderer);
inline constexpr std::string_view kLyingSnowSet = "Snow";  // the component whose census set brings the lying snow's forms
// Static initialisation. `components`: the set is asked and listed only for content that holds one of them, "A+B" is one that asks for both.
void register_shader_census(ShaderCensusFn fn, std::initializer_list<std::string_view> components = {});
// A set that asks the scene's own materials in more forms: only content that is seen to hold one of `components` brings it, whether the rest is known or not.
void register_form_census(ShaderCensusFn fn, std::initializer_list<std::string_view> components);
// The feature group of every census set registered with components, the form sets too ("feature|Ocean,Water,WakeEmitter"), sorted.
[[nodiscard]] std::vector<std::string> shader_census_set_groups();
// Whether register_form_census brought the set of these components ("Ocean,Water").
[[nodiscard]] bool census_set_asks_forms(std::string_view components);
// The components of every census set and feature group that names some, sorted.
[[nodiscard]] std::vector<std::string> shader_census_components();
// The record group of a feature's own pipelines (a RecordGroup around LazyPipeline::describe): listed only when the content holds one of
// `components`, and off the frame the feature stays out of a frame until the worker made them (manual 26, "Prewarm"). Static initialisation.
[[nodiscard]] std::string census_feature_group(std::initializer_list<std::string_view> components);
[[nodiscard]] const std::string& post_pipeline_group();  // post-processing and auto exposure: Camera, Volume
[[nodiscard]] const std::string& particle_pipeline_group();  // the particle kernels: ParticleEmitter, ParticleEffect, ParticleRenderer, TrailRenderer
[[nodiscard]] const std::string& scene_pipeline_group();  // a camera's scene: the sky's forms (Camera)
inline constexpr std::string_view kWetnessSet = "Wetness";  // the component whose census set brings the wet forms beside the dry ones
inline constexpr std::string_view kWetBanksSet = "Ocean,Water";  // asks for the same wet forms as the rain's set
inline constexpr std::string_view kSeveralSamplesFeature = "cameras|several samples";  // a list's feature record: a camera of the content takes more than one
inline constexpr std::string_view kDynamicGiFeature = "environment|dynamic gi";  // the same: a scene of the content can draw with the scene clipmap
// The same for the light forms (manual 15, "The light forms"): the content has a light effect, a scene that draws in a leaner form, a sun's shadow there. They say what the content holds, so every tier's list names the same.
inline constexpr std::string_view kEveryLightFeature = "lights|every effect";
inline constexpr std::string_view kPlainLightsFeature = "lights|plain";
inline constexpr std::string_view kSunShadowFeature = "lights|sun shadow";
inline constexpr std::string_view kPenumbraSwitchFeature = "shadows|penumbra switch";  // ShaderCensus::penumbra_switch: no form without the penumbra
[[nodiscard]] bool lists_census_set(std::span<const std::string> features, std::string_view components) noexcept;  // whether a list's features (rhi::pipeline_list_features) name the set of these
// What a renderer feature makes the scene's materials draw with: the forms the census asks of every material.
struct FeatureCensus {
    bool decal_buffers = false;     // opaque Lit, Lit/GroundSplat and Terrain Lit buckets read the decal buffers (kLitDBuffer)
    bool rendering_layers = false;  // the depth-normals prepass writes the rendering layers target
    bool shore_surf = false;        // specialised Lit and Lit/GroundSplat buckets read the camera's shore field (kLitShore)
    bool lying_snow = false;        // the surfaces that take it draw with the lying snow as well as without (Renderer::snow_bit)
    bool wet_surfaces = false;      // the same surfaces draw wet as well as dry (Renderer::wet_bit)
    bool terrain_cells = false;     // the terrain has a stochastic layer: the graphs that sample it draw with its cells as well as without (kLitGraphCells)
};
// Subsystems that need a mesh asset's vertices on the CPU (the VFX Mesh shape): bind_project_assets hands them each one a document names.
using MeshPrimitiveSink = void (*)(std::uint64_t asset_id, const assets::MeshPrimitive& primitive);
void register_mesh_primitive_sink(MeshPrimitiveSink sink);  // static initialisation
[[nodiscard]] std::vector<MeshPrimitiveSink>& mesh_primitive_sinks();
// The sun's shadow levels as a feature's own pass reads them (light_shafts.slang): the camera's block and the shadow records, the atlas to declare as read.
struct SunLevels {
    rhi::BufferHandle camera, records;
    rendergraph::TextureId atlas{};
    std::uint32_t entry = 0;  // the light's first level in the records
    bool on = false;
};
// What a feature sees at its injection point; `color`: MSAA target until AfterRenderingTransparents, then resolved.
struct FeatureFrame {
    Renderer& renderer;
    rendergraph::Graph& graph;
    ecs::World& world;
    const RenderSettings& settings;
    RenderPassEvent event;
    Mat4 view, projection;
    std::uint32_t width = 0, height = 0, samples = 1;
    rendergraph::TextureId color, depth, velocity, linear_depth;  // depth: the forward depth (D32, `samples`), velocity and linear depth resolved
    rendergraph::TextureId normals, prepass_depth;  // the depth-normals prepass (world normals RGBA16F, linear eye depth R32F, single sample) when a feature asked for it
    const PostSettings* post = nullptr;
    std::uint32_t frame_index = 0;  // the renderer's frame counter (URP's Time.frameCount role for animated noise)
    ExtractedCamera camera{};
    // prepass rendering layers (RGBA8Unorm, the mask's four bytes) and depth buffer (D32); valid only when a feature asks
    rendergraph::TextureId prepass_layers, prepass_zbuffer;
    // a temporal feature's reprojection: the frame camera's last view projection (an announced origin move included), a history (manual 15)
    Mat4 prev_view_projection{};
    bool history = false;
    // The camera's depth and opaque textures once the scene copies ran: linear view depth, the downsampled and the full opaque colour
    rendergraph::TextureId scene_depth{}, scene_opaque{}, scene_opaque_full{};
    const DepthPyramid* depth_pyramid = nullptr;  // from BeforeRenderingOpaques on, when a feature asked for it
    // `projection` is the raster projection; these decide what to draw and reproject what the last jittered frame wrote (manual 15, "Temporal anti-aliasing")
    Mat4 cull_projection{}, prev_raster_view_projection{};
    Jitter jitter{}, previous_jitter{};
    bool temporal = false;  // the camera renders with the temporal method
    bool advance_history = false;  // with `history`: the frame advances it; false in a reference-offset frame, which reads it alone
    // the water's nearest surface when record_over_water follows `record` (manual 15, "Drawing over the water"), and the targets its draw writes
    rendergraph::TextureId water_depth{};
    PassTargets water_targets{};
    rendergraph::TextureId occlusion_zbuffer{};  // the occlusion prepass's depth buffer (D32, `samples`); valid when a feature asks and the camera culls
    LightShaftsBlock shafts{};
    rendergraph::TextureId shaft_atlas{};
    SunLevels sun_levels{};
    std::vector<rendergraph::ResourceUse>* blended_reads = nullptr;  // what the transparents read by table index of this feature's passes
    rendergraph::TextureId fog_light_atlas{};  // the lamps' light in the fog, which a feature that covers the scene adds in front of itself
    float reflected_sky = 0;  // the presented sky's reflection intensity when the camera draws it
    bool trace_water = false;  // the clipmap gets the water's missed rays before they take the sky
};

// What a feature takes of the scene's lighting (Renderer::scene_lighting): the lights in their clusters, or their shadows too.
enum class SceneLightNeed : std::uint8_t { None, Lists, Shadows };

class RendererFeature {
public:
    virtual ~RendererFeature() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept JAGE_LIFETIMEBOUND = 0;
    [[nodiscard]] virtual RenderPassEvent event() const noexcept = 0;
    [[nodiscard]] virtual int event_offset() const noexcept { return 0; }  // added to the event, features run in order of the sum
    [[nodiscard]] virtual bool requires_depth_normals() const noexcept { return false; }  // true runs the depth-normals prepass
    // Asked per frame, after prepare: the prepass also writes the rendering layers (4 bytes per pixel), keeps its depth.
    [[nodiscard]] virtual bool requires_rendering_layers() const noexcept { return false; }
    [[nodiscard]] virtual bool requires_prepass_depth() const noexcept { return false; }
    [[nodiscard]] virtual bool requires_occlusion_depth() const noexcept { return false; }  // the occlusion prepass keeps its depth too
    // Asked per frame, after prepare, with requires_depth_normals: the depth pyramid of the prepass in FeatureFrame::depth_pyramid.
    [[nodiscard]] virtual bool requires_depth_pyramid() const noexcept { return false; }
    // Asked per frame, after prepare: the feature reads FeatureFrame::velocity or ::linear_depth. A frame in which no pass does renders the colour alone and
    // leaves both ids invalid; a feature that reads neither returns false.
    [[nodiscard]] virtual bool requires_motion_depth() const noexcept { return true; }
    // With requires_motion_depth: the feature also reads FeatureFrame::velocity; else it gets the linear depth alone and the velocity id is invalid.
    [[nodiscard]] virtual bool requires_velocity() const noexcept { return false; }
    [[nodiscard]] virtual bool writes_camera_color() const noexcept { return true; }       // false: no clear pass is needed before the opaques for it
    [[nodiscard]] virtual std::uint32_t still_frames() const noexcept { return 1; }        // the frames a still needs for this feature's history to converge
    virtual void reset_history() noexcept {}                                               // Renderer::reset_history: the frames before stop counting
    // Runs before the camera block is filled and any pass is recorded; set up what the scene shaders read here.
    virtual void prepare(Renderer& renderer, const RenderSettings& settings) { (void)renderer; (void)settings; }
    virtual void record(FeatureFrame& frame) = 0;
    // The shader census: asks every stage the feature can draw with (Renderer::ask_shader) and says what it asks of the scene's materials.
    virtual void census(Renderer& renderer, const RenderSettings& settings, FeatureCensus& scene) { (void)renderer; (void)settings; (void)scene; }
    // The feature draws only over what the scene's renderers drew (decals, ambient occlusion): a frame without them leaves it out.
    [[nodiscard]] virtual bool needs_renderers() const noexcept { return false; }
    // Asked per camera, before prepare: a further camera that draws no surface makes the lists and the shadows for a feature alone.
    [[nodiscard]] virtual SceneLightNeed takes_scene_light() const noexcept { return SceneLightNeed::None; }
    // Asked per frame before `record` in a frame with water among the transparents: the feature will draw over the water this frame.
    [[nodiscard]] virtual bool composites_over_water(FeatureFrame& frame) { (void)frame; return false; }
    // After the features before the transparents recorded, in a frame whose FeatureFrame::water_depth `record` saw valid: the draw, or none.
    [[nodiscard]] virtual PassDraw record_over_water(FeatureFrame& frame) { (void)frame; return {}; }
    virtual void rest() noexcept {}  // Renderer::rest: the feature's own targets of a camera's size go
    // Asked per camera with its settings: false leaves the feature out of this camera's picture (RenderSettings::effects).
    [[nodiscard]] virtual bool wanted_by(const RenderSettings& settings) const noexcept { (void)settings; return true; }
    [[nodiscard]] bool in_picture() const noexcept { return active && !left_out; }
    bool active = true;
    bool left_out = false;  // the renderer's, set for each camera from wanted_by
};

// A renderer's part where the world places it now (Renderer::measure_instances): its matrix and bounds, relative to the render origin.
struct MeasuredInstance {
    float world[16] = {};
    float bounds_min[4] = {}, bounds_max[4] = {};
    std::uint64_t entity = 0;
    std::uint32_t layers = 0;
    bool camera = false;  // the camera draws it: no decal, not a shadow alone
};

// A picture beside the frame's own view: the next render draws it as a target camera, without extraction or history, and reads it back without a wait.
struct ViewPicture {
    ExtractedCamera camera;  // its entity is not 0
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;  // sRGB, rows top-down, after encode()
    std::vector<std::uint16_t> half;  // the linear frame as read back
    void encode();                   // half to rgba, on any thread
    // `words`: a feature gives a 32-bit texture it wrote, exported as CopySource, and this rect of it is read instead of the colours
    bool words = false;
    std::uint32_t x = 0, y = 0, rect_width = 1, rect_height = 1;
    bool two = false;  // `words`: the feature gives a second such texture, the same rect of which is read too
    rhi::TextureHandle texture, second;
    std::vector<std::uint32_t> read, read_second;
    float ev100 = 0;  // what it was drawn at, compensation included
    std::string lacks;  // the caller's: what had not come in when it was drawn
    double cpu_ms = 0;               // what the frame that drew it spent on it
    std::string error;
    bool ended = false;
    std::int64_t waits_since_ns = 0;  // drawn once with pipelines still being made: drawn again when they are
    std::optional<std::uint32_t> environment;  // the change of the environment it shows, with `environment_beside`: the one its first draw asked for
    std::optional<std::uint32_t> probes;       // the last capture asked for at its first draw, with `reflection_probes_beside`
};

class Renderer {
public:
    struct Shader;
    struct PostProgram;
    [[nodiscard]] static rhi::PipelineHandle pipeline_of(const PostProgram& program);  // for a pass the caller records itself; made at its first use
    [[nodiscard]] bool program_ready_off_frame(const PostProgram& program) const;      // ready now without a frame-thread compile
    using PostPushBuilder = std::function<std::size_t(const std::uint32_t* inputs, std::uint32_t sampler, std::uint8_t* out)>;
    // the bytes a full-screen pass pushes for a builder's `written`: zeros up to whole 16-byte rows, the size SPIR-V gives a push block
    [[nodiscard]] static constexpr std::size_t fullscreen_push_bytes(std::size_t written) noexcept { return written >= rhi::kMaxPushConstantBytes ? written : (written + 15) / 16 * 16; }
    // the post-processing volumes: profiles bound by asset id, evaluated at the camera each frame
    [[nodiscard]] VolumeStack& volumes() noexcept JAGE_LIFETIMEBOUND { return volumes_; }
    [[nodiscard]] const PostSettings& post_settings() const noexcept JAGE_LIFETIMEBOUND { return post_; }
    // Auto exposure starts again from the camera's ev100 and snaps to its first metering (a cut, a teleport); stats() forgets the EV100.
    void reset_exposure() noexcept;
    // Inside the frame, once it is drawn: it lacks something that is still to come, so its metering ends no known exposure (manual 15, "Auto exposure").
    void note_partial_picture() noexcept;
    // reset_exposure and every feature's history start again; a still settles the clipmap first (start_still, manual 15, "Auto exposure")
    void reset_history() noexcept;
    // Drops contact-shadow temporal history alone without disturbing AO or auto-exposure histories.
    void reset_contact_shadows_history() noexcept;
    // renderer features, ordered by event, then offset, then insertion
    void add_feature(std::unique_ptr<RendererFeature> feature);
    bool remove_feature(std::string_view name);
    [[nodiscard]] std::span<const std::unique_ptr<RendererFeature>> features() const noexcept JAGE_LIFETIMEBOUND { return features_; }
    [[nodiscard]] std::uint32_t still_frames() const noexcept;  // the most any active feature needs after the last frame (manual 15)
    // With view 42, measure one unfiltered ray at each trace texel.
    void measure_gather_ray(bool on) noexcept { measure_ray_ = on; }
    void time_camera_graphs(bool on) noexcept { time_cameras_ = on; }
    [[nodiscard]] std::span<const std::unique_ptr<rendergraph::Graph>> camera_graphs() const noexcept {
        return {camera_graphs_.data(), camera_graph_count_};
    }
    // Which of the frame's further cameras camera_graphs()[i] draws, 1 the first in render order; 0: work beside them (the environment, probes)
    [[nodiscard]] std::uint32_t camera_graph_place(std::size_t i) const noexcept { return i < camera_graph_places_.size() ? camera_graph_places_[i] : 0u; }
    void set_fold_resolves(bool on) noexcept { fold_resolves_ = on; }  // render_to_image's graph: rendergraph::Graph::set_fold_resolves
    // URP's Copy Color: the current camera colour as a sampled single-sample texture (resolves MSAA)
    [[nodiscard]] rendergraph::TextureId copy_color(FeatureFrame& frame, std::string_view name);
    // a full-screen program from any Slang file (absolute or relative to the engine shader library)
    enum class Blend : std::uint8_t { None, Alpha, MultiplyBySourceAlpha, Premultiplied, AlphaOver };  // MultiplyBySourceAlpha: `Blend One SrcAlpha` (dst * src.a + src); AlphaOver: a alone, src.a + dst.a * (1 - src.a)
    [[nodiscard]] PostProgram* fullscreen_program(std::string_view shader_path, std::string_view fragment_entry, rhi::Format format, std::uint32_t samples, Blend blend, std::string& error, std::source_location where = std::source_location::current()) JAGE_LIFETIMEBOUND;
    // a full-screen program writing two targets, SV_Target0 in `first` and SV_Target1 in `second`
    [[nodiscard]] PostProgram* fullscreen_program_pair(std::string_view shader_path, std::string_view fragment_entry, rhi::Format first, rhi::Format second, std::string& error, std::source_location where = std::source_location::current()) JAGE_LIFETIMEBOUND;
    [[nodiscard]] PostProgram* fullscreen_program_defined(std::string_view shader_path, std::string_view fragment_entry, const std::vector<std::string>& defines, rhi::Format format, std::uint32_t samples, Blend blend, std::string& error, std::source_location where = std::source_location::current()) JAGE_LIFETIMEBOUND;
    // samplers by filter and address mode, created once
    [[nodiscard]] std::uint32_t sampler_index(bool linear, bool repeat);
    // The traced reflections over a water's screen reflection: rays it lost go on through the scene clipmap (manual 15, "Traced reflections").
    // `front` the water's eye depth, `normals` its normal and roughness, `held` the reflection of width x height texels, `span` pixels a texel.
    void reflect_water(rendergraph::Graph& graph, rendergraph::TextureId front, rendergraph::TextureId normals, rendergraph::TextureId held, std::uint32_t width, std::uint32_t height, std::uint32_t span);
    // Procedural draws (ProceduralSource); the source outlives its registration.
    void add_clipmap_provider(ClipmapProvider* provider);
    void remove_clipmap_provider(ClipmapProvider* provider);
    void add_procedural_source(ProceduralSource* source);
    void remove_procedural_source(ProceduralSource* source);
    // The vegetation cells' source (VegetationSource); not owned, one at a time, null removes it.
    [[nodiscard]] ViewWork* view_work() noexcept { return history() ? work_.get() : nullptr; }
    [[nodiscard]] core::json::Value take_view_work(std::uint64_t frame);
    void set_vegetation_source(VegetationSource* source) noexcept { vegetation_source_ = source; }
    // The terrain and plant graphs of which a form did not compile, whose draws are left out, by shader name and in the order found.
    [[nodiscard]] const std::vector<std::string>& left_out_graphs() const noexcept JAGE_LIFETIMEBOUND { return left_out_graphs_; }
    [[nodiscard]] VegetationSource* vegetation_source() const noexcept { return vegetation_source_; }
    // Submitted plant records and indexed triangles per sun level, including strips and moving tiles.
    struct PlantShadow { std::uint64_t plants = 0, triangles = 0, bytes = 0; };
    [[nodiscard]] std::array<PlantShadow, 4> plant_shadow_counts() const noexcept;

    // Terrain sampling block sources (TerrainSampleSource); not owned, adding twice keeps one entry.
    void add_terrain_sample_source(TerrainSampleSource* source);
    void remove_terrain_sample_source(TerrainSampleSource* source);
    [[nodiscard]] TerrainLayerMask terrain_layer_mask(std::uint32_t index) const noexcept {
        const std::lock_guard lock(terrain_sources_mutex_);
        return terrain_sample_sources_.empty() ? TerrainLayerMask{} : terrain_sample_sources_.front()->terrain_layer_mask(index);
    }
    [[nodiscard]] TerrainContact terrain_contact(double x, double z) const noexcept {
        const std::lock_guard lock(terrain_sources_mutex_);
        return terrain_sample_sources_.empty() ? TerrainContact{} : terrain_sample_sources_.front()->terrain_contact(x, z);
    }
    // The ground patches the drawn terrain takes (manual 42, "Ground patches"), in the order they lie over each other; a set equal to the last changes nothing.
    void set_ground_patches(std::vector<GroundPatchDraw> patches) { if (patches != ground_patches_) { ground_patches_ = std::move(patches); ++ground_patches_version_; } }
    [[nodiscard]] const std::vector<GroundPatchDraw>& ground_patches() const noexcept { return ground_patches_; }
    [[nodiscard]] std::uint64_t ground_patches_version() const noexcept { return ground_patches_version_; }
    [[nodiscard]] bool terrain_relief(double x, double z, float& ground, float& height) const noexcept {
        const std::lock_guard lock(terrain_sources_mutex_);
        return !terrain_sample_sources_.empty() && terrain_sample_sources_.front()->terrain_relief(x, z, ground, height);
    }
    [[nodiscard]] rendergraph::TextureId water_depth(const rendergraph::Graph& graph) const {
        for (const ProceduralSource* source : procedural_sources_) if (auto id = source->water_depth(graph); id.valid()) return id;
        return {};
    }
    void still_waters(ecs::World& world, std::vector<StillWater>& out) const { for (const ProceduralSource* s : procedural_sources_) s->still_waters(world, out); }
    void air_sources(ecs::World& world, std::vector<AirSource>& out) const { for (const ProceduralSource* s : procedural_sources_) s->air_sources(world, out); }
    // From begin_frame of a source whose own pass reads the ground: this frame's terrain sample block is written whatever the materials read.
    void want_terrain_sample() noexcept { terrain_sample_wanted_ = true; }
    // Current frame's terrain sample block bindless index plus 1 (0 when none was written for this frame).
    [[nodiscard]] std::uint32_t terrain_sample_buffer() const noexcept { return terrain_sample_frame_ == frame_ ? terrain_sample_buffer_ : 0u; }
    [[nodiscard]] std::uint64_t terrain_sample_key() const noexcept;  // a hash of that block's words, 0 without one
    // A buffer with this frame's bytes on the upload heap, destroyed three frames later (the sources' per-frame data).
    [[nodiscard]] rhi::BufferHandle upload_frame_buffer(std::span<const std::uint8_t> bytes, std::uint32_t usage, std::string_view name) { return frame_buffer(bytes, usage, name); }
    [[nodiscard]] std::uint32_t frame_index() const noexcept { return frame_; }
    // Work submitted outside every graph (a slot copy): the graphs of the next frame, and of each one after until the queue passed it, wait on the GPU for `value` of `queue`. No CPU wait.
    void order_after(rhi::QueueType queue, std::uint64_t value) noexcept;
    // The order_after value of `queue` for the frame's graphs: begin_frame's carried value, raised by any call since (camera-less frames run no begin_frame), 0 when none.
    [[nodiscard]] std::uint64_t ordered_after(rhi::QueueType queue) const noexcept { return ordered_after_[static_cast<int>(queue)]; }
    // Highest queue value submitted since begin_frame by camera, texture, material, skinning or outside work, 0 when none.
    [[nodiscard]] std::uint64_t camera_submitted(rhi::QueueType queue) const noexcept { return camera_submitted_[static_cast<int>(queue)]; }
    [[nodiscard]] std::uint32_t procedural_draws() const noexcept { return procedural_drawn_; }  // procedural draws of the last camera
    // Trims every camera graph's frame heap (called on window resize and LowMemory so split-screen targets return immediately).
    void trim_camera_graphs(std::uint32_t idle_frames = 0) noexcept;
    // Releases idle frame-heap resources on every camera graph without waiting for another compile.
    void release_idle_camera_graphs() noexcept;
    // Called before the first mesh: meshes and uploaded textures whose bytes another sharing renderer of the device holds already are held once (the editor's
    // views; manual 15, "One copy for several renderers"). All sharing renderers of a device draw on one thread.
    void share_content();
    // Nobody looks at this renderer for a while (a hidden editor view): its cameras' targets, histories and the suns' shadow atlas go back to
    // the device, between two frames; the next frame makes them again. What the assets and the world made stays (manual 15, "A renderer at rest").
    void rest() noexcept;
    // Releases the frame heaps of the camera graphs the frame just drawn did not use (a preview camera that is gone).
    void release_unused_camera_graphs() noexcept;
    // The forward pass's screen-space occlusion: oct bent normal, visibility, eye depth (RGBA16F at the camera's size).
    void set_screen_space_occlusion(rendergraph::TextureId texture, AmbientOcclusionForm form) { ssao_texture_ = texture; stats_.ambient_occlusion = texture.valid() ? form : AmbientOcclusionForm::Off; }
    void set_ao_max_distance(float max_distance) noexcept { ao_max_distance_ = max_distance; }
    // The depth pyramid of a linear depth target (manual 15, "Depth pyramid"); its consumers ask through RendererFeature::requires_depth_pyramid.
    [[nodiscard]] DepthPyramid add_depth_pyramid(rendergraph::Graph& graph, rendergraph::TextureId source, std::uint32_t width, std::uint32_t height);
    // The same of a depth target with `samples` samples a texel: level 0 holds the farthest sample, the min planes from level 1 the nearest.
    [[nodiscard]] DepthPyramid add_depth_pyramid(rendergraph::Graph& graph, rendergraph::TextureId source, std::uint32_t width, std::uint32_t height, std::uint32_t samples);
    // The pyramid of a depth image built on the GPU and read back in its buffer layout (tests, `jage ao pyramid`); refused where depth_pyramid_uses_texture().
    [[nodiscard]] bool read_depth_pyramid(std::span<const float> depth, std::uint32_t width, std::uint32_t height, std::vector<float>& out, std::string& error);
    // The fragment mip-chain texture pyramid built on the GPU and read back per mip (tests, `jage ao pyramid` on a device of that form).
    [[nodiscard]] bool read_depth_pyramid_texture(std::span<const float> depth, std::uint32_t width, std::uint32_t height, std::vector<float>& out, DepthPyramidLayout& layout, std::string& error);
    // Capability-resolved render-target formats (manual 15).
    [[nodiscard]] rhi::Format shadow_atlas_format() const noexcept;
    [[nodiscard]] rhi::Format depth_pyramid_texture_format() const noexcept;
    [[nodiscard]] bool depth_pyramid_uses_texture() const noexcept;
    [[nodiscard]] bool ao_pyramid_supported() noexcept;
    [[nodiscard]] bool depth_pyramid_deferred() const noexcept { return depth_pyramid_deferred_; }
    [[nodiscard]] rhi::Format probe_upload_format_for(const RenderSettings& settings) const noexcept;
    [[nodiscard]] rhi::Format probe_atlas_format_for(const RenderSettings& settings) const noexcept;
    [[nodiscard]] bool scene_hdr_active(const RenderSettings& settings) const noexcept;
    [[nodiscard]] rhi::Format scene_color_format() const noexcept { return frame_scene_hdr_ ? rhi::Format::RGBA16Float : rhi::Format::RGBA8Srgb; }
    [[nodiscard]] rhi::Device& device() noexcept { return device_; }
    // The scene clipmap (manual 15, "Scene clipmap"); null unless dynamic GI is active at a tier other than off.
    [[nodiscard]] SceneClipmap* scene_clipmap() noexcept JAGE_LIFETIMEBOUND { return scene_clipmap_.get(); }
    // The first level is not in the picture in full, or any level fades in: a picture to keep waits for it (manual 15, "The first frames").
    [[nodiscard]] bool sky_light_comes() const noexcept;
    [[nodiscard]] bool sky_light_fades() const noexcept;
    [[nodiscard]] bool sky_light_settled() const noexcept;
    // The light changed at once, everywhere or in a world box (its least corner, then its greatest): the next frame lights those cells first. Any thread.
    void refresh_lighting();
    void refresh_lighting(const std::array<double, 6>& box);
    // The weather renderer's presentation of the frame's sun, sky and fog (manual 38): set from ProceduralSource::begin_frame, applied
    // to the extracted lights right after the extraction and to the environment of every camera; the world is never written.
    void set_frame_override(FrameOverride frame) { frame_override_ = std::move(frame); }
    [[nodiscard]] const FrameOverride& frame_override() const noexcept JAGE_LIFETIMEBOUND { return frame_override_; }
    [[nodiscard]] FrameOverride& frame_override() noexcept JAGE_LIFETIMEBOUND { return frame_override_; }  // the presenter's own: a camera's collect updates what is per camera
    // The map from above (manual 15, "The map from above"): one requester, in each frame's begin_frame; the map and its id while features record.
    void request_overhead(const OverheadRequest& request) noexcept { overhead_request_ = request; }
    [[nodiscard]] const OverheadMap& overhead_map() const noexcept JAGE_LIFETIMEBOUND { return overhead_; }
    [[nodiscard]] rendergraph::TextureId overhead_texture() const noexcept { return overhead_id_; }
    [[nodiscard]] bool read_overhead_map(std::vector<float>& out, std::uint32_t& size);  // the map as it is now, waiting for the GPU (tests, tools)
    [[nodiscard]] const OverheadDepths& overhead_depths() const noexcept JAGE_LIFETIMEBOUND { return overhead_depths_; }
    // A feature's own shader lit as the scene is, from AfterRenderingOpaques on (manual 15, "A feature lit by the scene"); its takes_scene_light names what it reads.
    struct SceneLighting {
        rhi::BufferHandle camera, lights, shadows, clusters, probes, cluster_probes;
        rhi::BindingKind lights_kind = rhi::BindingKind::StorageBuffer;
        std::vector<rhi::TextureHandle> slot_reads;  // on texture slots the camera's textures outside the graph
    };
    [[nodiscard]] SceneLighting scene_lighting() const;  // while the feature records, for its pass to keep
    [[nodiscard]] std::span<const rendergraph::ResourceUse> scene_light_reads() const noexcept JAGE_LIFETIMEBOUND { return scene_reads_; }  // what its pass reads
    void declare_scene_lighting(rhi::CommandList& list, const SceneLighting& scene) const;  // once per pass, after its pipeline is set
    void bind_scene_lighting(rhi::CommandList& list, const SceneLighting& scene, std::span<const rhi::ShaderBinding> stage) const;  // per stage, by name
    [[nodiscard]] SceneWind scene_wind() const noexcept { return renderer::scene_wind(frame_override_); }  // the wind the frame's sway follows
    [[nodiscard]] SceneWind scene_wind_at(double x, double z) const { return renderer::scene_wind_at(frame_override_, x, z); }  // with the gust front over a place
    // The shadow of a material reads the frame (the time, the view, a texture the renderer writes): its casters never rest in a kept tile.
    [[nodiscard]] bool caster_reads_frame(std::uint32_t material) const;
    // The extracted light the frame's sun is: the override's, the Environment's or the brightest directional one (0: no sun).
    [[nodiscard]] std::uint64_t sun_entity() const noexcept { return sun_entity_; }
    [[nodiscard]] const LightScale& light_scale() const noexcept { return light_scale_; }  // the last frame's
    [[nodiscard]] const Mat4& frame_projection() const noexcept { return frame_projection_; }  // the last frame camera's, without jitter
    // The camera being rendered: its projection with this frame's jitter, its last frame's view projection with that frame's jitter, the jitter.
    [[nodiscard]] const Mat4& raster_projection() const noexcept { return raster_projection_; }
    [[nodiscard]] const Mat4& prev_raster_view_projection() const noexcept { return frame_prev_raster_view_projection_; }
    [[nodiscard]] const Mat4& cull_projection() const noexcept { return cull_projection_; }
    [[nodiscard]] const Jitter& frame_jitter() const noexcept { return frame_jitter_; }
    // The names of the last frame camera's post passes in their order (tests)
    [[nodiscard]] std::vector<std::string> post_pass_names() const { return {post_pass_names_.begin(), post_pass_names_.end()}; }
    // Whether a frame with these settings is one of the temporal method: the method asked, a capable device, an HDR scene and no diagnostic view.
    void hold_census_form() noexcept { census_form_held_ = true; }  // tests: from now on the form of the last census alone, as with a pack that lacks the other
    [[nodiscard]] bool temporal_asked(const RenderSettings& settings) const noexcept;  // by the settings alone, whatever this frame allows
    [[nodiscard]] bool temporal_method(const RenderSettings& settings) const noexcept;
    // The motion target in a frame of the method, for a feature's reactive value; invalid in any other frame.
    [[nodiscard]] rendergraph::TextureId reactive_target(const FeatureFrame& frame) const noexcept;
    // The motion target's format: four channels at one sample (a the reactive value), two in a multisampled frame.
    [[nodiscard]] static constexpr rhi::Format motion_format(std::uint32_t samples) noexcept { return samples <= 1 ? rhi::Format::RGBA16Float : rhi::Format::RG16Float; }
    // The samples a camera's forward pass draws with: one for a screen camera under the temporal method, else the key capped by the camera and the device.
    [[nodiscard]] std::uint32_t forward_samples(const RenderSettings& settings, const Camera& camera) const noexcept;
    // An overlay view over a scene the temporal method draws without it: its lit frame keeps the method's targets, so it compiles no new forms.
    [[nodiscard]] bool overlay_keeps_motion(const RenderSettings& settings) const noexcept;
    // The water renderer's frame for JAGE/Water (manual 37), set while collecting procedural draws.
    void set_water_frame(const WaterFrame& frame) { water_frame_ = frame; }
    // Whether the ground of this frame's camera reads a shore field, and whether a bucket's program reads it in a form of its own (kLitShore).
    [[nodiscard]] bool shore_frame() const noexcept { return water_frame_.shore.ground.index != 0; }
    [[nodiscard]] static constexpr bool takes_shore(std::uint32_t program, std::uint32_t variant) noexcept {
        return (program == kLitProgram || program == kGroundSplatProgram) && (variant & kLitSpecialised) != 0 && (variant & kLitUnlit) == 0;
    }
    void census_shore_surf() noexcept { census_shore_ = true; }  // from a ShaderCensusFn: the content can show shore surf
    // The lying snow (manual 38): whether this frame draws its forms, the variant bit of a program's form with it, and which surfaces take it.
    [[nodiscard]] bool snow_frame() const noexcept { return snow_packed_ && frame_override_.snow.amount > 0; }
    // Whether surfaces read the map from above this frame: the lying snow, the rain's wetness, or water the rain falls on.
    [[nodiscard]] bool covers_frame() const noexcept { return snow_frame() || wet_frame() || frame_override_.rain_rings >= 0; }
    // Whether a built game's pack holds the forms with the lying snow: without them no frame asks for one.
    void set_lying_snow_packed(bool packed) noexcept { snow_packed_ = packed; }
    [[nodiscard]] static constexpr std::uint32_t snow_bit(std::uint32_t program) noexcept { return program >= kMaterialPrograms ? kLitGraphSnow : kLitSnow; }
    [[nodiscard]] static constexpr bool takes_snow(std::uint32_t program, const GpuMaterial& rec, bool transparent) noexcept {
        const bool lit = program != kParticlesProgram && program != kWaterProgram && program != kWaterFallProgram && program != kSpriteProgram && program != kSpriteMaskProgram;
        return lit && !transparent && (rec.flags & (kTransparent | kUnlit)) == 0 && (rec.features & GpuMaterial::kFeatureSkin) == 0;
    }
    void census_lying_snow() noexcept { census_snow_ = true; }  // from a ShaderCensusFn: the content can show lying snow
    // Rain and wet banks share the wet forms of the surfaces takes_snow names (manual 38, "Wetness").
    [[nodiscard]] bool wet_frame() const noexcept { return wet_packed_ && (frame_override_.wet.any() || !water_frame_.banks.empty()); }
    void set_wet_surfaces_packed(bool packed) noexcept { wet_packed_ = packed; }  // as set_lying_snow_packed
    // The forms the pipelines of a list were made in, by its features: from now on a frame asks for those (manual 15, "The form without a clipmap").
    void set_listed_forms(std::span<const std::string> features) noexcept;
    void set_content_forms(const ShaderCensus& content) noexcept;  // the light forms a census of that content lists, for the frames before it
    [[nodiscard]] static constexpr std::uint32_t wet_bit(std::uint32_t program) noexcept {
        const bool ground = program == kTerrainLitProgram || program == kTerrainProgram || program == kTerrainHolesProgram || program >= kMaterialPrograms;
        return ground ? kLitGroundWet : kLitWet;
    }
    [[nodiscard]] const RenderSettings* census_settings() const noexcept { return census_settings_; }  // the running census's, for a ShaderCensusFn
    void census_wet_surfaces() noexcept { census_wet_ = true; }  // from a ShaderCensusFn: the content can show wet surfaces
    // the bits of a program's forms that only the forward fragments read: what lies on the surface
    [[nodiscard]] static constexpr std::uint32_t lying_bits(std::uint32_t program) noexcept { return snow_bit(program) | wet_bit(program); }
    [[nodiscard]] const WaterFrame& water_frame() const noexcept JAGE_LIFETIMEBOUND { return water_frame_; }
    void add_fullscreen_pass(rendergraph::Graph& graph, std::string name, PostProgram* program, std::vector<rendergraph::TextureId> inputs, rendergraph::TextureId output, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rendergraph::BufferId params = {}, bool load = false, rendergraph::BufferId storage = {}, bool clear = false);
    // a pass of a fullscreen_program_pair; a builder reads up to kFullscreenInputs inputs' bindless indices
    static constexpr std::size_t kFullscreenInputs = 6;
    void add_fullscreen_pass_pair(rendergraph::Graph& graph, std::string name, PostProgram* program, std::vector<rendergraph::TextureId> inputs, rendergraph::TextureId output, rendergraph::TextureId second, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rendergraph::BufferId params = {});
    // the depth of field of a linear HDR picture over its view depth in metres; the result is a texture of the graph
    [[nodiscard]] rendergraph::TextureId add_depth_of_field(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId depth, const DepthOfField& dof, std::uint32_t width, std::uint32_t height);
    // a per-frame constant buffer imported into `graph` (destroyed three frames later)
    [[nodiscard]] rendergraph::BufferId frame_constants(rendergraph::Graph& graph, std::span<const std::uint8_t> bytes, std::string_view name);
    // textures volume profiles reference (lens dirt, colour lookup), by their profile string
    struct PostTexture { std::uint32_t index = 0, width = 1, height = 1; };
    void bind_post_texture(std::string key, std::uint32_t bindless_index, std::uint32_t width, std::uint32_t height) { post_textures_[std::move(key)] = PostTexture{device_.bindless_alias(bindless_index, rhi::kBindlessGlobalWindow), width, height}; }  // post passes read it in any window: the global range
    void unbind_post_texture(const std::string& key) { post_textures_.erase(key); }
    [[nodiscard]] const PostTexture* post_texture_binding(const std::string& key) const JAGE_LIFETIMEBOUND { const auto it = post_textures_.find(key); return it == post_textures_.end() ? nullptr : &it->second; }
    explicit Renderer(rhi::Device& device);
    ~Renderer();
    [[nodiscard]] bool init(std::string& error);  // compiles the shader family; false without a native backend
    // init in two halves: the first waits for the driver's compiler and runs on any one thread (RendererStart), the second on the owner's.
    [[nodiscard]] bool make_device_objects(std::string& error);
    // Before it: what makes the shader object of a start's compiled request on any thread and keeps it on the device for the create that follows
    // (rhi::Device::keep_ahead); empty where the device takes compiled code. Without this call make_device_objects makes its own ones so.
    [[nodiscard]] std::function<void(const shaders::CompileRequest&)> shader_maker();
    void attach_extensions();
    // What init compiles for this device: a shell that paints meanwhile compiles them first (shaders::BackgroundBatch). Empty without a compiler.
    [[nodiscard]] std::vector<shaders::CompileRequest> init_requests() const;
    // Those and the ones views and a game's frames build on first use, materials aside: with them compiled no such frame waits for the compiler.
    // `fullscreen`: fragment entries of the caller's own fullscreen programs, each as file and entry.
    [[nodiscard]] std::vector<shaders::CompileRequest> view_requests(std::span<const std::pair<std::string, std::string>> fullscreen = {});
    // The process's shader profile is low (its bindings and variants), read once at construction.
    [[nodiscard]] bool low_forms(const RenderSettings& s) const noexcept { return low_profile_ || s.low_forms; }
    [[nodiscard]] bool low_profile() const noexcept { return low_profile_; }  // the shaders compile JAGE_PROFILE_LOW: no layer normal or mask map read
    [[nodiscard]] MeshStore& meshes() noexcept JAGE_LIFETIMEBOUND { return *meshes_; }
    [[nodiscard]] TextureStore& textures() noexcept JAGE_LIFETIMEBOUND { return *textures_; }
    [[nodiscard]] std::uint64_t tool_textures_seen() const noexcept { return tool_textures_seen_; }  // tool_textures_version at the last frame
    [[nodiscard]] std::int64_t mip_upload_ns() const noexcept { return mip_upload_ns_; }
    [[nodiscard]] std::int64_t mip_copy_job_ns() const noexcept { return mip_copy_job_ns_; }
    void submit_texture_uploads() { submit_uploads(); }  // the staged texture copies now, outside a frame's render
    [[nodiscard]] GraphGuidCache& graph_guids() noexcept JAGE_LIFETIMEBOUND { return graph_guids_; }
    [[nodiscard]] MaterialStore& materials() noexcept JAGE_LIFETIMEBOUND { return *materials_; }
    // Decals (decals.hpp, manual chapter 15 "Decals"): the decal materials and their bindings by asset id
    [[nodiscard]] DecalMaterialStore& decal_materials() noexcept JAGE_LIFETIMEBOUND { return *decal_materials_; }
    void bind_decal_material(std::uint64_t asset_id, std::uint32_t index);
    // DecalFeature's steps: the frame's decals before the camera block is filled, then the passes at the feature's event
    void prepare_decals(const DecalSettings& settings, DecalTechnique technique, const RenderSettings& render_settings);
    void census_decals(const DecalSettings& settings, DecalTechnique technique, const RenderSettings& render_settings, bool meshes = true);
    void ask_screen_space_decals(const RenderSettings& render_settings, bool meshes);  // the shader census of the Screen Space entries
    void record_decals(FeatureFrame& frame);
    [[nodiscard]] bool decal_screen_space_frame() const noexcept;  // after prepare_decals: this frame draws Screen Space decals

    // Decals without an entity, queued per frame and drawn by QueuedDecalFeature (manual 15, "Queued decals")
    void queue_decal(const QueuedDecal& d) { queued_decals_.push_back(d); }
    void census_queued_decals();  // from a ShaderCensusFn: the content can queue decals
    [[nodiscard]] bool queued_decals_frame() const noexcept;  // after prepare_queued_decals: this frame draws some
    [[nodiscard]] std::span<const QueuedDecal> queued_decals() const noexcept JAGE_LIFETIMEBOUND { return queued_decals_; }
    [[nodiscard]] std::uint32_t bound_decal_material(std::uint64_t asset_id) const noexcept;  // its DecalMaterialStore index, 0xFFFFFFFF unbound
    void prepare_queued_decals(const RenderSettings& render_settings);
    void record_queued_decals(FeatureFrame& frame);
    // Registers the skybox material an AssetRef id means (Environment::skybox, custom_reflection)
    void bind_skybox(std::uint64_t id, SkyboxMaterial material);
    // The baked environment of the last frame (ambient probe and reflection chain); false before the first frame.
    [[nodiscard]] bool read_environment(EnvironmentReadback& out);
    // The ambient probe the camera block carries (seven rows of SH), read back after each environment bake
    [[nodiscard]] std::span<const float, 28> ambient_probe() const noexcept JAGE_LIFETIMEBOUND { return std::span<const float, 28>(&ambient_sh_[0][0], 28); }
    // Releasing assets (manual 15): a scene's asset goes once no user names it, a caller's stays, a streamed chunk's asset goes
    // through release_streamed_assets once no resident chunk names it (manual 15, "Streamed chunk assets").
    enum class AssetOwner : std::uint8_t { Caller, Scenes, Streamed };
    // `store_keys`: the asset's keys in the mesh, material or decal store (a model's primitives each one).
    void own_asset(std::uint64_t asset_id, AssetOwner owner, std::vector<std::string> store_keys = {});
    // The texture keys an asset's binding read and added: a material's maps, a sky's, a volume profile's, a probe's cube.
    void own_asset_textures(std::uint64_t asset_id, const TextureStore::TouchLog& log, AssetOwner owner);
    // An impostor drawn for a mesh asset's renderers, its material under `material_key`: it goes with the mesh.
    void own_impostor(std::uint64_t mesh_asset, std::uint64_t impostor_key, std::string material_key, AssetOwner owner);
    // A scene's far-field proxy set: it goes once no loaded scene counts its scene::scene_asset_id.
    void own_hlod_set(std::string_view scene_name, std::string set_key, AssetOwner owner);
    void pin_texture(std::string_view key);  // a texture its caller uses by key: never released
    [[nodiscard]] std::vector<std::uint64_t> scene_asset_ids() const;  // the candidates of a release

    // Frees at the next frame start the scenes' assets `users` found unused and nothing bound again since; recorded frames keep theirs.
    void release_unused_assets(const scene::AssetUsers& users);
    // Frees streamed assets now, with the textures nothing else reads; an asset a scene or the caller also bound stays theirs. Only while
    // no frame records (the render thread after its frame, or behind the render gate); frames in flight keep theirs (deferred destroy).
    std::size_t release_streamed_assets(std::span<const std::uint64_t> ids, bool sweep = true);  // `sweep` false: their textures go with sweep_released
    void release_streamed_picture(std::uint64_t id);  // a probe, lamp or volume, checking just its texture keys
    std::size_t release_all_streamed();  // every streamed asset with its impostors, sky and textures and every streamed proxy set, once the stream that bound them is closed
    // `key` holds another texture than before: what names it by key reads the new one.
    void texture_replaced(std::string_view key);
    // The assets whose binding reads `key`.
    [[nodiscard]] std::vector<std::uint64_t> texture_readers(std::string_view key) const;
    // What draws from a picture by its id, where its file does not tell it: bits of BoundAsset::parts, 0 for an asset whose file does.
    enum AssetPart : std::uint8_t { kProbeFacesPart = 1, kProbeCubePart = 2, kLightCookiePart = 4, kLightProfilePart = 8, kTexturePart = 16, kLinearTexturePart = 32 };
    struct BoundAsset { std::uint64_t id = 0; std::uint8_t parts = 0; std::uint64_t set = 0; };  // `set`: of a material, the one of the names it reads
    struct StoreName { std::string key; std::uint64_t asset = 0; std::uint64_t set = 0; };  // a file as texture store keys begin (up to their `#`), its asset and the changed texture set it belongs to
    // What is bound here, whoever bound it, of the changed assets `ids` or with a picture of `names`; both sorted. Never a caller's mesh or material.
    [[nodiscard]] std::vector<BoundAsset> bound_assets(std::span<const std::uint64_t> ids, std::span<const StoreName> names) const;
    // The pictures of probes and lamps the frames since the last call drew without, for the streamer of the chunks they stand in.
    [[nodiscard]] std::vector<BoundAsset> take_missing_parts(const std::function<bool(std::uint64_t)>& in_chunk = {});
    void unbind_asset_part(std::uint64_t id, AssetPart part);  // its file is gone or no picture of that kind any more
    // Whether a caller bound one of the meshes and materials `ids` itself, or a material with a picture of `names`.
    [[nodiscard]] bool bound_for_caller(std::span<const std::uint64_t> ids, std::span<const StoreName> names) const;
    // Frees what `id` is bound to for a binding that follows at once: pinned or a scene's as well, never a caller's. Its textures stay until `sweep_released`.
    void release_replaced(std::uint64_t id);
    // The textures nothing reads after `release_replaced` and `drop_streamed_textures`, once for all of them.
    void sweep_released() { if (sweep_due_) sweep_textures(); }
    // `held` names the textures that materials of `owner` not bound yet will read; a sweep asks for them and frees none.
    using HeldTextures = std::function<void(std::vector<std::string>& keys)>;
    void hold_textures(const void* owner, HeldTextures held);
    // `material` comes to replace `drawn`: the frames that draw `drawn` make its pipelines on the worker, and it draws nothing yet.
    void make_ahead(std::uint32_t material, std::uint32_t drawn);
    // Every pipeline of the newest frame's draws of `drawn` is made for `material` too, or refused.
    [[nodiscard]] bool made_ahead(std::uint32_t material) const { const auto it = ahead_materials_.find(material); return it == ahead_materials_.end() || it->second.made; }
    void end_ahead(std::uint32_t material) { ahead_materials_.erase(material); }
    // The textures a streamed material's upload added before its chunk dropped it unbound: the next sweep frees them unless something else reads them.
    void drop_streamed_textures(const TextureStore::TouchLog& log);
    [[nodiscard]] bool streamed_asset(std::uint64_t id) const noexcept { return streamed_assets_.contains(id); }
    [[nodiscard]] bool release_pending() const noexcept { return release_pending_; }
    // Asked at a frame start for each mesh, material, volume profile and sprite asset the frame before used unbound; true once bound. One call per id.
    enum class MissedAsset : std::uint8_t { Mesh, Material, VolumeProfile, Sprite, LightCookie, LightProfile };
    // A slot error names the file. No answer means the read belonged to an earlier import.
    using SlotSource = std::function<std::optional<std::string>(std::uint64_t, MissedAsset)>;
    void set_slot_source(SlotSource source) { slot_source_ = std::move(source); }
    void set_asset_binder(std::function<bool(std::uint64_t asset_id, MissedAsset kind)> binder);
    // Told the ids whose mesh, material or environment binding a release freed (the scenes' release, release_streamed_assets),
    // on the thread that released them; a token per listener, removed before the listener goes.
    using FreedListener = std::function<void(std::span<const std::uint64_t> asset_ids)>;
    // A notice holds the listeners' lock: no listener removes itself or releases assets from inside one.
    [[nodiscard]] std::uint64_t add_freed_listener(FreedListener listener);
    void remove_freed_listener(std::uint64_t token);
    // In play: an asset the binder binds at a frame start is one Warning, once per asset (nothing bound it off the frame).
    void set_rebind_warnings(bool on) noexcept { rebind_warnings_ = on; }
    // Manual 15, "Assets code names": while on, the unbound id a drawn component names goes to the awaiter and the component waits for the
    // bind or the read's end; off, every row draws. `awaiter_follows`: without an awaiter rows wait too, for the one set later.
    void set_await_assets(bool on, bool awaiter_follows = false) noexcept;
    [[nodiscard]] bool awaiting_assets() const noexcept { return await_on_.load(std::memory_order_acquire); }
    // `documents` takes what a scene's document names beside the ids its rows draw; without one its binder reads that itself.
    void set_asset_awaiter(std::function<void(std::span<const std::uint64_t> ids)> awaiter, std::function<void(AwaitedDocument&&)> documents = {});
    // The frame thread: true when the asset draws as it is (bound, none, its read ended, or nothing awaits), false while it is read: what
    // names it draws nothing of it meanwhile.
    bool await_material(std::uint64_t id) { return !awaits_now() || await_settled(id, false); }
    bool await_mesh(std::uint64_t id) { return !awaits_now() || await_settled(id, true); }
    // The frame thread, for a material a source found unbound: read off the frame while assets are awaited, else bound at the next frame's start.
    void ask_material(std::uint64_t id) {
        if (awaits_now()) (void)await_settled(id, false);
        else note_missed(id, MissedAsset::Material);
    }
    // While the frame records too: an id asked for since this frame began, or before, is still read.
    [[nodiscard]] bool awaits_asset(std::uint64_t id) const { const auto it = await_.find(id); return it != await_.end() && it->second.state == Await::Awaited && awaits_now(); }
    // The awaiter, while it takes its ids: a SkinnedMesh draws the mesh, so its skin is read with it.
    [[nodiscard]] bool skin_awaited(std::uint64_t mesh) const { const auto it = await_.find(mesh); return it != await_.end() && it->second.skin_asked; }
    // The frame thread: the document goes to the awaiter with the ids of the next frame start, and to the next awaiter when one follows
    // before it ended.
    [[nodiscard]] bool awaiting_documents() const noexcept { return awaiting_assets() && (awaiter_due_ || document_awaiter_); }
    void await_document(AwaitedDocument document);
    // Moves when a document asked for before is bound again by whoever shows it: its awaiter went before its end, or a new index may
    // hold what it lacked.
    [[nodiscard]] std::uint64_t documents_due() const noexcept { return documents_due_; }
    // The awaiter, on the frame thread: its index is another one, so what ended without its asset is asked for again.
    void take_new_index();
    // The owner of a hidden view: no frame ends its documents, so their effects wait for them nowhere until it draws again.
    void rest_documents(bool on) noexcept { asker_->rests.store(on, std::memory_order_release); }
    [[nodiscard]] const std::shared_ptr<DocumentAsker>& document_asker() const noexcept JAGE_LIFETIMEBOUND { return asker_; }
    // Any thread: its parts are bound, or never will be; `kept` lives until the next frame start.
    void finish_awaited_document(AwaitedDocumentEnd end);
    // What a scene's effects bring beyond the assets its entities name (materials and meshes of emitters and graph outputs), as its last
    // binding found them: a release counts them as used while the scene shows.
    void note_document_assets(std::string_view scene, std::vector<std::uint64_t> ids);
    [[nodiscard]] std::span<const std::uint64_t> document_assets(std::string_view scene) const noexcept JAGE_LIFETIMEBOUND;
    // The volume profiles a scene's document names, bound or not, as its last binding found them.
    void note_document_profiles(std::string_view scene, std::vector<std::uint64_t> ids) { document_profiles_.insert_or_assign(std::string(scene), std::move(ids)); }
    [[nodiscard]] bool document_names_profile(std::uint64_t id) const noexcept;
    [[nodiscard]] std::size_t documents_awaited() const noexcept { return awaiting_documents() ? documents_pending_.load(std::memory_order_relaxed) : 0; }
    [[nodiscard]] bool awaiter_follows() const noexcept { return awaiting_assets() && awaiter_due_; }
    // A picture that is read back, not a frame of a view that goes on: a source makes on this thread what a live frame leaves out and fades nothing.
    void set_whole_frames(bool on) noexcept { whole_frames_ = on; }
    [[nodiscard]] bool whole_frames() const noexcept { return whole_frames_; }
    // After a frame: its water draws while its own programs are being made, or a procedural source is unsettled (ProceduralSource::unsettled).
    [[nodiscard]] bool unsettled() const noexcept;
    // Manual 15, "Levels beside the frames": while on, a mesh whose levels the derivation cache lacks binds at its full level at once,
    // and a StreamedAssets of this renderer derives the others in the background and adds them.
    void set_coarse_loading(bool on) noexcept { coarse_loading_.store(on); }
    [[nodiscard]] bool coarse_loading() const noexcept { return coarse_loading_.load(); }
    void set_levels_beside(bool on);  // off: nothing is wanted any more
    [[nodiscard]] bool levels_beside() const noexcept { return levels_beside_.load(std::memory_order_acquire); }
    // Manual 15, "The physical sky without a presenter": while on, a changed sky's tables build on the workers and frames draw the last ones
    // until then; off, the frame waits for them. off_frame_work counts them, so a saved picture and a view at rest wait for the sky.
    void set_sky_beside(bool on) noexcept { sky_beside_.store(on, std::memory_order_relaxed); }
    [[nodiscard]] bool sky_comes() const noexcept { return physical_waits_.load(std::memory_order_relaxed); }  // the last frame drew a sky older than its material, or the scene's is still read
    void make_physical_sky();  // on the thread that starts the renderer: the default sky's tables and their pass, for the first picture
    struct WantedLevels {
        std::uint64_t mesh = 0;            // the asset
        core::Sha256 model;                // what its derivations are keyed by
        std::vector<std::uint32_t> parts;  // the store's entry of each primitive
        std::uint32_t levels = 0;          // of a chain with a set count, 0 the default target's
        std::string key{};                 // the entry's name in the store, empty for the asset's own
        bool reverse = false;
    };
    // Any thread: a StreamedAssets takes what is wanted and ends each once it is in place or its mesh is gone.
    void want_levels(WantedLevels wanted);
    [[nodiscard]] std::vector<WantedLevels> take_wanted_levels();
    void end_levels(std::size_t count);
    [[nodiscard]] std::size_t levels_left() const;  // wanted or taken, not ended
    // The frame thread behind the gate: the gate the extract tests with while awaiting is on (benches drive an Extractor with it).
    [[nodiscard]] AssetGate& asset_gate() noexcept { return await_gate_; }
    // The frame thread behind the gate, before a decision that waits for assets (the start's release, a loading screen's end): every
    // id a drawn component of the world names now is tested, and the unbound ones go to the awaiter at once, so the decision counts them.
    void await_world(ecs::World& world);
    // Any thread: an awaited id's read ended; `read` false when the reader failed (the frame start then binds it once as before).
    void finish_awaited_asset(std::uint64_t id, bool read);
    // Any thread: whether a MeshRenderer naming these ids draws them (each 0, script-local, bound, or ended); one that is not goes to
    // the awaiter at the next frame start.
    [[nodiscard]] bool assets_visual_ready(std::uint64_t mesh, std::span<const std::uint64_t> materials);
    // The frame thread: a script read a material asset's values before its bind, so an edit records with the textures; a copy made of an
    // unbound one records after `source` is bound. A row, a draw or a sky that names either waits with it (manual 15, "Assets code names").
    void note_material_values(std::uint64_t asset_id);
    void record_copy_after(std::uint64_t material_id, std::uint64_t source);
    [[nodiscard]] std::uint64_t unbound_source(std::uint64_t material_id) const noexcept;  // the asset a material waits for; 0: none
    // The frame thread: the ids whose read ended are forgotten (a new binder, an import, a content release) and read again where named.
    void forget_ended_assets();
    // A script call (`by`: Material.FromAsset and its kin) bound a material asset synchronously: in play one count with the rebinds
    // and one Warning per id; `ahead_pending`: an Assets.Bind of it had not finished.
    void note_synchronous_bind(std::uint64_t id, std::string_view by, bool ahead_pending);
    struct AwaitCounts {
        std::uint64_t awaited = 0;        // ids that were awaited, since the renderer was made
        std::uint64_t frames_peak = 0;    // the most frames one id was awaited
        std::size_t pending = 0;          // awaited now, a document's parts as one
        std::size_t in_picture = 0;       // of them, what stood near the camera and in its view when the order was last made
        std::size_t entries = 0;          // ids the await table holds (awaited and ended)
        std::size_t guarded = 0;          // ids the guarded copies hold: bound meshes and materials, ended, run-time
    };
    [[nodiscard]] AwaitCounts await_counts() const;
    // Any thread: the awaited ids to read next, those in the picture first, then the nearest to the camera; false when `seen` is the last order.
    [[nodiscard]] bool awaited_order(std::uint64_t& seen, std::vector<std::uint64_t>& ids) const;
    // Assets.Bind (manual 22): a pinned asset is freed by no release, scene or streamed, while any pin on it lasts; a pin also takes
    // the id off a release that waits for the next frame start. Counted per id.
    void pin_asset(std::uint64_t id);
    void unpin_asset(std::uint64_t id);
    [[nodiscard]] bool pinned_asset(std::uint64_t id) const noexcept { return pins_.contains(id); }
    [[nodiscard]] std::size_t pinned_assets() const noexcept { return pins_.size(); }
    // An asset the renderer has bound becomes the scenes' (a caller's stays the caller's); false when it is not bound.
    bool own_bound_for_scenes(std::uint64_t id);
    // Any thread: the asset is bound as a mesh or a material, as IsVisualReady reads it.
    [[nodiscard]] bool asset_bound_now(std::uint64_t id) const;
    // The run-time mesh and material ids made in C++ that IsVisualReady passes: as many as are alive.
    [[nodiscard]] std::size_t run_time_ids_passed() const;
    [[nodiscard]] bool skybox_bound(std::uint64_t id) const noexcept { return skybox_material(id) != nullptr; }
    [[nodiscard]] const SkyboxMaterial* skybox_material(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool reflection_probe_bound(std::uint64_t asset_id) const noexcept { return probe_faces_bound_.contains(asset_id) || probe_cubemaps_.contains(asset_id); }
    [[nodiscard]] bool impostor_bound(std::uint64_t impostor_key) const noexcept { return impostor_binding_.contains(impostor_key); }
    [[nodiscard]] std::size_t impostor_count() const noexcept { return impostor_binding_.size(); }
    struct AssetCounts {
        std::size_t meshes = 0, materials = 0, textures = 0;  // live in the stores, the renderer's own among them
        std::size_t scene_assets = 0;                          // assets bound for the scenes
        std::uint64_t freed_meshes = 0, freed_materials = 0, freed_textures = 0;  // since the renderer was made
        std::uint64_t freed_environment = 0;  // skies, volume profiles, probe textures, impostors and far-field sets
        std::uint64_t rebound = 0;            // missed assets the binder bound again
        std::uint64_t texture_sweeps = 0;     // passes over every texture and what reads it
    };
    [[nodiscard]] AssetCounts asset_counts() const noexcept;
    // Binds the extractor's AssetRef ids to store indices (the asset database or a test fills them).
    void bind_mesh(std::uint64_t asset_id, std::uint32_t mesh_index);
    void bind_material(std::uint64_t asset_id, std::uint32_t material_index);
    [[nodiscard]] std::uint32_t bound_mesh(std::uint64_t asset_id) const noexcept { const auto it = mesh_binding_.find(asset_id); return it == mesh_binding_.end() ? 0u : it->second; }
    // A model mesh's primitives (manual 15, "Submeshes of an imported mesh"): primitive i binds under mesh_part_key(asset_id, i) and a
    // MeshRenderer naming asset_id draws each with its materials[i].
    void bind_mesh_parts(std::uint64_t asset_id, std::span<const std::uint32_t> mesh_indices);
    [[nodiscard]] std::uint32_t mesh_part_count(std::uint64_t asset_id) const noexcept { const auto it = mesh_parts_.find(asset_id); return it == mesh_parts_.end() ? 1u : it->second; }
    // bind_mesh_parts ran for the mesh; a MeshStore entry under its key alone (a mesh particle's primitive 0) is not that.
    [[nodiscard]] bool mesh_parts_bound(std::uint64_t asset_id) const noexcept { return mesh_parts_.contains(asset_id); }
    // The name a warning gives an entity (the scene flow's document names); unset or empty: its EntityName, else its parent's name, else its id.
    using EntityNameSource = std::function<std::string(const ecs::World& world, ecs::Entity entity)>;
    void set_entity_name_source(EntityNameSource source) { entity_names_ = std::move(source); }
    [[nodiscard]] const EntityNameSource& entity_name_source() const noexcept JAGE_LIFETIMEBOUND { return entity_names_; }
    // Skinned meshes (manual chapter 15, "Skinned meshes"): a mesh asset's joints, weights and inverse bind matrices (joint order);
    // the MeshRenderer of an entity with a SkinnedMesh then draws that mesh skinned on the GPU, its shadows and velocity included.
    void bind_cloth(struct PreparedCloth asset);
    [[nodiscard]] bool cloth_bound(std::uint64_t asset_id) const noexcept;
    bool bind_skin(std::uint64_t mesh_asset, const assets::MeshBlob& blob, std::span<const assets::Mat4> inverse_bind);
    // A skin made on any thread (load_skin): its buffers are filled or on their way, no frame knows it.
    struct LoadedSkin {
        std::shared_ptr<void> source;
        LoadUploads::Ticket ticket;
        bool failed = false;  // it has a skin, and the device gave no room for it
        [[nodiscard]] bool valid() const noexcept { return source != nullptr; }
    };
    [[nodiscard]] LoadedSkin load_skin(LoadUploads::Batch* batch, const assets::MeshBlob& blob, std::span<const assets::Mat4> inverse_bind,
                                       LoadUploads::Wait wait = LoadUploads::Wait::Yes) const;  // null batch: the device's own upload fills them
    bool hand_over_skin(std::uint64_t mesh_asset, LoadedSkin&& skin);  // the frame's thread, once its ticket is Done
    void give_up_skin(LoadedSkin&& skin) const;                        // on any thread
    [[nodiscard]] bool has_skin(std::uint64_t mesh_asset) const noexcept;
    [[nodiscard]] std::size_t skin_levels(std::uint64_t mesh_asset) const noexcept;  // the mesh levels its skin or its shapes deform, 0 without either
    using ClothSource = void (*)(const ecs::World&, ecs::Entity, const SkinnedMesh&, std::span<const schema::StringId>, std::vector<struct ClothBone>&);
    void set_cloth_source(ClothSource source) noexcept { cloth_source_ = source; }
    // The bone matrices of a skinned mesh without bone entities, relative to its entity and in joint order (the animator's pose).
    using PoseSource = std::function<bool(const ecs::World& world, ecs::Entity entity, std::uint64_t mesh, std::span<Mat4> bones)>;
    // One entry per channel, prefilled with the mesh defaults.
    using ShapeSource = std::function<void(const ecs::World&, ecs::Entity, std::span<const schema::StringId>, std::span<float>)>;
    void set_shape_source(ShapeSource source) { shape_source_ = std::move(source); }
    void set_pose_source(PoseSource source) { pose_source_ = std::move(source); }
    // How the frame poses one part of the mesh a SkinnedMesh draws: a matrix for each joint with its inverse bind within, from the part's own
    // space into the entity's, and a weight for each shape channel in the part's order. False: the part draws as it was made.
    struct PosedSkin {
        std::vector<Mat4> joints;
        std::vector<float> shapes;
        std::uint32_t influences = 8;
        // The part's vertices in this form.
        void apply(const assets::MeshPrimitive& part, std::vector<schema::Vec3>& positions) const;
    };
    [[nodiscard]] bool posed_skin(const ecs::World& world, ecs::Entity entity, const assets::MeshPrimitive& part, std::span<const assets::Mat4> inverse_bind, PosedSkin& out) const;
    // Presentation-only state for the frame: worlds that replace LocalToWorld in the draw, crowd keys that share one skinning.
    struct PresentedFrame {
        const std::unordered_map<std::uint64_t, Mat4>* worlds = nullptr;
        const std::unordered_map<std::uint64_t, std::uint64_t>* shares = nullptr;
        const std::unordered_map<std::uint64_t, std::uint32_t>* skin_limits = nullptr;
        std::span<const std::uint64_t> hidden{};  // sorted entity ids
        ViewOverride (*view)(const ecs::World&, const ExtractedCamera&, float aspect, bool frame, bool consume) = nullptr;
    };
    [[nodiscard]] const ViewOverride& view_override() const noexcept JAGE_LIFETIMEBOUND { return view_override_; }
    using PresentationSource = std::function<PresentedFrame(const ecs::World& world)>;
    void set_presentation_source(PresentationSource source) { presentation_source_ = std::move(source); }
    // gpu_ns: the skinning pass of the last frame whose timestamps resolved while timing runs, gpu_measured with it (false and 0 untimed);
    // timed_*: every resolved frame since the start; made: the instances that got buffers of their own in this frame
    struct SkinStats { std::uint32_t instances = 0, vertices = 0, joints = 0, dispatches = 0, offscreen = 0, shared = 0, made = 0; std::int64_t cpu_ns = 0, gpu_ns = 0; bool gpu_measured = false; std::uint64_t timed_frames = 0, timed_vertices = 0, timed_gpu_ns = 0; std::uint32_t moving = 0; };  // moving: the parts with the last frame's vertices to move from
    [[nodiscard]] SkinStats skin_stats() const noexcept;
    // Times the skinning pass also without a profiler consumer (jage play's GPU time options, chapter 26).
    void time_skinning(bool always) noexcept { skin_timing_ = always; }
    [[nodiscard]] std::uint32_t bound_material(std::uint64_t asset_id) const noexcept { const auto it = material_binding_.find(asset_id); return it == material_binding_.end() ? 0xFFFFFFFFu : it->second; }
    // Shader.SetGlobal* and EnableKeyword for shader graphs (manual chapter 21, "Global properties and keywords").
    void set_global_float(std::string_view name, float value);
    void set_global_vector(std::string_view name, const float value[4]);
    void set_global_matrix(std::string_view name, const Mat4& value);  // rows first
    void set_global_vectors(std::string_view name, std::span<const float> values);  // consecutive float4 slots (Unity's SetGlobalVectorArray)
    // a global texture: bindless index (Global residency), the sampler (default: the store's) and its size for _TexelSize
    void set_global_texture(std::string_view name, std::uint32_t texture, std::uint32_t width, std::uint32_t height, std::uint32_t sampler = 0xFFFFFFFFu);
    void clear_global(std::string_view name) { global_texture_bindings_.erase(std::string(name)); materials_->clear_global(name); }  // no set value any more: the graph's default
    void set_global_keyword(std::string_view name, int value) { materials_->set_global_keyword(name, value); }
    // Adds the frame's passes into `graph` for `target` (single-sample colour, RenderTarget); call before compile.
    void render(ecs::World& world, rendergraph::Graph& graph, rendergraph::TextureId target, const RenderSettings& settings);
    // The frame as a sampled texture of the graph, no copy into a target (manual 15, "Frame"); invalid when not ready.
    [[nodiscard]] rendergraph::TextureId render_frame(ecs::World& world, rendergraph::Graph& graph, const RenderSettings& settings);
    // A frame of `world` that draws nothing but its screen camera's SolidColor clear (manual 15, "A camera with nothing to draw"):
    // true with the linear colour that clear shows, which the caller presents without render_frame; false when the frame needs the renderer.
    [[nodiscard]] bool clear_only_frame(ecs::World& world, const RenderSettings& settings, schema::Color& colour);
    // The screen camera of `world` clears to a colour and nothing is drawn over it, whatever the frame then does with that colour.
    [[nodiscard]] bool nothing_to_draw(ecs::World& world, const RenderSettings& settings);
    // A scaled frame's camera image, left to render_frame's caller (manual 15, "Render scale"); false: none, or the forward pass drew it.
    [[nodiscard]] bool frame_background_deferred() const noexcept { return deferred_background_.on; }
    // The image's reads, acquire and release into `pass`; the recorder draws it at the pass's size, first.
    [[nodiscard]] std::function<void(rendergraph::PassContext&)> frame_background(rendergraph::PassDesc& pass, rhi::Format format);
    // The image's pipeline into a caller's target of `format`, made ahead so a frame never builds one.
    void prepare_frame_background(rhi::Format format);
    // The pass that scales a frame up into its target, made ahead for both scene formats: a frame may be the first scaled one at any time.
    void prepare_upscale(RenderScaleFilter filter);
    // The pipelines of blit and draw_texture, made ahead of a script's first call.
    void prepare_texture_copies();
    // The shaders of the clear colour behind the lamps' fog, made ahead for a view that switches its sky off.
    void prepare_clear_fog();
    // Convenience for tests and the CLI: a whole frame into RGBA8 pixels, at the display size where the settings name one.
    [[nodiscard]] bool render_to_image(ecs::World& world, const RenderSettings& settings, std::vector<std::uint8_t>& out, std::string& error);
    // The same frame in two halves for a device that reads back asynchronously (manual 15, "Images on an asynchronous device"):
    // start renders and asks for the read-back, finish converts the image once device().readback_ready(run.ticket).
    struct ImageRun { rhi::BufferHandle readback; rhi::ReadbackTicket ticket; std::uint32_t width = 0, height = 0, pitch = 0; bool half = false; };
    [[nodiscard]] bool start_render_to_image(ecs::World& world, const RenderSettings& settings, ImageRun& run, std::string& error);
    [[nodiscard]] bool finish_render_to_image(ImageRun& run, std::vector<std::uint8_t>& out, std::string& error);
    // The same frame as linear RGBA floats (the RGBA16Float target unclamped, NaN and infinities kept, rows top down): what shader tests read.
    [[nodiscard]] bool render_to_float(ecs::World& world, const RenderSettings& settings, std::vector<float>& out, std::string& error);

    // Cameras and render targets (manual chapter 15): every frame renders the target cameras, then the screen cameras.
    // The create_* calls take the caller's id (a script's, counted by its own calls so a world is the same with and without a renderer); 0 makes one.
    [[nodiscard]] std::uint64_t create_render_texture(std::string_view name, std::uint32_t width, std::uint32_t height, std::uint64_t id = 0);  // 0: failed
    [[nodiscard]] std::uint64_t create_render_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format, std::uint64_t id = 0);
    [[nodiscard]] TextureFormat render_texture_format(std::uint64_t id) const noexcept;
    bool bind_render_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height, std::optional<TextureFormat> format = {});  // under a given id (a *.rendertexture.json asset)
    [[nodiscard]] std::array<std::uint32_t, 2> render_texture_size(std::uint64_t id) const noexcept;  // 0, 0 when unknown
    bool alias_render_texture(std::uint64_t id, std::string_view alias);  // a material slot may name the texture by `alias` (its asset path or id), kept across resizes
    // Renders one camera into its target texture (Unity's Camera.Render) inside the caller's device frame; false without a target.
    bool render_camera(ecs::World& world, ecs::Entity camera, const RenderSettings& settings);
    void queue_picture(std::shared_ptr<ViewPicture> picture);
    [[nodiscard]] std::size_t pictures_waiting() const noexcept;  // that the next render would draw
    // One is on the GPU, or the workers still make its pipelines: until that ends a render does nothing for it, and no event says when.
    [[nodiscard]] bool pictures_come() const noexcept { return !picture_reads_.empty() || pictures_waiting() != pictures_.size(); }
    void take_pictures();  // ends those the GPU has finished
    void fail_pictures(const std::string& why);  // ends those not drawn yet
    [[nodiscard]] ViewPicture* drawing_picture() noexcept { return drawing_picture_; }  // while its camera records
    // Renders a camera placed in world space into a target texture from the frame's extraction, without altering the frame's stats.
    bool render_secondary_camera(ecs::World& world, const ExtractedCamera& camera, rhi::TextureHandle target, rhi::ResourceState& state, std::uint32_t width, std::uint32_t height, const RenderSettings& settings);
    // The cameras the frames rendered by themselves since the last call (the frame camera and the target cameras), in order.
    [[nodiscard]] std::vector<std::uint64_t> take_rendered_cameras();
    // GPU readback of a render texture (linear RGBA32F, rows top-down).
    [[nodiscard]] bool read_render_texture(std::uint64_t id, assets::Image& out);
    // Storage textures (manual 15, "Compute ahead of the frame"): RGBA32F a compute pass writes, sampled through texture_reference(id)
    // like a runtime texture (bilinear, clamped); 0 when the device writes no RGBA32F storage texture.
    [[nodiscard]] std::uint64_t create_storage_texture(std::string_view name, std::uint32_t width, std::uint32_t height);
    // The renderer's own textures: the id comes from the name, so a game's runtime ids do not depend on whether the renderer made them
    [[nodiscard]] std::uint64_t create_internal_storage_texture(std::string_view name, std::uint32_t width, std::uint32_t height);
    [[nodiscard]] std::uint64_t create_internal_float_texture(std::string_view name, std::uint32_t width, std::uint32_t height);
    struct StorageTarget { rhi::TextureHandle texture; rhi::ResourceState* state = nullptr; };
    [[nodiscard]] StorageTarget storage_texture(std::uint64_t id) noexcept;
    [[nodiscard]] bool read_storage_texture(std::uint64_t id, std::vector<float>& rgba);  // GPU readback, RGBA32F rows top-down

    // A caller's graph run before this frame's bake and cameras: begin_ahead begins it behind the graphs submitted so far,
    // submit_ahead uploads the staged textures, compiles and submits it
    void begin_ahead(rendergraph::Graph& graph);
    bool submit_ahead(rendergraph::Graph& graph);
    // Texture2D.ReadPixels: a rect of a render texture into a runtime texture at (dst_x, dst_y); sRGB RGBA8 textures get sRGB encoded values.
    bool read_pixels(std::uint64_t render_texture, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::uint64_t texture, std::uint32_t dst_x = 0, std::uint32_t dst_y = 0);
    // Bilinearly copies a runtime or render texture into a render texture inside the caller's device frame.
    bool blit(std::uint64_t source, std::uint64_t dest);
    // Draws clear, brush or stamp operations into a runtime or render texture on the render graph (manual 15, "Drawing into textures").
    bool draw_texture(std::uint64_t target, std::span<const TextureDrawOp> ops);
    // draw_texture beside a recording render thread: checked now, drawn in call order by apply_staged_texture_draws under the render gate.
    bool stage_texture_draw(std::uint64_t target, std::span<const TextureDrawOp> ops);
    void apply_staged_texture_draws();
    [[nodiscard]] std::size_t staged_texture_draws() const noexcept;
    [[nodiscard]] bool has_staged_texture_ops() const noexcept { return !staged_texture_draws_.empty(); }
    [[nodiscard]] bool texture_draws_staged(std::uint64_t id) const noexcept;  // a staged draw or readback names `id`
    bool clear_texture(std::uint64_t target, const schema::Color& color, std::uint64_t mask_texture = 0, TextureMaskChannel mask_channel = TextureMaskChannel::Alpha, const TextureClipRect* clip = nullptr, TextureBlendMode blend = TextureBlendMode::Replace);
    bool draw_brush(std::uint64_t target, const TextureDrawOp& op);
    bool draw_stroke(std::uint64_t target, std::span<const TextureStrokePoint> points, const schema::Color& color, float hardness = 1.0f, TextureBlendMode blend = TextureBlendMode::Alpha, std::uint64_t tip_texture = 0, float rotation_radians = 0.0f, std::uint64_t mask_texture = 0, TextureMaskChannel mask_channel = TextureMaskChannel::Alpha, const TextureClipRect* clip = nullptr);
    bool draw_stamp(std::uint64_t target, const TextureDrawOp& op);
    // Graphics.Blit with a material: its forward shader on a full-screen triangle into a render texture or a promoted runtime texture,
    // the source (0: none) as its main texture; pass 0 or -1 (manual 15, "Drawing with materials").
    bool blit(std::uint64_t source, std::uint64_t dest, std::uint64_t material, std::int32_t pass);
    // One mesh with a material into a render texture or a promoted runtime texture under a view-projection.
    bool draw_mesh_into(std::uint64_t dest, const MeshIntoParams& params);
    [[nodiscard]] std::uint64_t material_draws() const noexcept { return material_draws_; }
    // Copies GPU-drawn pixels of a promoted runtime texture back into its CPU RuntimeTexture buffer (unpremultiplied; sRGB-encoded when non-linear RGBA8).
    bool read_drawn_texture(std::uint64_t target);
    static constexpr std::size_t kMaxPendingTextureReadbacks = 16;
    // Asynchronous readback of a runtime texture (whole when width and height are 0, else the top-down rect): records a GPU copy without waiting.
    [[nodiscard]] std::uint64_t request_texture_readback(std::uint64_t target, std::uint32_t x = 0, std::uint32_t y = 0, std::uint32_t width = 0, std::uint32_t height = 0);
    // Stages an async readback beside a recording render thread, executed in call order by apply_staged_texture_draws.
    [[nodiscard]] std::uint64_t stage_texture_readback(std::uint64_t target, std::uint32_t x = 0, std::uint32_t y = 0, std::uint32_t width = 0, std::uint32_t height = 0);
    // Resolves completed async GPU readbacks without blocking (safe on the render thread / device owner).
    void pump_texture_readbacks();
    // Reads a resolved async readback without touching the device: 0 in flight, 1 ready with top-down unpremultiplied RGBA8 bytes, -1 failed or unknown.
    [[nodiscard]] std::int32_t take_texture_readback(std::uint64_t request, std::uint32_t& out_width, std::uint32_t& out_height, std::vector<std::uint8_t>& out_rgba8);
    // Pumps and takes an async readback for single-threaded callers (no GPU wait).
    [[nodiscard]] std::int32_t poll_texture_readback(std::uint64_t request, std::uint32_t& out_width, std::uint32_t& out_height, std::vector<std::uint8_t>& out_rgba8);
    void clear_texture_readbacks(bool wait_for_gpu = false);
    [[nodiscard]] std::size_t pending_texture_readbacks() const noexcept;
    [[nodiscard]] bool is_drawn_runtime_texture(std::uint64_t id) const noexcept;
    [[nodiscard]] rhi::TextureHandle drawable_texture_handle(std::uint64_t id) const noexcept;
    [[nodiscard]] std::array<std::uint32_t, 2> drawable_texture_size(std::uint64_t id) const noexcept;
    // Frees the GPU texture backing a render texture while keeping its id, size and aliases; a later use or resize recreates it.
    bool release_render_texture(std::uint64_t id);
    [[nodiscard]] bool render_texture_resident(std::uint64_t id) const noexcept;
    [[nodiscard]] std::size_t property_block_count() const noexcept { return property_blocks_.size(); }
    // Runtime meshes: MeshRenderer.mesh names submesh_id(id, i); changes upload at the next frame.
    [[nodiscard]] std::uint64_t create_mesh(std::string_view name, std::uint64_t id = 0);
    [[nodiscard]] DynamicMesh* dynamic_mesh(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND;
    bool destroy_mesh(std::uint64_t id);
    // MeshRenderer.mesh without a material on purpose, as a block without a material list: no warning names it.
    void set_bare_mesh(std::uint64_t mesh, bool bare) { extractor_.set_bare_mesh(mesh, bare); }
    [[nodiscard]] static std::uint64_t submesh_id(std::uint64_t mesh, std::uint32_t submesh) noexcept;
    // Runtime textures: a material slot names texture_reference(id), of a runtime or a render texture.
    [[nodiscard]] std::uint64_t create_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format = TextureFormat::RGBA8, bool linear = false, bool mip_chain = true, std::uint64_t id = 0);
    [[nodiscard]] RuntimeTexture* runtime_texture(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND;
    // The texels written since the last apply go into staging in one copy (a mip chain whole); the bindless index stays.
    bool apply_texture(std::uint64_t id);
    bool apply_texture(std::uint64_t id, const TextureRect& block);  // the block alone, written or not; what else was written stays for a later apply
    // The serial of the last apply that staged texels, and whether the GPU copies of every apply up to a serial have completed (read at a frame start).
    [[nodiscard]] std::uint64_t texture_uploads_requested() const noexcept { return uploads_requested_; }
    [[nodiscard]] bool texture_uploads_done(std::uint64_t serial) const noexcept { return serial <= uploads_completed_.load(std::memory_order_acquire); }
    // Whether the GPU never took the texels of the apply with this serial: its submit was refused or the device was lost before its copy completed.
    [[nodiscard]] bool texture_upload_failed(std::uint64_t serial) const;
    bool set_texture_sampler(std::uint64_t id, const assets::SamplerSettings& sampler);  // updates a runtime or render texture's sampler and refreshes materials, property blocks and globals
    bool set_texture_sampler(std::string_view key, const assets::SamplerSettings& sampler);  // runtime sampler override for an imported texture by TextureStore key (in-memory only, never written to disk)
    [[nodiscard]] bool render_texture_sampler(std::uint64_t id, assets::SamplerSettings& out) const noexcept;
    [[nodiscard]] static std::string texture_reference(std::uint64_t id);
    [[nodiscard]] std::uint32_t texture_index(std::uint64_t id) const noexcept;  // bindless index, 0 when unknown
    // A texture asset a subsystem names by asset id (VFX graphs, manual 49): its store key, and its index in the global range (0: none).
    void bind_asset_texture(std::uint64_t id, std::string key) { asset_texture_keys_[id] = std::move(key); }
    [[nodiscard]] std::uint32_t asset_texture_index(std::uint64_t id);
    [[nodiscard]] rhi::TextureType asset_texture_type(std::uint64_t id) const noexcept;  // the view a bound asset texture is (2D when unbound)
    [[nodiscard]] std::string asset_texture_key(std::uint64_t id) const { const auto it = asset_texture_keys_.find(id); return it == asset_texture_keys_.end() ? std::string() : it->second; }
    [[nodiscard]] rhi::TextureHandle texture_handle(std::uint64_t id) const noexcept;  // a runtime texture's GPU texture (shader readable once uploaded)
    // Tests: the authored physical sky's table from the GPU and the CPU's for the same inputs, display units, rgb; false off the GPU path
    [[nodiscard]] bool read_physical_sky_table(std::vector<float>& gpu, std::vector<float>& cpu);
    // The EV100 the camera a ProceduralSource::prepare_view is called for renders at, compensation included: a metering camera's adapted one
    [[nodiscard]] float view_ev100() const noexcept { return view_ev100_; }
    [[nodiscard]] float frame_pre_exposure() const noexcept { return frame_pre_exposure_; }  // the rendered camera's scale of scene-linear values: 2^(15 - EV100)
    // Runtime materials: MeshRenderer.material names the id; changes are recorded at the next frame.
    [[nodiscard]] std::uint64_t create_material(std::string_view name, const RuntimeMaterial& material, std::uint64_t id = 0);
    [[nodiscard]] RuntimeMaterial* runtime_material(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const RuntimeMaterial* runtime_material(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND;
    // The material asset an asset id was recorded from (bind_project_assets keeps it); re-recorded when a render texture it samples resizes.
    // `content`: its material_content, 0 to have it made here.
    void bind_material_asset(std::uint64_t asset_id, std::string_view key, const MaterialAsset& asset, std::uint64_t content = 0);
    [[nodiscard]] const MaterialAsset* material_asset(std::uint64_t asset_id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const MaterialAsset* material_asset_or_hurry(std::uint64_t asset_id) JAGE_LIFETIMEBOUND;
    // A shader graph material asset kept for runtime copies (new Material(graphMaterial), renderer.material) and shared edits.
    void bind_graph_material_asset(std::uint64_t asset_id, std::shared_ptr<const GraphMaterialSource> source, const core::json::Value& material, std::string_view key = {}, std::uint32_t index = 0xFFFFFFFFu, GraphMaterialLayout layout = {}, std::uint64_t content = 0);
    [[nodiscard]] const RuntimeMaterial* graph_material_asset(std::uint64_t asset_id) const noexcept JAGE_LIFETIMEBOUND;  // a copy's starting point; nullptr when none
    [[nodiscard]] const RuntimeMaterial* graph_material_asset_or_hurry(std::uint64_t asset_id) JAGE_LIFETIMEBOUND;
    // Non-ECS visual hold sets for pending async prefab bind groups (manual 15, "Async prefab binding").
    void hold_entity_group(std::uint64_t world_id, std::uint64_t entity_id, std::uint64_t group_id);
    void release_entity_group(std::uint64_t group_id);
    // The group's assets are bound: it stays held until each of its draws has its pipelines or a stand-in, then appears whole.
    void bound_entity_group(std::uint64_t group_id);
    [[nodiscard]] bool is_entity_held(std::uint64_t world_id, std::uint64_t entity_id) const noexcept;
    [[nodiscard]] bool is_group_held(std::uint64_t group_id) const noexcept;
    // Parts left out of every pass, with their shadow, while the rest of their entity draws: the whole list in place of the last one. Called on the thread that renders.
    void hold_parts(std::uint64_t world_id, std::vector<HeldPart> parts);
    [[nodiscard]] bool is_part_held(std::uint64_t world_id, std::uint64_t entity_id, std::size_t slot) const noexcept;
    [[nodiscard]] std::uint64_t held_group_of(std::uint64_t world_id, std::uint64_t entity_id) const noexcept;
    void on_entity_instantiated(std::uint64_t world_id, std::uint64_t source_id, std::uint64_t copy_id);
    void on_entity_destroyed(std::uint64_t world_id, std::uint64_t entity_id);
    void clear_held_world(std::uint64_t world_id);
    [[nodiscard]] static std::size_t global_held_entities() noexcept { return global_held_entities_.load(std::memory_order_acquire); }
    void set_material_hurry(std::function<bool(std::uint64_t)> cb) { material_hurry_ = std::move(cb); }
    void set_mesh_bounds_hurry(std::function<bool(std::uint64_t, schema::Vec3&, schema::Vec3&)> cb) { mesh_bounds_hurry_ = std::move(cb); }
    // Both bind paths and forget_asset_material publish under the registry mutex. Readers keep an immutable version.
    struct AssetMaterialRead {
        std::shared_ptr<const RuntimeMaterial> snapshot;
        const RuntimeMaterial* value = nullptr;
    };
    [[nodiscard]] AssetMaterialRead read_asset_material(std::uint64_t id, std::uint64_t* wait_ns = nullptr) const;
    [[nodiscard]] bool has_asset_material(std::uint64_t id, std::uint64_t* wait_ns = nullptr) const;
    [[nodiscard]] RuntimeMaterial* asset_material_editable(std::uint64_t asset_id) noexcept JAGE_LIFETIMEBOUND;  // a bound library or graph asset material, synced in place when changed
    void restore_asset_materials();         // restores edited shared asset materials back to their original bound values and syncs this renderer
    static void restore_all_asset_materials();  // restores every edited shared asset material across every renderer of the process (editor play end)
    // Unity's renderer.material: the entity's material copied into a runtime material its MeshRenderer names from now on.
    [[nodiscard]] std::uint64_t instance_material(ecs::World& world, ecs::Entity entity, std::uint64_t id = 0);
    // Runtime objects made before this renderer existed (the C# bindings' CPU store), taken in under their ids.
    bool adopt_mesh(std::uint64_t id, std::string_view name, DynamicMesh mesh);
    bool adopt_texture(std::uint64_t id, RuntimeTexture texture, bool mip_chain);
    bool adopt_material(std::uint64_t id, const RuntimeMaterial& material);
    bool adopt_property_block(std::uint64_t id, PropertyBlock block);
    [[nodiscard]] bool texture_mip_chain(std::uint64_t id) const noexcept;
    void set_object_name(std::uint64_t id, std::string_view name);
    void note_local_object(std::uint64_t id) noexcept;
    // The script services' run boundary: every script-local object is destroyed and no script-local id is known.
    void release_script_objects();
    [[nodiscard]] bool is_known_local(std::uint64_t id) const noexcept;
    void warn_foreign_local(std::uint64_t id, std::string_view component, std::string_view kind);
    [[nodiscard]] std::size_t cull_foreign_local_entries() const noexcept;
    [[nodiscard]] std::string_view object_name(std::uint64_t id) const noexcept;
    bool destroy_texture(std::uint64_t id);   // a runtime, render or storage texture (Object.Destroy)
    bool destroy_material(std::uint64_t id);  // a runtime material; its instances draw with no material
    // The bounds of a runtime mesh or of an asset mesh in the store; false when neither is known.
    [[nodiscard]] bool mesh_bounds(std::uint64_t mesh, schema::Vec3& min, schema::Vec3& max) const noexcept;
    // The owner imports the texture in its current state and exports the final state back to the slot.
    struct RenderTarget { rhi::TextureHandle texture; rhi::ResourceState* state = nullptr; std::uint32_t width = 0, height = 0; };
    [[nodiscard]] RenderTarget render_texture_target(std::uint64_t id) noexcept;
    [[nodiscard]] std::uint64_t drawable_texture_revision(std::uint64_t id) const noexcept;
    void render_texture_written(std::uint64_t id) noexcept;
    [[nodiscard]] bool render_texture_mips_ready(rhi::Format format);
    void record_render_texture_mips(rendergraph::Graph& graph, rendergraph::TextureId target);
    // Takes a panel's finished texture with its new level count, keeping the id, aliases and material users.
    bool replace_panel_texture(std::uint64_t id, rhi::TextureHandle texture);
    // Property blocks for MaterialOverride: instances naming one block share one derived material.
    [[nodiscard]] std::uint64_t create_property_block();
    [[nodiscard]] PropertyBlock* property_block(std::uint64_t id) noexcept JAGE_LIFETIMEBOUND;
    bool destroy_property_block(std::uint64_t id);
    [[nodiscard]] std::uint32_t resolve_material(std::uint32_t material, std::uint64_t block);  // the material an instance with `block` draws
    [[nodiscard]] std::uint32_t resolve_material_override(std::uint32_t material, std::uint64_t block, std::uint32_t& graph_override);  // per-instance graph slot (1-based) when batching on the base material
    void sync_runtime_assets();  // uploads changed runtime meshes and records changed runtime materials; every frame calls it
    // Runtime materials recorded so far, and shader graph copies whose value writes went into their block without a record.
    [[nodiscard]] std::uint64_t runtime_material_records() const noexcept { return runtime_material_records_; }
    [[nodiscard]] std::uint64_t runtime_material_value_updates() const noexcept { return runtime_material_value_updates_; }
    // Draws without entities, in the order they are queued: an instance draws as an entity's renderer does.
    void draw_mesh(const DrawParams& params, const Mat4& world, std::uint32_t user_value = 0);
    void draw_mesh_instanced(const DrawParams& params, std::span<const Mat4> worlds, std::span<const std::uint32_t> user_values = {});
    // One draw per command, its instances placed by the material's shader graph from `buffer` (sg_draw_*).
    bool draw_mesh_indirect(const DrawParams& params, std::uint64_t buffer, std::span<const IndirectCommand> commands, const Mat4& world = Mat4{}, std::span<const DrawBounds> command_bounds = {});
    [[nodiscard]] std::size_t queued_draws() const noexcept { return draws_.size() + indirect_draws_.size(); }
    [[nodiscard]] const DrawParams* queued_draw(std::size_t index) const noexcept { return index < draws_.size() ? &draws_[index].params : nullptr; }  // draw_mesh's, in call order
    void clear_draws();  // render() calls it after the frame
    // Draw buffers: `count` elements of `stride` bytes (a multiple of four) the game fills, whole or in parts.
    static constexpr std::uint64_t kMaxDrawBufferBytes = 1ull << 30;  // an element's word index stays inside 32 bits in the shader
    [[nodiscard]] std::uint64_t create_draw_buffer(std::string_view name, std::uint32_t count, std::uint32_t stride);
    bool set_draw_buffer_data(std::uint64_t id, std::uint32_t first, std::span<const std::uint8_t> bytes, bool stage = false);
    [[nodiscard]] bool has_staged_draw_buffers() const noexcept { return !pending_draw_buffers_.empty(); }
    bool apply_staged_draw_buffers();
    struct DrawUploadMemory { std::uint64_t queued_capacity = 0, upload_capacity = 0; };
    [[nodiscard]] DrawUploadMemory draw_upload_memory() const noexcept;
    bool destroy_draw_buffer(std::uint64_t id);
    [[nodiscard]] std::array<std::uint32_t, 2> draw_buffer_size(std::uint64_t id) const noexcept;  // count and stride; 0 when unknown
    [[nodiscard]] const RenderStats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    // Counts the lists on the processor into the memory pool "renderer-lists", for a report its caller takes now; a frame does so only while a profiler recording runs.
    void count_memory() noexcept;
    // The levels the last drawn camera's materials added to their texture reads; 0 in a probe capture.
    // A vegetation source supplies demand before either stage writes its lists.
    [[nodiscard]] schema::Vec3 level_eye(const schema::Vec3& eye) const noexcept;
    void price_plant_shadows(const TriangleDemand& shadows) { triangle_frame_.shadows.include(shadows); }
    [[nodiscard]] unsigned choose_triangle_error(const RenderSettings& settings, const TriangleDemand& plants);
    [[nodiscard]] float texture_lod_bias() const noexcept { return texture_lod_bias_; }
    // The frame camera's last upscaler result and fallback reason.
    [[nodiscard]] const UpscalerStatus& upscaler_status() const noexcept JAGE_LIFETIMEBOUND { return upscaler_status_; }
    // The environment changes the frames saw, and the one the frames shade with: a host holds a cover until the second reaches the first.
    [[nodiscard]] std::uint32_t environment_change() const noexcept { return env_change_; }
    [[nodiscard]] std::uint32_t environment_shown() const noexcept { return env_shown_change_; }
    // The last frame with `environment_beside` shaded with an older environment than its scene's, whose probe is on its way: draw again.
    [[nodiscard]] bool environment_comes() const noexcept { return env_comes_.load(std::memory_order_acquire) != EnvironmentComes::None; }
    [[nodiscard]] bool first_environment_comes() const noexcept { return env_comes_.load(std::memory_order_acquire) == EnvironmentComes::First; }  // with none at all: nobody should see it
    void end_environment_wait() noexcept { env_comes_.store(EnvironmentComes::None, std::memory_order_release); }  // the host's frame drew nothing the environment lights
    // The next frame's bakes stand at once, and a fade under way ends with it: a cover waits for the environment (manual 15).
    void stand_environment() noexcept { env_fade_.stand = true; }
    [[nodiscard]] bool environment_stands() const noexcept { return env_fade_.stand; }
    // The next frame bakes the environment whole and shades with it: the hidden frame of a quality change (manual 15).
    void bake_environment_whole() noexcept { env_fade_.whole = true; }
    // A change whose bake is spread over frames is not in the picture yet: a view that draws on demand draws on until it is.
    [[nodiscard]] bool environment_behind() const noexcept { return env_valid_ && env_change_ != env_shown_change_; }
    // With `reflection_probes_beside`: a probe's capture or cube is still to come, or takes over from the sky, draw again.
    [[nodiscard]] bool reflection_probes_come() const noexcept { return probes_come_.load(std::memory_order_acquire); }
    [[nodiscard]] bool reflection_probe_captured(std::uint64_t entity) const noexcept;  // the probe's texture holds a capture or a baked cube
    // Something around an On Awake probe (of a Via Scripting one the ground) was on its way at its capture or came since: draw again, a frame captures it once more.
    [[nodiscard]] bool reflection_probes_lack() const noexcept { return probes_lack_.load(std::memory_order_acquire); }
    [[nodiscard]] bool reflection_probes_due() const noexcept { return probes_due_.load(std::memory_order_acquire); }  // nothing more is on its way: the next frames do
    // What the captures and cubes still to come wait for, as of the last frame, in words for a host's log; any thread.
    struct ProbeWaits { std::uint32_t captures = 0, programs = 0; std::string lacks; };
    [[nodiscard]] ProbeWaits reflection_probe_waits() const;
    // The next frame brings one of them on: it waits for no program, or the last one it lacked is made; any thread.
    [[nodiscard]] bool reflection_probes_go_on() const;
    struct ProbeCaptures { std::int64_t captured_ns = 0; bool capturing = false; };  // the wall time the last one ended, 0 without one; one is asked for or under way
    [[nodiscard]] ProbeCaptures reflection_probe_captures(std::uint64_t entity) const;  // a Realtime probe's as of the last frame; any thread
    // Boxes in the authored grid: parts that entered, those on their way and pending ground (manual 15, "A capture and its surroundings").
    void set_scene_arrivals(std::span<const local_shadows::Box> entered, std::vector<local_shadows::Box> coming, std::vector<local_shadows::Box> ground = {});
    [[nodiscard]] bool wants_scene_arrivals() const noexcept { return probes_settle_.load(std::memory_order_acquire); }  // the last frame had a Realtime probe
    // A copy of the last frame's stats taken when render() finished; any thread may read it while the next frame records.
    [[nodiscard]] RenderStats published_stats() const { std::lock_guard lock(published_mutex_); return published_stats_; }
    // How the last frame drew a material, over all its draws the one furthest behind (manual 15, "Asking for a material's programs"); any thread.
    [[nodiscard]] MaterialPrograms material_programs(std::uint64_t asset_id) const;
    [[nodiscard]] std::uint64_t programs_in_making() const { const std::lock_guard lock(published_mutex_); return published_in_making_; }  // of everything asked for up to the last frame; any thread
    [[nodiscard]] const BackgroundStats& background_stats() const noexcept JAGE_LIFETIMEBOUND { return background_stats_; }
    // jage build's shader census (manual 28): asks every stage this renderer can draw with under `settings` beyond those built at start; the stages asked.
    std::size_t census(const RenderSettings& settings, const ShaderCensus& census);
    // Asks one stage as build_shader would, without its device object; queues during census (returning true) and compiles on flush_census_shaders.
    bool ask_shader(std::string_view file, std::string_view entry, rhi::ShaderStage stage, const std::vector<std::string>& defines = {}, const std::vector<std::string>& disabled_warnings = {});
    bool ask_fullscreen(std::string_view file, std::string_view fragment_entry, const std::vector<std::string>& defines = {});  // the two stages of a fullscreen_program
    // Queues a subsystem shader request into the active census batch, or compiles immediately outside census.
    void queue_census_shader(shaders::CompileRequest req, bool count_stage = false);
    // Compiles any queued census shader requests in parallel before pipeline creation.
    void flush_census_shaders();
    void ask_depth_pyramid();  // the pyramid's compute stages, for a feature that returns requires_depth_pyramid and for occlusion culling
    bool ask_material(std::string_view shader, std::uint32_t variant, bool layers = false, bool motion = false, bool depth = false, bool ldr = false, bool coverage = false, bool plane = false, StageGroup group = 0);  // the stages of a material shader's bucket variant, `group` a bucket's debug_group
    [[nodiscard]] bool census_asks_prepass_plane() const noexcept { return census_prepass_plane_; }  // for a registered census: the settings it asks for can run the pass that resolves the sun's shadow
    // A census set's material as its subsystem makes it: the census asks it in every form a bucket of it takes, as a scene's material.
    void census_material(const RuntimeMaterial& material);
    void census_material(std::uint32_t material);  // one the set put into the material store itself
    // The made forward and sky pipelines again in every form a frame binds them in (the velocity form only with `motion`); how many were new.
    std::size_t make_form_pipelines(bool motion, bool skip_temporal = false);
    // Project-fixed scene depth format: D32FloatS8 when stencil is enabled and supported, else D32Float.
    void configure_stencil(bool enabled);
    void set_stencil_awaited(bool on) noexcept { stencil_awaited_ = on; }  // the project's scan has not answered: no draw reports the missing target
    // Editor sessions: enable stencil after startup when a saved material adds the first stencil state.
    void enable_stencil_for_editor();
    // Stencil for a running frame loop: beside the pipeline worker the frames keep their picture until what they show is made for the stencil target.
    void turn_stencil_on();
    void stencil_turn_unseen();  // no frame draws a world now, so the turn is over at once; between two frames, with no render thread at work
    [[nodiscard]] bool stencil_turns() const noexcept { return stencil_turn_ != nullptr; }  // asked for, and the frames still draw without it
    [[nodiscard]] rhi::Format scene_depth_format() const noexcept { return scene_depth_format_; }
    [[nodiscard]] bool stencil_active() const noexcept { return stencil_active_; }
    // The depth-normals pipelines built so far, and the variant they are keyed by (kLitDBuffer cleared).
    [[nodiscard]] std::size_t depth_normals_pipeline_count() const noexcept { return depth_normals_pipelines_.size(); }
    // Pipelines a pass had to build because the warm-up before the recording missed them: 0, or two cameras race on the maps.
    [[nodiscard]] std::uint32_t late_pipelines() const noexcept { return late_pipelines_.load(std::memory_order_relaxed); }
    // While on, a material pipeline a frame first asks for is made on a worker thread; a frame waits up to `wait_ns` for one the idle worker begins at once, never for one asked before (manual 15, "Pipelines off the frame").
    // `worker_delay_ns` (tests): what the worker waits before each pipeline; kWorkerSteps: it makes one only when step_threaded_pipelines asks. Taken when the worker starts.
    static constexpr std::int64_t kWorkerSteps = -1;
    void set_threaded_pipelines(bool on, std::int64_t wait_ns = kThreadedPipelineWaitNs, std::int64_t worker_delay_ns = 0);
    // For a program somebody plays: the worker checks a stage once nothing is asked of it (manual 07, "The check after the result"). Taken when it starts.
    void set_checks_follow(bool on) noexcept { checks_follow_ = on; }
    // Settings that are part of every pipeline wait for the worker while frames draw with the ones before (manual 15, "Pipelines off the frame").
    // For a caller that commits a change itself: asks `next` with the frames that follow; true once a frame may draw with it.
    [[nodiscard]] bool settings_ready(ecs::World& world, const RenderSettings& next);
    void forget_next_settings() noexcept;  // a change settings_ready asked for is off
    static constexpr std::int64_t kSettingsWaitNs = 20'000'000'000;
    void restart_settings_wait() noexcept;  // the time limit of a change begins now: its list is still being made, or nobody waits
    void set_settings_wait(std::int64_t ns) noexcept { settings_wait_ns_ = ns; }  // a change of upscaler has no timeout
    // Tests, with kWorkerSteps: the worker makes its next job and the call returns when it is made; false with nothing asked.
    bool step_threaded_pipelines();
    // A blended procedural draw of this material can draw for the camera being collected, in a frame that splits at its opaques as one with
    // JAGE/Water does: its record is on the GPU and the very pipeline the camera's warm-up will ask is made, or no worker makes them
    [[nodiscard]] bool procedural_ready(std::uint32_t material, const RenderSettings& settings);
    // An opaque procedural draw of this material can take another's place: the last camera that held one ahead found its forward, prepass and caster pipelines made or refused.
    [[nodiscard]] bool ahead_made(std::uint32_t material) const noexcept;
    [[nodiscard]] bool threaded_pipelines() const noexcept { return pipeline_maker_ != nullptr; }
    // While nobody sees the frames yet (a Play's first picture waits; manual 14, "First frame"): the worker makes up to kPictureThreads
    // stages and pipelines at once, and what stands in the picture is looked for every frame (AwaitCounts::in_picture).
    static constexpr std::uint32_t kPictureThreads = 4;
    void set_picture_waits(bool on);
    [[nodiscard]] bool picture_waits() const noexcept { return picture_waits_; }
    // Without set_threaded_pipelines each picture waits for all it draws. On: the programs it lacks are made on up to kPictureThreads threads before it is recorded, else one after the other.
    void set_side_by_side(bool on) noexcept { side_by_side_ = on; }
    [[nodiscard]] std::uint32_t side_by_side_most() const noexcept { return side_most_; }  // the most stages and pipelines in the making at one time
    [[nodiscard]] std::uint32_t threaded_most_at_once() const;             // the most stages and pipelines in the making at one time
    [[nodiscard]] std::uint64_t threaded_pipelines_made() const noexcept;  // made on the worker since it started
    [[nodiscard]] std::uint64_t threaded_pipelines_late() const noexcept;  // of them, made after their frame's wait
    [[nodiscard]] std::uint64_t threaded_stages_made() const noexcept;     // material program variants whose stages the worker made
    [[nodiscard]] std::uint64_t threaded_waits() const noexcept;           // times a frame slept for the worker
    [[nodiscard]] std::uint64_t threaded_jobs_asked() const noexcept;      // pipelines and stages handed to the worker, made or not
    // Asks for what stands for a debug view's draws in the making, ahead of the view's own programs; false while the worker makes it.
    [[nodiscard]] bool debug_view_stands(const RenderSettings& settings, const Camera& camera);

    // While on, with threaded pipelines, a bucket whose program is in the making draws a plain lit surface in its own shape until it is ready (manual 15,
    // "Stand-in surfaces"); a capture and a debug view never do.
    void set_stand_in_surfaces(bool on) noexcept { stand_ins_ = on; }
    [[nodiscard]] bool stand_in_surfaces() const noexcept { return stand_ins_; }
    // The owner's word that its start is over: from then on the water's first surface is made ahead of any water (manual 37).
    void start_is_over() noexcept;
    // Off: that surface is made when water is drawn, as where the driver holds every pipeline's program in memory.
    void set_plain_water_ahead(bool on) noexcept;
    // Whether that surface is still to come in the last frame's samples and format. No count of the work in the making holds it.
    [[nodiscard]] bool plain_water_comes() const noexcept { return plain_water_comes_ && pipeline_maker_ != nullptr; }
    // While on, once the start is over and with threaded pipelines, the programs of what the world holds out of view are made too: one after the
    // other, behind all that is drawn, and no count of the work in the making holds them (manual 15, "What the world holds").
    void set_world_programs_ahead(bool on) noexcept { world_ahead_ = on; }
    [[nodiscard]] bool world_programs_ahead() const noexcept { return world_ahead_; }  // else no source has to name what it leaves out
    // The draws named for that so far, and those of them the last frame found not made yet: what is made for later stands back for them.
    [[nodiscard]] rhi::LazyWork world_programs() const noexcept;
    // A source's word that the world holds a draw of `material` it does not hand over, being out of view; `layout`: its mesh's (GpuMesh::layout).
    void world_holds(std::uint32_t material, std::uint32_t layout);
    // The start thread builds their shared stages before play, also while the view shaders compile before init; a draw asks for its pipeline.
    bool make_stand_in_surfaces();
    [[nodiscard]] std::vector<shaders::CompileRequest> stand_in_requests() const;  // those stages, for an owner that compiles ahead
    [[nodiscard]] std::uint64_t threaded_jobs_unfinished() const noexcept; // of those, the ones not finished yet; one the loader made ahead is finished when taken
    // Those two with the lazy pipelines' worker, which every renderer shares, and the physical sky's tables: while some are unfinished a picture may lack a draw.
    [[nodiscard]] rhi::LazyWork off_frame_work() const;
    void run_start_work();  // after make_device_objects, on its thread
    [[nodiscard]] std::shared_ptr<void> take_started(RendererStartWork work);  // once; null when no start ran it
    // The material pipelines the device refused, by shader, variant, layout and the requesting file when known.
    [[nodiscard]] const std::vector<std::string>& failed_pipelines() const noexcept JAGE_LIFETIMEBOUND { return failed_pipelines_; }
    [[nodiscard]] bool failed_post_programs() const;
    // The record groups of the last census's pipelines that its pipeline list leaves out: forms play makes off the frame (manual 26, "Prewarm").
    [[nodiscard]] std::vector<std::string> census_unlisted_groups() const;
    // A pipeline the materials of the last census ask for: what it draws, in which pass, for which reason beside the material itself, and the rest of its key.
    struct CensusForm { std::string shader, pass, reason, detail; };
    [[nodiscard]] const std::vector<CensusForm>& census_forms() const noexcept JAGE_LIFETIMEBOUND { return census_forms_; }
    [[nodiscard]] bool census_over_ceiling() const noexcept { return census_over_; }  // they are more than ShaderCensus::ceiling: nothing was compiled or listed
    // The feature groups the last census's content holds: the list names them, so a start replays only their own pipelines.
    [[nodiscard]] std::vector<std::string> census_listed_features() const;
    // Tests: a material pipeline whose cause (shader, variant, layout, stencil) holds `text` is refused on the frame, as JAGE_RENDERER_FAIL_PIPELINE does.
    void refuse_pipelines(std::string text) { refused_pipelines_ = std::move(text); }
    // Warm emission, shadow clip and the loaded player's Toon hulls. The census already lists every material pass.
    std::size_t make_switched_pipelines(const RenderSettings* player_settings = nullptr);
    // Builds both cluster-cull compute pipelines ahead on compute devices so the first local light takes the GPU path.
    void warm_cluster_pipelines();
    // Each census material's forward, depth-normals, occlusion and shadow pipelines; how many were new.
    std::size_t make_material_pipelines(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, const FeatureCensus& scene = {}, bool motion = false, bool one_sample = false);
    // Registers the mesh vertex layout keys a material draws with in census and creation-time checks (unset: 0..meshes().layout_count()).
    void set_census_material_layouts(std::uint32_t material, std::span<const std::uint32_t> layouts);
    void set_census_material_file(std::uint32_t material, std::string_view path) { census_material_files_[material] = path; }
    // Configures the flipped-material (det < 0) census set for project runs and built players (unset by default on standalone Renderers).
    void set_census_flipped_materials(std::span<const std::string> keys, bool read_only = false);
    // Adds canonical 16-hex material keys to the flipped census set while preserving census_flipped_read_only_.
    void add_census_flipped_materials(std::span<const std::string> keys);
    void set_flipped_awaited(bool on) noexcept { flipped_awaited_ = on; }  // the project's scan has not answered: no draw reports a missing material
    // Marks or clears a single material store index in the flipped census set (used by derived and census-cloned materials).
    void set_census_material_flipped(std::uint32_t material, bool flipped);
    [[nodiscard]] bool census_flipped_configured() const noexcept { return census_flipped_configured_; }
    [[nodiscard]] bool census_flipped_read_only() const noexcept { return census_flipped_read_only_; }
    [[nodiscard]] bool material_is_flipped_in_census(std::uint32_t material) const noexcept;
    // Every device-supported MSAA sample count among 1, 2, 4, 8 (populated during census(), independent of the tier).
    [[nodiscard]] std::span<const std::uint8_t> census_samples() const noexcept JAGE_LIFETIMEBOUND { return census_samples_; }
    static constexpr std::int64_t kThreadedPipelineWaitNs = 2'000'000;
    [[nodiscard]] static constexpr std::uint32_t depth_normals_variant(std::uint32_t program, std::uint32_t variant) noexcept { return without_shadow_forms(variant) & ~lying_bits(program) & ~static_cast<std::uint32_t>(kLitDBuffer | kLitDebug | kLitBounce | ((variant & kLitAlphaClip) != 0 ? 0u : kLitShore)); }  // a clipped surface clips under the swash's shift in both passes
    // The decal buffers allocated now (DBuffer technique; released after kDecalBufferIdleFrames frames without DBuffer decals)
    [[nodiscard]] std::uint32_t decal_buffer_count() const noexcept;
    struct LodChoice { std::uint32_t wanted = 0xFFFFFFFFu, drawn = 0xFFFFFFFFu; };
    // The last camera's primary level, for a group, a member or a mesh. All bits set means no level.
    [[nodiscard]] LodChoice lod_choice(std::uint64_t entity, std::uint64_t world = 0) const;
    [[nodiscard]] const std::vector<Bucket>& buckets() const noexcept JAGE_LIFETIMEBOUND { return buckets_; }
    // set_bindless_window calls of the last frame's scene passes (forward, depth-normals, shadows)
    [[nodiscard]] std::uint32_t bindless_window_switches() const noexcept { return window_switches_.load(std::memory_order_relaxed); }
    [[nodiscard]] const std::vector<ExtractedLight>& lights() const noexcept JAGE_LIFETIMEBOUND { return lights_; }  // this frame's extracted lights in light table order (the indices of the cluster lists)
    [[nodiscard]] const std::vector<GpuInstance>& instances() const noexcept JAGE_LIFETIMEBOUND { return store_; }  // the instance store's records by slot
    // This frame's visible lists: a bucket draws entries first_instance to first_instance + instance_count (kVisible* bits, the fade's bits).
    [[nodiscard]] const std::vector<std::array<std::uint32_t, 2>>& visible() const noexcept JAGE_LIFETIMEBOUND { return visible_; }
    // The record instance k of bucket b draws with, as the shaders' instance_at reads it (fade, outline, motion and probe applied).
    [[nodiscard]] GpuInstance drawn_record(const Bucket& b, std::uint32_t k) const noexcept;
    // The entity instance k of bucket b draws (0: none, a draw without an entity or a far-field proxy).
    [[nodiscard]] std::uint64_t drawn_entity(const Bucket& b, std::uint32_t k) const noexcept;
    // The entity a store slot's record belongs to (0: none, a free slot, a draw without an entity or a far-field proxy).
    [[nodiscard]] std::uint64_t store_entity(std::uint32_t slot) const noexcept { return slot < store_entity_.size() ? store_entity_[slot] : 0; }
    // The store slots of the given entities (ids sorted ascending) whose records the camera draws, ascending: the editor's selection.
    void store_slots_of(std::span<const std::uint64_t> entities, std::vector<std::uint32_t>& out, bool include_hidden = false);
    enum class CameraDecision : std::uint8_t { Submitted, Waiting, Layers, Outside, Level, Hidden, Unknown };
    [[nodiscard]] CameraDecision camera_decision(std::uint32_t slot) const noexcept;
    // The renderers of `world` as it stands between frames, relative to the render origin as the store's records are; it draws nothing.
    void measure_instances(ecs::World& world, std::vector<MeasuredInstance>& out);
    // The device buffer the lists and records share (`gInstances`), and the 16-byte step of its first record.
    [[nodiscard]] rhi::BufferHandle store_buffer() const noexcept { return store_buffer_; }
    [[nodiscard]] std::uint32_t store_record_step() const noexcept;
    // A bucket's first list entry in the store buffer; the GPU cull stage's draw arguments (20 bytes per `Bucket::gpu_arg`).
    [[nodiscard]] std::uint32_t draw_list_base(const Bucket& b) const noexcept { return instance_base(b); }
    [[nodiscard]] rhi::BufferHandle draw_arguments() const noexcept { return cull_args(); }
    // A floating origin's rigid move, old position to new, before the frame that extracts the moved transforms (manual 15, "Origin moves").
    void move_scene_origin(const Mat4& map);
    // A camera cut before the next frame: occlusion's phase A draws every occluder of that frame instead of the last frame's (manual 15, "Occlusion culling").
    void cut_camera() noexcept;
    [[nodiscard]] bool camera_cut_pending() const noexcept { return camera_cut_; }
    // The cells and portals of a world beside its authored OcclusionCell and OcclusionPortal components (manual 15, "Cells and portals"); copied, an
    // empty graph clears it. A portal naming a missing cell, with more than 8 or fewer than 3 points, or not convex and planar is refused with one Error.
    void set_occlusion_graph(const ecs::World& world, OcclusionGraph graph);
    // A breach not yet represented by a portal keeps sunlight until the repaired graph is supplied.
    void invalidate_sun_seal(const ecs::World& world);
    // Opens or closes portal `portal` of the graph set for `world`, false when there is none; a graph set again keeps a door on a shut aperture shut.
    bool set_portal_open(const ecs::World& world, std::uint32_t portal, bool open);
    // This frame's cells and portals in render space with the walk's states, for debug view 41 and the editor (manual 15, "Cells and portals").
    struct PortalCellView { std::array<float, 12> to_local{}; std::array<float, 3> half{}; std::uint32_t state = 0; std::uint64_t id = 0; bool sunlit = true; };
    struct PortalView { std::uint32_t a = 0, b = 0, count = 0; std::array<schema::Vec3, OcclusionGraph::kMaxPoints> points{}; bool open = true, sunlight_passes = true; };
    [[nodiscard]] std::vector<PortalCellView> portal_cells() const;
    [[nodiscard]] std::vector<PortalView> portal_list() const;
    // The last frame's occlusion lists read back after it finished (tests): per tested draw its key and the store slots of phase A
    // (the prepass) and phase B (the forward pass) in list order.
    struct OcclusionList { std::uint32_t material = 0, mesh = 0, lod = 0; std::vector<std::uint32_t> phase_a, phase_b, depth; };
    [[nodiscard]] bool occlusion_lists(std::vector<OcclusionList>& out, std::string& error, std::vector<std::vector<std::uint32_t>>* shadows = nullptr);
    [[nodiscard]] const std::vector<ExtractedInstance>& extracted() const noexcept JAGE_LIFETIMEBOUND { return extracted_; }
    [[nodiscard]] const ExtractedCamera& camera() const noexcept JAGE_LIFETIMEBOUND { return camera_; }
    // The camera begin_frame is about to render, in world coordinates: settings.view, settings.frame_camera, else the last screen camera
    // in render order; invalid when there is none. A ProceduralSource's begin_frame reads it, as camera() is still the last frame's.
    [[nodiscard]] static ExtractedCamera upcoming_camera(ecs::World& world, const RenderSettings& settings, ecs::Query& cameras);
    [[nodiscard]] ExtractedCamera upcoming_camera(ecs::World& world, const RenderSettings& settings) const;
    // The frame's render origin (manual 15, "Camera-relative positions"): the extracted data, the camera block, the instances and
    // every view above are relative to it; on the 1024 m grid in x and z, y 0, moved only when the camera leaves its cell by a cell.
    [[nodiscard]] const schema::Vec3& render_origin() const noexcept JAGE_LIFETIMEBOUND { return render_origin_; }
    [[nodiscard]] schema::Vec3 frame_camera_position() const noexcept { return camera_.valid ? camera_.world.transform_point({0, 0, 0}) : schema::Vec3{}; }
    [[nodiscard]] core::Vec3d scene_origin_flat() const noexcept { return scene_origin_flat_; }
    [[nodiscard]] core::Vec3d world_origin_double() const noexcept {
        return {scene_origin_flat_.x + static_cast<double>(render_origin_.x),
                scene_origin_flat_.y + static_cast<double>(render_origin_.y),
                scene_origin_flat_.z + static_cast<double>(render_origin_.z)};
    }
    static constexpr float kRenderOriginGrid = 1024;
    // The clouds' shadow map (manual 15, "The clouds' shadow"), set in a feature's prepare: place and warp, the light with 1 / its even dimming,
    // the clouds' span and their share while they fade in; without `lights` the light shafts alone read it
    struct CloudShadow {
        rhi::TextureHandle texture;
        float map[4]{}, sun[4]{}, shell[4]{0, 0, 1, 0};
        bool lights = true;
        rendergraph::TextureId id;
        // the map before a step of its middle while this one fades in: its centre as map's and this one's share of the light
        rhi::TextureHandle last;
        float last_centre[2]{}, share = 1;
        rendergraph::TextureId last_id;
    };
    void set_cloud_shadow(const CloudShadow& c) noexcept { cloud_shadow_ = c; }
    void set_cloud_shadow_id(rendergraph::TextureId id, rendergraph::TextureId last = {}) noexcept { cloud_shadow_.id = id; cloud_shadow_.last_id = last; }  // the maps in the camera's graph, before the passes that read them
    [[nodiscard]] const CloudShadow* cloud_shadow() const noexcept JAGE_LIFETIMEBOUND { return cloud_shadow_.texture.valid() ? &cloud_shadow_ : nullptr; }
    // the camera being prepared is the frame camera and its frame moves the features' histories (a feature's prepare asks; a reference frame's does not)
    [[nodiscard]] bool advances_history() const noexcept { return history(); }
    // a texture slots device has no unit left for the map (manual 07, "Texture slots")
    [[nodiscard]] static bool cloud_shadow_capable(const rhi::Device& device) noexcept;
    // The clouds above the horizon for the bake of a presented sky (manual 15, "The clouds' shadow"): radiance and transmittance, azimuth across,
    // rows up by the square root of the height; `scale` to the presented units; stays until set again, the presenter's sky_key names its content
    struct SkyDeck { rhi::TextureHandle texture; float scale = 1; };
    void set_sky_deck(const SkyDeck& d) noexcept { sky_deck_ = d; }
    // The next frame's: a point of that grid near the camera. In a Flat world the grid is the world's in x and z, wherever its SceneOrigin is.
    [[nodiscard]] static schema::Vec3 next_render_origin(const schema::Vec3& now, const core::Vec3d& scene_origin_flat, const schema::Vec3& camera) noexcept;
    [[nodiscard]] const std::vector<ShadowView>& shadow_views() const noexcept JAGE_LIFETIMEBOUND { return shadow_views_; }
    // the last frame's main light: its record index plus one, 0 without one
    [[nodiscard]] std::uint32_t main_light() const noexcept { return main_light_; }
    [[nodiscard]] const std::vector<Bucket>& shadow_buckets() const noexcept JAGE_LIFETIMEBOUND { return shadow_buckets_; }
    // the directional levels' radii of the last frame up to the fitted far end, last = that far end
    [[nodiscard]] const float* shadow_level_ends() const noexcept JAGE_LIFETIMEBOUND { return shadow_level_ends_; }
    // the shadow atlas cap of the last frame (the settings' side as a power of two); the texture is stats().shadow_atlas
    [[nodiscard]] std::uint32_t shadow_atlas_cap() const noexcept { return shadow_atlas_cap_; }
    // The fitted distance along the view and its orthographic half diagonal give the radii of all the sun's views.
    static std::uint32_t shadow_level_radii(float far_distance, const RenderSettings& settings, float* out, float ortho_half = 0);
    // Automatic levels start at first and at least double.
    static std::uint32_t shadow_level_radii(float far_distance, std::uint32_t levels, float* out, float first = kShadowLevelRadius);
    // The light culling's lists on the job system on any device, the same words cluster_cull.slang writes (manual 15, "Clustered lighting without compute").
    void set_cpu_cluster_lists(bool on) noexcept { cpu_cluster_lists_ = on; }
    // cluster light lists of the last frame (readback for tests): count then indices per cluster
    [[nodiscard]] bool read_clusters(std::vector<std::uint32_t>& out);
    // cluster probe lists of the last frame: count then probe record indices per cluster (kMaxVisibleReflectionProbes + 1 entries)
    [[nodiscard]] bool read_cluster_probes(std::vector<std::uint32_t>& out);
    // Baked probes take the faces `jage probe bake` wrote by asset id (six squares: +X, -X, +Y, -Y, +Z, -Z of JAGE's world).
    void bind_reflection_probe_faces(std::uint64_t asset_id, assets::Image faces) { probe_faces_bound_[asset_id] = std::make_shared<const assets::Image>(std::move(faces)); probe_bound_at_[asset_id] = ++probe_binding_generation_; }
    void bind_reflection_cubemap(std::uint64_t asset_id, std::string texture_key) { probe_cubemaps_[asset_id] = std::move(texture_key); probe_bound_at_[asset_id] = ++probe_binding_generation_; }
    // A spot light's cookie by its texture asset id (manual 15, "Light cookies"): the texture store's key the light reads.
    void bind_light_cookie(std::uint64_t asset_id, std::string texture_key) { light_cookies_[asset_id] = std::move(texture_key); }
    [[nodiscard]] bool light_cookie_bound(std::uint64_t asset_id) const noexcept { return light_cookies_.contains(asset_id); }
    // A local light's IES profile by its asset id (manual 15, "IES profiles"): its table's key, columns and the shape's integral in steradian.
    void bind_light_profile(std::uint64_t asset_id, std::string texture_key, std::uint32_t columns, double integral) { light_profiles_[asset_id] = LightProfileBinding{std::move(texture_key), columns, integral}; }
    [[nodiscard]] bool light_profile_bound(std::uint64_t asset_id) const noexcept { return light_profiles_.contains(asset_id); }
    [[nodiscard]] std::uint32_t planar_pictures() const noexcept { return planar_pictures_; }  // mirrored pictures drawn since init
    // Captures a Realtime probe anew: returns the render id (see reflection_probe_finished). Any thread.
    [[nodiscard]] std::uint32_t render_reflection_probe(std::uint64_t entity);
    [[nodiscard]] std::uint32_t render_reflection_probe(const ecs::World& world, std::uint64_t entity);
    [[nodiscard]] ReflectionProbeStatus reflection_probe_status(std::uint32_t render_id, std::uint64_t world_id = 0) const noexcept;
    [[nodiscard]] bool reflection_probe_finished(std::uint32_t render_id) const noexcept;
    // Captures a probe's six faces now: the image `jage probe bake` writes (RGBA32F, 6 face_size x face_size).
    [[nodiscard]] bool capture_reflection_probe(ecs::World& world, const RenderSettings& settings, std::uint64_t entity, assets::Image& faces, std::string& error);
    [[nodiscard]] bool read_reflection_probe(std::uint64_t entity, ReflectionProbeReadback& out);
    [[nodiscard]] bool read_probe_atlas(ProbeAtlasReadback& out);
    [[nodiscard]] const ProbeAtlasFrame& probe_atlas_frame() const noexcept JAGE_LIFETIMEBOUND { return probe_frame_; }
    [[nodiscard]] rhi::Format probe_atlas_format() const noexcept { return probe_atlas_format_; }
    // the shadow atlas of the last frame (R32F depths, atlas size squared); false without shadows
    [[nodiscard]] bool read_shadow_atlas(std::vector<float>& out, std::uint32_t& size);
    // the spot and point lights' atlas (R32F depths); false until a spot or point light first has a tile
    [[nodiscard]] bool read_local_shadow_atlas(std::vector<float>& out, std::uint32_t& size);
    // spot and point views drawn since the renderer started, by every camera and capture
    [[nodiscard]] std::uint64_t local_shadow_views_drawn() const noexcept;
    // sun levels the frame camera's renders drew at rest so far (manual 15, "Sun shadow cache")
    [[nodiscard]] std::uint64_t sun_shadow_views_drawn() const noexcept { return sun_shadow_drawn_total_; }
    // the sun's levels all draw in the next frame camera render (a quality change's hidden frame builds what they draw with)
    void empty_sun_shadow_cache() noexcept { sun_cache_emptied_ = true; }
    // The local shadow atlas's tiles, faces and budget as the last render left them; read on the rendering thread between renders.
    [[nodiscard]] LocalShadowState local_shadow_state() const;
    // The sun's levels and what each tile did, as the last render left them; read on the rendering thread between renders.
    [[nodiscard]] SunShadowState sun_shadow_state() const;
    // Far-field proxies (manual chapter 15, "Far-field proxies"): one set per key (a scene's), every set on one cell size.
    // `made` gives the mesh of the proxy at an index a store key where a loader thread made it of proxy_levels; without it each is uploaded here.
    using MadeProxy = std::function<MeshHandle(std::size_t proxy, std::string_view store_key)>;
    [[nodiscard]] bool add_hlod_proxies(std::string_view key, std::span<const assets::HlodProxy> proxies, std::string& error, const MadeProxy& made = {});
    [[nodiscard]] static std::vector<MeshStore::PreparedLod> proxy_levels(const assets::HlodProxy& proxy);  // any thread; empty for one without geometry
    void remove_hlod_proxies(std::string_view key);
    [[nodiscard]] bool has_hlod_proxies(std::string_view key) const noexcept;
    void clear_hlod_proxies();
    [[nodiscard]] std::size_t hlod_proxy_count() const noexcept { return hlod_proxies_.size(); }
    [[nodiscard]] float hlod_cell_size() const noexcept { return hlod_cell_size_; }
    [[nodiscard]] std::uint32_t hlod_material() const noexcept { return hlod_material_; }
    // A cell after the last frame's camera: its member parts in the world against the bake's, the distance to its box and its state
    enum class HlodState : std::uint8_t { Sources = 0, Fading = 1, Proxy = 2, Stale = 3 };
    struct HlodCellView { std::int32_t x = 0, z = 0; std::uint32_t members = 0, parts = 0; float distance = 0, fade = 0; HlodState state = HlodState::Sources; };
    [[nodiscard]] std::vector<HlodCellView> hlod_cells() const;
    [[nodiscard]] bool hlod_frame_refused() const noexcept { return std::any_of(hlod_frames_.begin(), hlod_frames_.end(), [](const HlodFrame& f) { return f.refused; }); }
    // Streamed far-field sets (manual 15, "Streamed far-field sets"): a chunk's proxies, drawn unless its sources are, with no member
    // count and no distance. Prepared on any thread; added and removed with no frame recording; the state from the frame thread.
    struct PreparedHlodProxy {
        MeshStore::PreparedLod lod;
        std::int32_t cell_x = 0, cell_z = 0;
        std::uint32_t members = 0, layers = 0;
        bool casts = false, receive_shadows = true, has_frame = false;
        double frame_ecef[3]{};
    };
    [[nodiscard]] static std::vector<PreparedHlodProxy> prepare_hlod_proxies(std::span<const assets::HlodProxy> proxies);
    [[nodiscard]] static std::uint64_t hlod_upload_bytes(std::span<const PreparedHlodProxy> proxies) noexcept;
    [[nodiscard]] bool add_streamed_hlod_set(std::string_view key, std::span<const PreparedHlodProxy> proxies, std::string& error, const MadeProxy& made = {});
    void remove_streamed_hlod_set(std::string_view key);
    // true: the set's sources draw and its proxies do not; taken at the next frame's start, so it switches with the world it extracts
    void set_streamed_hlod_sources(std::string_view key, bool sources_drawn);
    // The entities' mesh and sprite records draw in no view (false) or again (true), from the next frame: their records stay uploaded. What
    // enters the picture in that frame keeps them drawn until its last record is up (manual 41, "Stand-ins"). Frame thread.
    void set_entities_drawn(std::uint64_t world_id, std::span<const std::uint64_t> entities, bool drawn);
    void draw_all_entities();  // every entity set_entities_drawn hid draws again
    [[nodiscard]] std::size_t undrawn_entities() const noexcept { return undrawn_.size(); }
    struct StreamedHlodView { std::uint32_t sets = 0, shown = 0, proxies = 0; std::uint64_t bytes = 0, triangles = 0; };
    [[nodiscard]] StreamedHlodView streamed_hlod() const noexcept;
    // Sprites (manual 46): a page is an atlas's array texture or a sprite's 2D texture with a property block every material derives
    // through; `owns_texture`: an asset's page, its texture freed with its last sprite ("Builds, release, streaming and preload").
    [[nodiscard]] std::uint64_t add_sprite_page(std::uint64_t page, std::string_view texture_key, bool array, bool owns_texture = false);
    [[nodiscard]] std::uint64_t sprite_page_block(std::uint64_t page) const noexcept;
    [[nodiscard]] std::uint32_t sprite_page_sprites(std::uint64_t page) const noexcept;  // the sprites bound to it now
    [[nodiscard]] std::vector<std::uint64_t> sprite_page_members(std::uint64_t page) const;  // their ids, ascending
    [[nodiscard]] std::vector<std::uint64_t> asset_sprite_pages() const;  // the bound pages of assets (atlases, sprite textures), ascending
    [[nodiscard]] std::string_view sprite_page_texture(std::uint64_t page) const noexcept;
    // A re-packed page's new texture, the old one freed unless read elsewhere; false without the page or the texture.
    bool replace_sprite_page_texture(std::uint64_t page, std::string_view texture_key);
    bool update_sprite_binding(std::uint64_t sprite, SpriteBinding binding);  // a bound sprite's new rect, its owner kept
    [[nodiscard]] std::size_t sprite_page_count() const noexcept { return sprite_pages_.size(); }
    // Binds a sprite id to its place in a page (`binding.block` filled from the page) for `owner`, as bind_mesh and own_asset do
    // for a mesh; false when the page was never added. A page counts its sprites: its last one unbound frees an owned page.
    bool bind_sprite(std::uint64_t sprite, SpriteBinding binding, AssetOwner owner = AssetOwner::Caller);
    void unbind_sprite(std::uint64_t sprite);
    [[nodiscard]] const SpriteBinding* sprite_binding(std::uint64_t sprite) const noexcept;
    [[nodiscard]] std::size_t sprite_count() const noexcept { return sprite_bindings_.size(); }
    // Sprites code will show (a flipbook's frames, an atlas id for all its sprites): pinned until released, an unbound one asked of
    // the awaiter now (else of the binder at the next frame start), so no frame withholds it (manual 46, "Preload").
    void preload_sprites(std::span<const std::uint64_t> ids);
    void release_preloaded_sprites(std::span<const std::uint64_t> ids);
    // A runtime sprite over a runtime, render or bound texture key (a 2D page); 0 when the key names no texture. destroy_sprite frees it.
    [[nodiscard]] std::uint64_t create_sprite(std::string_view texture_key, const assets::SpriteRect& rect, schema::Vec2 pivot, float pixels_per_unit, const std::uint16_t (&border)[4]);
    void destroy_sprite(std::uint64_t sprite);
    // The size a runtime sprite's texture has now; {0, 0} when the texture is gone or the sprite's rect no longer fits it.
    [[nodiscard]] std::array<std::uint32_t, 2> runtime_sprite_texture_size(std::uint64_t sprite) const;
    // Runtime sprites follow their textures (manual 46, "Scripts"): a resized texture moves the rect, one that is gone or too small draws and binds nothing.
    void sync_runtime_sprites();
    // Sorting layers and the transparency sort (manual 46, "Sorting layers"): every transparent unit sorts by them from the next frame.
    void set_sprite_settings(const SpriteSettings& settings);
    [[nodiscard]] const SpriteSettings& sprite_settings() const noexcept JAGE_LIFETIMEBOUND { return sprite_settings_; }
    void set_sprite_run_break(SpriteRunBreak run_break) noexcept { sprite_run_break_ = run_break; }
    [[nodiscard]] SpriteRunBreak sprite_run_break() const noexcept { return sprite_run_break_; }
    // The last frame's sprite draws (runs) and sprites drawn.
    [[nodiscard]] std::uint32_t sprite_draws() const noexcept { return sprite_draws_; }
    // The last frame's draws of sprite mask events (runs of pushes and of pops).
    [[nodiscard]] std::uint32_t mask_draws() const noexcept { return mask_draws_; }
    // The asset ids of the built-in JAGE/Sprite-Unlit material a SpriteRenderer without a material draws with, the sprite quad
    // (Simple) and the 4 x 4 grid (Sliced and Tiled, its inner lines at 1/3 and 2/3, which the vertex stage moves).
    static constexpr std::uint64_t kSpriteMaterialId = 0x5350524954454D31ull, kSpriteQuadMeshId = 0x5350524954455131ull, kSpriteGridMeshId = 0x5350524954454731ull;
    // The built-in JAGE/Sprite-Mask material every SpriteMask draws with: its push and pop events set the stencil (manual 46, "Sprite masks").
    static constexpr std::uint64_t kSpriteMaskMaterialId = 0x5350524954454D32ull;
    // Impostors (manual chapter 15, "Impostors"): add_impostor returns the material (0xFFFFFFFF: upload failed).
    [[nodiscard]] std::uint32_t add_impostor(std::string_view key, const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, const GpuMaterial* source = nullptr);
    [[nodiscard]] std::uint32_t add_impostor(std::string_view key, const assets::ImpostorBlob& blob, const GpuMaterial* source = nullptr);
    [[nodiscard]] bool capture_impostor(std::span<const struct ImpostorCapturePart> parts, const assets::ImpostorSettings& settings, assets::ImpostorBlob& out, std::string& error, std::vector<std::string>* issues = nullptr, const ImpostorPace* pace = nullptr);
    // One of add_impostor's texture arrays (0 to 3: albedo, normal, surface, depth) ahead of it, for an upload in steps.
    static constexpr std::uint32_t kImpostorArrays = 4;
    [[nodiscard]] bool add_impostor_array(std::string_view key, const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, std::uint32_t array);
    [[nodiscard]] static std::string impostor_array_key(std::string_view key, std::uint32_t array);
    // The layers of that array: the texture itself, or `pair`, which takes the albedo with the emission beside it.
    [[nodiscard]] static std::span<const assets::TextureBlob> impostor_layers(const assets::ImpostorBlob& blob, const assets::ImpostorTextures& textures, std::uint32_t array, std::vector<assets::TextureBlob>& pair);
    // The textures and the material of `key` go once no binding draws them.
    void free_impostor(std::string_view key);
    // Set before the first streamer starts and kept until the renderer goes: a bind hands its impostors over and returns (manual 15, "Impostors").
    [[nodiscard]] LoaderThreads& loader_threads() JAGE_LIFETIMEBOUND;  // the owner's thread; made when the first stream asks
    void set_impostors_beside(std::shared_ptr<ImpostorsBeside> beside) { impostors_beside_ = std::move(beside); }
    [[nodiscard]] ImpostorsBeside* impostors_beside() const noexcept { return impostors_beside_.get(); }
    void bind_impostor(std::uint64_t impostor_key, std::uint32_t material);
    static constexpr std::uint64_t kImpostorQuadMeshId = 0x494D504F53545131ull;  // the quad an impostor of a whole LOD group binds as its mesh
    [[nodiscard]] std::uint32_t impostor_mesh() const noexcept { return impostor_mesh_; }  // the quad every impostor draws (0 before the first add_impostor)
    // the impostor material an instance draws as its last LOD (0xFFFFFFFF: none, or impostors off)
    [[nodiscard]] std::uint32_t impostor_of(const ExtractedInstance& e, const RenderSettings& settings) const;
    // The LOD by screen fraction; with an impostor (`impostor_fraction` > 0) the impostor level is mesh.lods.size()
    [[nodiscard]] std::uint32_t select_lod(const GpuMesh& mesh, const Mat4& world, const RenderSettings& settings, float lod_bias, float impostor_fraction = 0) const;
    // the LOD of an instance with its cross-fade partner: `fade` is the visible share of `lod`, `other` the second LOD or none
    // `levels`: the mesh LODs of the renderer's primitive 0, so a level past them is its impostor, which stands for every primitive
    struct LodPick { std::uint32_t lod = 0; std::uint32_t other = 0xFFFFFFFFu; float fade = 1; std::uint32_t levels = 0; };
    // A LOD group's pick: the level drawn, the level it fades with (0xFFFFFFFF: none) and the fade; level past the last: none drawn.
    struct GroupPick { std::uint32_t level = 0; std::uint32_t other = 0xFFFFFFFFu; float fade = 0; };
    // An instance of a LOD group: false when its level does not draw; `fade` the dither share (0: none, negative: the fading-out level).
    [[nodiscard]] bool group_member(const ExtractedInstance& e, float& fade) const;
    [[nodiscard]] LodPick pick_lod(const GpuMesh& mesh, const ExtractedInstance& e, const RenderSettings& settings);
    Extractor& extractor() noexcept JAGE_LIFETIMEBOUND { return extractor_; }
    // World switches seen so far, the first extract included: each drops state keyed by the previous world's entity ids.
    [[nodiscard]] std::uint64_t world_switches() const noexcept { return world_switches_; }
    [[nodiscard]] std::size_t lod_fade_state_count() const noexcept { return lod_fade_states_.size(); }  // animated cross-fade states of the current world
    // The material program of a shader name (0 lit, 1 particles, 2 terrain_lit, then the constants below)
    [[nodiscard]] static std::uint32_t program_of(std::string_view shader) noexcept;
    static constexpr std::uint32_t kMaterialPrograms = 16;  // the stand-in surfaces from 13
    static constexpr std::uint32_t kStandInProgram = 13, kStandInTerrainProgram = 14, kStandInPlantsProgram = 15;
    static constexpr std::uint32_t kSpriteProgram = 9;
    static constexpr std::uint32_t kSpriteMaskProgram = 10;
    static constexpr std::uint32_t kImpostorProgram = 3;
    static constexpr std::uint32_t kLitProgram = 0;
    static constexpr std::uint32_t kParticlesProgram = 1;
    static constexpr std::uint32_t kTerrainLitProgram = 2;
    static constexpr std::uint32_t kGroundSplatProgram = 4;
    static constexpr std::uint32_t kWaterProgram = 5;
    static constexpr std::uint32_t kHlodProgram = 6;
    static constexpr std::uint32_t kTerrainProgram = 7;
    static constexpr std::uint32_t kTerrainHolesProgram = 8;
    static constexpr std::uint32_t kWaterFallProgram = 11;
    // A material whose renderers a far-field proxy takes: the surface shaders, the bake's and the runtime's rule
    [[nodiscard]] static bool hlod_member_shader(std::string_view shader) noexcept;
    [[nodiscard]] static bool program_is_water(std::uint32_t program) noexcept;
    [[nodiscard]] static bool program_has_shadow_stages(std::uint32_t program) noexcept;  // its ShadowCaster pass has stages of its own (the impostors', the world terrain's)
    [[nodiscard]] static bool program_has_depth_normals(std::uint32_t program) noexcept;  // the shader has a DepthNormals pass
    [[nodiscard]] static bool program_casts_shadows(std::uint32_t program) noexcept;      // the shader has a ShadowCaster pass
    [[nodiscard]] static std::uint32_t program_extra_stride(std::uint32_t program) noexcept;  // the second vertex stream's stride, 0 none
    [[nodiscard]] std::uint32_t program_extra_stride_of(std::uint32_t program) const noexcept;  // includes UV2/UV3 graph programs
    [[nodiscard]] ExtraStreamKind program_extra_kind_of(std::uint32_t program) const noexcept;  // what the second vertex stream holds
    struct ForwardFragment { std::string file, entry; };
    // every forward fragment entry of the library programs (generic, specialised, DBuffer), each built in the three forward forms
    [[nodiscard]] static std::vector<ForwardFragment> forward_fragments();
    [[nodiscard]] static bool program_reads_scene_depth(std::uint32_t program) noexcept;  // reads the camera's depth texture
    [[nodiscard]] static bool program_reads_scene_color(std::uint32_t program) noexcept;  // reads the camera's opaque texture

private:
    struct PipelineKey {
        std::uint32_t program = 0, variant = 0;
        StageGroup debug_group = 0;
        // The depth alone keeps the asking form for stage lookup, outside the pipeline identity.
        StageGroup source_group = 0;
        std::uint32_t source_variant = 0;
        std::string shader;
        bool transparent = false;
        std::uint32_t render_state = 0;
        std::uint32_t stencil_state = 0;
        bool outline = false;
        std::uint8_t samples = 1;  // the pass's sample count: a pipeline draws into targets of its own count only
        std::uint8_t aux = 1;  // the targets beside the colour: kFormColor none, kFormMotion velocity and linear depth, kFormDepth linear depth
        std::uint32_t layout = 0;
        bool flipped = false;
        bool ldr = false;  // scene.hdr off: RGBA8Srgb scene target with forward exposure and display transform
        bool temporal = false;  // a frame of the temporal method, kept only where it changes the masks: a blended Surface or SurfaceReactive material in the motion form
        std::uint8_t depth_equal = 0;  // kEqualNone, kEqualCoverage: the clips and the depth alone; kEqualDepth: the depth without a fragment stage; kEqualShade: tests Equal against that depth and writes none
        void depth_pass(bool solid) noexcept;
        std::uint32_t stage_variant() const noexcept { return depth_equal == kEqualDepth ? source_variant : variant; }
        StageGroup stage_group() const noexcept { return depth_equal == kEqualDepth ? source_group : debug_group; }
        auto identity() const noexcept { return std::tie(program, variant, debug_group, shader, transparent, render_state, stencil_state, outline, samples, aux, layout, flipped, ldr, temporal, depth_equal); }
        bool operator<(const PipelineKey& o) const noexcept { return identity() < o.identity(); }
        bool operator==(const PipelineKey& o) const noexcept { return identity() == o.identity(); }
    };
    struct DepthNormalsKey {
        std::uint32_t program = 0, variant = 0, cull = 0;
        bool layers = false;
        std::uint32_t layout = 0;
        bool flipped = false;
        bool plane = false;  // with the receiver's plane target (prepass_wants_plane_)
        bool operator<(const DepthNormalsKey& o) const noexcept { return std::tie(program, variant, cull, layers, layout, flipped, plane) < std::tie(o.program, o.variant, o.cull, o.layers, o.layout, o.flipped, o.plane); }
        bool operator==(const DepthNormalsKey& o) const noexcept = default;
    };
    [[nodiscard]] bool occlusion_resolves(std::uint32_t samples) const noexcept;
    struct OcclusionKey {
        std::uint32_t program = 0, variant = 0, cull = 0, layout = 0, samples = 1;
        bool culled_view = false;
        bool flipped = false;
        bool operator<(const OcclusionKey& o) const noexcept { return std::tie(program, variant, cull, layout, samples, culled_view, flipped) < std::tie(o.program, o.variant, o.cull, o.layout, o.samples, o.culled_view, o.flipped); }
        bool operator==(const OcclusionKey& o) const noexcept = default;
    };
    struct MaterialPassKeys {
        std::vector<PipelineKey> forward;
        std::vector<DepthNormalsKey> depth_normals;
        std::vector<OcclusionKey> occlusion;
    };
    [[nodiscard]] static bool material_has_outline(const GpuMaterial& rec, std::string_view shader) noexcept;
    // a transparent material the traced reflections draw into their own prepass: a glossy lit surface with a DepthNormals pass
    [[nodiscard]] bool material_reflects_through(std::uint32_t program, const GpuMaterial& rec, bool transparent, bool depth_normals_flag) const noexcept;
    [[nodiscard]] static bool material_takes_depth_normals(std::uint32_t program, bool transparent, std::uint32_t queue, bool depth_normals_flag) noexcept;
    [[nodiscard]] static bool material_is_occlusion_occluder(std::uint32_t program, const GpuMaterial& rec, bool transparent, std::uint32_t queue, const RenderState& rs, std::uint32_t stencil) noexcept;
    [[nodiscard]] MaterialPassKeys material_pass_keys(std::uint32_t program, std::string_view shader, const GpuMaterial& rec, bool transparent, bool depth_normals_flag,
                                                      std::uint32_t stencil_state, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                                      const FeatureCensus& scene, bool ldr, bool motion, std::span<const std::uint8_t> samples, std::span<const std::uint32_t> layouts, bool include_flipped = false) const;
    [[nodiscard]] std::vector<std::uint32_t> material_census_layouts(std::uint32_t material) const;
    [[nodiscard]] bool effective_bucket_flipped(std::uint32_t material, bool requested_flipped, bool warn = true);
    [[nodiscard]] bool allow_flipped_in_census_check(std::uint32_t material) const noexcept;
    void sync_derived_flipped_flags();
    void check_forward_key_in_census(const Bucket& b, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                     const FeatureCensus& scene, bool motion, const PipelineKey& key);
    void check_depth_normals_key_in_census(const Bucket& b, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                           const FeatureCensus& scene, const DepthNormalsKey& key);
    void check_occlusion_key_in_census(const Bucket& b, const RenderSettings& settings, const FeatureCensus& scene, const OcclusionKey& key);
    [[nodiscard]] rhi::PipelineHandle pipeline(const PipelineKey& key);
    std::set<PipelineKey> forward_key_warned_;
    std::set<DepthNormalsKey> depth_normals_key_warned_;
    std::set<OcclusionKey> occlusion_key_warned_;
    std::vector<std::uint8_t> census_samples_;
    bool census_covered_ = false;   // the form of the running census: a pack holds the one its settings draw with
    bool passes_covered_ = false;   // the form of the frame in the making (covered_inputs)
    bool census_asked_lookup_ = false;  // the last census took the forms with the clipmap's lookup: the frames after it draw with them
    bool census_no_clipmap_ = false, passes_no_clipmap_ = false;  // as census_covered_ and passes_covered_, for no_clipmap
    bool census_form_held_ = false;
    std::vector<StageGroup> census_light_stages_{0};  // the light forms of the running or the last census, the fullest first
    StageGroup passes_light_ = 0;   // the light form the world of the frame in the making asks (world_light_stages)
    StageGroup passes_forms_ = 0;   // that frame's forms of the clipmap and the lights
    std::vector<StageGroup> frame_forms_, kept_forms_;  // those frames drew with, the newest first; those a surface may keep while the frame's is made
    std::uint8_t light_listed_ = 0;  // the light forms the pipelines of a list were made in, a bit each; 0: no list
    bool penumbra_listed_ = false;  // that list holds the variable penumbra in every form
    bool fuller_first_ = false;     // a built game with two light forms: a surface draws in the leaner one once its fuller one is made
    bool kept_no_clipmap_ = false;  // a draw of the last frame kept the form without the lookup while the other is made
    std::uint32_t screen_msaa_ = 1;  // the samples the screen's camera asks, whose form a one-sample capture and a camera beside it draw with
    std::map<std::uint32_t, std::vector<std::uint32_t>> census_material_layouts_;
    std::map<std::uint32_t, std::string> census_material_files_;
    std::string_view census_material_file_;
    bool census_flipped_configured_ = false;
    bool flipped_awaited_ = false;
    bool census_shore_ = false;  // census_shore_surf since the census began
    bool census_snow_ = false;   // census_lying_snow since then
    bool census_wet_ = false;    // census_wet_surfaces since then
    bool snow_packed_ = true;    // set_lying_snow_packed
    bool wet_packed_ = true;     // set_wet_surfaces_packed
    bool lookup_listed_ = false;  // set_listed_forms: a frame of a tier with the clipmap keeps its lookup without dynamic GI
    bool census_flipped_read_only_ = false;
    std::uint64_t census_flipped_serial_ = 0;
    std::set<std::string, std::less<>> census_flipped_keys_;
    std::set<std::uint32_t> census_flipped_indices_;
    std::set<std::uint32_t> unflagged_flipped_warned_;
    struct PipelineMaker;
    struct PipelineJob;
    enum class MaterialPass : std::uint8_t { Forward, ForwardMotion, ForwardDepth, ForwardLdr, ForwardCoverage, ForwardVertices, DepthNormals, DepthNormalsLayers, DepthNormalsPlane, DepthNormalsLayersPlane, Shadow, Occlusion };  // Occlusion: the vertex stage alone, ForwardVertices: the forward pass's alone
    [[nodiscard]] static constexpr MaterialPass depth_normals_pass(bool layers, bool plane) noexcept {
        return plane ? (layers ? MaterialPass::DepthNormalsLayersPlane : MaterialPass::DepthNormalsPlane) : layers ? MaterialPass::DepthNormalsLayers : MaterialPass::DepthNormals;
    }
    [[nodiscard]] static constexpr bool is_depth_normals(MaterialPass p) noexcept { return p >= MaterialPass::DepthNormals && p <= MaterialPass::DepthNormalsLayersPlane; }
    struct PipelineMakerStop { void operator()(PipelineMaker* maker) const noexcept; };
    rhi::LazyPipelineRequest lazy_pipelines_;
    std::unique_ptr<PipelineMaker, PipelineMakerStop> pipeline_maker_;
    std::unique_ptr<PipelineMaker, PipelineMakerStop> side_lanes_;  // from a picture's first asking to its last
    struct SideLanes;
    bool side_by_side_ = false;
    std::uint32_t side_most_ = 0;
    [[nodiscard]] bool makes_side_by_side() const noexcept { return side_by_side_ && pipeline_maker_ == nullptr && !census_running_; }
    [[nodiscard]] std::unique_ptr<PipelineMaker, PipelineMakerStop> start_lanes(std::int64_t wait_ns, std::int64_t delay_ns, bool checks_follow, std::uint32_t threads);
    void make_side_by_side(std::size_t missing, const std::function<void()>& ask);
    void make_graph_programs(std::vector<std::uint32_t> materials);  // the base form of every graph these name and nobody asked for yet
    std::int64_t worker_wait_ns_ = 0, worker_delay_ns_ = 0;  // as set_threaded_pipelines was given them, for restart_threaded_pipelines
    bool picture_waits_ = false;
    bool checks_follow_ = false;
    bool view_prepares_ = false;  // a debug view waits for its programs
    void set_view_prepares(bool on);
    [[nodiscard]] std::uint32_t picture_threads() const noexcept;
    // The lit frame's variant once it is known, so a debug view's prepass waits for nothing; else the bucket's own.
    [[nodiscard]] std::uint32_t prepass_variant(const Bucket& b) const;
    std::map<PipelineKey, std::shared_ptr<PipelineJob>> pending_pipelines_;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, std::shared_ptr<PipelineJob>> pending_depth_normals_;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, bool>, std::shared_ptr<PipelineJob>> pending_stage_shadow_;
    std::map<OcclusionKey, std::shared_ptr<PipelineJob>> pending_occlusion_;
    std::map<std::tuple<std::uint32_t, std::uint8_t, bool, bool>, std::shared_ptr<PipelineJob>> pending_skybox_;
    std::map<std::tuple<std::uint32_t, std::uint8_t, bool>, std::shared_ptr<PipelineJob>> pending_background_;
    using StageKey = std::tuple<std::uint32_t, std::uint32_t, StageGroup, MaterialPass>;
    std::map<StageKey, std::shared_ptr<PipelineJob>> pending_stages_;
    void drain_occlusion_pending();
    void drain_view_mode_pending();
    void drain_decal_pending();
    void drain_skin_scatter_pending();
    [[nodiscard]] bool env_bake_pipelines_ready() const;
    [[nodiscard]] bool stages_in_making(std::uint32_t program, std::uint32_t variant, StageGroup debug_group = kPassStages, MaterialPass pass = MaterialPass::Forward) const;
    // Through the worker while it runs and a frame warms its pipelines, else at once; an empty handle while `pending` is in the making.
    [[nodiscard]] rhi::PipelineHandle make_pipeline(const rhi::GraphicsPipelineDesc& desc, std::string_view cause, std::shared_ptr<PipelineJob>& pending, std::string_view census_group = {});
    [[nodiscard]] static bool finish_pending_job(const std::shared_ptr<PipelineJob>& job, rhi::PipelineHandle& out) noexcept;
    [[nodiscard]] const std::string& census_material_group(std::uint32_t program);
    [[nodiscard]] bool census_holds(std::string_view group) const;
    [[nodiscard]] rhi::PipelineHandle create_on_frame(const rhi::GraphicsPipelineDesc& desc, std::string_view cause);  // a refusal is kept in failed_pipelines_
    std::vector<std::string> failed_pipelines_;
    std::vector<std::shared_ptr<PipelineJob>> census_pipelines_;  // listed by the running census, the driver's objects not made yet
    bool census_list_only_ = false, census_gives_back_ = false;
    void make_listed_pipelines();  // makes them on job threads, a refusal is kept in failed_pipelines_; a list_only census drops them, an ended one the rest
    [[nodiscard]] bool census_goes_on(std::size_t ended = 0);  // asks the running census's report, which gets `ended`; its first no stands
    std::string refused_pipelines_;
    // What a camera bucket and the shadow buckets of its renderers share: material, vertex layout and mirroring.
    struct CasterId {
        std::uint32_t material = 0, layout = 0;
        bool flipped = false;
        auto operator<=>(const CasterId&) const = default;
    };
    // A caster whose forward pipeline the device refused and that no bucket draws (sorted): its drawn renderers cast no shadow.
    struct RefusedCaster { CasterId id; std::string key, shader; std::uint32_t variant = 0; };
    std::vector<RefusedCaster> refused_casters_;
    std::set<std::string> refusals_warned_;  // material key and pipeline cause, so a refusal warns once
    [[nodiscard]] Bucket group_bucket(const CasterId& id, const GpuMaterial& rec, const RenderSettings& settings);
    [[nodiscard]] bool group_program_ready(const CasterId& id, const RenderSettings& settings);
    [[nodiscard]] bool group_stand_in_ready(const CasterId& id, const RenderSettings& settings);  // its plain surface's
    [[nodiscard]] bool caster_refused(const CasterId& id) const noexcept;
    [[nodiscard]] bool refusal_holds(const RefusedCaster& r) const noexcept;
    // This frame's casters the shadow views skip (sorted): a forward pipeline in the making, or refused this frame, and no bucket drawn.
    std::vector<CasterId> forward_skip_;
    [[nodiscard]] bool forward_skipped(const Bucket& b) const noexcept { return !forward_skip_.empty() && std::binary_search(forward_skip_.begin(), forward_skip_.end(), CasterId{b.material, b.layout, b.flipped}); }
    // A forward pipeline in the making whose caster was skipped: the boxes it was skipped in draw again once it is made, refused or no longer asked.
    struct OwedForward { PipelineKey key; CasterId id; std::vector<local_shadows::Box> boxes; bool whole = false, asked = false; };
    std::vector<CasterId> shadow_skipped_ids_;  // casters a shadow pipeline in the making skipped since the last arrival
    void skipped_by_shadow(const CasterId& id) { if (std::find(shadow_skipped_ids_.begin(), shadow_skipped_ids_.end(), id) == shadow_skipped_ids_.end()) shadow_skipped_ids_.push_back(id); }
    std::vector<OwedForward> forward_owed_;
    std::vector<local_shadows::Box> owed_boxes_;  // of the arrivals, for the frame camera's next caster observation
    bool owed_whole_ = false;
    void settle_forward_casters(std::span<const std::pair<CasterId, PipelineKey>> drawn_ids, std::span<const std::pair<CasterId, PipelineKey>> pending, std::span<const std::pair<CasterId, PipelineKey>> refused);
    [[nodiscard]] bool job_done(const PipelineJob& job) const;
    // A fragment stage outside the material programs, made by the worker: true once `out` holds it or `error` says why not
    [[nodiscard]] bool make_fragment(std::shared_ptr<PipelineJob>& pending, std::string_view file, const std::string& entry, const std::vector<std::string>& defines, std::unique_ptr<Shader>& out, std::string& error);
    [[nodiscard]] bool take_made(std::shared_ptr<PipelineJob>& pending, rhi::PipelineHandle& out);  // true once made: `out` holds it
    [[nodiscard]] bool render_to_half(ecs::World& world, const RenderSettings& settings, std::vector<std::uint16_t>& half, std::string& error);
    [[nodiscard]] PipelineKey pipeline_key(const Bucket& b, std::uint32_t samples, std::uint8_t form, bool ldr = false, bool temporal = false) const;
    [[nodiscard]] bool bucket_needs_color_only(const Bucket& b) const noexcept;
    [[nodiscard]] PipelineKey split_forward_key(const Bucket& b, std::uint32_t samples, bool ldr) const;  // that of a blended bucket in a frame that splits at its opaques
    [[nodiscard]] PipelineKey frame_forward_key(const Bucket& b, std::uint32_t samples) const;  // the key this frame's warm-up makes for the bucket's forward draw
    [[nodiscard]] bool keeps_former_form(Bucket& b, PipelineKey& key, bool without_split, bool shade_once);
    void keep_ground_pair(Bucket& b, PipelineKey& key, std::uint32_t samples);
    // The settings every pipeline is keyed by, held together (held_settings.cpp).
    struct KeyedSettings {
        std::uint32_t msaa = 0, shadow_filter = 0, debug_view = 0, impostor_march_steps = 0;
        AaMethod aa_method = AaMethod::None;
        UpscalerBackend upscaler = UpscalerBackend::None;
        ShEvaluation sh_evaluation = ShEvaluation::Auto;
        AdditionalLights additional_lights = AdditionalLights::PerPixel;
        bool scene_hdr = false, reflection_probe_blending = false, low_forms = false, impostor_blend = false, impostor_parallax = false, shadow_straight_edges = false;
        bool depth_equal = false, depth_normals_prepass = false, prepass_depth = false;
        bool stencil = false;  // the scene target's, of the renderer and not of a view
        bool operator==(const KeyedSettings&) const = default;
        [[nodiscard]] static KeyedSettings of(const RenderSettings& s) noexcept;
        void apply(RenderSettings& s) const noexcept;
    };
    // Scale changes alone need no new material pipelines.
    struct FrameScale {
        UpscalerMode mode;
        float render, reference;
        RenderScaleFilter filter;
        static FrameScale of(const RenderSettings& s) noexcept { return {s.upscaler_mode, s.render_scale, s.reference_fsr_scale, s.render_scale_filter}; }
        void apply(RenderSettings& s) const noexcept { s.upscaler_mode = mode; s.render_scale = render; s.reference_fsr_scale = reference; s.render_scale_filter = filter; }
    };
    // What picks a program and is held for no frame: a change turns it with its first frame.
    struct TurnedSettings {
        bool shadows = true, sun_visibility = false, local_visibility = false, sky_visibility = false, dynamic_gi = false;
        bool post = true, post_effects = true, auto_exposure = true, requires_depth_texture = false, requires_opaque_texture = false, rain_wetness = true, water_wet_banks = true;
        bool terrain = true;
        TerrainSample terrain_sample = TerrainSample::Full;
        bool terrain_layers = true, terrain_lod = true, terrain_stochastic = true, terrain_relief = false;
        GiBounce gi_bounce = GiBounce::Off;
        SceneClipmapTier scene_clipmap = SceneClipmapTier::High;
        ReflectionsTier reflections = ReflectionsTier::Off;
        FinalGather final_gather = FinalGather::Off;
        ShadowPenumbraTier shadow_penumbra = ShadowPenumbraTier::High;
        SkinScatterTier skin_scatter = SkinScatterTier::High;
        WaterWeatherTier water_weather_tier = WaterWeatherTier::Auto;
        AaTemporalQuality aa_temporal_quality = AaTemporalQuality::High;
        ExposureMeteringMode exposure_metering = ExposureMeteringMode::Histogram;
        float reflections_strength = 1, reflections_roughness = 0.6f, terrain_relief_distance = 48, terrain_relief_step = 0.016f;
        std::uint32_t terrain_relief_detail = 1;
        bool operator==(const TurnedSettings&) const = default;
        [[nodiscard]] static TurnedSettings of(const RenderSettings& s) noexcept;
        void apply(RenderSettings& s) const noexcept;
    };
    struct NextSettings {
        KeyedSettings keyed;
        FrameScale scale{};
        std::optional<TurnedSettings> turned{};  // of a change the caller commits; one set directly has them in its frames already
        std::int64_t since = 0;
        std::uint32_t missing = 0;  // of the frame that asked last
        std::uint32_t frame = 0;    // the frame that asked last
        bool asked = false, committer = false, late = false;
        void set_scale(const RenderSettings& s) noexcept {
            const FrameScale target = FrameScale::of(s);
            if (scale.mode != target.mode || scale.filter != target.filter || (scale.render < 1) != (target.render < 1)) asked = false;
            scale = target;
        }
        void set_turned(const RenderSettings& s) noexcept {
            const TurnedSettings target = TurnedSettings::of(s);
            if (turned != target) asked = false;
            turned = target;
        }
    };
    // A view's Camera.msaa, held as the settings are.
    struct ViewSamples { std::uint32_t drawn = 0, next = 0, missing = 0, frame = 0; std::int64_t since = 0; bool asked = false; };
    // What the frame would draw with under other settings: the targets its passes would ask.
    struct NextFrame { bool wants_depth = false, depth = false, velocity = false, split = false; };
    std::optional<KeyedSettings> drawn_settings_;
    FrameScale drawn_scale_{};
    std::optional<TurnedSettings> drawn_turned_;  // of the last frame
    std::optional<NextSettings> next_settings_;
    // Views that draw in turn, each with settings of its own: what the last frames drew and what other views wait for.
    struct TurnSettings { KeyedSettings keyed; std::uint32_t frame = 0; };
    std::vector<TurnSettings> turn_settings_;
    std::vector<NextSettings> other_next_settings_;
    bool asks_next_settings_ = false;  // this frame's view waits for next_settings_
    std::map<std::uint64_t, ViewSamples> view_samples_;
    std::int64_t settings_wait_ns_ = kSettingsWaitNs;
    std::int64_t scale_since_ = 0;  // since when a change waits for the pass of a smaller picture; 0: none does
    std::shared_ptr<jobs::Counter> scale_job_;  // that pass in the making on a job
    [[nodiscard]] bool next_scale_ready(const RenderSettings& next);
    bool settings_held_ = false;  // this frame's settings went through hold_settings
    [[nodiscard]] KeyedSettings keyed_settings(const RenderSettings& s) const noexcept;
    void drop_next_settings() noexcept;
    void turn_to_next_settings(const KeyedSettings& want, const RenderSettings& settings, bool committer);
    [[nodiscard]] bool next_settings_done();
    [[nodiscard]] RenderSettings hold_settings(const RenderSettings& settings);
    [[nodiscard]] RenderSettings frame_settings(ecs::World& world, const RenderSettings& asked);
    std::uint32_t hold_view_samples(const RenderSettings& settings);  // the msaa the view's camera asks; 0 with nothing to ask ahead
    [[nodiscard]] RenderSettings next_frame_settings(const RenderSettings& settings) const;  // this frame's with what the change turns
    void ask_next_settings(const RenderSettings& settings, const RenderSettings& target, std::uint32_t camera_msaa, std::uint32_t samples, const NextFrame& frame);
    // whether the frames of `next` read what a pass before them resolved; its program is asked, one in the making counts into `missing`
    [[nodiscard]] bool next_reads_visibility(const RenderSettings& settings, const RenderSettings& next, std::uint32_t samples, std::uint32_t& missing);
    [[nodiscard]] bool main_light_shadowed() const noexcept;  // the frame's shadow maps hold the main light's
    [[nodiscard]] DecalTechnique next_decal_technique(const RenderSettings& next) const noexcept;  // of the decals in this frame's picture
    [[nodiscard]] bool decals_read_depth(const RenderSettings& s) const noexcept;  // the decals in the picture draw in Screen Space under `s`
    [[nodiscard]] bool decals_between(const RenderSettings& s) const noexcept;     // they draw between the opaques and the transparents
    [[nodiscard]] bool decals_emit() const noexcept;                               // one of them gives light of its own
    [[nodiscard]] static bool takes_decal_buffers(std::uint32_t program, std::uint32_t variant, bool transparent) noexcept;
    std::int64_t exchange_frame_wait(std::int64_t left_ns);  // what is left of the frame's wait for the worker
    void restart_threaded_pipelines() { set_threaded_pipelines(true, worker_wait_ns_, worker_delay_ns_); }  // after a stop within a frame
    [[nodiscard]] std::uint32_t ask_decal_pipelines(const RenderSettings& next, std::uint32_t samples);  // of the frame's decal draws; how many are not made
    [[nodiscard]] bool skin_scatter_in_making(std::uint32_t samples) const;
    [[nodiscard]] bool depth_normals_in_making(const DepthNormalsKey& key) const;
    [[nodiscard]] bool forward_made(const Bucket& b, const PipelineKey& key) const;  // a sprite mask's event needs its pair's pipeline too
    bool stand_ins_ = false, asks_stand_in_ = false;  // asks_stand_in_: make_pipeline hands what it is asked to the stand-ins' own thread
    bool asks_together_ = false;  // submit all the forms of a draw without spending the frame's wait on one
    [[nodiscard]] std::uint32_t stand_in_program(const Bucket& b, bool caster = false) const noexcept;  // kMaterialPrograms: none stands for it
    static void take_stand_in(Bucket& b, std::uint32_t program);
    // the material programs (material_passes.cpp): vertex, forward and depth-normals stages and their parameter slots
    struct MaterialProgram;
    struct MaterialStages;
    struct ShadowStages;
    struct StageRequest;
    struct StageCache;
    struct MaterialStagesOut;  // a variant's stages as the worker or the frame made them, with what failed
    struct StageSource;  // a program's row and source file, as a stage job carries them to the worker
    struct StageWork;    // one stage of a variant as a thread made it
    [[nodiscard]] StageSource stage_source(std::uint32_t program) const;
    [[nodiscard]] static bool build_stages(rhi::Device& device, const StageSource& source, std::uint32_t variant, MaterialStagesOut& out, StageGroup debug_group = 0, const StageCache* hits = nullptr);
    [[nodiscard]] bool request_stages(const StageKey& key, const std::string& cause, MaterialStagesOut& out, MaterialPass first_pass = MaterialPass::Forward);
    void merge_made_stages(MaterialStagesOut& out);
    void install_shadow_stages(std::uint32_t program, std::uint32_t shadow_variant, MaterialStagesOut& built);
    [[nodiscard]] const ShadowStages* drawn_shadow_stages(std::uint32_t program, std::uint32_t variant) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const ShadowStages* shadow_stages(std::uint32_t program, std::uint32_t variant) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool made_in_frame(const PipelineJob& job, bool next);
    void wait_made(const PipelineJob& job);
    static constexpr std::uint8_t kEqualNone = 0, kEqualCoverage = 1, kEqualShade = 2, kEqualDepth = 3;  // PipelineKey::depth_equal
    [[nodiscard]] StageGroup stage_group(std::uint32_t program, std::uint32_t variant, bool transparent, const RenderSettings& settings, std::uint32_t samples) const noexcept;  // Bucket::debug_group
    [[nodiscard]] StageGroup start_group(std::uint32_t program) const noexcept;  // of the programs made before a scene is known: the one with the lookup
    // Whether a forward pass of these samples takes the programs with covered inputs: a game of the temporal method keeps the one form its screen draws with.
    [[nodiscard]] bool covered_inputs(const RenderSettings& settings, std::uint32_t samples) const noexcept;
    // Whether the frame has no scene clipmap: its forward programs hold no lookup then.
    [[nodiscard]] bool no_clipmap(const RenderSettings& settings) const noexcept;
    [[nodiscard]] StageGroup world_light_stages() const noexcept;  // what the lights and planar probes of the world let a forward fragment leave out
    [[nodiscard]] StageGroup light_stages(const RenderSettings& settings) const noexcept;  // the light form a frame or the running census asks
    [[nodiscard]] StageGroup penumbra_stage(const RenderSettings& settings) const noexcept;
    void list_light_forms(std::span<const StageGroup> forms) noexcept;
    void make_fuller_first(std::uint32_t samples, bool shade_once);  // the frame's buckets, by fuller_first_
    [[nodiscard]] StageGroup form_of(std::uint32_t program, std::uint32_t variant, StageGroup asked) const noexcept;  // what the variant has a form of
    void settle_frame_forms(const RenderSettings& settings);
    [[nodiscard]] std::uint32_t screen_samples(const ExtractedCamera& screen) const noexcept;  // those its last frame drew with, a camera not drawn yet those it asks
    [[nodiscard]] bool program_reads_covered(std::uint32_t program) const noexcept;
    [[nodiscard]] StageGroup pass_group(std::uint32_t program, std::uint32_t variant) const noexcept;  // what kPassStages stands for
    [[nodiscard]] static MaterialPass forward_pass_of(const PipelineKey& key) noexcept { return key.depth_equal == kEqualCoverage ? MaterialPass::ForwardCoverage : forward_pass_of(key.aux, key.ldr); }
    [[nodiscard]] bool cutouts_shade_once(const RenderSettings& settings, std::uint32_t samples) const;  // the device and the settings let cutouts test Equal against a depth written before
    [[nodiscard]] std::uint8_t equal_pass(const Bucket& b, std::uint32_t samples) const;
    [[nodiscard]] MaterialPrograms forward_program(const PipelineKey& key, bool ask = true);
    [[nodiscard]] MaterialPrograms equal_programs(const PipelineKey& key, std::uint8_t pass, bool ask = true);
    [[nodiscard]] bool bucket_is_cutout(const Bucket& b) const;  // an opaque alpha-clipped mesh or vegetation draw of default depth state
    [[nodiscard]] bool bucket_is_solid(const Bucket& b) const;   // one that no fragment cuts
    [[nodiscard]] bool material_is_solid(std::uint32_t program, std::uint32_t variant, const GpuMaterial& rec, std::uint32_t render_state) const;  // the same by the material and the variant alone
    [[nodiscard]] bool material_is_cutout(std::uint32_t program, const GpuMaterial& rec, std::uint32_t render_state) const;  // the same by the material alone
    void make_next(PipelineJob& job);  // ahead of the jobs no thread took
    // What the view's draws wait for, each with its size on screen: made ahead of the rest, the largest first.
    void make_largest_first(std::vector<std::pair<float, PipelineKey>>& waits);
    [[nodiscard]] const PipelineJob* forward_job(const PipelineKey& key) const;  // its pipeline in the making, else the stages it needs
    [[nodiscard]] float bucket_view_size(const Bucket& b, bool first);  // of its largest instance in the view, squared; for comparing only; `first`: of the frame
    static constexpr std::uint8_t kFormColor = 0, kFormMotion = 1, kFormDepth = 2;  // a forward pass's targets (PipelineKey::aux)
    static constexpr std::array<std::uint8_t, 3> kFormsByTargets{kFormColor, kFormDepth, kFormMotion};  // each holds the targets of those before it
    [[nodiscard]] static constexpr int form_width(std::uint8_t form) noexcept { return form == kFormColor ? 0 : form == kFormDepth ? 1 : 2; }
    [[nodiscard]] static MaterialPass forward_pass_of(std::uint8_t form, bool ldr = false) noexcept { return ldr ? MaterialPass::ForwardLdr : form == kFormMotion ? MaterialPass::ForwardMotion : form == kFormDepth ? MaterialPass::ForwardDepth : MaterialPass::Forward; }
    void init_material_slots();
    [[nodiscard]] bool init_material_programs(std::string& error);
    [[nodiscard]] MaterialStages* material_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group = kPassStages, MaterialPass first_pass = MaterialPass::Forward) JAGE_LIFETIMEBOUND;  // compiles a variant on first use (before recording)
    // The stages a built variant draws with: its own, or the every-path stages it fell back to; null when it has none.
    [[nodiscard]] const MaterialStages* drawn_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group = kPassStages) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] MaterialStages* drawn_stages(std::uint32_t program, std::uint32_t variant, StageGroup debug_group = kPassStages) noexcept JAGE_LIFETIMEBOUND;
    std::size_t census_stages_ = 0;  // stages asked by the running census
    bool census_batching_ = false;
    bool census_collecting_ = false;  // view_requests: asks are taken, nothing is compiled or built
    bool census_running_ = false;
    bool census_prepass_plane_ = false;
    std::map<std::uint32_t, std::string> census_groups_;  // program -> its material pipelines' record group
    std::string census_feature_;  // the components of the census set that runs, joined
    std::map<std::uint64_t, std::string> census_only_materials_;  // a census set's materials, by id, with its components
    std::map<std::uint32_t, std::string> census_feature_programs_;  // a program only census sets' materials draw with -> their components
    std::set<std::uint32_t> census_content_programs_;  // programs the game's own materials draw with
    ShaderCensus census_content_;
    std::vector<shaders::CompileRequest> census_queue_;
    shaders::AskedOnce census_asked_;  // the running census's: most of its materials share their stages
    const CensusReport* census_report_ = nullptr;  // the running census's
    bool census_stopped_ = false;
    bool census_over_ = false, census_naming_ = false;  // name_census_forms runs: a graph's program is known and not compiled
    std::vector<CensusForm> census_forms_;
    std::vector<std::string> census_named_graphs_;  // whose programs the naming made without a compile
    void collect_post_init_shaders(std::vector<shaders::CompileRequest>& out) const;
    void collect_material_init_shaders(std::vector<shaders::CompileRequest>& out) const;
    void collect_decal_init_shaders(std::vector<shaders::CompileRequest>& out) const;
    void ask_skinning();  // the skinning compute stage and the skinned velocity stages (skinning.cpp)
    void ensure_skinning_pipelines();
    void bind_material_program(rhi::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, rhi::BufferHandle materials, StageGroup debug_group = kPassStages, std::uint64_t store_offset = 0, bool store_only = false, rhi::BufferHandle camera_override = {}) const;
    struct MaterialBuffers { rhi::BufferHandle camera, instances, materials, lights, clusters, shadows, probes, cluster_probes, water, graph_properties, graph_globals; std::uint64_t store_offset = 0; bool store_only = false; };
    void bind_material_buffers(rhi::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, const MaterialBuffers& buffers, StageGroup debug_group = kPassStages) const;
    // A material draw's pipeline into an RGBA16F premultiplied texture: no depth, the material's colour factors with premultiplied alpha.
    [[nodiscard]] rhi::PipelineHandle target_pipeline(const Bucket& b, bool full_screen, rhi::Format format);
    std::map<std::pair<PipelineKey, std::pair<bool, rhi::Format>>, rhi::PipelineHandle> target_pipelines_;
    // The fragment stage a pass draws a variant with; the motion pass takes the plain one where its own did not build.
    [[nodiscard]] static const Shader* stage_of(const MaterialStages& st, MaterialPass pass) noexcept;
    [[nodiscard]] static const Shader* vertex_of(const MaterialStages& st, MaterialPass pass) noexcept;
    [[nodiscard]] bool fragment_ready(std::uint32_t program, MaterialStages& stages, MaterialPass pass);
    // Lit's per-draw material record in the low profile (`gMaterial`): the material's slot of the constant buffer
    void bind_material_record(rhi::CommandList& list, std::uint32_t program, std::uint32_t variant, MaterialPass pass, std::uint32_t material, StageGroup debug_group = kPassStages) const;
    rhi::BufferHandle material_constants_;  // MaterialStore::constant_buffer of the frame (uploaded before recording)
    rhi::BindingKind record_kind_ = rhi::BindingKind::StorageBuffer;  // how the shaders read the light records (common.slang); the shadow-view records are a storage buffer in every profile
    // programs_: the kMaterialPrograms library programs, then one per shader graph shader name ("ShaderGraph:<hash>")
    std::vector<std::unique_ptr<MaterialProgram>> programs_;
    std::unique_ptr<StageCache> stage_cache_;
    std::map<std::string, std::uint32_t, std::less<>> graph_programs_;
    std::uint64_t graph_remaps_ = 0;
    std::vector<std::string> left_out_graphs_;
    void leave_graph_out(const std::string& shader);
    [[nodiscard]] std::uint32_t material_program(std::string_view shader);
    // A graph program no material names any more goes at a frame start: its slot stays empty, no index moves or is used again.
    void retire_graph_programs();
    void retire_graph_program(std::uint32_t program);
    void settle_retired_programs();  // the worker's jobs of a retired program once made, its stages once no queued job reads them
    void occlusion_retire_program(std::uint32_t program);
    void view_modes_retire_program(std::uint32_t program);
    struct RetiredStages { std::vector<std::shared_ptr<Shader>> stages; const PipelineMaker* maker = nullptr; std::uint64_t asked = 0; };
    std::vector<RetiredStages> retired_stages_;
    std::vector<std::shared_ptr<PipelineJob>> retired_jobs_;
    std::uint64_t graph_departures_seen_ = 0;
    std::uint64_t graph_programs_retired_ = 0;
    [[nodiscard]] std::uint32_t program_requirements(std::uint32_t program) const noexcept;
    void order_bucket(Bucket& b) const noexcept;  // its program, mesh and material order keys, the same whichever arrived first
    rhi::BufferHandle graph_property_buffer_, graph_global_buffer_;
    static constexpr std::uint32_t kNoGraphInstanceBase = 0xFFFFFFFFu;
    std::uint32_t graph_instance_base_ = kNoGraphInstanceBase;  // first float4 slot of per-instance graph overrides in graph_property_buffer_ (kNoGraphInstanceBase = none)
    [[nodiscard]] rhi::BufferHandle prepare_graph_property_buffer();
    bool low_graph_copies_warned_ = false;
    bool unblended_mirror_warned_ = false;
    // JAGE/Water's frame globals, the zero vertex stream, the shadow pipelines of programs with stages of their own
    void prepare_water();
    void prepare_zero_stream();
    [[nodiscard]] rhi::PipelineHandle stage_shadow_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout = 0, bool flipped = false);  // every program with shadow stages of its own
    // The vertex input of a program's attributes for a mesh layout: a packed mesh's own offsets and formats, the default vertex for the rest.
    struct VertexInput { std::vector<rhi::VertexAttribute> attributes; std::vector<rhi::VertexBufferLayout> buffers; std::uint32_t default_slot = 0; };
    [[nodiscard]] VertexInput vertex_input(std::span<const rhi::VertexAttribute> attributes, std::uint32_t extra_stride, std::uint32_t layout) const;
    void bind_mesh_streams(rhi::CommandList& list, const Bucket& b, const GpuLod& lod) const;  // the vertex, extra and default streams and the index buffer
    void bind_draw_buffer(rhi::CommandList& list, const Bucket& b, MaterialPass pass) const;      // an indirect draw's buffer
    void append_draws();  // after extraction: the queued draws as instances
    void add_indirect_buckets(const RenderSettings& settings, const Frustum& frustum, const Mat4& view, std::uint32_t lit_frame);
    struct QueuedIndirect;
    // What an indirect draw resolves to this frame; false when it cannot draw (reported once per reason).
    struct IndirectTarget { std::uint32_t mesh = 0, material = 0, program = 0, stride_words = 0, elements = 0, graph_override = 0; const GpuMaterial* record = nullptr; rhi::BufferHandle buffer; };
    [[nodiscard]] bool resolve_indirect(const QueuedIndirect& d, IndirectTarget& out);
    // One bucket per command behind one instance record; `args` also writes the indirect arguments (the shadow views' buckets).
    void emit_indirect(const QueuedIndirect& d, const IndirectTarget& t, const Bucket& proto, std::vector<Bucket>& out, bool args, const std::function<bool(const DrawBounds&)>& visible);
    struct QueuedDraw { DrawParams params; std::uint32_t first = 0, count = 0; };  // its worlds and user values in draw_worlds_ and draw_values_
    std::vector<QueuedDraw> draws_;
    std::vector<Mat4> draw_worlds_;
    std::vector<std::uint32_t> draw_values_;
    struct QueuedIndirect { DrawParams params; std::uint64_t buffer = 0; Mat4 world; std::uint32_t first = 0, count = 0; bool bounds = false; };  // commands in indirect_commands_, their bounds beside them
    friend struct PresentationDraws;
    bool keep_indirect_queue_ = false;
    std::vector<QueuedIndirect> presented_indirect_;
    std::vector<IndirectCommand> presented_commands_;
    std::vector<DrawBounds> presented_bounds_;
    void exchange_indirect_queue();
    void recycle_indirect_queue();
    std::vector<QueuedIndirect> indirect_draws_;
    bool draw_waits(const DrawParams& params, const Mat4& at);  // while assets are awaited: its mesh or material is not in
    std::vector<IndirectCommand> indirect_commands_;
    std::vector<DrawBounds> indirect_bounds_;  // one per command, read where QueuedIndirect::bounds
    std::vector<QueuedIndirect> frame_indirect_draws_;  // this frame's, relative to the render origin (the queue keeps the world's)
    std::vector<std::uint32_t> frame_indirect_slots_;   // per queued draw its transient record this frame (0xFFFFFFFF: none yet)
    std::vector<std::uint32_t> presented_index_;        // this frame's extracted instances with a presented world
    std::vector<std::uint64_t> store_presented_serials_; // the chunks the last update wrote presented worlds into
    std::vector<std::uint32_t> store_capture_moved_;     // slots a probe capture moved since the last frame update
    struct StorePending { std::uint64_t frame = 0; std::vector<std::array<std::uint32_t, 2>> runs; bool all = false; std::uint32_t transient_from = 0; std::shared_ptr<std::atomic<bool>> done; };
    void recover_store_uploads(std::size_t from);        // the pending uploads from `from` on whose pass never ran are written again
    std::vector<StorePending> store_pending_;            // this and the last frame's uploads, until their graph pass ran
public:
    // Shader graph programs (manual 15, "Graph programs"): the live ones, their pipelines of the material passes, the stages the
    // renderer caches for all programs, the programs retired since the renderer was made, and what of those still waits for the worker.
    struct GraphProgramCounts { std::size_t programs = 0, pipelines = 0, cached_stages = 0, waiting = 0; std::uint64_t retired = 0; };
    [[nodiscard]] GraphProgramCounts graph_program_counts() const;
    struct StoreLayout { std::uint64_t list_offset = 0, list_bytes = 0, record_offset = 0, buffer_bytes = 0; };
    [[nodiscard]] StoreLayout store_layout() const noexcept;  // where the device buffer keeps the camera's lists and the records
    [[nodiscard]] std::uint64_t store_reach() const noexcept;  // bytes of the store a draw may read: the binding range, at most 4 GiB less one
    // The last frame's lists as the cull stage made them, the GPU's read back: per view and key its count, index count and entries; called before the next frame begins.
    [[nodiscard]] bool cull_lists(std::vector<std::uint32_t>& out, std::string& error);
    // A listed slot's smallest relative margins in the last frame, in double: to a frustum, split or receiver plane, and to a LOD threshold.
    struct CullMargins { double plane = 1e300, lod = 1e300; bool known = false; };
    [[nodiscard]] CullMargins cull_margins(std::uint32_t view, std::uint32_t slot) const;  // view 0 the camera, v + 1 shadow view v
    // The GPU cull stage's kernels exist on this renderer: built by the first frame that took the GPU stage (manual 15, "Cull stage").
    [[nodiscard]] bool gpu_cull_built() const noexcept;
private:
    std::vector<DrawBounds> frame_indirect_bounds_;
    struct DrawWrite { std::size_t offset = 0; std::vector<std::uint8_t> bytes; };
    struct DrawBufferSlot {
        std::string name;
        std::uint32_t count = 0, stride = 0;
        rhi::BufferHandle buffer;
        bool device_local = false;
        std::vector<DrawWrite> writes;
        void stage(std::size_t offset, std::span<const std::uint8_t> bytes);
    };
    struct DrawUpload {
        rhi::BufferHandle source;
        rhi::CommandList* list = nullptr;
        std::uint64_t size = 0, fence = 0, last_full = 0, frame = 0;
    };
    struct DrawCopy { DrawBufferSlot* slot; std::size_t offset; std::span<const std::uint8_t> bytes; };
    std::uint64_t draw_upload_serial_ = 0;
    std::vector<DrawUpload> draw_uploads_;
    std::vector<DrawBufferSlot*> pending_draw_buffers_;
    DrawUpload* draw_upload(std::uint64_t bytes);
    bool submit_draw_upload(std::span<const DrawCopy> copies, std::size_t bytes);
    std::map<std::uint64_t, DrawBufferSlot> draw_buffers_;
    rhi::BufferHandle default_vertex_, default_draw_buffer_;
    bool warming_ = false;  // record_frame builds the frame's pipelines
    std::atomic<std::uint32_t> late_pipelines_{0};
    void count_pipeline_build() noexcept { if (!warming_) late_pipelines_.fetch_add(1, std::memory_order_relaxed); }
    std::uint32_t indirect_warned_ = 0;
    // far-field proxies: the uploaded proxies, the cells on a dense grid, the shared material
    struct HlodProxyEntry { std::string set; std::uint32_t mesh = 0; std::uint64_t mesh_key = 0; std::uint32_t cell = 0, members = 0, layers = 0; bool casts = false; bool receive_shadows = true; std::vector<std::uint64_t> member_ids; };
    struct HlodCell { std::int32_t x = 0, z = 0; std::uint32_t frame = 0; float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0}; std::uint32_t members = 0, parts = 0; std::vector<std::uint32_t> proxies; HlodState state = HlodState::Sources; float fade = 0, distance = 0; bool warned = false; };
    std::vector<HlodProxyEntry> hlod_proxies_;
    std::vector<HlodCell> hlod_cells_;
    // the bakes' frames: each set follows its own, and each frame's cells have a grid of their own
    struct HlodFrame {
        bool authored = false, refused = false, warned = false;  // refused: no authored frame in a world with a SceneOrigin
        double ecef[3]{};
        Mat4 world{};  // the bake's coordinates into the scene's
        core::geo::Mat3d to_bake{};
        core::Vec3d to_bake_offset{};
        std::vector<std::int32_t> grid;  // cell index per grid slot, -1 none
        std::int32_t grid_x = 0, grid_z = 0, grid_w = 0, grid_h = 0;
    };
    std::vector<HlodFrame> hlod_frames_;
    float hlod_cell_size_ = 0;
    std::uint32_t hlod_material_ = 0;
    std::uint64_t hlod_serial_ = 0;
    bool hlod_frames_dirty_ = false, hlod_has_origin_ = false;
    core::Vec3d hlod_origin_{};  // the SceneOrigin the frames' maps are for
    scene::WorldSpace hlod_space_ = scene::WorldSpace::Geodetic;
    std::vector<std::pair<std::uint64_t, std::int32_t>> hlod_member_cell_;  // member stable id to each cell naming it, ascending
    std::vector<std::int8_t> hlod_member_materials_;  // per material store index this frame: -1 unknown, 0 no, 1 a member's
    // streamed sets: by key, the frame thread's states and the ones not applied yet, the proxies drawn as prepared instances
    struct StreamedHlodSet { std::vector<std::uint32_t> meshes; std::vector<std::uint64_t> mesh_keys; std::vector<ExtractedInstance> instances; std::uint64_t bytes = 0, triangles = 0; bool sources = false; std::uint32_t frame = 0; };
    std::map<std::string, StreamedHlodSet, std::less<>> streamed_sets_;
    std::map<std::string, bool, std::less<>> streamed_sources_;
    std::vector<std::pair<std::string, bool>> streamed_pending_;
    std::vector<ExtractedInstance> streamed_shown_;
    bool streamed_changed_ = false;
    std::uint32_t streamed_shown_sets_ = 0;
    std::uint64_t streamed_bytes_ = 0;
    std::int64_t hlod_begin_ns_ = 0;
    [[nodiscard]] bool ensure_hlod_material(std::string& error);
    [[nodiscard]] std::uint32_t hlod_frame(bool authored, const double ecef[3]);  // the frame's index, added when new
    void prune_hlod_frames();  // drops the frames no set holds
    void place_hlod_frames();  // every frame's maps for the scene's current origin
    void list_streamed_hlod();
    void apply_streamed_hlod();  // the frame start: pending states applied, the drawn proxies listed again when anything changed
    void rebuild_hlod_cells();
    void append_hlod_proxies();  // after extraction: each instance's cell, the member parts per cell, a live proxy per cell as an instance
    [[nodiscard]] std::int32_t hlod_cell_of_instance(const ExtractedInstance& e) const;  // -1: no cell
    void update_hlod_states(const RenderSettings& settings);  // the frame camera's view of each cell
    // false: the instance is not drawn for this camera (a source of a proxy cell, a proxy of a source cell); `fade` the cross-fade share
    [[nodiscard]] bool hlod_shows(const ExtractedInstance& e, float& fade) const noexcept;
    // hlod_shows for extracted instance `i`, false as well when the vegetation density leaves its plant out
    [[nodiscard]] bool instance_shows(std::size_t i, float& fade) const noexcept;
    // impostors: the bound materials by impostor key, the shared quad
    std::unordered_map<std::uint64_t, std::uint32_t> impostor_binding_;
    ImpostorSpheres impostor_spheres_;
    std::uint64_t impostor_serial_ = 0;
    void unbind_impostor(std::uint64_t impostor_key);
    std::uint32_t impostor_mesh_ = 0;
    std::shared_ptr<ImpostorsBeside> impostors_beside_;
    std::unique_ptr<LoaderThreads> loader_threads_;
    // sprites: the bindings the extractor reads, the pages and their blocks, the quad and the built-in material
    struct SpritePage { std::string texture; std::uint64_t block = 0; bool array = false, owns_texture = false; std::uint32_t sprites = 0; };
    void release_sprite_page(std::uint64_t page);
    struct RuntimeSprite {
        std::string texture;                    // the store key it reads
        assets::SpriteRect rect;                // texels from the texture's bottom-left
        std::uint32_t width = 0, height = 0;    // the texture's size its binding holds; 0 while it draws nothing
    };
    std::unordered_map<std::uint64_t, RuntimeSprite> runtime_sprite_pages_;  // create_sprite's: a runtime sprite is its own page and owns no asset
    SpriteBindings sprite_bindings_;
    std::map<std::uint64_t, SpritePage> sprite_pages_;
    std::uint64_t sprite_version_ = 0, runtime_sprite_serial_ = 0;
    bool sprite_assets_ = false;
    void ensure_sprite_assets();
    void report_sprite_rows(const ecs::World& world);
    std::unordered_set<std::uint64_t> sprite_material_warned_;
    std::unordered_set<std::uint64_t> impostor_override_warned_;
    // the transparent order (manual 46): the camera's sprite entries as units, the settings, the unknown layer ids reported per world
    // group: the extract's sorting group (1-based, 0 none); sprite: its row in Extractor::sprites (a mask's range is there)
    struct SpriteUnit { TransparentKey key; std::uint32_t camera_key = 0, layer = 0, group = 0, sprite = 0xFFFFFFFFu; schema::Vec3 point{}; std::array<std::uint32_t, 2> entry{}; };
    std::vector<SpriteUnit> sprite_units_;
    std::vector<std::uint32_t> sprite_slot_row_;
    SpriteSettings sprite_settings_;
    SpriteRunBreak sprite_run_break_ = SpriteRunBreak::None;
    std::uint32_t sprite_draws_ = 0, mask_draws_ = 0;
    bool mask_interactions_ = false;                       // the camera draws a sprite with a mask interaction
    std::unordered_set<std::uint64_t> mask_range_warned_;  // masks of this world reported for an empty or inverted range
    std::uint64_t mask_warned_world_ = 0;
    bool mask_stencil_warned_ = false;                     // once per run: masks without a stencil target
    std::set<std::string, std::less<>> mask_collision_warned_;  // materials reported for sharing the masks' stencil bits
    std::unordered_set<std::uint32_t> sorting_layer_warned_;
    std::uint64_t sorting_layer_warned_world_ = 0;
    void order_transparents(const Mat4& view, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile);
    void cut_sprite_mask_bits();
    [[nodiscard]] float sort_metric(const schema::Vec3& point, const Mat4& view) const noexcept;
    [[nodiscard]] std::uint8_t sort_rank(std::uint32_t layer);
    WaterFrame water_frame_;
    bool water_unsettled_ = false;  // a camera of this frame drew water with WaterFrame::programs_pending
    rhi::BufferHandle water_buffer_, zero_stream_;
    std::uint64_t zero_stream_bytes_ = 0;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, bool>, rhi::PipelineHandle> stage_shadow_pipelines_;  // (program, variant, cull, layout, flipped)
    // decals (decal_pass.cpp): the frame's decal draws, pipelines and the persistent decal buffers
    struct DecalGpu;
    std::unique_ptr<DecalGpu> decal_gpu_;
    bool make_decal_pipeline(int kind, int targets, bool back, std::uint32_t samples, bool depth, bool ldr);  // false while the worker makes it
    std::unique_ptr<DecalMaterialStore> decal_materials_;
    std::map<std::uint64_t, std::uint32_t> decal_material_binding_;
    std::vector<QueuedDecal> queued_decals_;  // the frame's queue: its capacity stays between frames
    const RenderSettings* census_settings_ = nullptr;  // the running census's
    [[nodiscard]] bool init_decals(std::string& error);
    void destroy_decals();
    void rest_decals() noexcept;
    void reset_decal_frame();
    void decal_camera_indices(std::uint32_t out[3]) const noexcept;  // the DBuffer textures Lit reads this frame (0xFFFFFFFF none)
    [[nodiscard]] bool decal_emissive_pass() const noexcept;     // the DBuffer technique's emissive pass runs after the opaques this frame
    void add_decal_emissive_pass(FeatureFrame& frame);
    // screen-space skin scattering (skin.cpp): forward-skin target selection, scatter pass and debug view 29
    struct SkinScatterGpu;
    struct SkinScatterGpuFree { void operator()(SkinScatterGpu*) const noexcept; };
    std::unique_ptr<SkinScatterGpu, SkinScatterGpuFree> skin_scatter_gpu_;
    [[nodiscard]] rhi::Format skin_diffuse_format() const noexcept;
    [[nodiscard]] bool frame_can_split_skin(const RenderSettings& settings, std::uint32_t samples) const noexcept;
    [[nodiscard]] bool bucket_skin_split_eligible(const Bucket& b) const noexcept;
    bool ensure_skin_scatter_gpu(std::uint32_t samples, bool debug);
    void release_skin_scatter();
    void add_skin_scatter_pass(rendergraph::Graph& graph, rendergraph::TextureId color, rendergraph::TextureId prepass_depth, rendergraph::TextureId prepass_normals, rendergraph::TextureId skin_diffuse, rendergraph::TextureId skin_coverage, std::uint32_t samples, std::size_t first_skin, std::size_t end_skin, const RenderSettings& settings);
    void add_skin_debug_pass(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId prepass_depth, rendergraph::TextureId prepass_normals, rendergraph::TextureId skin_diffuse, rendergraph::TextureId skin_coverage, const RenderSettings& settings);
    // the camera background (camera_background.cpp): the first draw of the frame's first forward pass, from the imported camera buffer or the uploaded image
    struct BackgroundDraw {
        bool on = false;
        rhi::TextureHandle external;       // the device's import of the camera buffer, drawn through its conversion
        rendergraph::TextureId target;     // else the uploaded image's target, drawn with `pipeline`
        rhi::PipelineHandle pipeline;
        std::uint32_t sampler = 0;
        std::array<float, 8> uv{};
        bool colour_only = false;  // the frame's form is in the making: a pass of the colour alone draws it
    };
    BackgroundDraw prepare_camera_background(ecs::World& world, rendergraph::Graph& graph, std::uint32_t samples);
    BackgroundDraw deferred_background_;  // a scaled frame's camera image for render_frame's caller
    void draw_camera_background(rendergraph::PassContext& ctx, const BackgroundDraw& bg);
    rhi::PipelineHandle background_pipeline(std::uint32_t samples);
    rhi::PipelineHandle background_pipeline(std::uint32_t samples, std::uint8_t form, bool ldr = false);
    void release_camera_background();
    void prepare_light_scale(ecs::World& world);
    struct BackgroundTarget {
        rhi::TextureHandle texture;
        rhi::ResourceState state = rhi::ResourceState::Common;
        std::uint32_t width = 0, height = 0;
        std::uint64_t image = 0;
        std::uint32_t epoch = 0;
        bool imported = false;  // the device holds imports of this source's buffers
        bool written = false;
        rhi::TextureHandle external;  // the import of the last image
    } background_{};
    std::unique_ptr<Shader> background_vs_, background_fs_;
    std::map<std::tuple<std::uint32_t, std::uint8_t, bool>, rhi::PipelineHandle> background_pipelines_;
    BackgroundStats background_stats_{};
    std::vector<std::uint8_t> background_rgba_;
    [[nodiscard]] bool is_decal_mesh(const ExtractedInstance& e) const noexcept { return decal_material_binding_.contains(e.material_key); }
    std::vector<rendergraph::TextureId> decal_reads_;      // the decal buffers the forward passes read this frame
    std::vector<rendergraph::ResourceUse> light_layer_reads_;  // this camera's arrays of cookies and profiles, for every pass that lights with lamps
    std::vector<rendergraph::ResourceUse> scene_reads_;    // what the forward pass reads to light a surface (clusters, shadow and probe atlases, environment)
    // URP's camera depth and opaque textures for the transparents (material_passes.cpp)
    struct SceneTextures { rendergraph::TextureId depth, opaque, opaque_full; };
    // `opaque_resolved`: the opaques' pass already resolved its colour into this texture, the full opaque copy
    [[nodiscard]] SceneTextures add_scene_copies(FeatureFrame& frame, bool depth, bool opaque, const RenderSettings& settings, rendergraph::TextureId opaque_resolved = {});
    PostProgram* opaque_copy_program_[2] = {nullptr, nullptr};  // bilinear, 4 x 4 box
    PostProgram* blit_premultiply_program_ = nullptr;  // a straight-alpha texture into a render texture, which holds premultiplied alpha
    PostProgram* linear_depth_resolve_program_ = nullptr;  // multisampled R32F linear depth resolve (nearest, farthest or sample 0)
    [[nodiscard]] bool msaa_depth_resolve_supported() const noexcept;
    // terrain base maps, baked once per terrain material
    void prepare_basemap_bakes();
    void add_basemap_bakes(rendergraph::Graph& graph, std::vector<rendergraph::TextureId>& baked);
    std::unique_ptr<Shader> basemap_vs_, basemap_albedo_fs_, basemap_metallic_fs_;
    rhi::LazyPipeline basemap_pipelines_[2];
    [[nodiscard]] rhi::BufferHandle frame_buffer(std::span<const std::uint8_t> bytes, std::uint32_t usage, std::string_view name);
    void build_frame(const RenderSettings& settings);
    void build_shadows(const RenderSettings& settings, const Mat4& view);
    [[nodiscard]] bool dynamic_gi_on(const RenderSettings& settings) const noexcept {
        return !settings.neutral_light && ((extractor_.environment.valid && extractor_.environment.environment.dynamic_gi) || settings.dynamic_gi);
    }
    void resolve_main_light() noexcept;
    void fill_camera_block(const RenderSettings& settings, std::uint32_t sprite_lights, std::uint32_t sprite_edges);
    // this frame's draws without entities as one hash, and whether a prepass draw moves with the shader time (contact shadow change inputs)
    [[nodiscard]] std::uint64_t queued_draws_hash() const noexcept;
    [[nodiscard]] bool prepass_follows_time() const noexcept;
    [[nodiscard]] bool init_post(std::string& error);
    void destroy_post();
    void trim_grading_strips(bool all);
    [[nodiscard]] rendergraph::TextureId grading_lut(FeatureFrame& frame, const PostSettings& ps, const RenderSettings& settings, std::uint32_t lut_h);
    [[nodiscard]] rendergraph::TextureId post_texture(rendergraph::Graph& graph, std::uint32_t width, std::uint32_t height, std::string_view name, rhi::Format format);
    void fullscreen_pass(rendergraph::Graph& graph, std::string name, const char* program, std::vector<rendergraph::TextureId> inputs, rendergraph::TextureId output, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rendergraph::BufferId grading = {}, rendergraph::BufferId curves = {});
    [[nodiscard]] rendergraph::TextureId add_post_passes(struct FeatureFrame& frame, rendergraph::TextureId velocity, rendergraph::TextureId depth, const RenderSettings& settings);
    // exposure.cpp: the frame camera's EV100 before the camera block, the histogram after the forward passes
    [[nodiscard]] bool init_exposure(std::string& error);
    void destroy_exposure();
    void prepare_exposure(ecs::World& world, const RenderSettings& settings);
    [[nodiscard]] double camera_frame_ev100(const RenderSettings& settings) const noexcept;  // the current camera's, once the frame's exposure is resolved
    [[nodiscard]] double probe_frame_ev100(const RenderSettings& settings) const noexcept;  // the frame camera's for a probe's capture, which runs before the frame's exposure is resolved
    void resolve_frame_exposure(ecs::World& world, const RenderSettings& settings);  // before any camera of the frame records
    void resolve_exposure(const Exposure& ex, const RenderSettings& settings);
    void restart_exposure() noexcept;  // reset_exposure without forgetting the last frame's EV100
    void add_exposure_passes(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId depth, const RenderSettings& settings);
    [[nodiscard]] bool exposure_wants_depth(const RenderSettings& settings) const noexcept;
    [[nodiscard]] MeteredExposure exposure_place() const noexcept;  // the frame camera's place
    // Generic shadow caster pipeline key and predicates shared by the shadow pass, cull stage and shader census.
    struct ShadowCasterKey {
        bool clip = false;
        std::uint32_t cull = 0;
        bool packed = false;
        std::uint32_t layout = 0;
        bool flipped = false;
        bool less_equal = false;
        bool operator<(const ShadowCasterKey& o) const noexcept { return std::tie(clip, cull, packed, layout, flipped, less_equal) < std::tie(o.clip, o.cull, o.packed, o.layout, o.flipped, o.less_equal); }
        bool operator==(const ShadowCasterKey& o) const noexcept = default;
    };
    // What a census's make_material_pipelines asks of every material.
    struct CensusPass {
        const RenderSettings& settings;
        const FeatureCensus& scene;
        std::uint32_t lit_frame = 0;
        bool low_profile = false, motion = false, one_sample = false;
        std::vector<std::uint8_t> samples{};
        std::set<std::uint32_t> caster_culls{};
    };
    struct StageShadowKey { std::uint32_t program = 0, variant = 0, cull = 0, layout = 0; bool flipped = false; auto operator<=>(const StageShadowKey&) const noexcept = default; };
    struct CensusKeys { MaterialPassKeys passes; std::vector<StageShadowKey> stage_shadows; std::vector<ShadowCasterKey> shadows; };
    [[nodiscard]] CensusPass census_pass(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, const FeatureCensus& scene, bool motion, bool one_sample) const;
    void each_census_material(const std::function<void(std::uint32_t material, const std::string& shader)>& each) const;
    [[nodiscard]] CensusKeys census_keys(std::uint32_t material, const std::string& shader, const CensusPass& pass);
    void note_census_programs();
    // The forms census() lists for the materials, by key alone: no stage is compiled for them.
    void name_census_forms(std::span<const CensusPass> passes, bool form_motion, bool skip_temporal);
    void settle_named_graphs();  // compiles the programs a naming made without; a graph that does not compile draws with lit.slang
    [[nodiscard]] PipelineKey listed_key(PipelineKey key) const;  // without what its pipeline does not read
    [[nodiscard]] static bool material_casts_shadows(std::uint32_t program, const GpuMaterial& rec) noexcept;
    [[nodiscard]] static bool material_static_shadow_clip(const GpuMaterial& rec) noexcept;
    [[nodiscard]] static bool material_takes_packed_shadow(const GpuMaterial& rec, std::uint32_t layout = 0) noexcept;
    [[nodiscard]] static std::uint32_t shadow_caster_cull(std::uint32_t program, const GpuMaterial& rec) noexcept;
    [[nodiscard]] static ShadowCasterKey generic_shadow_key(const Bucket& b, const GpuLod& lod, const GpuMaterial* rec) noexcept;
    [[nodiscard]] std::uint32_t mesh_shadow_variant(std::uint32_t program, const GpuMaterial& rec, bool fading) const noexcept;
    [[nodiscard]] std::uint32_t mesh_shadow_program(std::uint32_t program, const GpuMaterial& rec) const noexcept;
    [[nodiscard]] std::uint32_t shadow_program_variant(std::uint32_t program, const GpuMaterial& rec, const RenderSettings& settings, bool fading, bool low_profile) const noexcept;
    [[nodiscard]] std::size_t shadow_caster_keys_for_layout(std::uint32_t program, const GpuMaterial& rec, std::uint32_t layout, bool include_switched, ShadowCasterKey out[8], bool include_flipped = false) const noexcept;
    [[nodiscard]] std::vector<ShadowCasterKey> shadow_caster_keys(std::uint32_t program, const GpuMaterial& rec, std::span<const std::uint32_t> layouts, bool include_switched = true, bool include_flipped = false) const;
    [[nodiscard]] bool shadow_caster_keys_contain(std::uint32_t program, const GpuMaterial& rec, const ShadowCasterKey& key, bool allow_flipped = false) const noexcept;
    [[nodiscard]] rhi::PipelineHandle shadow_pipeline(const ShadowCasterKey& key);  // packed: the 20 byte shadow stream
    // the environment (environment_pass.cpp): sky parameters, the baked reflection chain and ambient probe, the skybox
    [[nodiscard]] bool init_environment(std::string& error);
    void destroy_environment();
    void prepare_environment(const RenderSettings& settings);
    // A texture a sky block names by `index`, and on texture slots the sampler its unit binds (manual 15, "Sky textures").
    void note_sky_texture(std::uint32_t index, rhi::TextureHandle texture, rhi::SamplerHandle sampler = {});
    // Binds a sky block and declares every texture it names to the list's pass.
    void bind_sky_block(rhi::CommandList& list, std::uint32_t slot, rhi::BufferHandle buffer, const GpuSkyParams& block);
    // On texture slots the camera block's textures outside the graph a lit pass declares: `dither` (a key or empty), environment, fog sky view.
    [[nodiscard]] std::vector<rhi::TextureHandle> camera_slot_reads(std::string_view dither) const;
    // On WGSL the camera block's textures a stage declares by name (gPassShadowAtlas and its kin, manual 07, "Pass textures"), bound to their slots.
    void bind_pass_textures(rhi::CommandList& list, const Shader& s) const;
    void bind_pass_textures(rhi::CommandList& list, std::span<const rhi::ShaderBinding> stage) const;
    void present_sun_light();
    void apply_neutral_light(const RenderSettings& settings);
    void apply_frame_override(const RenderSettings& settings);  // after an extraction: the sun light's presentation and which light is the sun, or the neutral lights
    // A bake's passes in their order (manual 15); a spread bake cuts a pass over a frame's work into bands of its target's rows, a row over it into columns.
    enum class EnvPart : std::uint8_t { Raster, ScaleBlocks, Scale, Sky, Convolve, Probe };
    struct EnvBakePart {
        EnvPart kind = EnvPart::Raster;
        std::uint32_t source = 0, mip = 0, row0 = 0, row1 = 0, col0 = 0, col1 = 0, band = 0;
        bool banded = false;
        std::uint64_t work = 0;
    };
    std::vector<EnvBakePart> env_parts_;
    std::uint32_t env_part_ = 0;  // the first part the next frame of a spread bake records
    std::uint32_t env_raster_parts_ = 0;  // the parts that read the frame's sky: the first of the list
    bool env_raster_again_ = false;       // the bake in flight began its raster again for a changed sky
    std::uint64_t env_sky_hash_ = 0, env_flight_sky_hash_ = 0;  // what the raster reads: the frame's, and the bake's in flight
    void list_environment_bake();
    void add_environment_bake(rendergraph::Graph& graph, std::uint32_t first, std::uint32_t last, std::uint32_t target);
    void bake_environment(const RenderSettings& settings);  // when an input changed: at once with the probe read back, or a frame's work a frame
    bool run_environment_parts(std::uint32_t first, std::uint32_t last, std::uint32_t target);
    void latch_environment_inputs();
    void switch_environment();
    void finish_environment_fade();
    void swap_environment(std::uint32_t a, std::uint32_t b);
    void fade_environment();
    bool read_ambient_probe(bool wait);
    bool settle_ambient_probe(bool wait);
    void note_environment(const RenderSettings& settings);  // after bake_environment: whether the frame drew an older one
    void meet_first_environment(const RenderSettings& settings);  // before a frame: the first light ends the histories of the frames without any
    void drop_ambient_probe();
    void draw_skybox(rhi::CommandList& list, std::uint32_t samples, std::uint32_t width, std::uint32_t height, std::uint8_t form, bool ldr = false, bool clear = false);
    // reflection probes (reflection_probe_pass.cpp)
    struct ProbeGpu;
    struct ProbeWork;
    struct ProbeWant { ReflectionProbeType type = ReflectionProbeType::Baked; std::uint64_t key = 0; std::uint32_t face = 0, cube = 0; rhi::Format format = rhi::Format::Unknown; std::shared_ptr<const assets::Image> image; };
    void prepare_reflection_probes(ecs::World& world, const RenderSettings& settings);
    void release_world_probes();  // probe textures, atlas entries and warnings of the previous world
    void reset_world_state();  // after an extract that saw another world
    [[nodiscard]] rendergraph::TextureId add_probe_atlas_passes(rendergraph::Graph& graph);  // the atlas, imported into `graph`
    void destroy_reflection_probes();
    [[nodiscard]] bool capture_probe_faces(ecs::World& world, const RenderSettings& settings, const ExtractedReflectionProbe& probe, ProbeGpu& gpu, std::uint32_t first_face, std::uint32_t faces, bool beside);
    [[nodiscard]] bool run_probe_steps(ProbeGpu& gpu, const ExtractedReflectionProbe& probe, std::span<const int> steps, bool beside);
    [[nodiscard]] bool probe_may_start(ProbeGpu& gpu, const RenderSettings& settings, bool patient);  // beside the frames: its programs are made and its light is in
    [[nodiscard]] bool probe_programs_ready(bool cube) const;                                         // without a compile on the frame's thread; `cube`: a Custom probe's
    [[nodiscard]] bool renew_probe_beside(const ExtractedReflectionProbe& probe, ProbeGpu& shown, const ProbeWant& want, std::uint32_t& steps);
    [[nodiscard]] bool fade_probes_in(const RenderSettings& settings);                                // one of them still takes over from the sky
    void release_probe(ProbeGpu& gpu);
    [[nodiscard]] bool take_probe_work(ProbeGpu& gpu);
    void leave_probe_work(ProbeGpu& gpu);
    void submit_probe_work(ProbeWork& work, rendergraph::Graph& graph);
    void destroy_probe_work(ProbeWork& work);
    void trim_probe_work();  // once a frame: the free ones no capture has taken for a while go
    void drop_next_probe(std::uint64_t entity);
    [[nodiscard]] bool probe_captures_open(std::uint32_t asked) const noexcept;                       // one asked for up to `asked` has not ended
    std::uint32_t probe_asks_ = 0;           // the captures asked for beside the frames
    std::vector<std::shared_ptr<PipelineJob>>* capture_lacks_ = nullptr;  // while such a capture draws: the programs it finds in the making
    void note_lack(const std::shared_ptr<PipelineJob>& job);
    void make_first(std::span<const std::shared_ptr<PipelineJob>> jobs);  // ahead of what no capture waits for
    [[nodiscard]] std::size_t jobs_left(std::span<const std::weak_ptr<PipelineJob>> jobs) const;
    [[nodiscard]] std::string first_job_left(std::span<const std::weak_ptr<PipelineJob>> jobs) const;
    [[nodiscard]] bool probe_lacks_programs(const ProbeGpu& gpu) const;
    ProbeWaits probe_waits_;                               // these four under the mutex: as of the last frame
    std::vector<std::weak_ptr<PipelineJob>> probe_programs_;
    bool probe_passes_ = false, probe_goes_on_ = false;
    std::atomic<bool> probes_come_{false};
    std::atomic<bool> probes_settle_{false}, probes_lack_{false}, probes_due_{false};
    struct SceneArrivals { std::vector<local_shadows::Box> entered, coming, ground; };
    std::mutex lighting_told_mutex_;         // of these two: what refresh_lighting was told since the last frame
    std::vector<std::array<double, 6>> lighting_told_;
    bool lighting_told_all_ = false;
    mutable std::mutex probe_mutex_;         // of what other threads tell and ask: the arrivals, the renders asked for, the captures
    static void ensure_renderer_ecs_hooks();
    static void ecs_destroy_bridge(ecs::World& world, ecs::Entity entity);
    void cancel_probe_requests(std::uint64_t world, std::uint64_t entity, std::vector<std::uint64_t>& refused);
    inline static std::atomic<std::size_t> pending_probe_requests_{0};
    std::uint64_t probe_world_ = 0;
    struct ProbeRequest {
        std::uint64_t world, entity;
        bool submitted = false;
        std::array<std::uint64_t, 3> signals{};
    };
    struct ProbeAnswer { std::uint64_t world; ReflectionProbeStatus status; };
    mutable std::map<std::uint32_t, ProbeRequest> probe_pending_;
    mutable std::map<std::uint32_t, ProbeAnswer> probe_answers_;
    mutable std::deque<std::uint32_t> probe_history_;
    [[nodiscard]] std::uint32_t ask_probe(std::uint64_t world, std::uint64_t entity);
    void answer_probe(std::uint32_t id, ReflectionProbeStatus status) const;
    [[nodiscard]] bool probe_copy_done(const ProbeRequest& request) const;
    void poll_probe_copies() const;
    std::map<std::uint64_t, ProbeCaptures> probe_captures_;
    SceneArrivals arrivals_;                 // as told; `entered` until a frame has read it
    scene::GridFrame probe_grid_;
    [[nodiscard]] schema::Vec3 probe_place(const ExtractedReflectionProbe& probe) const;
    [[nodiscard]] bool on_its_way(const ExtractedReflectionProbe& probe, const SceneArrivals& arrivals) const;
    [[nodiscard]] bool probe_outdated(ProbeGpu& gpu, const ExtractedReflectionProbe& probe, const RenderSettings& settings, const SceneArrivals& arrivals);
    void note_probe_capture(ProbeGpu& gpu, const ExtractedReflectionProbe& probe, const SceneArrivals& arrivals);  // one starts
    [[nodiscard]] bool ensure_probe_chain(ProbeGpu& gpu, std::uint32_t face_size, bool live, rhi::Format faces_format);
    [[nodiscard]] rendergraph::Graph& probe_graph() JAGE_LIFETIMEBOUND;
    void choose_planar_probes(const RenderSettings& settings);
    [[nodiscard]] int probe_capture_stops(const RenderSettings& settings, bool& automatic, bool& metered) const;
    void render_planar_probes(ecs::World& world, const RenderSettings& settings);
    std::uint32_t planar_pictures_ = 0;
    [[nodiscard]] bool write_planar_probe(const PlanarFrame& frame, const GpuReflectionProbe& record);
    [[nodiscard]] const PostProgram* planar_program(std::string_view entry, rhi::Format format);
    std::vector<PlanarFrame> planar_frame_;
    std::map<std::uint64_t, PlanarGpu> planar_gpu_;
    struct PlanarImage { rhi::TextureHandle handle; rhi::ResourceState state = rhi::ResourceState::Common; };
    std::map<std::uint32_t, PlanarImage> planar_images_;  // the pictures' target for each side in use, drawn one probe after the other
    std::optional<schema::Vec4> planar_clip_;  // set while a mirrored camera records: its near plane in view space
    schema::Vec4 planar_fog_{};                // the same mirror in world space, where the picture's fog starts
    std::uint64_t planar_camera_ = 0;          // the mirror's id: its camera carries the frame camera's
    std::unique_ptr<rendergraph::Graph> probe_graph_;
    bool fold_resolves_ = true;
    std::map<std::uint64_t, std::unique_ptr<ProbeGpu>> probe_gpu_;
    std::vector<std::unique_ptr<ProbeWork>> probe_work_;  // the captures take them in turn
    std::map<std::uint64_t, std::unique_ptr<ProbeGpu>> probe_next_;  // the content a Baked or Custom probe gets beside the frames that show what it holds
    std::map<std::uint64_t, std::shared_ptr<const assets::Image>> probe_faces_bound_;
    std::map<std::uint64_t, std::string> probe_cubemaps_;
    std::map<std::uint64_t, std::string> light_cookies_;
    // a texture a lamp names: its global bindless index (0 none), its texels, what counts its changes; live: drawn on the GPU at any time
    struct LightSource { rhi::TextureHandle texture; std::uint32_t index = 0, width = 1, height = 1, levels = 1; std::uint64_t revision = 0; bool live = false; };
    [[nodiscard]] LightSource light_source(std::string_view key) const;
    [[nodiscard]] LightSource light_cookie(std::uint64_t id);
    void append_light_functions();                             // the second records of this frame's lights behind light_records_
    struct LightProfileBinding { std::string key; std::uint32_t columns = 1; double integral = 0; };
    std::map<std::uint64_t, LightProfileBinding> light_profiles_;
    struct LightProfileTable { LightSource source; float columns = 1; double integral = 0; };
    [[nodiscard]] LightProfileTable light_profile(std::uint64_t id);
    // the texture arrays the shaders read cookies and profiles from (light_layers.cpp)
    static constexpr std::uint32_t kNoLightLayer = 0xFFFFFFFFu;
    struct LightArray;
    struct LightLayers;
    std::unique_ptr<LightLayers> light_layers_;
    std::uint32_t light_arrays_word_ = 0;                      // both arrays' bindless indices for the camera block (common.slang, fog_layer.w)
    [[nodiscard]] bool light_layers_ready();
    void ask_light_layers();
    [[nodiscard]] static std::uint32_t want_light_layer(LightArray& array, const LightSource& source);
    void settle_light_layers(LightArray& array, bool cookies, std::uint64_t serial);
    void add_light_layer_passes(rendergraph::Graph& graph);
    void drop_light_arrays();
    void release_light_layers();
    std::uint64_t probe_binding_generation_ = 0, probe_texture_ids_ = 0;
    std::map<std::uint64_t, std::uint64_t> probe_bound_at_;  // by asset: the generation of its last bind, so another asset's renews no probe
    std::uint32_t next_probe_render_ = 1;
    std::uint32_t probe_chain_passes_ = 0;
    std::uint64_t probe_filter_texels_ = 0;
    std::unique_ptr<ProbeAtlas> probe_atlas_;
    std::uint32_t probe_atlas_max_ = 0;
    rhi::Format probe_atlas_format_ = rhi::Format::Unknown;
    rhi::TextureHandle probe_atlas_tex_, probe_atlas_old_;
    rhi::ResourceState probe_atlas_state_ = rhi::ResourceState::Common, probe_atlas_old_state_ = rhi::ResourceState::Common;
    bool probe_atlas_pending_ = false;
    ProbeAtlasFrame probe_frame_;
    std::vector<GpuReflectionProbe> probe_records_;
    std::vector<GpuReflectionProbe> probe_upload_;
    bool had_ambient_ = false;
    std::vector<std::uint64_t> probe_record_ids_;
    std::vector<float> probe_inverse_scales_;
    rhi::BufferHandle probe_buffer_, cluster_probe_buffer_;
    PostProgram* probe_faces_program_ = nullptr;
    PostProgram* probe_blit_program_[3] = {nullptr, nullptr, nullptr};  // RG11B10Float, RGBA16Float, RGBA8Srgb atlas
    std::deque<std::string> probe_pass_names_;
    ShaderClock shader_clock_;  // unity_DeltaTime of the camera block
    bool low_profile_ = false;
    bool slot_records_ = false;  // the slots profile: records in record textures, material records in the per-draw constant block
    std::uint32_t refusals_logged_ = 0;  // feature_refusal's keys this renderer logged, a bit each
    void log_refusal(std::string_view key);
    bool low_copies_warned_ = false;
    bool low_penumbra_warned_ = false;  // the low profile compiles no variable penumbra: warned once when a light asks for one
    bool penumbra_compiled_ = true;  // the profile's shaders compile the variable penumbra (shaders::ProfileRules::shadow_penumbra, JAGE_SHADOW_PENUMBRA)
    [[nodiscard]] bool penumbra_compiled() const noexcept { return penumbra_compiled_; }
    void warn_low_penumbra();
    bool capturing_ = false;          // a probe face renders through `render`: no extraction, features, probes or history
    bool capture_beside_ = false;     // that face takes what is made, as a frame does, and is drawn again when the rest is
    [[nodiscard]] bool capture_waits() const noexcept { return capturing_ && !capture_beside_; }  // it is drawn once: what it needs is made first
    bool capture_plants_ = false;     // and its probe draws the vegetation cells (not ReflectionProbe::exclude_vegetation)
    std::uint32_t capture_x_ = 0;     // the face's column in the faces strip
    ExtractedCamera capture_camera_;
    struct RenderTextureSlot { std::string key; TextureFormat format = TextureFormat::RGBAFloat; std::uint32_t width = 0, height = 0, index = 0; rhi::TextureHandle texture; rhi::ResourceState state = rhi::ResourceState::Common; std::vector<std::string> aliases; assets::SamplerSettings sampler{}; std::uint64_t revision = 0; bool sampler_override = false; };
    std::uint64_t draw_revision_ = 0;
    std::map<std::uint64_t, RenderTextureSlot> render_textures_;
    struct GlobalTextureBinding { std::string key; std::uint32_t texture = 0, width = 1, height = 1; bool explicit_sampler = false; };
    std::map<std::string, GlobalTextureBinding, std::less<>> global_texture_bindings_;
    [[nodiscard]] bool reads_global_texture(std::uint32_t material, rhi::TextureHandle texture) const;  // the material's program reads `texture` through a shader global
    void write_global_texture(std::string_view name, std::uint32_t texture, std::uint32_t sampler, std::uint32_t width, std::uint32_t height, bool premultiplied = false);
    void refresh_texture_users(std::string_view key, std::uint32_t index, bool replaced, bool sampler_changed, std::uint32_t width, std::uint32_t height);
    struct StorageTextureSlot { std::string key; std::uint32_t width = 0, height = 0; rhi::TextureHandle texture; rhi::ResourceState state = rhi::ResourceState::Common; };
    std::map<std::uint64_t, StorageTextureSlot> storage_textures_;
    // cameras besides the frame camera render through `render` in graphs of their own, before the frame's, with no CPU wait
    PixelRect begin_frame(ecs::World& world, const RenderSettings& settings, std::uint64_t only_target = 0);
    void record_frame(ecs::World& world, rendergraph::Graph& graph, rendergraph::TextureId target, const RenderSettings& settings);
    void record_frame_ready(ecs::World& world, rendergraph::Graph& graph, rendergraph::TextureId target, const RenderSettings& settings);
    // Off the frame: whether the post programs a frame is about to bind can be bound without a compile (rhi::LazyPipeline::ready_off_frame)
    [[nodiscard]] bool post_programs_ready(std::initializer_list<std::string_view> names);
    [[nodiscard]] bool exposure_pipelines_ready(const RenderSettings& settings);
    [[nodiscard]] bool exposure_pipelines_failed(const RenderSettings& settings) const noexcept;
    bool render_camera_into(ecs::World& world, const ExtractedCamera& camera, rhi::TextureHandle target, rhi::ResourceState& state, const PixelRect& rect, std::uint32_t target_width, std::uint32_t target_height, const RenderSettings& settings);
    std::uint32_t render_target_cameras(ecs::World& world, const RenderSettings& settings);
    void render_picture(ecs::World& world, const RenderSettings& settings);
    void end_picture_reads(bool wait);
    struct PictureRead { std::shared_ptr<ViewPicture> picture; rhi::TextureHandle texture; rhi::BufferHandle buffer; rhi::CommandList* list = nullptr; std::uint64_t value = 0; std::uint32_t pitch = 0; std::uint32_t texel = 4; };
    std::deque<std::shared_ptr<ViewPicture>> pictures_;
    std::vector<PictureRead> picture_reads_;
    ViewPicture* drawing_picture_ = nullptr;
    std::mutex rendered_mutex_;
    std::vector<std::uint64_t> rendered_cameras_;
    bool read_region(rhi::TextureHandle texture, rhi::ResourceState state, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::vector<float>& rgba, bool wide = false);
    void wait_for_cameras(rendergraph::Graph& graph) const;   // GPU waits for every camera graph submitted so far
    void clear_new_render_texture(RenderTextureSlot& slot);   // a texture bind_render_texture made, transparent black before any use
    void submit_uploads();                                    // staged texture copies on the graphics queue, before any graph of the frame
    void stream_camera_mips(ecs::World& world, const RenderSettings& settings);
    std::int64_t mip_upload_ns_ = 0, mip_copy_job_ns_ = 0;
    std::vector<std::uint8_t> mip_priority_;
    std::vector<std::vector<TextureStore::MipDemand>> mip_demands_;
    std::vector<TextureStore::MipView> mip_views_;
    void collect_mip_view(ecs::World& world, const RenderSettings& settings, const ExtractedCamera& eye);
    std::vector<std::uint32_t> mip_cutouts_;
    std::vector<std::uint32_t> mip_pixels_, mip_materials_;
    void resolve_instance_materials();                        // ExtractedInstance::material once per frame
    void rerecord_materials_of(const RenderTextureSlot& slot);
    [[nodiscard]] rendergraph::Graph& next_camera_graph() JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool history() const noexcept { return !capturing_ && !secondary_ && !reference_frame_; }  // only the frame camera moves velocities and fades LODs
    [[nodiscard]] bool reads_history() const noexcept { return !capturing_ && !secondary_; }  // the frame camera, a reference-offset frame too: it reads what history() advances
    [[nodiscard]] bool motion() const noexcept { return reads_history() || (secondary_ && frame_temporal_); }
    bool secondary_ = false;          // a camera other than the frame camera renders: no extraction, no history
    ExtractedCamera secondary_camera_;
    std::uint32_t present_x_ = 0, present_y_ = 0;
    bool present_region_ = false;     // the present copy writes the camera's rect, not the whole target
    rendergraph::TextureId frame_out_;  // render_frame's answer: the frame's texture
    void add_upscale_pass(rendergraph::Graph& graph, rendergraph::TextureId source, rendergraph::TextureId out, const RenderSettings& settings, bool scaled);
    [[nodiscard]] rendergraph::TextureId frame_target(rendergraph::Graph& graph, rendergraph::TextureId target, const RenderSettings& settings);
    std::vector<std::unique_ptr<rendergraph::Graph>> camera_graphs_;  // one per camera of a frame: their transients never alias
    bool time_cameras_ = false;
    std::vector<std::uint32_t> camera_graph_places_;  // per camera graph: camera_graph_place
    std::uint32_t further_cameras_ = 0;               // the further cameras drawn in this frame so far
    std::uint32_t camera_graph_count_ = 0;
    std::uint64_t camera_submitted_[3] = {0, 0, 0};  // the latest value a camera graph signalled per queue
    std::uint64_t outside_submitted_[3] = {0, 0, 0};  // order_after's value per queue until the queue passed it
    std::uint64_t ordered_after_[3] = {0, 0, 0};      // the order_after value this frame's graphs wait for
    bool outside_fresh_[3] = {false, false, false};    // order_after was called since the last begin_frame
    struct LowerCamera { ExtractedCamera camera; PixelRect rect; };
    void lower_cameras(const ExtractedCamera& frame_camera, const RenderSettings& settings, PixelRect frame_rect);
    std::vector<LowerCamera> lower_;
    std::vector<std::pair<rhi::CommandList*, std::uint64_t>> upload_lists_;  // reused once their graphics submit completed
    std::vector<rhi::BufferHandle> upload_staging_;
    std::uint64_t uploads_requested_ = 0;
    std::atomic<std::uint64_t> uploads_completed_{0};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> uploads_in_flight_;  // a submit's last serial and its graphics value
    static constexpr std::size_t kFailedUploadRanges = 32;
    mutable std::mutex uploads_failed_mutex_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> uploads_failed_;  // first and last serial of each failed submit, the newest kept
    std::atomic<bool> uploads_failed_any_{false};
    void fail_uploads(std::uint64_t first, std::uint64_t last);
    bool apply_texture_block(std::uint64_t id, const TextureRect* block);
    std::vector<std::uint64_t> material_stamp_;  // the frame a derived material was last drawn in
    std::uint32_t derived_count_ = 0;
    std::map<std::uint64_t, bool> target_warned_;
    std::deque<std::string> camera_pass_names_;
    struct ScreenTarget { rhi::TextureHandle texture; std::uint32_t width = 0, height = 0; rhi::ResourceState state = rhi::ResourceState::Common; };
    std::map<std::uint64_t, ScreenTarget> screen_targets_;  // screen cameras below the frame camera, by entity
    // runtime assets
    std::uint64_t next_runtime_id_ = 0;
    [[nodiscard]] std::uint64_t runtime_id(std::string_view kind, std::string_view name);
    // a texture the renderer owns: its id from its name alone, so the game's runtime ids never depend on when it was made
    [[nodiscard]] std::uint64_t create_internal_texture(std::string_view name, std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear, bool mip_chain);
    [[nodiscard]] std::uint64_t make_storage_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height);
    [[nodiscard]] std::uint64_t make_texture(std::uint64_t id, std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear, bool mip_chain);
    struct RuntimeMeshSlot { DynamicMesh mesh; std::string name; std::uint64_t uploaded_vertices = 0, uploaded_indices = 0; std::vector<std::uint32_t> store; rhi::BufferHandle vertices, splat, shadow; };
    std::map<std::uint64_t, RuntimeMeshSlot> runtime_meshes_;
    void upload_packed_mesh(std::uint64_t id, RuntimeMeshSlot& s);
    struct RuntimeTextureSlot {
        RuntimeTexture texture;
        bool mip_chain = true;
        std::uint32_t index = 0;
        bool drawable = false;
        rhi::TextureHandle gpu_texture{};
        rhi::ResourceState state = rhi::ResourceState::Common;
        std::uint32_t gpu_width = 0, gpu_height = 0;
        std::uint64_t draw_revision = 0;
        std::uint64_t uploaded_pixels_version = 0;
        std::uint64_t uploads = 0;  // staged uploads of the CPU's texels: what a light cookie's layer follows
        std::vector<std::array<double, 4>> mean_tiles;  // empty while every texel is the fill
    };
    std::map<std::uint64_t, RuntimeTextureSlot> runtime_textures_;
    std::unique_ptr<rendergraph::Graph> texture_draw_graph_;
    struct StagedTextureDraw {
        std::uint64_t target = 0;
        std::vector<TextureDrawOp> ops;
        bool is_readback = false;
        std::uint64_t readback_id = 0;
        std::uint32_t x = 0, y = 0, width = 0, height = 0;
    };
    std::vector<StagedTextureDraw> staged_texture_draws_;
    enum class TextureReadbackState : std::uint8_t { Staged = 0, InFlight = 1, Ready = 2, Failed = 3 };
    struct TextureReadbackSlot {
        TextureReadbackState state = TextureReadbackState::Staged;
        rhi::BufferHandle buffer{};
        rhi::CommandList* cmd = nullptr;
        std::uint64_t fence = 0;
        std::uint64_t gpu_errors_at_submit = 0;
        std::uint64_t refused_at_submit = 0;
        std::uint32_t width = 0, height = 0, pitch = 0, bpp = 0;
        rhi::Format gpu_format = rhi::Format::RGBA16Float;
        TextureFormat tex_format = TextureFormat::RGBA8;
        bool premultiplied = false;
        bool encode_srgb = false;
        bool raw_needs_unpack = false;
        std::vector<std::uint8_t> rgba8;
        rhi::LateReadback read;  // asked once its submit completed, read once the device answered
    };
    struct RetiredTextureReadback {
        rhi::BufferHandle buffer{};
        rhi::CommandList* cmd = nullptr;
        std::uint64_t fence = 0;
    };
    mutable std::mutex texture_readbacks_mutex_;
    std::atomic<bool> texture_readbacks_active_{false};
    std::unordered_map<std::uint64_t, TextureReadbackSlot> texture_readbacks_;
    std::vector<RetiredTextureReadback> retired_texture_readbacks_;
    [[nodiscard]] bool check_texture_draw(std::uint64_t target, std::span<const TextureDrawOp> ops) const;
    [[nodiscard]] bool check_texture_readback_rect(std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::uint32_t& out_x, std::uint32_t& out_y, std::uint32_t& out_w, std::uint32_t& out_h) const;
    [[nodiscard]] std::uint64_t allocate_texture_readback_slot(std::uint32_t width, std::uint32_t height);
    void submit_texture_readback_slot(std::uint64_t request_id, std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);
    void release_retired_readbacks(std::uint64_t done, bool wait_for_gpu);
    std::unique_ptr<Shader> texture_draw_vs_, texture_draw_fs_;
    std::map<rhi::Format, std::array<rhi::PipelineHandle, 7>> texture_draw_pipelines_;
    bool ensure_texture_draw_pipelines(rhi::Format format = rhi::Format::Unknown);
    void destroy_texture_draw();
    bool promote_runtime_texture(std::uint64_t id, RuntimeTextureSlot& slot);
    bool draw_material_into(std::uint64_t dest, std::uint64_t source, std::uint64_t material, std::uint32_t mesh_index, const Mat4& world, const Mat4& view_projection, bool clear, const schema::Color& clear_color, bool full_screen);
    [[nodiscard]] std::vector<float> target_camera_block(const Mat4& view_projection, std::uint32_t width, std::uint32_t height);
    rhi::BufferHandle material_draw_zero_;
    std::uint64_t material_draw_block_ = 0;
    std::uint32_t material_draw_triangle_ = 0;
    std::uint64_t material_draws_ = 0;
    struct GraphRead;
    struct RuntimeMaterialSlot {
        RuntimeMaterial material;
        std::uint64_t uploaded = 0;
        std::uint32_t index = 0xFFFFFFFFu;
        std::uint64_t recorded = 0;
        GraphMaterialLayout layout{};
        std::uint64_t pending_group = 0;
        std::uint64_t waits_on = 0;
        std::shared_ptr<GraphRead> reading{};
        std::vector<std::pair<std::string, int>> keywords{};
    };
    std::uint64_t runtime_material_records_ = 0, runtime_material_value_updates_ = 0;
    std::map<std::uint64_t, RuntimeMaterialSlot> runtime_materials_;
    // Non-ECS visual hold sets for pending async prefab groups (guarded by held_mutex_ for render-thread commit release).
    mutable std::mutex held_mutex_;
    static std::atomic<std::size_t> global_held_entities_;
    std::atomic<std::uint64_t> hold_version_{0};
    std::atomic<std::size_t> held_count_{0};
    std::uint64_t held_parts_world_ = 0;
    std::vector<HeldPart> held_parts_;  // sorted
    std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>> held_by_world_;  // world_id -> entity ids
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint64_t, std::uint64_t>>> held_by_group_;  // group_id -> (world_id, entity_id)
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> entity_to_group_;  // (world_id, entity_id) -> group_id
    std::unordered_set<std::uint64_t> extract_held_snapshot_;
    std::vector<std::uint64_t> bound_groups_;        // guarded by held_mutex_: their assets are bound, their pipelines are asked
    std::atomic<bool> groups_ask_pipelines_{false};  // a worker makes pipelines beside the frames
    std::function<bool(std::uint64_t)> material_hurry_;
    std::function<bool(std::uint64_t, schema::Vec3&, schema::Vec3&)> mesh_bounds_hurry_;
    struct SharedAssetMaterial {
        RuntimeMaterial material, original;
        std::uint64_t initial_version = 0, epoch = 1;
        bool is_graph = false;
        std::shared_ptr<const RuntimeMaterial> snapshot{};
        std::uint64_t snapshot_epoch = 0;
        std::uint64_t content = 0;  // shared_material_content of `original`: a rebind with the same leaves the entry
    };
    struct SharedAssetRegistry;
    static SharedAssetRegistry& shared_asset_registry();
    // manual 15, "Tool textures": at a frame's start, before its materials are recorded
    void take_tool_textures();
    static void dress_with_tool_slots(SharedAssetRegistry& reg, std::uint64_t id, SharedAssetMaterial& shared);  // under the registry's mutex
    std::uint64_t tool_textures_seen_ = 0, tool_places_seen_ = 0;
    std::map<std::string, std::vector<ToolTexturePlace::Value>, std::less<>> tool_slot_keys_;  // the store's keys of slots a tool holds, with its values there
    void forget_asset_material(std::uint64_t id);
    struct AssetMaterialSlot { std::string key; std::shared_ptr<SharedAssetMaterial> shared; std::uint64_t uploaded = 0; std::uint64_t uploaded_epoch = 0; bool values_only = false; };
    std::map<std::uint64_t, AssetMaterialSlot> asset_materials_;  // bind_material_asset: for instance copies, shared edits and re-recording
    struct GraphAssetMaterialSlot { std::string key; std::shared_ptr<SharedAssetMaterial> shared; std::uint64_t uploaded = 0; std::uint64_t uploaded_epoch = 0; std::uint32_t index = 0xFFFFFFFFu; std::uint64_t recorded = 0; GraphMaterialLayout layout{}; bool values_only = false; };
    std::map<std::uint64_t, GraphAssetMaterialSlot> graph_asset_materials_;  // bind_graph_material_asset
    std::set<std::uint64_t> instanced_;                            // runtime materials made by instance_material
    std::map<std::uint64_t, PropertyBlock> property_blocks_;
    struct DerivedMaterial { std::string key; std::uint32_t index = 0; std::uint64_t version = 0, base_revision = 0; };
    std::map<std::pair<std::uint32_t, std::uint64_t>, DerivedMaterial> derived_materials_;
    std::vector<std::string> free_derived_keys_;
    std::uint64_t next_derived_ = 0;
    std::uint64_t row_signature_ = 0;  // the frame's rows whose material no binding tells: a property block's
    void sign_row(const ExtractedInstance& e, std::uint64_t draws) noexcept { row_signature_ = core::hash_combine(core::hash_combine(row_signature_, core::hash_combine(e.entity.id(), e.part)), draws); }
    struct GraphInstanceOverride { std::uint32_t slot = 0, slots = 0; std::uint64_t version = 0, base_revision = 0, pass = 0; };  // pass: the resolve pass that wrote its words, or the next one when written between two
    std::uint64_t resolve_pass_ = 0;
    std::vector<std::uint32_t> overridden_rows_;    // the rows whose graph override's words were written in this pass
    std::vector<std::uint32_t> store_overridden_;   // their slots, until the cull stage took them
    std::map<std::pair<std::uint32_t, std::uint64_t>, GraphInstanceOverride> graph_instance_overrides_;
    std::vector<std::uint32_t> graph_instance_words_;
    std::map<std::uint32_t, std::vector<std::uint32_t>> graph_instance_free_;  // slot_count -> free 0-based slot offsets
    bool graph_instance_dirty_ = false;
    std::uint64_t graph_combined_material_version_ = 0;
    struct GraphPropertySlot {
        rhi::BufferHandle buffer;
        std::uint64_t capacity = 0;
        std::optional<std::uint64_t> last_bound;
    };
    std::vector<GraphPropertySlot> graph_combined_ring_;
    std::size_t graph_combined_current_ = 0;
    bool graph_combined_error_emitted_ = false;
    void free_graph_instance_slot(const GraphInstanceOverride& o);
    std::map<std::uint64_t, bool> probe_every_frame_warned_;
    [[nodiscard]] bool ensure_sky_motion();
    [[nodiscard]] bool ensure_clear_fog(std::size_t form);  // of clear_fs_
    [[nodiscard]] rhi::PipelineHandle skybox_pipeline(std::uint32_t samples, std::uint8_t form, bool ldr = false, bool clear = false);
    [[nodiscard]] bool census_reads_velocity(const RenderSettings& settings) const;
    // an authored physical sky's table (manual 15, "The physical sky without a presenter"): built for its material and the frame's sun
    void prepare_physical_table(const SkyboxMaterial& sky, SkyInputs& in, const RenderSettings& settings);
    [[nodiscard]] const weather::AtmosphereTables& physical_air(const SkyboxMaterial& sky, bool follows);
    void show_physical_view(const weather::SkyView& view, schema::Vec3 sun, std::uint64_t key);
    void end_physical_view();
    std::map<std::uint64_t, SkyboxMaterial> skyboxes_;
    std::set<std::uint64_t> skybox_mesh_warned_, non_skybox_env_warned_, foreign_local_warned_;
    std::uint64_t shown_sky_ = 0;  // the Environment's sky of the last frame that had it bound
    std::uint64_t max_local_ordinal_ = 0;
    std::unordered_map<std::uint64_t, std::string> object_names_;
    [[nodiscard]] std::string format_object_id(std::uint64_t id) const;
    std::unique_ptr<Shader> sky_vs_, sky_fs_, sky_fs_motion_, sky_fs_ldr_;  // the sky's fragment without and with the velocity/depth or LDR targets
    bool sky_motion_failed_ = false;
    std::uint32_t slot_sky_params_ = 0, slot_sky_camera_ = 0, slot_bake_raster_sky_ = 0;
    std::map<std::tuple<std::uint32_t, std::uint8_t, bool, bool>, rhi::PipelineHandle> skybox_pipelines_;
    std::unique_ptr<Shader> clear_vs_, clear_fs_[3];  // the clear colour behind the lamps' fog: plain, with the velocity and depth targets, LDR
    std::array<float, 4> fog_clear_{};     // the clear value it draws
    rhi::Format env_raster_format_ = rhi::Format::RGBA32Float, env_half_format_ = rhi::Format::RGBA16Float;
    bool env_float_targets_ = true;  // RGBA32Float renderable for GPU SH and scale projection
    std::uint64_t physical_table_ = 0, physical_table_key_ = 0, physical_table_cpu_ = 0, physical_gpu_key_ = 0;  // the sky map's key (the quantum), the CPU table's, the GPU table's
    float physical_cpu_sun_[3] = {0, 1, 0};
    float physical_cpu_horizon_ = 0;
    bool physical_gpu_failed_ = false;  // a GPU build failed: the CPU path until sky_gpu_tables is turned off and on
    std::unique_ptr<GpuSkyTables> physical_gpu_;  // the authored physical sky's table on the GPU
    float physical_table_sun_[3] = {0, 1, 0};
    float physical_table_horizon_ = 0;
    std::shared_ptr<const weather::AtmosphereTables> physical_air_;    // the atmosphere the frames show
    std::shared_ptr<const weather::Atmosphere> physical_asked_;        // the one a worker builds for them
    std::shared_ptr<weather::SkyViewBuild> physical_view_;             // the CPU path's next table, its rows on the workers
    schema::Vec3 physical_view_sun_{};
    std::uint64_t physical_view_key_ = 0;
    std::atomic<bool> sky_beside_{false}, physical_waits_{false};      // the second: the last frame drew a sky older than its material, or the scene's is still read
    std::atomic<std::uint64_t> physical_asks_{0};
    PostProgram* bake_raster_ = nullptr;
    // the low tier's physical sky (manual 15, "The low tier's sky map"): a longitude and elevation map baked when its inputs change
    static constexpr std::uint32_t kSkyMapWidth = 512, kSkyMapHeight = 256;
    PostProgram* sky_map_program_ = nullptr;
    std::uint32_t slot_map_sky_ = 0, slot_map_camera_ = 0;
    rhi::TextureHandle sky_map_;
    rhi::ResourceState sky_map_state_ = rhi::ResourceState::Common;
    std::uint64_t sky_map_key_ = 0, sky_map_pending_ = 0;
    float sky_map_scale_ = 1;  // the map holds the sky times it: the pre-exposure's power of two, so a night sky keeps its half floats
    bool sky_map_active_ = false;
    GpuSkyParams sky_display_gpu_;
    rhi::BufferHandle sky_display_buffer_;
    void prepare_sky_map();
    PostProgram* bake_sky_ = nullptr;
    PostProgram* bake_convolve_ = nullptr;
    PostProgram* bake_sh_ = nullptr;
    PostProgram* bake_scale_blocks_ = nullptr;
    PostProgram* bake_scale_ = nullptr;
    rhi::TextureHandle env_scale_[2];  // the rasters' luminance by blocks (64 x 32), then a power of two per raster (2 x 1, fsScale)
    rhi::ResourceState env_scale_state_[2] = {rhi::ResourceState::Common, rhi::ResourceState::Common};
    rhi::TextureHandle env_source_[2], env_raster_[2];  // source 1: the custom reflection; raster: the sky at mip 0 size
    rhi::TextureHandle env_atlas_[3], env_sh_[3];       // 0 and 1 alternate. Slot 2 holds a fade target during the next spread bake.
    rhi::ResourceState env_source_state_[2] = {rhi::ResourceState::Common, rhi::ResourceState::Common};
    rhi::ResourceState env_raster_state_[2] = {rhi::ResourceState::Common, rhi::ResourceState::Common};
    rhi::ResourceState env_atlas_state_[3] = {rhi::ResourceState::Common, rhi::ResourceState::Common, rhi::ResourceState::Common};
    rhi::ResourceState env_sh_state_[3] = {rhi::ResourceState::Common, rhi::ResourceState::Common, rhi::ResourceState::Common};
    std::uint32_t env_front_ = 0;
    std::uint32_t env_stage_ = 0;          // a bake spread over frames: 0 none, 1 recording, 2 waiting for its switch
    std::uint32_t env_frame_ = 0;          // frames of Renderer::render: what the stages and the switch count (a Camera.Render is none)
    bool env_in_frame_ = false;            // inside Renderer::render, its target cameras and captures included
    bool env_owner_ = true;                // the graph being declared is the one a bake spread over frames follows
    std::uint32_t env_owner_frame_ = 0xFFFFFFFFu;  // the env_frame_ that has its owner
    std::uint32_t env_stage_frame_ = 0;    // the env_frame_ that recorded the last parts
    std::uint32_t env_switch_frame_ = 0;   // the env_frame_ that switches to the bake: frames_in_flight after its last part
    std::uint32_t env_baked_at_ = 0xFFFFFFFFu, env_switched_at_ = 0xFFFFFFFFu;  // the frame_ of the last bake or part and of the last switch, for the stats
    std::uint64_t env_baked_work_ = 0, env_baked_texels_ = 0;  // the work recorded in the frame env_baked_at_, and the texels its passes write
    std::uint32_t env_baked_passes_ = 0;   // and its passes
    bool env_baked_start_ = false;         // and whether a bake's first pass was among them
    std::uint32_t env_change_ = 0, env_flight_change_ = 0, env_shown_change_ = 0;  // the changes seen, the one the bake in flight holds, the one at the front
    std::uint32_t env_asked_change_ = 0;   // the change the graph being declared shows once it is in, a view's own before the owner saw it
    bool env_unlit_ = false;               // a frame was drawn before the first environment's probe was in
    bool env_flight_whole_ = false;        // the bake in flight was recorded in one frame: its switch waits for its probe's copy alone
    enum class EnvironmentComes : std::uint8_t { None, Change, First };
    std::atomic<EnvironmentComes> env_comes_{EnvironmentComes::None};
    std::uint64_t env_probe_fence_ = 0;    // the value of the probe's copy on the queue it ran on
    rhi::QueueType env_probe_queue_ = rhi::QueueType::Graphics;
    rhi::BufferHandle env_probe_readback_;
    rhi::LateReadback env_probe_read_;     // the spread bake's probe read-back; the switch waits for it
    // the ambient probe of a bake at once, read when the device answered (manual 15, "Read-backs on an asynchronous device")
    struct AmbientRead { rhi::BufferHandle buffer; rhi::CommandList* list = nullptr; std::uint64_t fence = 0; rhi::LateReadback read; std::uint32_t change = 0, mip_size = 0, pitch = 0; float intensity = 1; bool cpu = false, half = false; };
    AmbientRead ambient_read_;
    bool env_valid_ = false, env_flight_custom_ = false;  // a whole environment is in the front textures; the bake in flight has a custom reflection
    bool env_sky_waits_ = false;  // the scene's sky is still read and none stands in: what is baked now is not its first light
    std::uint32_t env_flight_ambient_mode_ = 0;            // the ambient inputs the bake in flight started with
    float env_flight_intensity_ = 1, env_flight_colors_[3][4] = {};
    std::uint32_t env_resolution_ = 0, env_source_size_ = 0, env_source_mips_ = 0, env_atlas_width_ = 0, env_atlas_height_ = 0, env_mips_ = 0;
    float env_mip_[7][4] = {};
    std::uint64_t env_hash_ = 0;
    bool env_dirty_ = true, env_custom_ = false, sky_visible_ = false;
    GpuSkyParams sky_gpu_, reflection_gpu_;  // what the bake reads
    GpuSkyParams sky_seen_gpu_;              // what the camera sees: sky_gpu_, but for the neutral light and a view without clouds
    bool env_presented_ = false;             // the bake holds a presented sky
    std::vector<std::pair<std::uint32_t, rhi::TextureHandle>> sky_textures_;  // the noted sky textures by the index a block names
    FrameOverride frame_override_;
    std::uint64_t sun_entity_ = 0;
    std::vector<ExtractedLight> world_suns_;  // under the neutral light: the world's directional lights, for the sky
    std::uint64_t world_sun_entity_ = 0;
    float neutral_scale_ = 1;                 // the neutral light at the frame camera's exposure, 1 at EV100 15
    LightScale light_scale_{};             // this frame's, from the light scale source
    std::uint32_t bake_ambient_mode_ = 0;
    float bake_intensity_ = 1, bake_colors_[3][4] = {};
    float env_fog_color_[4] = {}, env_fog_params_[4] = {}, env_fog_linear_[4] = {0, 0, 0.6f, 0}, env_intensity_ = 1;
    std::uint32_t env_fog_mode_ = 0;
    bool env_fog_lit_ = false;                 // FrameOverride::fog_scene_light
    float env_fog_albedo_[3] = {1, 1, 1};
    float env_fog_air_[4] = {}, env_fog_heights_[4] = {}, env_fog_sky_sun_[4] = {}, env_fog_layer_[4] = {0, 150, 0, 1};  // fog_mode 4: the Weather's medium
    std::uint32_t env_fog_sky_view_ = 0xFFFFFFFFu;
    std::uint32_t env_fog_zone_count_ = 0;     // the weather zones of fog_mode 4
    std::uint32_t env_fog_shafts_ = 0;         // FrameOverride::fog_shafts
    float env_fog_sun_share_[4] = {};          // FrameOverride::fog_sun_share
    float env_fog_zone_base_ = 0;
    WeatherZoneGpu env_fog_zones_[kWeatherZones];
    rhi::BufferHandle sky_buffer_, reflection_sky_buffer_, sky_seen_buffer_;
    float ambient_sh_[7][4] = {};  // the bake's ambient probe on the CPU: the camera block's ambient_sh
    rhi::Device& device_;
    std::atomic<std::uint32_t> window_switches_{0};
    // device frames whose binding counts are not read yet, and the counts of the frame read last
    std::deque<std::uint64_t> binding_frames_;
    std::uint64_t settled_texture_binds_ = 0, settled_table_writes_ = 0;
    void settle_binding_counts();
    std::unique_ptr<MeshStore> meshes_;
    std::unique_ptr<TextureStore> textures_;
    GraphGuidCache graph_guids_;
    std::unique_ptr<MaterialStore> materials_;
    std::map<std::uint64_t, std::uint32_t> mesh_binding_, material_binding_;
    std::uint64_t binding_serial_ = 0, indexed_bindings_ = 0;
    std::vector<std::uint64_t> rebound_meshes_, rebound_materials_;
    void note_binding(std::uint64_t id, bool mesh) {
        ++binding_serial_;
        ++indexed_bindings_;
        (mesh ? rebound_meshes_ : rebound_materials_).push_back(id);
    }
    std::uint64_t hlod_cell_serial_ = 0;  // changes with the far-field cells and their frames, which give an instance its cell
    void perform_release();
    void rebind_missed();
    void settle_assets();  // the frame start's awaits, releases and rebinds
    void fresh_stats();
    void note_missed(std::uint64_t asset_id, MissedAsset kind);
    void note_missing_part(std::uint64_t id, AssetPart part);
    bool free_streamed_parts(std::uint64_t id);
    [[nodiscard]] bool caller_binds(std::uint64_t id) const { return caller_assets_.contains(id) && (mesh_binding_.contains(id) || material_bound_now(id)); }
    void notify_freed(std::span<const std::uint64_t> ids);
    bool free_mesh_asset(std::uint64_t id, const std::vector<std::string>& keys);
    bool free_material_asset(std::uint64_t id, const std::vector<std::string>& keys);
    bool free_environment_asset(std::uint64_t id);
    bool free_sprite_asset(std::uint64_t id);
    [[nodiscard]] bool kept_by_pin(std::uint64_t id) const noexcept;  // pinned itself, or a sprite whose page (an atlas id) is
    void release_skin(std::uint64_t part_key);
    std::set<std::uint64_t> caller_assets_;
    std::map<std::uint64_t, std::vector<std::string>> scene_assets_;  // asset id -> its store keys
    std::map<std::uint64_t, std::vector<std::string>> streamed_assets_;  // the same for the streamed chunks' assets
    std::set<std::uint64_t> streamed_skies_;                              // bound skies of units that left
    void sweep_textures();
    bool sweep_due_ = false;
    std::size_t free_streamed_assets(std::span<const std::uint64_t> ids);
    std::map<const void*, HeldTextures> held_textures_;
    [[nodiscard]] std::set<std::string, std::less<>> textures_read() const;  // every store key a live asset, material or block reads
    void remove_unread_texture(const std::string& key);
    std::map<std::uint64_t, std::vector<std::string>> asset_textures_;  // an asset -> every texture key its binding read
    std::unordered_map<std::string, std::set<std::uint64_t>> texture_users_;  // store key -> assets whose bindings read it
    std::vector<std::string> forget_asset_textures(std::uint64_t id);
    [[nodiscard]] bool profile_reads(const std::string& key, std::uint64_t except) const;
    template <class Visit> void visit_texture_bindings(const Visit& visit) const;
    std::unordered_map<std::uint64_t, std::string> asset_texture_keys_;  // bind_asset_texture
    std::unordered_set<std::uint64_t> asset_texture_full_;               // ids asset_texture_index found no global entry for, reported once
    std::set<std::string, std::less<>> scene_textures_, caller_textures_;
    std::map<std::uint64_t, std::vector<std::pair<std::uint64_t, std::string>>> scene_impostors_;  // mesh asset -> impostor key, material key
    std::map<std::uint64_t, std::string> scene_hlod_sets_;  // scene_asset_id -> far-field set key
    std::vector<std::uint64_t> release_unused_;  // sorted: what the last count found unused
    bool release_pending_ = false;
    // asset ids the draw calls of this frame and the one before named: users no entity shows
    std::unordered_set<std::uint64_t> drawn_assets_, drawn_assets_before_;
    void note_drawn(std::uint64_t mesh, std::uint64_t material);
    [[nodiscard]] bool drawn_lately(std::uint64_t id) const noexcept { return drawn_assets_.contains(id) || drawn_assets_before_.contains(id); }
    SlotSource slot_source_;
    std::function<bool(std::uint64_t, MissedAsset)> asset_binder_;
    std::mutex freed_listeners_mutex_;
    std::vector<std::pair<std::uint64_t, FreedListener>> freed_listeners_;
    std::uint64_t freed_listener_serial_ = 0;
    std::vector<std::pair<std::uint64_t, MissedAsset>> missed_assets_;
    std::map<std::uint64_t, std::uint8_t> missing_parts_;
    std::set<std::uint64_t> unbindable_;
    bool rebind_warnings_ = false;
    std::set<std::uint64_t> rebind_warned_;
    std::set<std::uint64_t> skin_unbound_warned_;  // entities with a SkinnedMesh whose bound mesh has no skin, told once
    std::uint64_t freed_environment_ = 0, rebound_ = 0;
    // Assets code names: await_ and the lists below it are the frame thread's; the guarded part is written by the reader, the upload
    // step and IsVisualReady.
    enum class Await : std::uint8_t { Awaited, Failed, WrongKind };
    // `distance2` and `in_picture` are of the nearest row that names the id, as the frame `placed` tested it
    struct AwaitEntry {
        Await state = Await::Awaited;
        std::uint8_t kinds = 0;
        bool skin_asked = false, in_picture = false, earlier_index = false;
        float distance2 = std::numeric_limits<float>::infinity();
        std::uint64_t since = 0, placed = ~std::uint64_t{0};
    };
    class AwaitGate final : public AssetGate {
    public:
        explicit AwaitGate(Renderer& r) noexcept : r_(r) {}
        void row(const Mat4* world, bool shown) override { at_ = world; shown_ = shown; }
        bool settled(std::uint64_t id, bool mesh) override;
        bool skin_settled(std::uint64_t mesh) override;
        [[nodiscard]] bool still_bound(std::uint64_t id, bool mesh) const override;
    private:
        Renderer& r_;
        const Mat4* at_ = nullptr;
        bool shown_ = false;
    };
    AwaitGate await_gate_{*this};
    std::unordered_map<std::uint64_t, AwaitEntry> await_;
    std::vector<std::uint64_t> new_awaits_;
    std::function<void(std::span<const std::uint64_t>)> asset_awaiter_;
    std::function<void(AwaitedDocument&&)> document_awaiter_;
    std::vector<AwaitedDocument> open_documents_;     // until their end
    std::vector<std::uint64_t> new_documents_;        // of them, for the next hand_new_awaits
    std::vector<AwaitedDocumentEnd> documents_ended_;  // under await_mutex_, since the last drain_awaited
    std::map<std::string, std::vector<std::uint64_t>, std::less<>> document_assets_;  // note_document_assets by scene
    std::map<std::string, std::vector<std::uint64_t>, std::less<>> document_profiles_;
    std::uint64_t document_serial_ = 0, documents_due_ = 0;
    bool documents_lack_ = false;                     // one ended with something it names not loaded, since the last index
    std::shared_ptr<DocumentAsker> asker_ = std::make_shared<DocumentAsker>();
    std::atomic<std::size_t> documents_pending_{0};
    std::unordered_set<std::uint64_t> skinless_;      // meshes read for their skin that have none
    std::atomic<bool> coarse_loading_{false};
    std::atomic<bool> await_on_{false}, levels_beside_{false};
    std::vector<WantedLevels> wanted_levels_;  // guarded by await_mutex_
    std::size_t levels_taken_ = 0;             // guarded by await_mutex_
    bool awaiter_due_ = false;
    [[nodiscard]] bool awaits_now() const noexcept { return await_on_.load(std::memory_order_acquire) && (awaiter_due_ || asset_awaiter_); }
    std::atomic<std::uint64_t> await_version_{0};
    std::uint64_t awaited_total_ = 0, awaited_frames_peak_ = 0;
    mutable std::mutex await_mutex_;
    std::vector<std::pair<std::uint64_t, bool>> await_finishes_;      // guarded: id, read
    std::vector<std::pair<std::uint64_t, bool>> await_asks_;          // guarded: id, mesh
    std::unordered_set<std::uint64_t> bound_mesh_ids_, bound_material_ids_, bound_sprite_ids_, ended_ids_, run_time_ids_;  // guarded copies for IsVisualReady
    std::unordered_set<std::uint64_t> waiting_copies_;  // guarded: run-time materials whose source is not bound yet
    void end_copy_wait(std::uint64_t material_id);
    bool material_waits(std::uint64_t asset_id);  // asked for off the frame, or left to the binder where nothing awaits
    void note_unbound_sources();                  // where nothing awaits: what copies and early edits wait for, to the binder
    std::vector<std::uint64_t> values_only_ids_;  // the frame thread's: materials whose values came before their bind
    void note_run_time_id(std::uint64_t id, bool alive);
    std::map<std::uint64_t, std::uint32_t> pins_;  // the frame thread's: Assets.Bind pins by id
    [[nodiscard]] bool run_time_object(std::uint64_t id) const noexcept { return runtime_meshes_.contains(id) || runtime_materials_.contains(id); }
    [[nodiscard]] bool run_time_part(std::uint64_t id) const noexcept { return run_time_parts_.contains(id); }  // submesh_id(mesh, i > 0) of a run-time mesh
    void note_run_time_parts();  // the frame thread: parts of the run-time meshes as their submesh counts are now, into the guarded ids too
    void forget_run_time_parts(std::uint64_t mesh);
    std::unordered_map<std::uint64_t, std::uint32_t> run_time_part_counts_;  // the frame thread's: the parts noted per run-time mesh
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint32_t>> run_time_parts_;  // submesh id to owner and index
    std::atomic<std::size_t> awaited_pending_{0};
    [[nodiscard]] bool material_bound_now(std::uint64_t id) const noexcept;
    bool await_settled(std::uint64_t id, bool mesh, const Mat4* at = nullptr, bool shown = false);
    bool await_skin_settled(std::uint64_t mesh);  // the gate's slot kind kSkinSlot
    void order_awaited();                           // after the extract, once the frame's camera is known
    Mat4 await_view_{};                             // the camera the rows are measured from: the last frame's
    bool await_viewed_ = false;                     // a frame had a camera
    std::uint64_t next_order_ = 0;                  // the frame that orders again
    std::size_t in_picture_ = 0;
    std::vector<std::tuple<bool, float, std::uint64_t>> order_scratch_;
    std::vector<std::uint64_t> awaited_order_;      // guarded by await_mutex_, as its version
    std::uint64_t awaited_order_version_ = 0;
    bool await_sprite_settled(std::uint64_t id);  // the gate's slot kind kSpriteSlot: a sprite, an atlas or a Single texture id
    void ask_unbound_scenery();                   // the decal projectors' materials and the environment's skies
    void ask_skies(const Environment& environment);
    void ask_unbound_sprites(bool awaiting);      // the extract's unbound sprite ids: to the awaiter, else to the binder
    void drain_awaited();
    void hand_new_awaits();
    void publish_bound(std::uint64_t id, bool mesh, bool bound);
    std::uint64_t freed_meshes_ = 0, freed_materials_ = 0, freed_textures_ = 0, texture_sweeps_ = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> mesh_parts_;  // primitive counts of the meshes bind_mesh_parts bound, by MeshRenderer::mesh
    std::uint64_t mesh_parts_version_ = 0;
    EntityNameSource entity_names_;
    void report_short_renderers(const ecs::World& world);
    [[nodiscard]] std::string entity_label(const ecs::World& world, ecs::Entity entity) const;
    std::unique_ptr<Shader> cs_, cs_fold_, shadow_vs_, shadow_vs_packed_, shadow_fs_;
    std::shared_ptr<Shader> shadow_fs_depth_;  // shared by plain and displaced casters
    rendergraph::TextureId prepass_normals_, prepass_depth_, prepass_layers_, prepass_zbuffer_, occlusion_zbuffer_;
    rendergraph::TextureId glass_normals_, glass_depth_;  // the transparents' prepass of the traced reflections
    std::map<ShadowCasterKey, rhi::PipelineHandle> shadow_pipelines_;  // (clip, cull, packed stream, layout)
    std::map<ShadowCasterKey, std::shared_ptr<PipelineJob>> pending_shadow_;
    bool shadow_pipeline_skipped_ = false;
    std::set<std::pair<std::uint32_t, std::uint32_t>> skipped_shadow_stages_;
    void take_ready_shadow_pipelines();
    [[nodiscard]] bool record_stage_shadow_pending(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped);
    [[nodiscard]] bool stage_shadow_made(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, bool flipped) const;  // asks for nothing
    std::uint32_t slot_shadows_ = 0, slot_shadow_views_ = 0, slot_shadow_instances_ = 0, slot_shadow_materials_ = 0, slot_shadow_camera_ = 0, slot_shadow_vs_camera_ = 0, slot_packed_camera_ = 0;
    std::uint32_t slot_packed_views_ = 0, slot_packed_instances_ = 0, slot_packed_materials_ = 0;  // vsPacked's
    rhi::TextureHandle shadow_atlas_;
    std::uint32_t shadow_atlas_size_ = 0, shadow_atlas_index_ = 0;
    rhi::TextureHandle shadow_near_;  // the moving tiles' near map: the nearest and the farthest depth of every 8x8 texels of the atlas's lower half
    rhi::ResourceState shadow_near_state_ = rhi::ResourceState::Common;
    std::uint32_t shadow_near_side_ = 0;                // the atlas side it was made for
    const PostProgram* shadow_near_program_ = nullptr;  // null in a frame without the map
    [[nodiscard]] bool ensure_shadow_near();
    [[nodiscard]] rendergraph::TextureId shadow_near_record(rendergraph::Graph& graph, rendergraph::TextureId atlas);
    std::uint32_t shadow_atlas_target_ = 0;  // the side build_shadows packed the frame's views into
    std::uint32_t shadow_atlas_shrink_ = 0;  // frames in a row the views needed a smaller texture than the atlas is
    rhi::SamplerHandle shadow_sampler_;
    std::uint32_t shadow_sampler_index_ = 0;
    std::vector<ShadowView> shadow_views_;
    std::vector<std::size_t> shadow_pack_order_;  // pack_tiles' order, kept so a frame's packing allocates nothing
    std::vector<Bucket> shadow_buckets_;
    std::vector<float> shadow_records_;
    float shadow_level_ends_[4] = {0, 0, 0, 0};
    std::uint32_t shadow_atlas_cap_ = 0;
    std::vector<std::pair<std::uint64_t, float>> shadow_fit_far_;  // per camera entity: the levels' far end fitted to the scene
    std::uint32_t shadow_lights_dropped_ = 0;  // shadowed lights the atlas held no room for in the last frame
    [[nodiscard]] float fit_shadow_distance(const RenderSettings& settings, float reach, bool any);
    rhi::BufferHandle shadow_buffer_;
    rhi::ResourceState shadow_atlas_state_ = rhi::ResourceState::Common;
    // spot and point lights (local_shadows.cpp): their views as build_shadows made them, then sized and placed by the cache
    struct LocalShadowLight { std::uint32_t light = 0; std::vector<ShadowView> views, moving_views; std::uint64_t key = 0; std::uint32_t size = 0; bool render = false; };
    [[nodiscard]] std::uint64_t caster_level_key(const RenderSettings& settings) const noexcept;
    void grant_local_shadows(const RenderSettings& settings, std::vector<LocalShadowLight>& lights);
    void observe_local_casters(local_shadows::Cache& cache);
    void restore_lamp_movers();
    // the map from above (overhead_map.cpp)
    void plan_overhead(bool emptied);
    void finish_overhead(std::span<const std::vector<ProceduralDraw>> procedural);
    void drop_overhead();
    void collect_overhead();
    [[nodiscard]] rendergraph::TextureId add_overhead_pass(rendergraph::Graph& graph, rendergraph::BufferId indirect, const RenderSettings& settings, rhi::BufferHandle materials);
    static constexpr std::size_t kNoOverheadView = ~std::size_t{0};
    OverheadRequest overhead_request_;
    OverheadMap overhead_;
    std::vector<local_shadows::Box> overhead_boxes_;  // where a cover came, moved, changed or went this frame (observe_local_casters)
    std::uint64_t overhead_sets_ = 0, overhead_sets_drawn_ = 0, overhead_procedural_ = 0;  // the covers without an entity by what they draw, as of the map; its procedural draws
    std::size_t overhead_view_ = kNoOverheadView;     // its place in shadow_views_ this frame
    std::uint32_t overhead_looked_ = 0;               // the frame its casters were last gathered in
    std::uint64_t overhead_key_ = 0;                  // the world and the layers it was drawn of
    bool overhead_dirty_ = false;                     // a cover inside it changed since it was drawn
    rhi::ResourceState overhead_state_ = rhi::ResourceState::Common;
    rendergraph::TextureId overhead_id_;
    // the readback: one buffer, one copy in flight, read once the frame that recorded it has completed
    OverheadDepths overhead_depths_, overhead_reading_;
    rhi::BufferHandle overhead_readback_;
    std::uint64_t overhead_readback_bytes_ = 0, overhead_copied_ = 0, overhead_copy_frame_ = 0;
    bool overhead_copying_ = false;
    // the casters at rest that changed this frame and those that moved between the layers (observe_local_casters), for the sun's levels too
    std::vector<local_shadows::Box> caster_rest_boxes_, caster_switched_boxes_;
    struct ProceduralCaster { local_shadows::Box box; std::uint32_t layers; };
    std::vector<ProceduralCaster> procedural_casters_;
    std::uint64_t sun_shadow_drawn_total_ = 0;
    std::uint32_t shadow_atlas_generation_ = 0;  // textures the suns' atlas has had: a new one holds no level
    std::unique_ptr<Shader> shadow_reset_vs_, shadow_reset_fs_;
    rhi::LazyPipeline shadow_reset_;
    bool sun_shadow_load_ = false;               // the suns' atlas keeps its tiles: drawn tiles are reset, the others load
    bool shadow_atlas_cleared_ = false;          // the suns' atlas texture had its first pass, which clears it to far depth
    bool sun_cache_emptied_ = false;             // empty_sun_shadow_cache was called
    bool sun_cache_on_ = false;                  // the last render's shadows.sun_cache and shadows.sun_update (sun_shadow_state)
    std::uint32_t sun_update_ = 1;
    [[nodiscard]] std::uint32_t sun_cache_debug_word() const;  // debug view 22: per level of the first sun 1 drawn, 2 scrolled, 4 moving tile, 8 it drew; 8 bits a level
    [[nodiscard]] bool sun_cutout_coverage(const ShadowView& view, const RenderSettings& settings) const noexcept;
    void plan_sun_levels(const RenderSettings& settings, std::uint32_t side, std::vector<std::uint64_t>& keys, std::vector<ShadowView>& moving_views, std::vector<ShadowView>& strips);
    void finish_sun_levels(std::span<const std::uint64_t> keys, std::span<const std::vector<ProceduralDraw>> procedural);
    void place_moving_tile(ShadowView& m, const ShadowView& v) const;
    [[nodiscard]] float moving_penumbra(const RenderSettings& settings, const ShadowView& v, float tall);
    [[nodiscard]] float moving_drop(const schema::Vec3& dir);
    [[nodiscard]] float pixel_size(const RenderSettings& settings, float distance) const;
    struct CasterViews;
    void collect_procedural_casters(const RenderSettings& settings, const Mat4& view, std::span<const ProceduralShadowView> views, std::vector<std::vector<ProceduralDraw>>& casters);
    // A draw's plants and their triangles, 0 where the GPU alone knows the counts.
    [[nodiscard]] std::pair<std::uint32_t, std::uint64_t> vegetation_counts(const VegetationDraw& d) const noexcept;
    // every instance's, indirect draw's, the frame camera's procedural draws' and the sun levels' last procedural draws' boxes into the cache's, for the sun's turn threshold and blend rule (once a frame when asked; an instance's box where its slot changed)
    std::vector<local_shadows::Box> frame_procedural_boxes_;  // the bounds of the procedural draws the camera collected this frame, relative to the render origin
    bool sun_boxes_ready_ = false;
    void sun_reach_boxes();
    // the direction a sun's levels draw with: the one they drew with until the light turns past half a texel over the deepest caster-to-receiver distance
    schema::Vec3 sun_direction(const RenderSettings& settings, const ExtractedLight& light, std::uint32_t index, const float* radii, const std::uint32_t* res, std::uint32_t levels, std::uint32_t filter);
    void cull_update_picks();  // the changed casters' shadow picks for this camera
    // what that changed: the boxes a change reaches, how far an impostor's quad reaches past its box, the casters at rest
    void cull_pick_changes(std::vector<local_shadows::PickChange>& changed, float& impostor_reach, std::uint32_t& resting) const;
    float sun_impostor_reach_ = 0;  // this frame: how far across the light an impostor at rest draws past its box, added to an impostor's cull margin in the strips and rects
    // the cull stage's side of the local shadow cache (cull_stage.cpp): a slot's moving flag, the pick digests of lights' casters at rest
    struct LocalReach { std::uint64_t key = 0; schema::Vec3 centre{}; float radius = 0; std::span<const ShadowView> views; };
    void cull_set_moving(std::uint32_t slot, bool moving);
    [[nodiscard]] bool cull_slot_out(std::uint32_t slot) const noexcept;  // its LOD group's range cell is out this frame
    void cull_local_digests(std::span<const LocalReach> lights, std::vector<local_shadows::PickDigest>& out);
    void finish_local_shadows(std::span<const std::vector<ProceduralDraw>> procedural);
    void draw_shadow_view(rendergraph::PassContext& ctx, std::size_t vi, std::uint32_t x, std::uint32_t y, const RenderSettings& settings, rhi::BufferHandle materials);
    static void texture_rows_r32f(const std::uint8_t* rows, rhi::Format format, std::uint32_t side, std::vector<float>& out);
    [[nodiscard]] bool read_texture_r32f(rhi::TextureHandle texture, rhi::ResourceState state, std::uint32_t side, std::vector<float>& out, std::uint32_t& size);
    std::unique_ptr<local_shadows::Cache> local_shadow_cache_;
    std::vector<std::uint64_t> local_shadow_keys_;  // per light record its cache key, 0 none
    rhi::TextureHandle local_shadow_atlas_;
    std::uint32_t local_shadow_atlas_size_ = 0, local_shadow_atlas_index_ = 0, local_shadow_lights_dropped_ = 0;
    rhi::ResourceState local_shadow_atlas_state_ = rhi::ResourceState::Common;
    bool local_shadow_atlas_cleared_ = false;  // the local atlas texture had its first pass, which clears it to far depth
    Mat4 frame_view_, frame_projection_;
    Mat4 prev_view_projection_;
    Mat4 frame_prev_view_projection_;  // the last frame's view projection this frame's velocities use
    Mat4 raster_projection_, cull_projection_, frame_prev_raster_view_projection_;
    Jitter frame_jitter_{}, prev_jitter_{}, frame_previous_jitter_{};  // this frame's, the frame camera's last, the one this frame reprojects from
    float prev_clock_[4] = {0, 0, 0, 0};    // the frame camera's last clock (prev_frame_phase), with has_prev_camera_
    struct TemporalState;
    std::unique_ptr<TemporalState> temporal_;  // the frame camera's histories of the temporal method (manual 15, "The resolve")
    struct LowerTemporal {
        std::unique_ptr<TemporalState> state;
        Mat4 prev_view_projection;
        Jitter prev_jitter{};
        schema::Vec3 origin{};
        std::uint32_t epoch = 0;
        bool has_prev = false, prev_jittered = false, cut = false;
    };
    std::map<std::uint64_t, LowerTemporal> lower_temporal_;
    std::uint64_t lower_temporal_bytes_ = 0;
    bool lower_temporal_cut_ = false;
    bool temporal_cut_ = false;             // reset_history() since the method's last frame
    [[nodiscard]] AaTemporalQuality temporal_quality(const RenderSettings& settings);  // the resolve's form on this device
    [[nodiscard]] bool temporal_ready(const RenderSettings& settings);
    void prepare_temporal(const RenderSettings& settings);
    void release_temporal() noexcept;
    void release_temporal(TemporalState& state) noexcept;
    void settle_temporal();
    void collect_temporal_shaders(std::vector<shaders::CompileRequest>& out) const;
    [[nodiscard]] bool init_temporal(std::string& error);
    void import_temporal_targets(rendergraph::Graph& graph, rendergraph::TextureId& velocity, rendergraph::TextureId& linear_depth);
    [[nodiscard]] rendergraph::TextureId add_temporal_resolve(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId velocity, rendergraph::TextureId depth, const RenderSettings& settings);
    rendergraph::TextureId temporal_view_{};  // this frame's debug view 25 or 26
    bool frame_temporal_ = false;           // this camera renders with the temporal method
    bool blended_motion_ = false;           // the frame's blended surfaces that own their motion write it: the method's, and the views of it
    bool reference_frame_ = false;          // a reference-offset frame of the frame camera: record_frame alone, no history advances
    float frame_prev_clock_[4] = {0, 0, 0, 0};  // the last frame camera frame's camera block prev_clock, which a reference frame reads
    float prev_wind_[4] = {0, 0, 0, 0}, frame_wind_[4] = {0, 0, 0, 0}, frame_prev_wind_[4] = {0, 0, 0, 0};
    float prev_wind_way_[4] = {0, 0, 0, 0}, frame_wind_way_[4] = {0, 0, 0, 0}, frame_prev_wind_way_[4] = {0, 0, 0, 0};
    weather::GustField prev_gusts_, frame_gusts_, frame_prev_gusts_;
    ShaderTime frame_shader_time_{};        // the last frame camera frame's clock, which a reference frame reads
    ShaderTime frame_prev_shader_time_{};   // and the one before it, for the motion of vertices that follow the clock
    std::vector<float> frame_light_records_;  // the last frame camera frame's light records with its shadow folds, which a reference frame reads
    void reset_skin_history() noexcept;      // every skinned instance without a previous pose, as on a fresh renderer
    bool frame_jittered_ = false, prev_jittered_ = false;  // this frame's projection carries a jitter (the method or a reference offset); the last one's did
    void begin_jitter(const RenderSettings& settings, const Mat4& projection);
    void set_temporal_view(FeatureFrame& frame) const noexcept;
    std::unique_ptr<scene::OriginWatch> origin_watch_;
    std::uint64_t origin_world_id_ = 0;
    void follow_scene_origin(ecs::World& world);
    core::Vec3d scene_origin_flat_{};
    bool has_prev_camera_ = false;
    bool camera_bare_ = false;   // a further camera that draws no surface this frame (manual 15, "A further camera with nothing to draw")
    bool bare_lists_ = false, bare_shadows_ = false;  // what its effects still read: the lights' lists, the shadows of casters beside the picture
    std::uint64_t world_switches_ = 0;
    std::map<std::string, std::unique_ptr<PostProgram>> post_programs_;  // the frame's thread alone finds and adds; a build writes into its program
    [[nodiscard]] bool programs_off_frame() const;  // play: a full-screen program first asked for is compiled by the lazy pipelines' worker
    [[nodiscard]] bool finishes_stages() const;  // a program in the making is made here, now
    [[nodiscard]] PostProgram* keep_post_program(const std::string& key, std::string_view file, std::string_view entry, const std::vector<std::string>& defines, std::span<const rhi::Format> formats, std::uint32_t samples, Blend blend, std::string& error, std::source_location where) JAGE_LIFETIMEBOUND;
    void add_fullscreen_pass_to(rendergraph::Graph& graph, std::string name, PostProgram* program, std::vector<rendergraph::TextureId> inputs, std::vector<rendergraph::TextureId> outputs, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rendergraph::BufferId params, bool load, rendergraph::BufferId storage, bool clear);
    std::map<std::string, std::string> missing_post_programs_;  // a program the shader pack lacks, with its error: asked once, not every frame
    void post_program_failed(std::string_view file, std::string_view entry, const std::string& error);
    mutable std::mutex post_errors_mutex_;
    std::set<std::pair<std::string, std::string>> post_errors_;
    std::vector<std::unique_ptr<RendererFeature>> features_;
    rendergraph::TextureId ssao_texture_;
    float ao_max_distance_ = 0.0f;
    struct PyramidPipelines;
    std::unique_ptr<PyramidPipelines> pyramid_;
    DepthPyramid frame_pyramid_;
    bool depth_pyramid_deferred_ = false;
    [[nodiscard]] bool depth_pyramid_pipelines(std::string& error);
    // Temporal reconstruction at display resolution.
    struct UpscalerFsr;
    std::unique_ptr<UpscalerFsr> fsr_;
    XessContext* xess_ = nullptr;
    struct RetiredXess { XessContext* context; std::uint64_t frame; };
    std::vector<RetiredXess> retired_xess_;
    struct UpscalerXessInputs;
    std::unique_ptr<UpscalerXessInputs> xess_inputs_;
    std::string upscaler_logged_;  // the last fallback reason emitted
    std::atomic<bool> xess_execute_failed_{false};  // a pass's XeSS call failed: the next frame falls back
    UpscalerBackend frame_upscaler_ = UpscalerBackend::None;  // the backend that resolves this camera's frame
    float texture_lod_bias_ = 0.0f, mip_demand_ = 1.0f;       // the bias in the camera block; the frame camera's texels asked per texel of a full-size, unbiased frame
    bool frame_upscaled_ = false;                             // add_post_passes left the frame at the display size
    UpscalerStatus upscaler_status_;
    std::string upscaler_failure_;                            // why the backend asked for last failed at run time; it stays out until the settings change
    UpscalerBackend upscaler_failed_ = UpscalerBackend::None;
    [[nodiscard]] RenderSettings upscaled_settings(const RenderSettings& settings, const Camera& camera);
    [[nodiscard]] UpscalerBackend screen_upscaler(const RenderSettings& settings, const Camera& camera, std::string& reason) const;
    [[nodiscard]] bool scale_pipeline_ready(RenderScaleFilter filter, rhi::Format format);
    void make_scale_pass_beside(RenderScaleFilter filter);
    [[nodiscard]] bool upscaler_ready(UpscalerBackend backend);
    [[nodiscard]] bool next_xess_ready(const RenderSettings& settings);
    void retire_xess();
    void settle_xess();
    [[nodiscard]] rendergraph::TextureId add_upscaler(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId velocity, rendergraph::TextureId depth, const RenderSettings& settings);
    [[nodiscard]] rendergraph::TextureId add_xess(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId velocity, rendergraph::TextureId depth, const RenderSettings& settings, bool reset);
    void release_upscaler(UpscalerBackend previous = UpscalerBackend::None) noexcept;
    [[nodiscard]] bool fsr_pipelines();                   // off the frame, as light_shafts_pipeline: true once every FSR kernel is made
    [[nodiscard]] std::string fsr_refusal() const;        // why FSR cannot run on this device or why a kernel failed; empty when it can
    [[nodiscard]] rendergraph::TextureId add_fsr(rendergraph::Graph& graph, const FsrInputs& in);  // the RGBA16F frame at display size; invalid when it could not record
    [[nodiscard]] std::uint64_t fsr_bytes() const noexcept;  // the device memory of FSR's own textures and buffers
    void fsr_release() noexcept;
    struct SunVisibility;
    std::unique_ptr<SunVisibility> sun_visibility_;
    static constexpr std::string_view kSunVisibilityShader = "sun_visibility.slang", kSunVisibilityEntry = "fsSunVisibility";
    [[nodiscard]] bool prepass_capable() const;
    void find_bare_camera(const RenderSettings& settings);  // sets camera_bare_ and what it still needs, for the camera whose draws build_frame gathered
    [[nodiscard]] bool casters_on_layers(std::uint32_t layers) const;
    [[nodiscard]] bool prepass_asked(const RenderSettings& settings) const;  // a setting, a feature or a debug view draws the depth-normals prepass of this camera
    [[nodiscard]] bool sun_visibility_capable() const;
    [[nodiscard]] bool sun_visibility_asked(const RenderSettings& settings) const;  // the settings alone: a frame with a shadowed sun and a prepass resolves its shadow once per pixel
    // Whether a bucket's forward fragment reads the resolved shadow in a form of its own (kLitSunRead): an opaque surface of the prepass that receives shadows
    [[nodiscard]] static bool takes_sun_read(std::uint32_t program, std::uint32_t variant, const GpuMaterial& rec, bool transparent, std::uint32_t queue, bool depth_normals_flag) noexcept;
    [[nodiscard]] std::vector<std::string> sun_visibility_defines(bool straight_edges, unsigned extra = 0) const;
    [[nodiscard]] PostProgram* visibility_program(bool straight_edges, unsigned extra);
    void sun_visibility_prepare(const RenderSettings& settings, std::uint32_t (&block)[4], std::uint32_t (&extra)[4], bool has_sky);
    [[nodiscard]] bool sun_visibility_this_camera() const noexcept;
    void sun_visibility_record(rendergraph::Graph& graph, rendergraph::TextureId plane, rendergraph::TextureId atlas, rendergraph::TextureId local, rendergraph::BufferId clusters,
                               const std::vector<rendergraph::ResourceUse>& clipmap, std::vector<rendergraph::ResourceUse>& reads);
    void sun_visibility_release();
    void sun_visibility_release_idle() noexcept;  // the targets the last frame did not draw
    struct LightShafts;
    std::unique_ptr<LightShafts> shafts_;
    [[nodiscard]] bool light_shafts_pipeline();
    [[nodiscard]] std::vector<std::string> light_shafts_defines() const;
    void light_shafts_prepare(const RenderSettings& settings, LightShaftsBlock& block);
    void light_shafts_record(rendergraph::Graph& graph, rendergraph::TextureId atlas, FeatureFrame& frame, std::vector<rendergraph::ResourceUse>& reads);
    void light_shafts_release();
    struct FogLights;
    std::unique_ptr<FogLights> fog_lights_;
    [[nodiscard]] bool fog_lights_pipeline();
    void fog_lights_prepare(const RenderSettings& settings, LightShaftsBlock& block);
    void fog_lights_record(rendergraph::Graph& graph, rendergraph::BufferId clusters, rendergraph::TextureId local_atlas, FeatureFrame& frame, std::vector<rendergraph::ResourceUse>& reads);
    void fog_lights_drop();
    void fog_lights_release();
    [[nodiscard]] bool fog_lights_this_frame() const noexcept;
    [[nodiscard]] bool light_shafts_this_frame() const noexcept;  // the camera's fog takes the sun's shadows along its rays this frame
    void light_shafts_rest() noexcept;
    [[nodiscard]] bool depth_pyramid_texture_pipelines(rhi::Format format, std::string& error);
    [[nodiscard]] DepthPyramid add_depth_pyramid_texture(rendergraph::Graph& graph, rendergraph::TextureId source, std::uint32_t width, std::uint32_t height, rhi::Format format);
    void destroy_depth_pyramid();
    std::map<int, rhi::SamplerHandle> samplers_;
    struct LodFadeState { std::uint32_t current = 0xFFFFFFFFu, previous = 0xFFFFFFFFu; double start = 0; std::uint32_t seen = 0, levels = 0; };  // `levels`: the mesh's, the impostor comes after them
    std::uint32_t pick_stamp_ = 0;  // build_frame's count: a fade state its frame camera did not pick is dropped
    std::unordered_map<std::uint64_t, LodFadeState> lod_fade_states_;
    static constexpr std::uint32_t kFadeStands = 8;  // frames of one time: the game is paused
    double fade_time_ = -1;
    std::uint32_t fade_stands_ = 0;
    [[nodiscard]] static float fade_part(const LodFadeState& st, const RenderSettings& settings) noexcept;
    void turn_fade(LodFadeState& st, std::uint32_t level, bool hard, const RenderSettings& settings) const noexcept;
    // this frame's picks per extracted instance, shared by the camera and the shadows (the main camera's level); parts read their primitive 0's
    // the cull stage (cull_stage.cpp): records by store slot, slot tables, the CPU stage and the GPU stage's passes
    struct CullState;
    struct CullStateFree { void operator()(CullState* s) const noexcept; };
    std::unique_ptr<CullState, CullStateFree> cull_;
    struct CullDispatch {
        std::uint32_t total = 0, blocks = 0, slots = 0, keys = 0, views = 0;
        rhi::BufferHandle frame_buffer, tables, records, work, lists, args;
        rhi::BufferHandle draw_keys, draws;
        std::uint32_t runs = 0, entries = 0;
        std::uint64_t owners_offset = 0;
        struct Scatter { std::uint64_t offset; rhi::BufferHandle frame; };
        std::vector<Scatter> scatter{};
        bool windowed = false;
    };
    void cull_source(const ExtractedInstance& e, std::uint32_t mesh, std::uint32_t part0, const RenderSettings& settings, CullSource& s) const;
    void cull_record(std::uint32_t slot);
    [[nodiscard]] std::uint32_t cull_lod_table(std::uint32_t mesh);
    [[nodiscard]] std::uint32_t cull_kind(std::uint32_t slot, const RenderSettings& settings);
    void cull_place(std::uint32_t slot, std::uint32_t kind);
    void cull_unplace(std::uint32_t slot);
    void cull_rebuild(const RenderSettings& settings);
    void cull_share();
    void cull_lists_layout();
    void cull_tighten();
    struct TriangleFrame {
        TriangleDemand camera, shadows, rest, first;
        TriangleMotion motion;
        std::unordered_set<std::uint64_t> heroes;
        std::vector<float> heights;
        std::uint64_t cameras_drawn = 0, shadows_drawn = 0;
        unsigned step = 0;
        bool chosen = false, reset = true, prepared = false, first_complete = false;
        std::uint32_t limit = 0;
    } triangle_frame_, triangle_other_;
    bool triangle_scene_ = false;
    void begin_triangles(const RenderSettings& settings);
    void price_camera(const RenderSettings& settings, const Mat4& view_projection);
    void price_mesh(std::uint32_t slot, bool shadow, unsigned copies, const std::uint32_t* view = nullptr);
    void count_triangles(const RenderSettings& settings);
    void report_triangles();
    void settle_triangles();
    [[nodiscard]] float budget_height(const ExtractedLodGroup& g, float height, unsigned step) const;
    [[nodiscard]] float group_height(const ExtractedLodGroup& g, const RenderSettings& settings, const schema::Vec3& eye, float tan_half) const;
    void cull_begin(const RenderSettings& settings, const Mat4& view_projection);
    void cull_frame(const RenderSettings& settings, const Mat4& view_projection);
    void cull_groups();
    void check_group_levels(const RenderSettings& settings);
    [[nodiscard]] LodChoice mesh_choice(std::uint32_t slot) const;
    void show_lod_choices(bool show);
    void cull_ranges(const RenderSettings& settings);
    void cull_seats();
    void cull_gpu_buckets(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile);
    void cull_merge_buckets();
    void cull_camera(const RenderSettings& settings, const Mat4& view, std::uint32_t lit_frame, bool low_profile);
    void cull_shadows(std::span<const std::uint32_t> view_words, std::span<const std::uint32_t> drawn, std::size_t views, std::vector<std::uint32_t>& view_counts);  // drawn: the views that draw this frame
    void cull_shadow_list(std::size_t view, std::uint32_t key);
    [[nodiscard]] std::span<const std::uint32_t> cull_shadow_order() const noexcept;
    [[nodiscard]] std::uint32_t cull_shadow_first(std::size_t view, std::uint32_t key) const noexcept;
    [[nodiscard]] const CullShadowKey& cull_shadow_key(std::uint32_t key) const noexcept;
    [[nodiscard]] std::uint32_t cull_shadow_words() const noexcept;
    [[nodiscard]] std::uint32_t cull_camera_words() const noexcept;
    [[nodiscard]] std::uint32_t cull_camera_keys() const noexcept;
    [[nodiscard]] bool cull_shadows_on_gpu() const noexcept;
    [[nodiscard]] float cull_reach(const schema::Vec3& eye, bool& any);
    [[nodiscard]] bool cull_bucket_bounds(std::uint32_t cull_key, float lo[3], float hi[3]) const noexcept;
    [[nodiscard]] bool meets_bank(const float lo[3], const float hi[3]) const noexcept;  // a box relative to the render origin
    [[nodiscard]] bool meets_bank(const Bucket& b, std::uint64_t banks);  // manual 37, "Wet banks"; `banks` is WaterFrame::banks_key
    [[nodiscard]] bool cull_shadow_bounds(std::uint32_t cull_key, float lo[3], float hi[3]) const noexcept;  // a shadow key's members' box
    void cull_init();   // the cull stage's state; no shader and no pipeline
    void cull_build();  // the eight kernels of cull_stage.slang, once, when a frame takes the GPU stage
    void ensure_cull_pipelines();
    void ask_cull();    // the census: the eight kernels' shaders
    [[nodiscard]] static bool takes_gpu_cull(const RenderSettings& settings) noexcept;  // a frame of these settings builds the kernels
    void cull_release();
    void cull_reset();
    void cull_forget(std::uint32_t slot);
    [[nodiscard]] bool cull_camera_draws(std::uint32_t slot) const noexcept;  // the slot's source has a camera bit (or the stage has not seen it yet)
    [[nodiscard]] std::uint64_t cull_list_entries() const noexcept;
    void cull_dispatch(rhi::CommandList& list, const CullDispatch& d);
    void cull_layout(std::vector<std::uint32_t>& frame, std::uint64_t list_base, std::uint64_t record_offset) const;
    [[nodiscard]] std::uint64_t cull_binding_reach() const noexcept;
    void cull_submit(rendergraph::Graph& graph);
    [[nodiscard]] std::array<std::uint64_t, 36> cull_counts(std::uint64_t camera, std::size_t slot);
    void cull_apply(const std::array<std::uint64_t, 36>& counts, bool add);
    // draw runs (manual 15, "Draw runs"): per camera and shadow bucket its run, kRunMember past a run's first bucket, kRunNone
    static constexpr std::uint32_t kRunNone = 0xFFFFFFFFu, kRunMember = 0xFFFFFFFEu;
    struct DrawRun { std::uint32_t first = 0, count = 0, range = 0; };
    std::vector<std::uint32_t> camera_runs_, shadow_runs_;
    std::vector<DrawRun> draw_runs_;
    mutable std::atomic<std::uint32_t> run_commands_{0};  // draw_run calls since the last frame's runs were made
    std::uint64_t draw_ranges_at_ = 0;
    void cull_runs();
    void bind_run_streams(rhi::CommandList& list, const Bucket& b) const;
    void draw_run(rhi::CommandList& list, std::uint32_t run) const;
    // A vegetation bucket's draw: one count draw, a key at a time without draw counts, an instanced draw a key with its base in word 0 on GL.
    void draw_vegetation(rhi::CommandList& list, const Bucket& b, GpuDrawPush push, bool count = true) const;
    void add_vegetation_buckets(const RenderSettings& settings, const Mat4& view, const Frustum& frustum, std::uint32_t lit_frame);
    [[nodiscard]] std::uint32_t run_of(const std::vector<std::uint32_t>& runs, std::size_t bucket) const noexcept { return bucket < runs.size() ? runs[bucket] : kRunNone; }
    void cull_settle();
    [[nodiscard]] rhi::BufferHandle cull_args() const noexcept;
    [[nodiscard]] Bucket instance_bucket(std::uint32_t material, std::uint32_t mesh, std::uint32_t lod, bool outline, bool fading, bool flipped, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, bool warn_flipped = true);
    [[nodiscard]] static std::uint32_t bucket_variant(std::uint32_t program, const GpuMaterial& rec, std::uint32_t lit_frame, const RenderSettings& settings, bool fading) noexcept;  // an entity bucket's variant
    std::uint64_t gpu_list_base_ = 0;  // the GPU cull stage's lists in the device buffer, in 8-byte steps
    // occlusion culling (occlusion.cpp): per camera its history of drawn slots, the frame's tested draws and their lists
    struct OcclusionState;
    struct OcclusionStateFree { void operator()(OcclusionState* s) const noexcept; };
    // cells and portals (portals.cpp): the streamed and authored graph, its render-space copy and this camera's walk
    struct PortalState;
    struct PortalStateFree { void operator()(PortalState* s) const noexcept; };
    std::unique_ptr<PortalState, PortalStateFree> portals_;
    bool sun_sealed_ = false, sun_history_stale_ = false;
    void portals_extract(ecs::World& world, const RenderSettings& settings);
    [[nodiscard]] std::uint32_t portal_room(const float lo[3], const float hi[3]) const noexcept;
    [[nodiscard]] std::uint64_t portal_serial() const noexcept;  // moves when the cells change: every slot takes its cell again
    void portal_walk(const RenderSettings& settings, const Mat4& view_projection, std::vector<std::uint32_t>& frame);
    void portals_view(rendergraph::Graph& graph, rendergraph::TextureId color, const RenderSettings& settings);
    std::unique_ptr<OcclusionState, OcclusionStateFree> occlusion_;
    bool occlusion_active_ = false;          // this camera's draws go through the occlusion lists
    std::vector<std::uint32_t> occlusion_of_;  // per camera bucket its tested draw, kRunNone where it draws its own list
    std::vector<std::uint32_t> occlusion_runs_;  // per camera draw run its occlusion run, kRunNone where none
    std::uint64_t occlusion_list_base_ = 0;  // the occlusion lists in the store buffer, in 8-byte steps: phase A, phase B, the culled
    std::uint64_t occlusion_entries_ = 0;    // entries a phase's lists take
    std::uint32_t camera_cuts_ = 0;          // RenderStats::camera_cuts
    bool camera_cut_ = false;                // cut_camera() or a changed history_epoch, pending for the next frame camera frame
    bool frame_cut_ = false;                 // this frame is a cut, for every reader of the frame
    bool has_frame_epoch_ = false;
    std::uint32_t frame_epoch_ = 0;          // the frame camera's history_epoch of the last frame
    [[nodiscard]] std::uint64_t occlusion_list_entries() const noexcept { return occlusion_active_ ? occlusion_entries_ * occlusion_phases_ + occlusion_extra_entries_ : 0; }
    std::uint64_t occlusion_extra_entries_ = 0;  // the depth-normals prepass's own lists, then the shadow views' lists
    bool occlusion_dn_active_ = false;           // the depth-normals prepass draws through the occlusion lists
    bool occlusion_shadows_active_ = false;      // the shadow views draw through the occlusion lists, the chain before them
    std::vector<std::uint32_t> occlusion_shadow_of_;    // per shadow bucket its tested draw, kRunNone where it draws its own list
    std::vector<std::uint32_t> occlusion_shadow_runs_;  // per draw run of the shadow buckets its occlusion run, kRunNone where none
    std::vector<std::uint32_t> occlusion_dn_runs_;      // per camera draw run the depth-normals prepass's own occlusion run
    std::uint32_t occlusion_phases_ = 2;     // lists per tested draw: phase A, phase B, and the culled ones for debug view 14
    struct StoreCapacity {
        std::uint64_t records, entries;
        bool resize;
        [[nodiscard]] std::uint64_t bytes() const noexcept { return (records + 1) * sizeof(GpuInstance) + entries * 8; }
    };
    [[nodiscard]] StoreCapacity store_capacity_with(std::uint64_t extra_entries) const noexcept;
    [[nodiscard]] bool store_fits(std::uint64_t extra) const noexcept;
    [[nodiscard]] rhi::PipelineHandle material_vertex_pipeline(const Bucket& b, const Shader* fragment, rhi::GraphicsPipelineDesc pd);
    void occlusion_init();
    void occlusion_build();
    void ask_occlusion();  // the census: occlusion's kernels, its prepass and view fragments, the pyramid's stages
    void occlusion_release();
    void occlusion_forget_cameras();
    void occlusion_plan(const RenderSettings& settings, std::uint32_t samples);
    [[nodiscard]] VegetationOcclusion vegetation_occlusion() const noexcept;
    void occlusion_submit(rendergraph::Graph& graph, std::uint32_t samples, rhi::BufferHandle materials);
    void occlusion_view(rendergraph::Graph& graph, rendergraph::TextureId color, const RenderSettings& settings);
    void occlusion_shadow_plan(const RenderSettings& settings);
    void occlusion_depth_normals_plan(const RenderSettings& settings, std::uint32_t samples);
    void occlusion_shadow_submit(rendergraph::Graph& graph);
    void occlusion_depth_normals_submit(rendergraph::Graph& graph, rhi::BufferHandle materials);
    [[nodiscard]] bool occlusion_before_shadows() const noexcept { return occlusion_shadows_active_; }
    [[nodiscard]] std::uint32_t shadow_draw_base(const Bucket& b, std::size_t bi) const noexcept;  // a shadow draw's first entry: the occlusion lists' where tested
    [[nodiscard]] bool draw_shadow_tested(rhi::CommandList& list, std::size_t bi) const;  // a tested shadow draw outside a run from its occlusion list; false where untested
    void draw_shadow_run(rhi::CommandList& list, std::uint32_t run) const;
    [[nodiscard]] std::uint32_t depth_normals_draw_base(const Bucket& b, std::size_t i) const noexcept;
    void draw_depth_normals_bucket(rhi::CommandList& list, const Bucket& b, std::size_t i, const GpuLod& lod, const RenderSettings& settings) const;
    void draw_depth_normals_run(rhi::CommandList& list, std::uint32_t run) const;
    struct ViewModesState;
    struct ViewModesStateFree { void operator()(ViewModesState*) const noexcept; };
    std::unique_ptr<ViewModesState, ViewModesStateFree> view_modes_;
    std::set<std::pair<std::string, std::uint32_t>> view_refusals_warned_;  // material and shader, debug view
    void destroy_view_modes();
    [[nodiscard]] bool view_modes_built();       // the overlays' stages
    [[nodiscard]] bool plain_surfaces_built();   // the plain surfaces' stages
    void warn_view_refused(const Bucket& b, std::uint32_t view, bool plain);
    [[nodiscard]] rhi::PipelineHandle plain_surfaces_pipeline(std::uint32_t samples, bool hdr, bool linear_depth, bool writes_depth, bool* making = nullptr);
    void add_plain_surfaces_pass(rendergraph::Graph& graph, rendergraph::TextureId color, rendergraph::TextureId depth, rendergraph::TextureId linear_depth, rhi::PipelineHandle pipe, const RenderSettings& settings);
    void add_overdraw_counts(rendergraph::Graph& graph, rendergraph::BufferId indirect, const RenderSettings& settings, std::uint32_t impostor);
    void read_overdraw_counts(ViewWork& work);
    void add_view_mode_pass(rendergraph::Graph& graph, rendergraph::TextureId color, rendergraph::TextureId depth, rendergraph::BufferId indirect_id, std::uint32_t samples, const RenderSettings& settings);
    void clipmap_view(rendergraph::Graph& graph, rendergraph::TextureId color, const RenderSettings& settings);
    [[nodiscard]] RenderStats view_occlusion() const;
    void occlusion_settle();
    [[nodiscard]] std::uint32_t camera_draw_base(const Bucket& b, std::size_t i) const noexcept;  // the forward's first entry: the occlusion lists' where the bucket is tested
    void draw_camera_bucket(rhi::CommandList& list, const Bucket& b, std::size_t i, const GpuLod& lod, const RenderSettings& settings) const;  // the forward's draw of a bucket outside a run
    void draw_camera_run(rhi::CommandList& list, std::uint32_t run) const;
    void occlusion_ensure_built();
    [[nodiscard]] rhi::PipelineHandle occlusion_pipeline(const OcclusionKey& key);
    [[nodiscard]] rhi::PipelineHandle occlusion_pipeline(const Bucket& b, std::uint32_t samples, bool culled_view);
    [[nodiscard]] rhi::PipelineHandle material_vertex_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, const Shader* fragment, rhi::GraphicsPipelineDesc pd);
    [[nodiscard]] rhi::PipelineHandle make_material_vertex_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, std::uint32_t layout, const Shader* fragment, rhi::GraphicsPipelineDesc pd, std::string_view cause, std::shared_ptr<PipelineJob>& pending);
    std::vector<std::uint64_t> store_written_spans_;  // extractor spans the store wrote since the cull stage last compared their instances
    bool store_written_all_ = true;                  // every instance: a moved origin, a new store
    Mat4 scene_move_{};
    bool scene_moved_ = false;    // move_scene_origin called since the last store update
    bool scene_move_frame_ = false;  // this update applied a move: a record within the map's rounding of its mapped world stands still
    float scene_move_reach_ = 0;     // the largest translation of that move, for the rounding bound
    std::vector<std::string> streamed_switched_;  // far-field sets whose sources started drawing this frame
    bool frozen_ = false;
    ExtractedCamera frozen_camera_;
    schema::Vec3 frozen_origin_{};
    // The eye the levels are measured from: the last one until the camera is kLevelHold away, so a camera that sways on a switch distance flips no level
    // (manual 15, "When a level switches"). A capture and a second camera measure from their own.
    static constexpr float kLevelHold = 0.1f;  // metres
    schema::Vec3 level_eye_;
    bool level_eye_held_ = false;
    GroupPick pick_group(const ExtractedLodGroup& g, const RenderSettings& settings, const schema::Vec3& cam, float tan_half);
    [[nodiscard]] schema::Vec3 group_point(const ExtractedLodGroup& g) const;
    [[nodiscard]] static float group_scale(const ExtractedLodGroup& g);
    std::unordered_map<std::uint64_t, LodFadeState> group_fade_states_;  // the animated cross-fades of the LOD groups
    std::uint32_t bayer_index_ = 0, lod_blue_noise_index_ = 0;
    using DepthNormalsForm = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
    [[nodiscard]] DepthNormalsForm depth_normals_form_of(const DepthNormalsKey& dkey) const noexcept;
    struct StagesOf { std::uint32_t variant = 0; StageGroup group = 0; };
    [[nodiscard]] StagesOf depth_normals_stages(const Bucket& b, bool layers, bool plane) const noexcept;
    std::map<DepthNormalsForm, StagesOf> depth_normals_stages_;
    std::map<DepthNormalsForm, rhi::PipelineHandle> depth_normals_pipelines_;  // (program, depth_normals_variant, cull | 4 layers | 8 flipped | 16 plane, layout)
    [[nodiscard]] rhi::PipelineHandle depth_normals_pipeline(std::uint32_t program, std::uint32_t variant, std::uint32_t cull, bool layers, std::uint32_t layout = 0, bool flipped = false, bool plane = false);
    bool prepass_wants_layers_ = false, prepass_wants_zbuffer_ = false;  // the frame's features ask the prepass for its layers target, its depth buffer
    bool prepass_wants_plane_ = false;  // the camera's prepass writes the receiver's plane for the pass that resolves the sun's shadow
    void settle_prepass_plane();  // the form whose pipelines are made, while those of the other are in the making
    std::uint64_t feature_order_ = 0;
    void sort_features();  // by event and offset, then insertion order
    std::map<const RendererFeature*, std::uint64_t> feature_insert_;
    void run_features(FeatureFrame& frame, int lo, int hi);   // features with lo < event + offset <= hi
    // the draws of the features that answered composites_over_water this frame
    [[nodiscard]] std::vector<PassDraw> run_features_over_water(FeatureFrame& frame, const std::vector<RendererFeature*>& features);
    [[nodiscard]] PassTargets transparent_targets(std::uint32_t samples, std::uint8_t form, bool ldr) const;  // forward-transparent's attachments
    [[nodiscard]] bool has_features(int lo, int hi, std::string_view without = {}) const noexcept;  // `without`: a feature's name left out
    struct GradingStrip;
    using GradingView = std::tuple<std::uint64_t, std::uint64_t, std::uintptr_t>;
    std::map<GradingView, std::shared_ptr<GradingStrip>> grading_strips_;
    std::uint32_t grading_keep_frames_ = 8;
    friend struct GradingTest;
    rhi::SamplerHandle post_sampler_;
    std::uint32_t post_sampler_index_ = 0;
    std::deque<std::string> post_pass_names_;  // stable storage: pass names are views
    std::deque<std::string> forward_pass_names_;
    VolumeStack volumes_;
    std::vector<std::uint64_t> unbound_profiles_;  // the frame's volumes without a bound profile, for the asset binder
    std::map<std::string, PostTexture> post_textures_;
    PostSettings post_;
    struct ExposureReadback { rhi::BufferHandle buffer; std::uint64_t device_frame = 0; double seconds = 0; float pre_ev100 = 15; bool pending = false; bool mean_mode = false; bool at_once = false; bool real = false; bool partial = false; MeteredExposure place{}; rhi::LateReadback read; };
    std::unique_ptr<Shader> exposure_cs_;
    rhi::LazyPipeline exposure_pipeline_, exposure_reduce_pipeline_;
    std::unique_ptr<Shader> exposure_reduce_cs_;
    std::uint32_t slot_exposure_groups_ = 0, slot_exposure_reduce_groups_ = 0, slot_exposure_reduce_bins_ = 0;
    PostProgram* exposure_mean_log_ = nullptr;
    PostProgram* exposure_mean_down_ = nullptr;
    bool frame_scene_hdr_ = true;
    TonemappingMode frame_ldr_tonemap_ = TonemappingMode::Neutral;
    bool ao_pyramid_warned_ = false;
    rhi::BufferHandle exposure_bins_;
    std::vector<ExposureReadback> exposure_readbacks_;
    double exposure_ev100_ = 15;          // the adapted EV100 of the frame camera
    double exposure_seconds_ = 0;         // the time of the metering it adapted to last
    bool exposure_real_ = false;          // that time is RenderSettings::exposure_seconds
    bool exposure_ruled_ = false;         // the volume's or the camera's exposure changed under a camera that stands: this frame's metering is a cut
    std::array<double, 25> exposure_rule_{};  // the exposure and the camera's place of the last frame on real time
    // a view on real time that stands: the running second began at `from` with `ev`, the targets metered in it lie between `low` and `high`
    struct ExposureRest { double since = -1, from = 0, ev = 0, low = 0, high = 0; bool metered = false, done = false; } exposure_rest_;
    bool exposure_started_ = false;       // a metering or a known value arrived since the last reset
    // since the last reset: the frames resolved, a whole picture's metering came back, the exposure holds the known value of `from`
    struct ExposureStart { std::uint32_t frames = 0; bool whole = false, known = false, left = false; MeteredExposure from; } exposure_start_;
    MeteredExposure exposure_place_;      // the last whole picture's
    bool exposure_comes_ = false;         // this frame draws while the metering's pipelines are still made
    std::uint64_t exposure_camera_ = 0;   // the camera entity the state belongs to
    std::uint32_t exposure_resolved_ = 0;  // the frame_ whose metering is resolved
    float exposure_target_ = 15, exposure_metered_ = 15;  // the resolve's, for the frame's statistics
    std::uint32_t exposure_latency_ = 0;
    std::int64_t exposure_cpu_ns_ = 0;
    float frame_pre_exposure_ = 1;        // the camera block's scale of this frame: 2^(15 - EV100)
    float frame_ev100_ = 15;
    float view_ev100_ = 15;  // camera_frame_ev100 of the camera whose environment is prepared
    double capture_frame_ev100_ = 15;  // probe_frame_ev100 of the frame's camera while a probe's faces are captured
    std::map<PipelineKey, rhi::PipelineHandle> pipelines_;
    rhi::LazyPipeline cluster_pipeline_, cluster_fold_pipeline_;
    bool cpu_cluster_lists_ = false;
    std::uint32_t slot_cluster_out_ = 0, slot_cull_camera_ = 0, slot_cull_lights_ = 0;
    std::uint32_t slot_cull_probes_ = 0, slot_cluster_probes_out_ = 0;
    struct Skinning;
    struct SkinningDeleter { void operator()(Skinning* s) const noexcept; };
    std::unique_ptr<Skinning, SkinningDeleter> skinning_;
    bool skin_timing_ = false;
    std::uint64_t skin_pose_hash_ = 0, prev_skin_pose_hash_ = 0, prev_draws_hash_ = 0;
    bool extract_rebuilt_ = false;  // an extract rebuilt a chunk since the frame camera's last camera block
    ShapeSource shape_source_;
    PoseSource pose_source_;
    ClothSource cloth_source_ = nullptr;
    PresentationSource presentation_source_;
    PresentedFrame presented_;
    ViewOverride view_override_{};
    ViewOverride pose_secondary(ecs::World& world, ExtractedCamera& camera, std::uint32_t width, std::uint32_t height, bool consume) const;
    void prepare_skinning(ecs::World& world, const RenderSettings& settings, PixelRect frame_rect, std::uint64_t only_target);
    void release_skinning();
    void add_skinned_velocity(rendergraph::Graph& graph, rendergraph::TextureId velocity, rendergraph::TextureId linear_depth, const RenderSettings& settings);
    Extractor extractor_;
    std::vector<ExtractedInstance> extracted_;
    std::unique_ptr<Extractor> measured_;  // measure_instances: the world without what a frame's systems wrote
    [[nodiscard]] static core::MemoryShare lists_share() noexcept;  // a share of the memory pool "renderer-lists"
    core::MemoryShare lists_held_ = lists_share();
    std::vector<ExtractedLight> lights_;
    ExtractedCamera camera_;
    struct SpritePose2D { std::uint32_t index; schema::Vec2 corner; scene::Parallax2D layer; };
    std::vector<SpritePose2D> poses_2d_;
    std::map<std::uint64_t, scene::Camera2D> grids_2d_;
    std::uint64_t pose_camera_2d_ = 0;
    std::uint64_t parallax_camera_2d_ = 0;
    void fit_views_2d(ecs::World& world, const RenderSettings& settings);
    void gather_sprites_2d(ecs::World& world);
    void place_sprites_2d(bool initial);
    schema::Vec3 render_origin_{};
    bool render_origin_set_ = false;
    void rebase_to_render_origin();  // the frame camera's origin, then every extracted position relative to it
    bool screen_camera_ = false;  // this frame has a screen camera (the default view stands in for a world without cameras)
    bool clear_only_gap_ = false;  // frames went to clear_only_frame: the next render starts its history again
    [[nodiscard]] static float unmetered_pre_exposure(const Camera& camera) noexcept;  // prepare_exposure's scale for a camera without metering
    [[nodiscard]] static bool camera_background_given(ecs::World& world, std::uint64_t camera);  // the camera draws an image behind its scene
    std::vector<Bucket> buckets_;
    struct AheadMaterial { std::uint32_t drawn = 0; bool made = false; };
    std::map<std::uint32_t, AheadMaterial> ahead_materials_;
    void warm_ahead_materials(const RenderSettings& settings, std::uint32_t lit_frame, std::uint32_t samples);
    // the draw `b` of `old` with `material` in its place: that one's program and state, without the resolved sun's bit
    [[nodiscard]] Bucket follower_bucket(const Bucket& b, const GpuMaterial& old, std::uint32_t material, const GpuMaterial& rec, const RenderSettings& settings, std::uint32_t lit_frame);
    [[nodiscard]] bool follower_casts(const Bucket& b, const GpuMaterial& old, Bucket follower, const GpuMaterial& rec, std::uint32_t cells);  // its caster's pipeline is made, or none is needed
    std::vector<Bucket> ahead_buckets_;  // of ProceduralDraw::ahead: the warm-up asks their pipelines
    struct GroupDraw { std::uint64_t group = 0; Bucket bucket; };
    std::vector<GroupDraw> group_draws_;       // of the bound groups still held: the warm-up asks their pipelines
    std::vector<std::uint64_t> asked_groups_;  // the groups this frame asks for
    void collect_group_draws(const RenderSettings& settings, std::uint32_t lit_frame);
    void settle_bound_groups(const RenderSettings& settings, std::uint32_t samples, bool stand_ins);
    std::vector<std::uint32_t> ahead_made_;  // the opaque ones' materials with nothing left in the making
    [[nodiscard]] bool ask_opaque_ahead(const Bucket& b, const PipelineKey& key, bool prepass, bool shade_once);
    // The instance store (manual 15, "Instance store"): per renderer part a record kept between frames, then the frame's transient ones.
    std::vector<GpuInstance> store_;                       // the device buffer's mirror by slot
    std::vector<std::uint64_t> store_entity_;              // per slot its entity (0: none)
    std::vector<std::uint64_t> store_dirty_;               // a bit per persistent slot written since the last upload
    std::vector<std::uint32_t> store_free_;                // free persistent slots, the last freed reused first
    std::vector<std::uint32_t> store_moved_, store_moved_last_;  // slots whose world changed this frame, and last frame
    std::vector<std::uint8_t> store_moved_flag_, store_used_;  // per persistent slot: in store_moved_; holds a renderer part's record
    std::uint32_t store_live_ = 0, store_pass_ = 0;
    bool store_probe_rotation_ = false;
    struct StoreKey {
        std::uint64_t entity = 0;
        std::uint32_t part = 0;
        bool operator==(const StoreKey&) const = default;
    };
    struct StoreKeyHash { std::size_t operator()(const StoreKey& k) const noexcept { return static_cast<std::size_t>(k.entity * 0x9E3779B97F4A7C15ull) ^ k.part; } };
    struct StoreBox { std::uint32_t mesh = 0; std::array<float, 6> box{}; bool operator==(const StoreBox&) const = default; };
    std::vector<std::uint32_t> store_material_;          // per persistent slot the material its record names
    std::vector<std::uint32_t> store_graph_override_;    // per persistent slot its per-instance graph override slot (1-based, 0 none)
    std::vector<StoreBox> store_box_;                      // per persistent slot the mesh box its bounds were made from
    [[nodiscard]] StoreBox store_box(std::uint32_t mesh) const noexcept;
    void cull_rebound(std::uint32_t slot, std::uint32_t mesh, const Mat4& world, bool own_bounds);
    struct StoreChunk { std::vector<std::uint32_t> slots; std::vector<StoreKey> keys; std::uint32_t frame = 0, first = 0, last_order = 0xFFFFFFFFu; };
    std::unordered_map<std::uint64_t, StoreChunk> store_chunks_;  // by the extractor's chunk serial
    StoreChunk store_tail_;                                // the extracted instances after the chunks: draws without entities, proxies
    std::vector<std::uint32_t> slot_of_;                   // per extracted instance its slot
    std::uint32_t transient_base_ = 0, transient_count_ = 0, transient_uploaded_ = 0;  // this frame's transient records
    schema::Vec3 store_origin_{};                          // the render origin the records are relative to
    friend struct ShadowAtlasTest;
    friend struct StoreRangeTest;
    std::uint64_t store_range_limit_ = 0xFFFFFFFFull;
    struct StoreWindow {
        std::uint64_t offset = 0, bytes = 0;
        std::uint32_t first = 0, count = 0, entries = 0;
    };
    std::vector<StoreWindow> store_windows_;
    std::uint32_t store_window_slots_ = 1, store_plan_slots_ = 0;
    std::uint32_t store_shadow_views_ = 4, store_plan_views_ = 0;
    std::uint64_t store_plan_reach_ = 0, store_buffer_bytes_ = 0;
    std::uint64_t store_host_memory_ = 0;
    struct StoreShortfall {
        std::vector<StoreWindow> plan;  // the requested layout before clipping to the resident prefix
        std::uint64_t capacity = 0, limit = 0;
        std::uint32_t checked = 0;
        bool retry = false;
        [[nodiscard]] bool due(std::uint32_t frame) const noexcept { return frame - checked >= 60; }
    } store_shortfall_;
    [[nodiscard]] std::uint64_t store_memory_limit() const noexcept;
    [[nodiscard]] std::uint32_t store_window_size(const RenderSettings& settings, std::uint32_t slots) noexcept;
    [[nodiscard]] std::uint32_t fit_store_windows(std::uint32_t need, std::uint64_t bytes);
    mutable std::atomic<std::uint32_t> store_rebinds_{0};
    void track_store_binding(std::uint64_t& bound, std::uint64_t offset) const noexcept {
        if (bound != ~0ull && bound != offset) store_rebinds_.fetch_add(1, std::memory_order_relaxed);
        bound = offset;
    }
    std::uint32_t store_list_copies_ = 0;
    [[nodiscard]] bool plan_store_windows(std::uint32_t need);
    rhi::BufferHandle store_buffer_;
    rhi::BufferHandle store_retired_;                      // the buffer a new one copied its records from, released a frame later
    std::uint32_t store_retired_frame_ = 0;
    std::uint64_t store_capacity_ = 0;                     // records the device buffer holds
    std::uint64_t store_probe_hash_ = 0;                   // the probe set the records' probe indices were found in
    std::vector<std::array<float, 16>> store_probe_keys_;  // the boxes, positions and rotations of that set
    std::uint32_t store_written_ = 0, store_built_ = 0, store_unreachable_ = 0, cull_compared_ = 0;
    std::uint64_t store_bytes_ = 0, store_bytes_peak_ = 0;
    std::uint32_t store_frame_ = 0;                        // the frame the counters belong to
    std::string store_mismatch_;                           // this frame's named failure: the instances no longer match the extract's chunks
    std::uint64_t store_budget_ = 0;                       // RenderSettings::store_upload_budget of the frame
    std::uint32_t store_entered_ = 0, store_left_ = 0;
    std::vector<std::uint8_t> store_wait_;                 // per persistent slot: 0 draws, 1 held back by the budget, 2 uploaded and waiting for its batch, 3 its entity is undrawn
    std::vector<std::uint32_t> store_wait_batch_;          // per persistent slot: the batch it waits in
    std::vector<std::uint64_t> store_held_;                // a bit per held slot: its dirty bit stays until the budget takes it
    struct StoreBatch { std::uint32_t id = 0, held = 0, pass = 0; std::vector<std::uint32_t> slots; std::vector<std::uint64_t> serials; };
    std::deque<StoreBatch> store_batches_;                 // the records each store update added, oldest first, while any waits
    std::uint32_t store_batch_serial_ = 0;
    void index_store_entities() const;
    std::uint64_t store_entity_serial_ = 0;
    mutable std::uint64_t store_index_serial_ = ~0ull;
    mutable std::vector<std::pair<std::uint64_t, std::uint32_t>> store_entity_index_;  // (entity, slot) sorted
    void admit_store(std::uint64_t ahead, bool bounded);   // the budget's records go up, a batch whose records all are draws
    std::vector<std::array<std::uint32_t, 3>> store_carry_;  // a compaction's moves: old slot, new slot, count, copied on the device
    bool store_remake_ = false, store_carry_lost_ = false, store_compacted_ = false, store_remade_ = false;
    mutable std::mutex published_mutex_;
    RenderStats published_stats_;
    std::vector<MaterialPrograms> frame_programs_, published_programs_;  // by material slot: the frame being recorded, the last one
    std::unordered_map<std::uint64_t, std::uint32_t> published_materials_;  // the slots of material_binding_, for other threads
    std::uint64_t published_in_making_ = 0;
    void publish_frame();
    void note_programs(std::uint32_t material, MaterialPrograms programs);
    void set_material_binding(std::uint64_t id, std::uint32_t index);
    std::size_t erase_material_binding(std::uint64_t id);
    std::uint32_t store_carried_ = 0;
    struct UndrawnWait { std::vector<std::uint64_t> entities; std::uint32_t batch = 0; bool stamped = false; };
    std::unordered_set<std::uint64_t> undrawn_;            // the entities set_entities_drawn hid, of undrawn_world_
    std::vector<UndrawnWait> undrawn_waiting_;             // hidden once the batches up to this one draw
    std::uint64_t undrawn_world_ = 0, undrawn_shown_world_ = 0;  // shown: the world of the last sync
    bool undrawn_dirty_ = false;
    void sync_undrawn();
    void hold_streamed_switches();                         // a batch waits: the far-field sets switched this frame keep drawing
    void apply_scene_move();
    [[nodiscard]] bool store_waits(std::uint32_t slot) const noexcept { return slot < store_wait_.size() && store_wait_[slot] != 0; }
    std::vector<std::array<std::uint32_t, 2>> visible_;    // this camera's visible lists
    [[nodiscard]] GpuInstance store_record(const ExtractedInstance& e, const GpuInstance* last, std::uint32_t mesh) const;
    [[nodiscard]] std::uint32_t store_alloc();
    void store_free(std::uint32_t slot);
    void store_put(std::uint32_t slot, const GpuInstance& gi);
    void store_probe(GpuInstance& gi) const;
    [[nodiscard]] std::uint32_t store_ambient(const GpuInstance& gi, std::uint64_t entity) const noexcept;
    void compact_store();
    void update_store(bool history);  // after the extract and the rebase: every renderer part's record; a capture keeps the motion history
    void refresh_store_probes(const RenderSettings& settings);
    void reset_store();
    [[nodiscard]] std::uint32_t store_transient(const GpuInstance& gi);
    [[nodiscard]] bool submit_store(rendergraph::Graph& graph);  // a copy pass of what changed and the camera's lists, first in its graph
    [[nodiscard]] std::uint32_t instance_base(const Bucket& b) const noexcept;  // a draw's first list entry
    std::uint64_t entry_capacity_ = 0, entries_used_ = 0;  // list entries the device buffer holds before the records, used this frame
    std::uint32_t visible_base_ = 0;                       // this camera's first list entry in the device buffer, in 8-byte steps
    std::vector<std::uint32_t> indirect_args_;
    std::vector<Bucket> partition_buckets_;
    std::vector<std::uint32_t> partition_args_;
    std::vector<float> camera_block_;
    CloudShadow cloud_shadow_{};    // this camera frame's, none until its feature prepares
    SkyDeck sky_deck_{};
    std::vector<float> light_records_;
    std::vector<rhi::BufferHandle> frame_buffers_[3];
    // the CPU-culled cluster probe lists, kept while their bytes repeat: a device that packs storage buffers writes them once, not every frame
    struct ClusterBufferSlot {
        rhi::BufferHandle handle;
        std::uint64_t bytes = 0;
    };
    struct ClusterBufferRing {
        std::vector<ClusterBufferSlot> slots[3];
        std::uint32_t used[3] = {};
    };
    rhi::BufferHandle kept_cluster_probes_;
    std::vector<std::uint8_t> kept_cluster_probe_bytes_;
    rhi::BufferHandle kept_clusters_;  // the uniform light lists of a frame without the cull pass, kept while the row repeats
    std::vector<std::uint8_t> kept_cluster_bytes_;
    ClusterBufferRing cluster_device_ring_, cluster_probe_device_ring_;
    ClusterBufferRing cluster_upload_ring_, cluster_probe_upload_ring_;
    [[nodiscard]] rhi::BufferHandle acquire_cluster_buffer(ClusterBufferRing& ring, const rhi::BufferDesc& desc);
    void reset_cluster_rings() noexcept;
    void destroy_cluster_rings();
    // `kept` while `bytes` repeat, else a new device-memory buffer of them, the old one retired with the frame's buffers
    rhi::BufferHandle kept_buffer(rhi::BufferHandle& kept, std::vector<std::uint8_t>& kept_bytes, rhi::BufferDesc desc, std::span<const std::uint8_t> bytes);
    std::uint32_t frame_ = 0;
    std::vector<ProceduralSource*> procedural_sources_;
    bool whole_frames_ = false;
    mutable std::mutex terrain_sources_mutex_;
    std::vector<GroundPatchDraw> ground_patches_;
    std::uint64_t ground_patches_version_ = 0;
    std::vector<TerrainSampleSource*> terrain_sample_sources_;
    VegetationSource* vegetation_source_ = nullptr;
    std::vector<VegetationDraw> vegetation_draws_;  // this frame's camera draws, then the directional views' casters; Bucket::vegetation indexes them
    std::size_t vegetation_camera_draws_ = 0;
    std::vector<local_shadows::Box> vegetation_caster_boxes_;
    bool vegetation_casts_ = false;  // the source collected casters for this frame's directional views
    mutable std::atomic<std::uint32_t> vegetation_commands_{0};
    std::vector<std::uint32_t> terrain_sample_words_;
    bool terrain_sample_wanted_ = false;  // want_terrain_sample since the last begin_frame
    std::uint32_t terrain_sample_buffer_ = 0;
    std::uint32_t terrain_sample_frame_ = 0;
    std::uint64_t terrain_sample_list_version_ = 0, terrain_sample_warned_version_ = 0;
    bool terrain_sample_buf_warned_ = false;
    void upload_terrain_sample(const RenderSettings& settings);
    bool terrain_sample_cells_ = false;  // this frame's block holds a layer read through cells
    [[nodiscard]] bool terrain_cells(const RenderSettings& settings) const noexcept;
    [[nodiscard]] bool samples_terrain(std::uint32_t program) const noexcept;  // a mesh or plant graph that reads the sample block
    [[nodiscard]] bool samples_terrain(std::string_view shader) const noexcept;
    [[nodiscard]] bool census_terrain_cells(const RenderSettings& settings) const;
    // The frame's bit of such a graph's variant, 0 of every other program's
    [[nodiscard]] std::uint32_t cells_bit(std::uint32_t program) const noexcept { return terrain_sample_cells_ && samples_terrain(program) ? static_cast<std::uint32_t>(kLitGraphCells) : 0u; }
    void apply_material_sampler_rule(const RenderSettings& settings);
    bool metal_quad_guard_ = false;
    void apply_metal_quad_guard(bool on);
    // texture slots: the record buffer the sample's draws bind, its source and layout, and the copy lists the device has not passed
    rhi::BufferHandle terrain_sample_records_;
    TerrainSampleSource* terrain_sample_records_source_ = nullptr;
    std::uint64_t terrain_sample_records_layout_ = 0;
    struct TerrainSampleCopy { rhi::CommandList* list = nullptr; std::uint64_t fence = 0; };
    std::vector<TerrainSampleCopy> terrain_sample_copies_;
    void upload_terrain_sample_records(const RenderSettings& settings);
    std::vector<rendergraph::ResourceUse> procedural_reads_;  // what the prepass and the forward pass read of the sources' passes this frame, the shadow views of those ahead of them
    friend class SceneClipmap;
    struct ProviderEntry {
        ClipmapProvider* source = nullptr;
        std::weak_ptr<ClipmapProvider> reader;
        std::shared_ptr<JageBorrowedProvider> borrowed;
    };
    std::vector<ProviderEntry> clipmap_providers_;
    struct JageGather;
    std::shared_ptr<JageGather> gather_;
    std::uint32_t gather_result_ = 0xFFFFFFFFu;
    std::string_view gather_gate_;
    bool measure_ray_ = false, gather_refused_ = false;
    void reserve_gather(const RenderSettings& settings, const PixelRect& rect);
    void prepare_gather(const RenderSettings& settings);
    void gather_passes(rendergraph::Graph& graph, const RenderSettings& settings);
    void gather_capture(rendergraph::Graph& graph, rendergraph::TextureId color);
    void gather_view(rendergraph::Graph& graph, rendergraph::TextureId color, const RenderSettings& settings);
    void reset_gather() noexcept;
    std::unique_ptr<SceneClipmap> scene_clipmap_;
    std::vector<std::unique_ptr<SceneClipmap>> retired_clipmaps_;
    std::unique_ptr<ContactShadows> contact_shadows_;
    struct Reflections;
    std::shared_ptr<Reflections> reflections_;  // the lit history and the traced reflections of every camera (reflections.cpp)
    [[nodiscard]] std::string_view reflections_refusal(const RenderSettings& settings) const noexcept;
    [[nodiscard]] bool reflections_wanted(const RenderSettings& settings) const noexcept;
    [[nodiscard]] bool reflections_light_field(const RenderSettings& settings) const noexcept;  // the clipmap's cells carry light for the rays
    void begin_reflections(const RenderSettings& settings);
    [[nodiscard]] bool glass_traced() const noexcept;  // this frame traces the transparents
    void prepare_reflections(const RenderSettings& settings);  // before the camera block, which names this frame's result
    void reflection_camera_words(std::uint32_t (&out)[4], std::uint32_t (&glass)[4]) const noexcept;
    [[nodiscard]] bool prepare_water_trace(const rendergraph::Graph& graph);
    void record_reflections(rendergraph::Graph& graph, const RenderSettings& settings, std::span<const rendergraph::ResourceUse> scene_reads);
    void capture_lit(rendergraph::Graph& graph, rendergraph::TextureId color);
    // one mirror ray a texel from the surfaces of a prepass of their own (the transparents, the water); `words` the ReflectionFrame
    void trace_surface(rendergraph::Graph& graph, std::string_view name, std::span<const std::uint32_t, 16> words, rendergraph::TextureId front, rendergraph::TextureId normals, rendergraph::TextureId held, rendergraph::TextureId light, rendergraph::TextureId shape);
    void reflections_view(rendergraph::Graph& graph, rendergraph::TextureId color, const RenderSettings& settings);
    void cut_reflections() noexcept;
    ecs::World* frame_world_ = nullptr;                       // the world record_frame renders
    std::vector<ProceduralDraw> procedural_draws_;
    std::uint32_t procedural_drawn_ = 0;
    rhi::BufferHandle cluster_buffer_, instance_buffer_, light_buffer_, camera_buffer_, indirect_buffer_;
    std::uint64_t cluster_bytes_ = 0;
    bool motion_depth_ = false;                     // this frame writes the linear depth beside the colour, with the velocity in kFormMotion
    std::uint8_t forward_form_ = 0;                 // the opaque forward pass's targets: kFormColor, kFormMotion or kFormDepth
    bool forward_split_ = false;                    // the forward pass splits at the opaques this frame
    std::uint32_t main_light_ = 0;                  // the light record index plus one of the frame's main light, 0 none
    bool main_shadow_fills_ = false;                // a packed directional fill takes the main light's shadow (CameraData shadow_last.w)
    std::vector<std::uint32_t> uniform_row_;        // the list every cluster holds when the lights reach all of them (count, then indices)
    std::vector<std::uint8_t> uniform_clusters_;    // that row for every cluster, kept while the row and the cluster count stay
    RenderStats stats_;
    std::unique_ptr<ViewWork> work_;
    rhi::Format scene_depth_format_ = rhi::Format::D32Float;
    bool stencil_configured_ = false;
    bool stencil_active_ = false;
    bool stencil_device_refused_ = false;
    std::set<std::string, std::less<>> stencil_warned_materials_;
    bool stencil_awaited_ = false;
    void apply_bucket_stencil(Bucket& b, std::uint32_t material);
    // Stencil on its way: the pipelines keyed without the scene depth format, made for the target with stencil, and the sprite masks' draws they are for.
    struct StencilTurn {
        decltype(pipelines_) pipelines;
        decltype(pending_pipelines_) pending_pipelines;
        decltype(skybox_pipelines_) skybox;
        decltype(pending_skybox_) pending_skybox;
        decltype(background_pipelines_) background;
        decltype(pending_background_) pending_background;
        std::vector<Bucket> mask_draws;
    };
    std::unique_ptr<StencilTurn> stencil_turn_;
    void swap_stencil_turn();  // the turn's pipelines and target for the frame's, and back
    void drop_stencil_turn();  // what it made and asked for
    void end_stencil_turn();   // the frames draw with it from now on
    [[nodiscard]] Bucket procedural_bucket(std::uint32_t material, const GpuMaterial& rec, const RenderSettings& settings, std::uint32_t lit_frame);
    void clear_decal_pipelines();
    bool ready_ = false;
    bool shaders_ahead_ = false;  // shader_maker was asked for this start
    void make_shaders_ahead(std::span<const shaders::CompileRequest> requests);
    std::mutex ahead_mutex_;
    std::set<std::uint64_t> ahead_taken_;  // the keys of the stages it made or makes
    std::vector<std::pair<RendererStartWork, std::shared_ptr<void>>> started_;  // run_start_work's, not taken yet
    bool asks_plain_water_ = false;      // a live start's frames ask for the water's first surface, where the pack holds it
    bool start_over_ = false;            // before it a frame asks for this surface with water in it alone
    bool asks_ahead_ = false;            // while a job is asked for that nothing drawn wants: no count holds it
    bool plain_water_comes_ = false, plain_water_ahead_ = true;
    std::uint64_t asked_before_ = ~std::uint64_t{0};  // the jobs asked for up to the frame before
    std::optional<Bucket> plain_water_;  // that surface, once a frame asked for it
    void ask_plain_water(std::uint32_t samples, bool ldr);  // ahead of any water, of the stand-ins' own thread: at once with water in the world, else at rest
    [[nodiscard]] bool ask_drawn_water(const PipelineKey& key);  // for water in the frame: counted with the other programs
    // A draw that wants a job asked for ahead of it: the job counts from here on, and goes to the lanes if nothing began it.
    void want(const std::shared_ptr<PipelineJob>& job);
    struct WorldDraw { std::uint64_t form = 0; bool first = false; };  // the material's variant and state it was named with; first: a source's
    struct WorldForms {
        std::uint32_t samples = 0;
        bool ldr = false, blended_motion = false;
        KeyedSettings keyed;
        bool operator==(const WorldForms&) const = default;
    };
    bool world_ahead_ = false, world_water_ = false, world_looked_ = false;  // looked: this frame asked for what is left
    std::map<CasterId, WorldDraw> world_named_;  // all the world held so far, while their materials live
    std::vector<CasterId> world_left_;           // of them, in this order, those with a program to come
    std::size_t world_names_kept_ = 0;
    WorldForms world_forms_;
    std::atomic<std::uint64_t> world_asked_{0}, world_unfinished_{0};
    [[nodiscard]] bool asks_world() const noexcept { return world_ahead_ && start_over_ && pipeline_maker_ != nullptr; }
    [[nodiscard]] bool world_job_waits() const;  // one asked for ahead of the view is not begun
    void name_in_world(const CasterId& id, bool first);
    [[nodiscard]] bool world_draw_made(const CasterId& id, const RenderSettings& settings, std::uint32_t samples, bool ldr, bool shade_once);
    void ask_world(const RenderSettings& settings, std::uint32_t samples, bool ldr, bool shade_once);
    void publish_world() noexcept;
    ImageRun* image_run_ = nullptr;  // start_render_to_image's run: the frame hands its read-back to it
    struct EnvironmentFade {
        PostProgram* program = nullptr;
        float from[7][4] = {}, to[7][4] = {};              // the probes it runs between
        std::uint32_t left = 0;                            // its frames left, the switch among them
        std::uint32_t frames = 0;                          // the interval of the sky the bake took
        std::uint32_t target = 0, change = 0, cuts = 0, tick = 0;
        std::uint32_t flight_start = 0, flight_frames = 0;
        bool flight_presented = false, shown_presented = false;  // the bake in flight and the shown one are a presented sky's
        std::uint32_t flight_cuts = 0, shown_cuts = 0;     // FrameOverride::sky_cuts of the two
        bool stand = false;                                // stand_environment() for the next frame
        bool whole = false;                                // bake_environment_whole() until a frame baked so
    };
    EnvironmentFade env_fade_;
};

// One vertex set through the device's skinning form (csSkin, or vsSkin by vertex capture where compute writes no buffers), read back
// for renderer.floor (manual 15, "Skinned meshes"); weights: 12 words a vertex as skinning.slang, palette: 12 floats a joint.
struct SkinProbe {
    std::vector<GpuVertex> source;
    std::vector<std::uint32_t> weights;
    std::vector<float> palette;
    std::uint32_t influences = 4, morph = 0;
};
[[nodiscard]] bool run_skin_probe(rhi::Device& device, const SkinProbe& probe, std::vector<GpuVertex>& out, bool& captured, std::string& error);

// A full-screen feature: a Slang shader importing `feature` (feature.slang), drawn onto the camera colour.
struct FullscreenFeatureDesc {
    std::string name = "Full Screen Pass";
    std::string shader;                 // path to the .slang file
    std::string entry = "fsMain";
    RenderPassEvent event = RenderPassEvent::AfterRenderingPostProcessing;
    int offset = 0;
    bool blend = false;
    float reactive = 0.0f;              // 0 to 1: in a frame of the temporal method, laid over the motion target's reactive channel where the pass covers
    float params[32] = {};
};
class FullscreenFeature final : public RendererFeature {
public:
    explicit FullscreenFeature(FullscreenFeatureDesc desc) : desc_(std::move(desc)) {}
    [[nodiscard]] std::string_view name() const noexcept JAGE_LIFETIMEBOUND override { return desc_.name; }
    [[nodiscard]] RenderPassEvent event() const noexcept override { return desc_.event; }
    [[nodiscard]] int event_offset() const noexcept override { return desc_.offset; }
    [[nodiscard]] bool requires_velocity() const noexcept override { return true; }  // its shader may read the velocity
    void record(FeatureFrame& frame) override;
    void census(Renderer& renderer, const RenderSettings& settings, FeatureCensus& scene) override;
    [[nodiscard]] FullscreenFeatureDesc& desc() noexcept JAGE_LIFETIMEBOUND { return desc_; }
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
private:
    [[nodiscard]] bool lays_reactive() const noexcept;
    FullscreenFeatureDesc desc_;
    std::string error_;
    bool reactive_reported_ = false;
};

// A renderer made on a thread of its own while its owner's frames go on (manual 05, "Frame threads and loading"): a driver without its cache compiles seconds for it.
class RendererStart {
public:
    explicit RendererStart(rhi::Device& device);
    ~RendererStart();  // waits for the thread; the device outlives it
    RendererStart(const RendererStart&) = delete;
    RendererStart& operator=(const RendererStart&) = delete;
    [[nodiscard]] Renderer& renderer() noexcept JAGE_LIFETIMEBOUND;  // before begin: what it will compile
    void also(std::function<void(Renderer&)> more);  // before begin: what its owner's first picture makes on it, after its own objects on the same thread
    void begin(std::string_view title);         // once; shows as core::Work
    [[nodiscard]] bool done() const noexcept;
    [[nodiscard]] bool fits() const;            // the process's shader settings are the ones it was made for
    [[nodiscard]] std::unique_ptr<Renderer> take(std::string& error);  // on the owner's thread, sharing content; not done: waits, null: it did not start
private:
    struct Shared;
    std::unique_ptr<Shared> shared_;
};

}  // namespace jage::renderer
