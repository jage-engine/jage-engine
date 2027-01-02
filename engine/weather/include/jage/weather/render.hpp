#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/weather/weather.hpp"

namespace jage::renderer { class Renderer; struct RenderSettings; }

// The sky and weather renderer (manual 38, "Rendering"): every renderer draws the physical sky, owns the sun, fogs, rains and clouds the
// world's Sky and Weather once it is ready; hosts that make a renderer outside the extension list attach it themselves.
namespace jage::weather {

struct RenderClock { std::uint64_t step; std::uint32_t hz; };
[[nodiscard]] RenderClock render_clock(const renderer::RenderSettings& settings);
// The seconds the waves, gusts and rain are drawn at, between the two completed states. A preview uses its own time.
[[nodiscard]] double render_seconds(const renderer::RenderSettings& settings);

void attach_renderer(renderer::Renderer& r);
void detach_renderer(renderer::Renderer& r);

// What the weather renderer did for the last frame of a renderer, and what it did since it was attached.
struct RenderStats {
    bool sky = false;                 // the physical sky owns the frame's environment
    bool layer_clouds = false;        // the sky draws the base cloud layer
    bool volumetric_clouds = false;   // the raymarched clouds draw
    float cloud_fade = 1;             // their share while they fade in over the layer in live play
    bool cloud_moonlit = false;       // they take the moon's light: it outshines the sun at the shell's top
    bool rain = false;                // the rain draws
    bool overhead = false;            // it asked for the map from above, for the rain or the lying snow (manual 15, "The map from above")
    std::uint32_t table_builds = 0;   // sky-view tables built on the CPU since attaching
    std::uint32_t gpu_table_builds = 0;  // sky-view tables built on the GPU since attaching (manual 38, "The sky-view table on the GPU")
    bool gpu_tables = false;          // the last frame's table came from the GPU
    double table_gpu_ms = 0;          // the GPU time of the last GPU build whose timestamps resolved
    std::uint32_t table_blocking = 0; // of them those a frame's begin built or waited for (frames that follow each other: the start alone; later tables land when ready)
    std::uint32_t table_hits = 0;     // tables shown again from the kept ones without a build
    bool table_pending = false;       // a table builds on the job pool, the last one shown until it lands, or fades in
    bool table_ambient = false;       // the ambient probe bakes from a table of its own: the sky shows a share of the moon's light
    bool moon_face = false;           // the moon draws the Sky's face texture
    double table_wait_ms = 0;         // the last wait of a frame's begin for a table from the pool
    std::uint32_t table_yields = 0;   // late frames that handed none of a building table's rows to the pool
    std::uint32_t table_late = 0;         // tables not finished at their frame: the last one stayed until they were
    std::uint32_t table_late_frames = 0;  // the most frames one of them showed after its frame (a building one counts)
    double table_wait_worst_ms = 0;       // the longest a frame's begin built or waited for a table since attaching
    std::uint32_t rain_streaks = 0;
    std::uint32_t rain_pipelines = 0;         // three draws and, where supported, three sheet forms, depth and three drop kernels
    float rain_impact_rate = 0;               // impacts a second around the camera (manual 38, "Rain impacts"); 0 none
    std::uint32_t rain_impacts = 0, rain_impacts_water = 0, rain_decals = 0;  // the last frame's impacts, those on water, the decals they left
    std::uint32_t rain_splashes = 0;          // the impacts whose built-in splash is in the air
    std::uint64_t rain_impacts_total = 0, rain_decals_total = 0;  // since attaching
    double rain_impacts_ms = 0;               // the CPU time of the last frame's impacts
    double table_ms = 0;              // the last table build: atmosphere tables and sky view on the CPU
    double milky_way_ms = 0;          // the last Milky Way texture, made on the CPU when the stars' axis turns
    std::uint32_t milky_way_bytes = 0; // its texture's size while it draws, 0 when off and at the tier Low
    std::uint64_t sky_key = 0;        // what the environment bake keys on
    float sun_direction[3] = {0, 1, 0};
    float lut_sun_direction[3] = {0, 1, 0};   // the quantized direction the table was built for
    float table_altitude = 2;                 // the camera altitude the table was built for (finer steps inside a fog layer)
    std::uint32_t cloud_history_frames = 0;   // the frames the volumetric clouds' history averaged in the last frame (1: it started)
    float cloud_ev100 = 15;                   // the EV100 of the display units the clouds are stored in: a metering camera's in whole stops
    std::uint32_t weather_zones = 0;          // the weather zones the last frame's fog, clouds and rain read (at most kWeatherZones)
    std::uint32_t weather_zones_total = 0;    // the world's weather zones; those beyond the frame's reach draw nothing
    std::uint32_t weather_zones_reached = 0;  // of them the zones within the frame's reach (more than kWeatherZones: the nearest draw)
    WaterWeatherTier tier = WaterWeatherTier::High;  // the last frame's water and weather tier (manual 38, "Quality tiers"), never Auto
    std::uint32_t cloud_span = 0;             // pixels per volumetric march texel along each axis: 2 at High, 4 at Medium and Low, 1 at full resolution, or the key's; 0 none
    std::uint32_t cloud_history_span = 0;     // pixels per history texel along each axis: 1, or 2 with the renderer key; 0 without the volumetric clouds
    std::uint32_t cloud_steps = 0;            // the most steps a volumetric march ray takes: 128, 96 or 64 by the tier, or the key's; 0 none
    std::uint32_t cloud_march_groups = 0;     // the groups of 8 x 8 rays the last volumetric march ran as; 0 where it is drawn (manual 38, "The march")
    std::uint32_t cloud_march_form = 0;       // what the volumetric march leaves out: 0 nothing, 1 the second layer, 2 the land and the spread too (manual 38, "The march's forms")
    float sun_disc = 1;                       // the clouds' transmittance before the sun's disc (Weather.sun_shadow Disc; 1 with Mean)
    double sun_disc_us = 0;                   // the CPU time of that evaluation in the last frame
    float shaft_sunlight = 1;                 // the mean sunlight under the clouds the light shafts took (manual 38, "Light shafts"); 1 without
    bool shaft_sunlight_pending = false;      // a new seed's is on its way in live play: a background job makes its plan, or it comes in over the last one
    double table_fade_ms = 0;                 // the last step of a table's fade on the CPU: its blend and the upload of its two textures
    std::uint32_t cloud_map_builds = 0;       // weather maps built since attaching (manual 38, "The cloud model")
    double cloud_map_ms = 0;                  // the last one's build and upload on the CPU, over all its frames
    double cloud_map_frame_ms = 0;            // the last one's most expensive frame
    std::uint32_t cloud_map_frames = 0;       // the frames the last one took: 1 built whole in a still, 32 built over frames, 0 built by a background job in live play
    std::uint64_t cloud_map_hash = 0;         // the last one's bytes
    bool cloud_detail = false;                // the march eroded the edges with the detail noise (manual 38, "Detail")
    bool cloud_near = false;                  // the march took its first metres in the near span's finer steps (manual 38, "Flying through")
    bool cloud_alto = false;                  // the march drew the alto shell (manual 38, "The alto shell and the cirrus")
    bool cloud_cirrus = false;                // the march drew the cirrus volume; without it the sky draws its 2D cirrus
    bool cloud_far_deck = false;              // the march continued into the far deck (manual 38, "The far deck")
    std::uint32_t cloud_shadow = 0;           // the clouds' shadow map's texels across the last camera's main light read (manual 38, "Cloud shadows"); 0 none
    std::uint32_t layer_shadow_draws = 0;     // the layer tier's shadow maps drawn since attaching: the wind moves one between them
    std::uint32_t cloud_land_draws = 0;       // how often the clouds' view of the land was worked out since attaching: with the land, the weather or the moisture
    std::uint32_t cloud_tile_draws = 0;       // how many tables of the heights the clouds take per tile of the weather map were finished since attaching
    bool cloud_spans = false;                 // the last frame's march took the spans of its rays, not the whole rays
    std::uint32_t cloud_tile_rows = 0;        // the rows of their parts drawn, 256 a table: eight a frame in live play, a whole table at once for a still
    float cloud_shadow_share = 1;             // the new shadow map's share while it fades in over the last one (manual 38, "Cloud shadows"); 1 without a fade
    std::uint32_t sky_decks = 0;              // the sky decks drawn whole for the environment bake since attaching
    std::uint64_t cloud_shadow_bytes = 0;     // the shadow maps' and the sky decks' textures allocated after the last frame
    double cloud_noise_ms = 0;                // the process's noises: read from the derivation cache or built, then uploaded
    bool cloud_noise_cached = false;          // they came from the derivation cache
    std::uint64_t cloud_history_bytes = 0;    // the clouds' history targets allocated after the last frame
    std::uint64_t cloud_noise_bytes = 0;      // the clouds' noises and column means' table on the device after the last frame
    float cloud_ambient_low[3] = {0, 0, 0};   // the clouds' ambient light at their base the last frame: the sky's haze and the bounce
    float table_ev100 = 15;  // the units of the cloud lights before the march rescales them
    float cloud_ambient_top[3] = {}, cloud_direct[3] = {};  // the sky above and the direct light at the base, in the same units
    double cloud_drift[2] = {0, 0};           // the drift the last frame sampled the clouds at: the wind integrated over its time steps (m)
    float cloud_cirrus_axis[2] = {1, 0};      // the cirrus fibres' axis (the drift's direction)
    double cloud_cirrus_offset[2] = {0, 0};   // the cirrus fibres' frame's offset along (in fibre lengths) and across it (m)
    double cloud_cirrus_at_camera[2] = {0, 0};  // the frame camera's spot in that frame as the march's constants give it
    std::uint64_t cloud_map_bytes = 0;        // the weather map's texture allocated after the last frame
};
[[nodiscard]] RenderStats render_stats(const renderer::Renderer& r);
// Where a drop of the last frame ended (manual 38, "Rain impacts"): the world point and the surface's normal there. On water it left no
// decal; under `waves` it lies on a sea too rough for a splash.
struct RainImpact { double position[3] = {0, 0, 0}; Vec3 normal{0, 1, 0}; bool water = false, waves = false, decal = false; };
[[nodiscard]] std::vector<RainImpact> rain_impacts(const renderer::Renderer& r);
// What the water does with the impacts: it lifts each one under its surface back along the fall onto it and says so. The water renderer
// registers it; without one the rain falls through to the ground.
using RainWaterQuery = void (*)(ecs::World& world, RenderClock clock, Vec3 fall, std::span<RainImpact> impacts);
void register_rain_water(RainWaterQuery query) noexcept;
// The sky-view table the sky samples, in display units (luminance times pi times the display scale), as the last frame left it;
// `air`: the air's own light over the ray's opacity, the GPU's only.
[[nodiscard]] bool read_sky_table(const renderer::Renderer& r, std::vector<float>& rgb, std::uint32_t& width, std::uint32_t& height, bool air = false);
// The CPU's table (build_sky_view's texels) or its air for the inputs of the last table built on the GPU, in the same units: false without one.
[[nodiscard]] bool cpu_sky_table(const renderer::Renderer& r, std::vector<float>& rgb, bool air = false);
// What the volumetric clouds' march writes (tests), with the cloud's opacity: their light; the aerial perspective's transmittance (rgb); the first
// hit's distance in km; their own light with no air; a hundredth of the places a ray looked at, opaque within the clouds' heights (Steps); or what the whole ray finds outside its spans (Lost)
enum class CloudDebug : std::uint8_t { Off = 0, AerialTransmittance = 1, HitDistance = 2, OwnLight = 3, Steps = 4, Lost = 5 };
void set_cloud_debug(renderer::Renderer& r, CloudDebug mode);
// Whether the march leaves out what lies beyond the spans of a ray in which clouds can be (manual 38), on by default; and the tiles whose
// middle lies within `metres` of a place told to hold no cloud, for the test that it is then missing; 0 m gives the clouds back.
void set_cloud_spans(renderer::Renderer& r, bool on);
void empty_cloud_tiles(renderer::Renderer& r, double x, double z, double metres);
// The clouds' history (manual 38, "Accumulation"): a static camera converges in kCloudConvergedFrames; full resolution is the reference
inline constexpr std::uint32_t kCloudConvergedFrames = 32;
void set_cloud_full_resolution(renderer::Renderer& r, bool full);
// The folder the cloud noises are cached in: the engine's derivation cache unless a test names its own.
void set_cloud_noise_directory(std::string_view directory);
// Keeps a loaded noise from the views that wait for it until it is let go (tests): they draw the layer meanwhile.
void hold_cloud_noise(bool held);
// The reference march (tests): fine steps a quarter of the tier's over at most 4096 at the tier's resolution (manual 38, "The march")
void set_cloud_reference(renderer::Renderer& r, bool on);
// The march leaves nothing out whatever the sky has (tests: its smaller forms draw the same picture; manual 38, "The march's forms")
void set_cloud_whole_form(renderer::Renderer& r, bool on);
// Whether the march runs by groups of rays where the device can, on by default; drawn otherwise (tests: both give the same clouds)
void set_cloud_march_groups(renderer::Renderer& r, bool on);
void reset_cloud_history(renderer::Renderer& r);
// The opaques' and the water's fog through the medium (true, the default) or none: the reference the fog's cost is measured against
void set_fog(renderer::Renderer& r, bool on);

// A weather zone as the shaders read it (weather_zone.slang's WeatherZoneRecord, six float4): its frame, extent and blend, the sea set
// it reads (`sea`: 0 the world's, k the water's zone sea slot k), its fog layer, its fog medium, cloud coverage and density and rain, its cloud type.
inline constexpr std::size_t kZoneRecordFloats = 24;
void zone_record(const ResolvedZone& zone, float sea, float out[kZoneRecordFloats]);
// The zones whose surface lies within `reach` metres of a point (what a frame's view, fog, clouds or drawn sea reaches), the `limit`
// nearest of them when more, as indices in blending order; `reached` the count within reach.
[[nodiscard]] std::vector<std::size_t> zones_in_reach(std::span<const ResolvedZone> zones, Vec3 at, double reach, std::size_t limit, std::size_t* reached = nullptr);
[[nodiscard]] std::vector<std::size_t> zones_in_reach_world(std::span<const ResolvedZone> zones, const schema::Vec3d& at, double reach, std::size_t limit, std::size_t* reached = nullptr);

// The world of the stills, for tests and tools: a ground, buildings in view and a ridge on the horizon, a directional light the sky
// aims, the sky at `hours` (turned so the sun stands 22 degrees right of the camera) and the weather; the camera renders at a Fixed EV100 15.
struct StageEntities { ecs::Entity camera, light, sky, weather; };
[[nodiscard]] StageEntities build_stage(renderer::Renderer& r, ecs::World& world, double hours, WeatherPreset preset, CloudTier tier);

// The world stage (manual 38, "The world stage"): coast, town, forest, arcade and room, built and registered by jage::water_render
// (water::link_world_stage). A spot is where a named camera stands: yaw in degrees right of -z, pitch in degrees up.
struct WorldSpot { Vec3 position{}; float yaw = 0, pitch = 0; };
struct WorldStage {
    WorldSpot meadow, forest, interior;
    std::uint64_t hash = 0;  // FNV-1a of every placed entity's kind, pose and parameters and of the ground's heights
    std::vector<std::uint32_t> codes;  // the hash's integer words in order: kinds, counts, the seed
    std::vector<float> placements;     // the hash's floats in order: poses, parameters and ground heights
    std::uint32_t entities = 0, trees = 0, lights = 0;
    float lamp_candela = 0;  // the room's lamps' luminous intensity
};
struct WorldStageHooks {
    bool (*build)(renderer::Renderer& r, ecs::World& world, std::uint64_t seed, WorldStage& out, std::string& error) = nullptr;
    void (*release)(renderer::Renderer& r, ecs::World& world) = nullptr;
    void (*detach)(renderer::Renderer& r) = nullptr;
};
void register_world_stage(const WorldStageHooks& hooks) noexcept;
[[nodiscard]] bool world_stage_available() noexcept;
// The world stage's scenery under the stills' camera, sun, sky and weather (build_stage's), the camera at the meadow looking north
[[nodiscard]] bool build_world_stage(renderer::Renderer& r, ecs::World& world, std::uint64_t seed, double hours, WeatherPreset preset, CloudTier tier, StageEntities& entities, WorldStage& stage, std::string& error);
// Frees what the world stage holds outside the world's components: CSG and physics state, its meshes and materials
void release_world_stage(renderer::Renderer& r, ecs::World& world);
// After the last world stage of a renderer: detaches what the builder attached to it (the water)
void detach_world_stage(renderer::Renderer& r);

// The captures' named views (manual 38, "Captures"): Stage is the stage's own camera (the boxes': 2 m up, 20 degrees up)
// Sun looks at the sun by day and the moon at night from the stage's camera spot
enum class CaptureCamera : std::uint8_t { Stage = 0, Horizon, LookUp45, LookUp90, Above600, Above2600, Above3600, Above8000, Forest, Interior, Sun };
inline constexpr std::size_t kCaptureCameras = 11;
[[nodiscard]] const char* capture_camera_name(CaptureCamera camera) noexcept;
[[nodiscard]] bool capture_camera_from(std::string_view name, CaptureCamera& out) noexcept;
// Puts the stage's camera at a view; pitch, yaw (degrees) and height (above 0) override it; false where the view needs the world stage
[[nodiscard]] bool place_camera(ecs::World& world, const StageEntities& stage, const WorldStage* world_stage, CaptureCamera camera, float pitch, float yaw, float height);
inline constexpr float kKeepAngle = -1000;  // place_camera: the view's own pitch or yaw
// The captures' weathers: the presets and Scattered, Clear's values as Custom with a coverage of 0.4
enum class CaptureWeather : std::uint8_t { Clear = 0, Scattered, Overcast, Rain, Storm };
[[nodiscard]] const char* capture_weather_name(CaptureWeather weather) noexcept;
void apply_capture_weather(Weather& weather, CaptureWeather which);
// A named time: noon (12:00), low (the afternoon hour the sun stands 6 degrees high), night (23:00, the moon up), or an hour
struct CaptureTime { std::string name; double hours = 12; };
[[nodiscard]] bool capture_time_from(std::string_view text, CaptureTime& out);
// A stage's weather and time for a capture: the weather applied, the night's sky turned so the moon stands where the day's sun would,
// with `post` a global volume of ACES tonemapping and bloom that the camera applies
void prepare_capture(renderer::Renderer& r, ecs::World& world, const StageEntities& stage, CaptureWeather weather, const CaptureTime& time, bool post);
// A stage camera's exposure: Auto meters (a still includes its first metering), Fixed renders at `ev100`
enum class CaptureExposure : std::uint8_t { Auto = 0, Fixed };
void expose_stage(ecs::World& world, const StageEntities& stage, CaptureExposure exposure, float ev100 = 15);
// The mechanisms a capture switches off for the second image (manual 38, "Captures"): the volumetric clouds (their layer instead),
// the medium's fog (set_fog), the water and weather tier (Low), the light shafts (RenderSettings::light_shafts), the map from above
enum class CaptureOff : std::uint8_t { Clouds = 0, Fog, Tier, Night, MilkyWay, Stars, Shafts, OverheadMap, RainDrops, RainImpacts, Wetness, Detail, Near, Alto, Cirrus, FarDeck, CloudShadows };
enum class CapturePath : std::uint8_t { None = 0, Move, Fly, Walk, Tilt, Stand };

// A day through the player's frame loop (manual 38, "The table's cadence"; `jage weather cycle`): an Auto camera, the bake spread over
// frames, a transition from Clear to Storm; every frame's CPU time after the first second, the tables built and waited for, the bakes.
struct CycleOptions {
    bool world = true;                                // the world stage, else the boxes
    WaterWeatherTier quality = WaterWeatherTier::Auto;
    double hours = 24, speed = 60, fps = 60;          // game hours at `speed` times real time, frames a second
    double transition_at = 15, transition_hours = 1;  // the hour the transition starts and its length in game hours
    std::uint32_t width = 640, height = 360;
    bool gpu_tables = true, prefetch = true;          // the profile's sky_gpu_tables and sky_table_prefetch
    double profile_over_ms = 0;                       // a frame over this many ms keeps its longest profiler zones (0: none)
};
struct CycleZone { std::string name, subsystem; std::uint32_t thread = 0, depth = 0; double ms = 0; };
struct CycleFrame { double hour = 0, ms = 0; bool cpu_table = false, bake = false; std::uint64_t index = 0; std::vector<CycleZone> zones; };
struct CycleReport {
    std::uint64_t frames = 0;
    WaterWeatherTier tier = WaterWeatherTier::Auto;
    double warmup_worst_ms = 0, worst_ms = 0, worst_hour = 0, worst_cpu_table_ms = 0, median_ms = 0, p99_ms = 0, p999_ms = 0, table_gpu_ms = 0;
    std::uint32_t over_16 = 0, over_33 = 0, cpu_tables = 0, gpu_tables = 0, built_in_frame = 0, waited = 0, bakes = 0, late_pipelines = 0;
    std::vector<CycleFrame> slow;                     // the first 64 frames over 16.7 ms
    std::vector<CycleFrame> profiled;                 // the first 64 frames over profile_over_ms with their longest zones
};
[[nodiscard]] bool run_cycle(const CycleOptions& options, CycleReport& out, std::string& error);

// The sky and weather stills (manual 38, "Captures"): a stage, named cameras, times and weathers, one PNG per shot with the CPU and GPU
// cost of its frames per pass, the off-states as second images, camera paths as numbered frames, contact sheets per weather.
struct CaptureOptions {
    std::string out_dir;                              // sky-<hour>-<weather>-<tier>.png; else <stage>-<camera>[-h<metres>]-<time>-<weather>-<quality>.png
    bool world = false;                               // the world stage instead of the boxes
    std::uint64_t seed = 1;                           // the world stage's
    std::vector<CaptureTime> times{{"0600", 6}, {"1000", 10}, {"1200", 12}, {"1800", 18}, {"2100", 21}};
    std::vector<CaptureWeather> weathers{CaptureWeather::Clear, CaptureWeather::Overcast, CaptureWeather::Rain, CaptureWeather::Storm};
    std::vector<CaptureCamera> cameras{CaptureCamera::Stage};
    std::vector<WaterWeatherTier> qualities{WaterWeatherTier::Auto};
    std::vector<CaptureOff> off;
    CloudTier tier = CloudTier::Auto;
    std::uint32_t width = 1280, height = 720;
    std::uint32_t timing_frames = 30;                 // frames rendered to measure the cost
    double seconds = 40;                              // the presentation time of the still: the clouds have drifted
    std::uint32_t zones = 0;                          // weather zones across the view, one behind the other ("Weather zones")
    float fog_layer = 0, fog_layer_height = 150;      // a fog layer under each preset's weather ("The fog layer"): the preset's values as Custom
    float coverage = -1;                              // the clouds' cover over each preset's (0 to 1; below 0 the preset's)
    float cloud_altitude = -1, cloud_thickness = -1;                       // metres, over each preset's (below 0 the preset's)
    std::vector<float> camera_heights;                // each view at each of these heights (metres) instead of its own; empty: its own
    float pitch = kKeepAngle, yaw = kKeepAngle;       // degrees: the view's own unless set
    bool post = false;                                // tonemapping (ACES) and bloom through a global volume
    CaptureExposure exposure = CaptureExposure::Auto;
    float exposure_ev100 = 15;                        // Fixed
    CapturePath path = CapturePath::None;
    std::uint32_t sequence = 12;                      // a path's frames written, evenly spaced, first and last included
    bool motion = false;                              // a move path's cloud edges against converged stills (weather.render.cloud_motion's measure), a fly's pops
    bool sheet = false;                               // a contact sheet per weather and quality
    float moon_phase = 0.5f;                          // every view's Sky.moon_phase: 0 new, 0.25 first quarter, 0.5 full
    float moon_diameter = 0, moon_disc = 1, moon_disc_white = 0, moon_sky = 1;  // every view's Sky fields of those names (manual 38, "The moon apart from its light")
};
struct CaptureCost { std::string name; double ms = 0; };
struct CaptureMotion { std::uint32_t edges = 0; double mean_px = 0, ring = 0, field = 0; bool measured = false; };
// a fly's pops: each frame's change of the picture against the median of the 61 frames around it, at the near span's first frame, the
// worst frame's, and the worst of the frames where the sky's table stepped to another altitude (frames numbered from the path's first)
struct CapturePops { std::uint32_t frames = 0; std::int32_t near_start = -1; double worst = 0, at_near_start = 0, worst_table = 0; std::uint32_t worst_frame = 0; bool measured = false; };
// Medians of the timed frames: cpu_ms, gpu_ms, the cloud passes (history, composite), the rain, each pass; cpu_zones per frame over the
// threads; table_ms (CPU path) or table_gpu_ms, rebuild_ms, bake_ms: the table, the frame and the bake of a sun moved a table step.
struct CaptureShot {
    double hours = 0;
    std::string time, camera, off;
    CaptureWeather weather = CaptureWeather::Clear;
    CloudTier tier = CloudTier::Auto;
    WaterWeatherTier quality = WaterWeatherTier::Auto;
    float exposure_ev100 = 0;                         // the EV100 the still rendered at
    std::string path, strip;
    std::vector<std::string> frames;
    double cpu_ms = 0, gpu_ms = 0, cloud_gpu_ms = 0, cloud_history_gpu_ms = 0, cloud_composite_gpu_ms = 0, rain_gpu_ms = 0, table_ms = 0, table_gpu_ms = 0, rebuild_ms = 0, bake_ms = 0;
    std::vector<CaptureCost> gpu_passes, cpu_zones;
    CaptureMotion motion;
    CapturePops pops;
    std::vector<std::string> sheets;                  // the contact sheets written after this shot (the last of a run)
};
[[nodiscard]] bool capture_sky(const CaptureOptions& options, std::vector<CaptureShot>& shots, std::string& error);

// A column of the drifted plan as the march reads it (clouds.slang's column_of): its cover at the base, how far the deck closes, its base,
// top and profile; the profile and the cover at a share `h` of its height.
struct CloudColumn {
    float cov = 0, closing = 0, base = 0, top = 0, ramp = 0, taper = 0, anvil = 0;
    float rise = -1, heap = 0;  // a broken cover's heap: how high it rises in the column (negative beside it), its share against the deck
    float gap = 0, rho = 0, size = 1, tall = 1;  // m over the plan to its outline (0 inside), the place in its dome of radius `size` and height `tall`
    [[nodiscard]] bool cloudy() const { return cov > 0 || (heap > 0 && gap < 300.0f); }
};
[[nodiscard]] CloudColumn cloud_column(const WeatherMapInputs& in, const CloudTypeColumns& types, double x, double z, float coverage, float type_shift);
[[nodiscard]] CloudColumn cloud_column_of(const WeatherMapInputs& in, const WeatherMapTexel& texel, const CloudTypeColumns& types, float coverage, float type_shift);
[[nodiscard]] CloudColumn cloud_column_of(const CloudBody& body);
[[nodiscard]] float cloud_column_profile(const CloudColumn& column, float h);
[[nodiscard]] float cloud_column_cover(const CloudColumn& column, float h);
// a column's mean density at a share h of its height, over the shape noise and the lobes
[[nodiscard]] float cloud_column_density(const CloudColumn& column, float h, float gain = 1);
// the height a heap reads the shape noise at: its lower part stands on the outline it has above
[[nodiscard]] float cloud_heap_noise_height(const CloudColumn& column, float y);
// a heap's density at a height, `noise` the shape noise's channels at cloud_heap_noise_height, the two smallest lobes at their mean
[[nodiscard]] float cloud_heap_density(const CloudColumn& column, const float (&noise)[4], float y);

// The clouds' transmittance from `from` towards the sun as the sky draws it, 1 under a clear disc (manual 38, "The sun's shadow"); the
// drift the wind's over a still's `seconds` or the frame's, the shape `noise`'s or its mean, the edges steep as a view of `detail_fade` has them.
[[nodiscard]] float sun_disc_transmittance(const ResolvedWeather& r, std::span<const ResolvedZone> zones, Vec3 from, Vec3 sun, double seconds, bool volumetric,
                                           const CloudNoise* noise = nullptr, float detail_fade = 0);
[[nodiscard]] float sun_disc_transmittance_drift(const ResolvedWeather& r, std::span<const ResolvedZone> zones, Vec3 from, Vec3 sun, double drift_x, double drift_z, bool volumetric,
                                                 const CloudNoise* noise = nullptr, float detail_fade = 0);
// The same over a moment's sky, with the land under it and the second layer.
[[nodiscard]] float sun_disc_transmittance(const CloudSky& sky, Vec3 from, Vec3 sun, bool volumetric, const CloudNoise* noise = nullptr, float detail_fade = 0);
// The distance in metres from which a view's detail fades (1.25 detail texels a pixel, two with a march texel of `span` 2 or more pixels):
// `tan_y` the half height at unit depth, `height` in pixels.
[[nodiscard]] float cloud_detail_fade(float tan_y, std::uint32_t height, std::uint32_t span);
// The mean of that over a whole deck without cirrus, from rays through the map's columns (manual 38, "Light shafts"); sun_y the sine of the sun's elevation.
[[nodiscard]] float mean_sun_transmittance(const ResolvedWeather& r, float sun_y, bool volumetric, const WeatherMap& plan);
// the plan of a seed that mean reads, for every weather and sun: the map's first rows at the plan's origin
[[nodiscard]] WeatherMap mean_sun_plan(std::uint32_t seed);
// The share of the light the layer tier's shadow map adds back under a closed deck (coverage 0.85 and more), so that its mean on the ground is
// `lighting`: from the layer's cells and its noise, both by their ranks (manual 38, "Cloud shadows").
[[nodiscard]] float layer_deck_light(float coverage, float density, float lighting);
// The sun's shadow strength: `lighting` with Mean; with Disc from 1 under a clear disc down to `lighting` under a covered one.
[[nodiscard]] float sun_shadow_strength(const ResolvedWeather& r, float lighting, float disc_transmittance);

}  // namespace jage::weather
