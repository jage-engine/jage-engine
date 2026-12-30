#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/vec3d.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/renderer/environment.hpp"

// The water material JAGE/Water (docs/manual/37-water.md): its properties, its record and the frame state its shader reads.
namespace jage::renderer {

// JAGE/Water (water.slang, manual 37): the water material of the ocean, lakes and rivers; the waves come from the water
// renderer's frame (the ocean's FFT cascades), the look from here. Colours are linear.
enum class WaterSurfaceKind : std::uint8_t { Ocean, Lake, River };
struct WaterSurfaceProperties {
    WaterSurfaceKind kind = WaterSurfaceKind::Lake;
    schema::Color deep_color{0.004f, 0.026f, 0.05f, 1};
    schema::Color scatter_color{0.02f, 0.16f, 0.15f, 1};
    schema::Color shallow_color{0.06f, 0.24f, 0.22f, 1};
    schema::Color foam_color{0.82f, 0.86f, 0.88f, 1};
    float roughness = 0.08f;
    float clarity = 8;
    float refraction = 0.35f;
    float shore_fade = 0.6f;
    float foam = 1;
    float scatter = 1;
    float normal_strength = 1;
    float flow_speed = 1;
    float flow_cycle = 4;
    schema::Vec2 flow{0, 0};
    // a lake's or river's flow field (manual 37, "Flow fields"), set by the water renderer: its bindless index (0 none), the world
    // rectangle (least x and z, one over its size), half a texel in u and v, and the look of its foam and streaks
    std::int32_t flow_field = 0;
    schema::Vec4 flow_rect{0, 0, 0, 0};
    schema::Vec4 flow_rotation{0, 0, 0, 1};
    schema::Vec2 flow_texel{0, 0};
    float flow_foam = 1;
    std::int32_t flow_impact = 0;
    float flow_streaks = 1;
    float detail = 0;  // Lake, River: the fine ripple band's strength (0: none)
    float ripple_scale = 1;  // Lake, River: the ripples this many times shorter, a whole number
    float ripple_edge = 0;   // Lake: the band inside its edge over which its own ripples blend in from the world's (m)
    schema::Vec2 ripple_half{0, 0};  // Lake: its half size in x and z
    // Lake: per side (-x, +x, -z, +z) the stretch another body meets, 0 none; River: its banks (render.cpp's meet_lake)
    schema::Vec4 ripple_sides{0, 0, 0, 0};
    schema::Vec2 ripple_part{0, 0};  // Lake: the part of its box ripple_map covers in x and in z, packed as ripple_sides
    std::int32_t ripple_map = 0;     // Lake: the bindless index of its distance to the rivers inside its box, 0 none
    float wake_slope = 1;  // gains on the wake field's slope and foam (manual 37, "Wakes")
    float wake_foam = 1;
    // shore surf (manual 37, "Shore surf"): the breaking wave's height (0 none), wavelength, speed, band and swash reach in metres, foam gain
    float surf_height = 0;
    float surf_wavelength = 24;
    float surf_speed = 6;
    float surf_band = 16;
    float surf_reach = 8;
    float surf_foam = 1;
    // its look, 0 to 1 each: how much the waves differ, the foam breaks up and the sheet drains in channels; seconds the wet sand dries in
    float surf_variation = 0.5f;
    float surf_breakup = 0.5f;
    float surf_channels = 1;
    float surf_drying = 5;
    // the program variant the water renderer picks: a wake field bound this frame, the surface detail (WaterSurfaceDetail: 1 Low, 2 Full)
    std::int32_t wake_field = 0;
    std::int32_t surface_detail = 2;
    std::int32_t dry_volumes = 0;    // 1 beside sea volumes, 2 beside hulls (manual 37, "Dry volumes")
    // underwater (manual 37, "Underwater"), 0 to 1 each: the light the waves focus on the ground, the shafts of light, the picture's sway
    float caustics = 0;
    float shafts = 0;
    float distortion = 0;
    // the drift of a body without a flow field since each phase began (xy the first, zw the second), their blend, and 1 while its flow has changed since
    schema::Vec4 flow_drift{0, 0, 0, 0};
    float flow_drift_blend = 0;
    std::int32_t flow_drift_active = 0;
    // a river's banks: the drift of the lake they meet and 1 plus that lake's blend while it holds, 0 none
    float lake_drift_state = 0;
    schema::Vec4 lake_drift{0, 0, 0, 0};
    std::int32_t view = 0;           // WaterView: what the program variant draws, set by the water renderer
    std::int32_t render_queue = -1;  // -1: 2990, after the opaques and before the transparents
};

// What a water material draws: the surface seen from above; the picture of a camera in the water: the medium in front of the opaques, the
// surface seen from below, the line the surface draws across the lens (manual 37, "Underwater")
enum class WaterView : std::uint8_t { Surface = 0, Medium = 1, Below = 2, Line = 3 };

inline constexpr std::string_view kJageWater = "JAGE/Water";
// the render queue of the material: its own, or 2990
[[nodiscard]] std::int32_t water_render_queue(const WaterSurfaceProperties& p) noexcept;
// the program variant: 1 a flow field, 2 a wake field, 4 the low surface detail, 8 shore surf; from 16 the ocean beside dry volumes: 1 wake, 2 low, 4 surf;
// with caustics at full surface detail from 24: 1 a flow field, 2 a wake field, 4 shore surf, from 32 beside dry volumes: 1 wake, 2 surf
[[nodiscard]] std::uint32_t water_variant(const WaterSurfaceProperties& p) noexcept;
// and a camera in the water: 36 the medium, 38 the surface from below (one more at low surface detail each), 40 the line across the lens
inline constexpr std::uint32_t kWaterVariants = 53, kWaterHullVariant = 41;
inline constexpr std::uint32_t kWaterCausticVariant = 24, kWaterMediumVariant = 36, kWaterBelowVariant = 38, kWaterLineVariant = 40;
inline constexpr std::uint32_t kPlainWaterVariant = 4;  // what the water draws with until its own form is made

// ---- the GPU record (mirrored in engine/shaders/library/renderer/water.slang) ----
struct GpuWaterSurface {
    float deep_color[4], scatter_color[4], shallow_color[4], foam_color[4];
    float roughness, clarity, refraction, shore_fade;
    float kind, flow_speed, flow_cycle, normal_strength;
    float flow[2], foam, scatter;
    float flow_rect[4];
    float flow_field, flow_texel[2], flow_foam;
    float flow_streaks, detail, wake_slope, wake_foam;
    float ripple_scale, ripple_edge, ripple_half[2];
    float ripple_sides[4];
    float surf[4];   // height, wavelength, speed, band
    float surf2[4];  // reach, foam, surf_look_code
    float under[4];  // caustics, shafts, distortion, impact mask
    float flow_rotation[4];
    float ripple_part[2], ripple_map, pad1;
    float flow_drift[4];
    float flow_drift_active, flow_drift_blend, lake_drift_state, pad0;
    float lake_drift[4];
};
static_assert(sizeof(GpuWaterSurface) == 320, "GpuWaterSurface mirrors WaterMaterial in water.slang");
// A material's own record in the extension buffer, with the byte offsets of its texture fields and of its sampler fields.
struct MaterialRecord {
    static constexpr std::uint32_t kNoSampler = 0xFFFFFFFFu;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint32_t> textures;  // byte offsets of the bindless texture indices
    std::vector<std::string> properties;  // the property of each texture field, in `textures` order
    // per texture field: byte offset of its sampler field; kNoSampler where the shader reads another texture's or none
    std::vector<std::uint32_t> samplers;
};
[[nodiscard]] MaterialRecord water_record(const WaterSurfaceProperties& p);

// What a waterfall draws (water_fall.slang, manual 37): the falling sheet, the foam on its pool, the spray and the mist, the wet rock
enum class WaterFallPart : std::uint8_t { Sheet = 0, Pool = 1, Spray = 2, Wet = 3 };
inline constexpr std::uint32_t kWaterFallParts = 4;
inline constexpr std::string_view kWaterFallShader = "JAGE/Waterfall";
struct GpuWaterFall {
    float deep_color[3], roughness;
    float scatter_color[3], clarity;       // the colour times its gain
    float shallow_color[3], refraction;
    float foam_color[3], part;             // WaterFallPart, set by add_water_fall
    float edge[3], width;                  // in the world: the middle of the water over the edge
    float landing[3], width_foot;          // and where it lands
    float along[2], launch, seconds;       // the level way over the edge in x and z, m/s over it, seconds to the landing
    float impact, discharge, breaks, closed;   // m/s at the landing, m2/s over each metre of the edge, metres of thickness it comes apart at, the seconds until the sheet has closed
    float foam, spray, mist, wet;
    float reach, wave, seed, pool;         // metres the foam and the wet rock reach, how far the pool's level may wave, a whole number, 1 with water below
    float drift[2], across[2];             // the pool's own flow in x and z, the way across at the landing
    float carried;                         // metres the pool's flow carries the foam
    std::uint32_t lit, shaded, sampler;    // the spray's two pictures and their sampler, set by add_water_fall
    float ledges[4][4];                    // where it strikes the rock: metres across, below the edge and out from it, m/s
};
static_assert(sizeof(GpuWaterFall) == 256, "GpuWaterFall mirrors FallRecord in water_fall.slang");
class MaterialStore;
// A part's material under its key, made or rewritten in place; `sampler`: the store's record sampler (TextureStore::clamp_sampler).
// `lit` and `shaded`: the spray's two pictures (jage::water's spray book), 0 for the other parts.
std::uint32_t add_water_fall(MaterialStore& materials, std::string_view key, WaterFallPart part, bool low, GpuWaterFall record, std::uint32_t sampler, std::uint32_t lit = 0, std::uint32_t shaded = 0);

// mirrors WaterGlobals in water_common.slang (constant buffer gWater)
struct GpuWaterGlobals {
    std::uint32_t scene_samplers[4];  // x the camera depth texture's point sampler, y the camera opaque texture's linear sampler; z and w 0
    std::uint32_t water_displacement[4], water_derivatives[4], water_targets[4];
    float water_tiles[4], water_ocean[4], water_wind[4];
    std::uint32_t water_zone_info[4];  // the weather zones' records, the zone sea sets (1 to y)
    std::uint32_t water_sea_displacement[kZoneSeaSets][4], water_sea_derivatives[kZoneSeaSets][4];  // per zone sea set its cascades 0 to 2
    WeatherZoneGpu water_zones[kWeatherZones];
    std::uint32_t water_reflection[4];  // the screen-space reflection (0 none) and its sampler, the reflection mode (WaterReflection), its texels per pixel
    float water_wrap[2][4];             // the render origin modulo each cascade's tile (water_wraps)
    float water_phase[3][4];            // current scene directions into the retained wave frame
    float water_surface[4];             // z the water and weather tier drawn (WaterFrame::tier), w the seconds the water's clock ran since the frame before; x the frame before's normal target (0 none), y 0
    std::uint32_t water_wake[4];        // the wake field (manual 37, "Wakes"): fine and coarse level, sampler, fine height; 0 none
    float water_wake_rect[2][4];        // per level: centre x and z relative to the render origin, 1 / extent, texel in metres
    float water_slope_variance[4];      // the cascades' mean squared slopes (WaterFrame): slopes below a pixel as roughness; w the fine ripples' tile
    float water_detail[4];              // x the surface detail (WaterSurfaceDetail: 1 Low, 2 Full)
    float water_clock[4];               // the flow phases' seconds of lakes and rivers (the water clock when set) as shader_clock_split splits them
    std::uint32_t water_dry[4];         // the volumes the ocean stays out of (WaterFrame::dry): index and fields plus one, first list word, first record row
    float water_dry_place[4];           // the render origin less the index's in x and z, its height, one over the index's side
};
static_assert(sizeof(GpuWaterGlobals) == 2384, "GpuWaterGlobals mirrors WaterGlobals in water_common.slang");

// The render origin's x and z modulo each cascade's tile, in double (cascade 0 and 1 in the first row, 2 in the second): what a rest
// position relative to the origin adds to read the world's waves.
void water_wraps(const float (&tiles)[3], const double (&origin)[3], float (&out)[2][4]) noexcept;

// A surf's look in 24 bits, as every pass reads it (shore_profile.slang, surf_look): six each, the seconds in quarters, 0 by the period.
[[nodiscard]] std::uint32_t surf_look_code(float variation, float breakup, float channels, float drying) noexcept;

// The shore surf the ground and the water read (manual 37, "Shore surf"): a camera's shore fields and the body they are made for
struct ShoreSurfFrame {
    struct Field { std::uint32_t index = 0; double corner[2] = {0, 0}; float extent = 0, cell = 0; };  // bindless index (0 none), least world x and z, metres
    Field ground, water;            // the field the last frame's opaques gave, which the ground reads; this frame's, which the water reads
    bool wet = false;               // wet sand: Medium and High
    // the foam texture (lace, bubbles, ripples), its sampler for the ground (linear, repeat, anisotropic) and for the water (no anisotropy)
    std::uint32_t foam_texture = 0, foam_sampler = 0, foam_sampler_flat = 0;
    float level = 0;                // the body's level, world y
    bool sea = false;               // the Ocean, which reads the wave phase frame at height 0, a lake at its own level
    float height = 0, wavelength = 24, speed = 6, band = 16, reach = 8, foam = 1;
    std::uint32_t look = 0;         // surf_look_code
};

// The dry volumes' index and fields (manual 37, "Dry volumes") as water_dry.slang reads them; devices with texture slots bind the buffers
struct DryFrame {
    rhi::BufferHandle index, fields;
    std::uint32_t at[4] = {0, 0, 0, 0};         // their bindless indices plus one (0: no volume), the first list word, the first record row
    double origin[2] = {0, 0};                  // world x and z the index counts from
    float inv_side = 0;                         // one over its side in metres
    void place(const schema::Vec3& render_origin, float (&out)[4]) const noexcept {
        out[0] = static_cast<float>(static_cast<double>(render_origin.x) - origin[0]);
        out[1] = render_origin.y;
        out[2] = static_cast<float>(static_cast<double>(render_origin.z) - origin[1]);
        out[3] = inv_side;
    }
};

// How the water reflects (manual 37, "Reflection per tier"): environment and nearest probe, screen-space over them at half or full resolution
enum class WaterReflection : std::uint32_t { Probe = 0, ScreenHalf = 1, ScreenFull = 2 };
// What JAGE/Water reads of the water renderer each frame (Renderer::set_water_frame): bindless indices in the global range.
// Where a camera's lens is, and the water it is in (manual 37, "Underwater"); the values are CameraData::water_medium.w's
enum class WaterLens : std::uint8_t { Air = 0, AtSurface = 1, Under = 2, DryVolume = 3 };
struct UnderwaterFrame {
    WaterLens lens = WaterLens::Air;
    float extinction[3] = {0, 0, 0};  // per metre
    float glow[3] = {0, 0, 0};        // the body's deep colour
    float scatter[3] = {0, 0, 0};     // its scatter colour times its strength
    float light_loss = 0;             // the daylight's loss per metre of depth over the extinction
    float height = 0;                 // the surface's height in the world at the camera, and its slope along x and z
    float slope[2] = {0, 0};
    std::uint32_t map = 0;            // at the surface: the drawn surface over the near plane (R32F, metres under kLensMapTop over the camera), 0 none
    float map_half = 0;               // half the map's side in metres
};
inline constexpr float kLensMapTop = 40;  // water_under.slang's kMapTop
// Two triangles of a wet bank or the bounds of a run of them, after the probe records (wet.slang).
struct WaterBank {
    float hi[4]{}, lo[4]{};  // w: records in a run (0 a leaf, -1 the sea), height of the wet band
    float marks[4]{};        // rise and film of the high and the recent water marks
    float face[2][4][4]{};   // three vertices relative to lo and the triangle's altitudes
};
struct WaterFrame {
    std::uint32_t displacement[3] = {0, 0, 0};  // per cascade: RGBA16F x, y, z displacement and foam, 0 none
    std::uint32_t derivatives[3] = {0, 0, 0};   // per cascade: RGBA16F height slopes x and z, displacement derivatives xx and zz (mip chain)
    std::uint32_t sampler = 0;                  // linear, repeat, anisotropic
    std::uint32_t front_depth = 0;              // the water depth pre-pass: nearest water surface's linear view depth (R32F), 0 none
    std::uint32_t front_sampler = 0;            // point, clamp
    std::uint32_t cascades = 0;                 // 0: no ocean waves this frame
    std::uint32_t size = 0;                     // the two large cascades' table size (texels per side)
    std::uint32_t small_size = 0;               // the smallest cascade's table size (the quality tier's)
    float tiles[3] = {512, 96, 18};             // cascade tile sizes in metres
    std::uint32_t front_normal_before = 0;      // the pre-pass's normals of this camera's frame before (RGBA16F), 0 none
    double phase_origin[3]{};                    // the render origin in the wave field's retained scene frame
    float phase_rotation[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};  // current scene directions into that frame; w the shift per metre of height (x, z) and the render origin's height (y)
    float level = 0;                            // the ocean's mean sea level
    float render_distance = 12000;              // the ocean grid's radius
    float grid_snap = 1;                        // the grid's innermost spacing: the camera offset snaps to it
    float choppiness = 1;
    float foam_bias = 0;                        // Jacobian threshold of whitecaps: higher, more foam
    float wind[2] = {0, 1};                     // wind direction (xz, unit)
    float wind_speed = 0;
    // the zone seas (manual 37): sets 1 to `sea_sets`, and the zones in blending order (extent.z the set it reads, 0 the world's)
    std::uint32_t sea_sets = 0;
    std::uint32_t sea_displacement[kZoneSeaSets][3] = {};
    std::uint32_t sea_derivatives[kZoneSeaSets][3] = {};
    std::uint32_t zone_count = 0;
    WeatherZoneGpu zones[kWeatherZones];
    WaterReflection reflection_mode = WaterReflection::Probe;
    std::uint32_t reflection = 0;               // the screen-space reflection (RGBA16F: the hit's colour, its weight; 0 none)
    std::uint32_t reflection_sampler = 0;       // linear, clamp
    std::uint32_t reflection_span = 1;          // pixels per reflection texel along each axis (2 at half resolution)
    // the water clock of lakes and rivers (manual 37, "The water clock"): their flow, foam and wakes run on it when set
    bool surface_time_set = false;
    float flow_step = 0;                        // the seconds flow_time ran since this camera's frame before; 0 after a jump
    double flow_time = 0;                       // the seconds lakes' and rivers' flow phases run at: the water clock when set, else the presentation clock
    std::uint32_t tier = 3;                     // the water and weather tier drawn (WaterWeatherTier: 1 Low, 2 Medium, 3 High)
    std::uint32_t surface_detail = 2;           // the surface detail drawn (WaterSurfaceDetail: 1 Low, 2 Full)
    float slope_variance[3] = {0, 0, 0};        // the world sea's cascades' mean squared slopes
    // the wake field (manual 37, "Wakes"): fine and coarse level, their sampler, the fine height; 0 none
    std::uint32_t wake[4] = {0, 0, 0, 0};
    std::uint32_t near_ripples = 0;             // the fine ripples' tile (manual 37), 0 none
    double wake_centre[2][2] = {};              // per level: its centre's world x and z
    float wake_extent[2] = {0, 0};              // per level: metres a side
    float wake_texel[2] = {0, 0};               // per level: metres a texel
    ShoreSurfFrame shore;  // the shore surf (manual 37, "Shore surf")
    DryFrame dry;          // the volumes the ocean stays out of (manual 37, "Dry volumes")
    UnderwaterFrame under;
    bool programs_pending = false;  // the surface draws before the wave and depth programs arrive
    std::vector<WaterBank> banks;
    std::uint64_t banks_key = 0;  // of the boxes and the marks' heights in `banks`; 0 without one: every surface counts as at a bank
    // On texture slots the sea bank reads the dry volumes after the banks in the probe table.
    std::shared_ptr<const std::vector<std::uint8_t>> bank_index, bank_fields;
};
[[nodiscard]] core::Vec3d water_phase_position(const WaterFrame& frame, core::Vec3d relative) noexcept;
// The shore surf's place in the wave phase frame: a step in x and z by rows, the render origin there.
void shore_surf_place(const WaterFrame& frame, float (&phase)[4], float (&place)[4]) noexcept;
[[nodiscard]] core::Vec3d water_phase_direction_to_current(const WaterFrame& frame, core::Vec3d phase) noexcept;

}  // namespace jage::renderer
