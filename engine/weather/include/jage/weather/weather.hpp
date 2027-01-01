#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Weather and sky (manual 38): one weather state owning clouds, wind, precipitation and fog; the procedural photometric sky owning the
// sun, the moon and the image-based light; time of day from the simulation's step counter. Everything here is deterministic.
namespace jage::weather {

using schema::Color;
using schema::Vec2;
using schema::Vec3;

enum class WeatherPreset : std::uint8_t { Clear = 0, Overcast = 1, Rain = 2, Storm = 3, Custom = 4, Scattered = 5 };
enum class CloudTier : std::uint8_t { Auto = 0, Layer = 1, Volumetric = 2, Off = 3 };
// The water and weather tier (manual 38, "Quality tiers"), renderer::WaterWeatherTier's values: Auto takes the platform profile's
enum class WaterWeatherTier : std::uint8_t { Auto = 0, Low = 1, Medium = 2, High = 3 };
// What sets the sun's shadow strength (manual 38, "The sun's shadow"): Mean the cover's lighting, Disc the clouds before the sun's disc
enum class SunShadow : std::uint8_t { Mean = 0, Disc = 1 };
// How fine the volumetric clouds' outline is (manual 38, "Cloud shading"): Shell the map's, Volume broken into lobes by a warp
enum class CloudShading : std::uint8_t { Shell = 0, Volume = 1 };
// Which clouds a weather draws (manual 38, "The clouds' form"): Types the cloud types' map, Field the one form of before, whose files keep it
enum class CloudForm : std::uint8_t { Types = 0, Field = 1 };
// What cloud_altitude and second_altitude count from (manual 38): the world's height 0, or the valley line under the clouds
enum class CloudHeight : std::uint8_t { Sea = 0, Ground = 1 };
// Where the rain of a broken sky comes down (manual 38, "Rain from the clouds"): under the clouds large enough to rain, or all over.
enum class RainSource : std::uint8_t { Clouds = 0, Everywhere = 1 };
// Whose fog lies over the surfaces (manual 38, "Whose fog"): the weather's haze, fog layer and mist, or the fog of the scene's Environment
enum class FogSource : std::uint8_t { Weather = 0, Environment = 1 };

// The world's weather (the lowest entity id carrying one): a preset or Custom's fields; a transition blends towards `target` from step `transition_start`,
// so peers at one step resolve the same weather; a ghost of its entity carries every field but tier, cloud_tier and rain_impact_effect, each machine's own.
struct Weather {
    WeatherPreset preset = WeatherPreset::Clear;
    float wind_speed = 5;              // m/s at 10 m
    float wind_direction = 30;         // degrees the wind blows towards: 0 along +z, 90 along +x
    float gustiness = 0.25f;           // 0 steady, 1 gusts double the mean
    float cloud_coverage = 0.25f;      // 0 to 1
    float cloud_density = 0.5f;        // 0 to 1
    float rain = 0;                    // 0 to 1, mm/h over 10
    float fog_density = 0.0002f;       // extinction per metre at sea level of the haze in the aerosol's 1.2 km (fog_medium; 0.0002: about 17 km visibility)
    float cirrus = 0.2f;               // high cloud amount, 0 to 1
    std::uint32_t seed = 1;            // gusts and cloud placement
    WeatherPreset target = WeatherPreset::Clear;
    float transition_seconds = 0;      // 0: no transition
    std::uint64_t transition_start = 0;  // the simulation step it starts at
    float cloud_altitude = 1500;       // m, base of the cloud layer
    float cloud_thickness = 1800;      // m, a typical cumulus; every type's thickness scales with it
    CloudTier cloud_tier = CloudTier::Auto;
    float cloud_type = 0.62f;          // 0 stratus, 1/3 stratocumulus, 2/3 cumulus, 1 cumulonimbus (Custom)
    float fog_layer_density = 0;       // the low fog layer's extinction per metre at sea level (Custom; 0.0039: 1 km visibility)
    float fog_layer_height = 150;      // m, its scale height (every preset)
    float fog_layer_albedo = 0.99f;    // the share of its extinction that scatters (every preset)
    WaterWeatherTier tier = WaterWeatherTier::Auto;
    SunShadow sun_shadow = SunShadow::Mean;  // Disc: full shadows under a clear disc, the cover's lighting under a cloud
    CloudShading cloud_shading = CloudShading::Shell;  // Volume: the outlines break into lobes
    CloudForm cloud_form = CloudForm::Types;  // a file of version 1 with Custom reads as Field
    float cloud_light = 1;             // multiplies the volumetric clouds' own light: a look value (manual 38, "Cloud light")
    float sun_light_scale = 1;         // multiplies the frame's directional sun light without changing the sky table, aerial in-scatter or IBL bake
    schema::EntityRef rain_impact_effect{};  // a particle effect of the scene whose bursts fire where the rain hits; none: the built-in splash
    float gust_size = 40;              // m between the gust fronts that travel over the ground (manual 38, "Gust fronts")
    float gust_shelter = 1;            // how much hills shelter from the gusts and ridges take more of them, 0 to 1
    CloudHeight cloud_altitude_above = CloudHeight::Sea;
    float target_altitude = -1;        // m, the base at the transition's end; below 0: cloud_altitude
    float cloud_day_rise = 0;          // m the bases lie higher in the afternoon than in the early morning
    float cloud_spread = 0;            // m between the lowest and the highest base of neighbouring clouds
    float cloud_terrain = 1;           // 0 to 1: how far mountains gather, lower and hold the clouds (every preset)
    float cloud_peaks = 0.3f;          // the share of the mountains' height that stands in cloud, 0: the set height counts (Custom)
    float second_coverage = 0;         // a second layer of clouds: its cover (0: none), density, base, thickness and type (every preset)
    float second_density = 0.5f;
    float second_altitude = 3200;
    float second_thickness = 500;
    float second_type = 0.2f;
    RainSource rain_source = RainSource::Clouds;  // a file of version 2 with Custom reads as Everywhere
    FogSource fog_source = FogSource::Weather;  // Environment: the rain falls and the scene keeps its own fog (every preset)
    // the mist (manual 38, "Mist"): a haze over the low ground or a body of fog, every preset; 0 draws none
    float mist = 1;                    // 0 to 1, its strength; a file from before version 3 without one reads as 0
    float mist_density = 0.00045f;     // extinction per metre near the ground
    float mist_height = 120;           // m it rises
    float mist_start = 0;              // m above the ground its base stands
    float mist_gather = 1;             // 0 follows the ground everywhere, 1 pools in the low ground and over water
    float mist_patches = 0;            // 0 closed, 1 drawn back to the water
    float mist_patch_size = 520;       // m, a bank's extent
    float mist_softness = 1;           // 0 a body with a level, 1 a haze that thins out with the height and has no top
};

// How far the wind had carried the clouds at `step`, and the law of the wind since. Every Weather brings one; the system weather.way writes it
// in the step where that law changes, by a transition, a preset or a written value, and a ghost of the weather carries it to every client.
struct WeatherWay {
    double wind_x = 0, wind_z = 0;     // m the wind has gone at `step`
    double air_x = 0, air_z = 0;       // m the air's moisture has gone
    double length = 0;                 // m the wind has blown by then, whatever its direction
    std::uint64_t step = 0;            // the simulation step they were taken at
    std::uint64_t transition_start = 0;
    float transition_seconds = 0;      // the law since: from_speed, over transition_seconds from transition_start to to_speed
    float from_speed = 0, to_speed = 0;
    float direction = 0;
    bool counted = false;              // false: no simulation has taken it over, the way counts from step 0 by the Weather
};

struct TextureAssetTag { static constexpr std::string_view name = "texture"; };

// The step clock repeats the chosen day on a free arc or at a real place.
struct Sky {
    float time_of_day = 10;            // hours at step 0
    float day_length_minutes = 0;      // real minutes of a 24 hour day; 0: the sky holds the authored hour
    float sun_azimuth = 0;             // degrees: turns the whole arc about +y
    float sun_peak_elevation = 55;     // degrees at noon on the free arc
    float sun_illuminance = 110000;    // lux on a surface facing the sun above the atmosphere
    float sun_angular_diameter = 0.53f;  // degrees
    float moon_illuminance = 0.313f;   // lux of the full moon above the atmosphere (Schaefer 1993); the phase dims it
    float exposure_ev100 = 15;         // the display units `frame` and `jage weather sky` state; the renderer presents at its frame camera's EV100
    float turbidity = 1;               // multiplies the aerosol (Mie) density
    float rayleigh = 1;                // multiplies the air (Rayleigh) density
    float ozone = 1;                   // multiplies the ozone absorption
    Color ground_albedo{0.3f, 0.3f, 0.3f, 1};
    float star_brightness = 1;
    schema::EntityRef sun{};           // the directional light the sky aims; none: the Environment's sun or the brightest one
    float aerosol_height = 1200;       // m, the aerosol's scale height (the Weather's haze shares it)
    float aerosol_anisotropy = 0.8f;   // the aerosol's Cornette-Shanks g: 0 scatters evenly, towards 1 into a bright aureole
    float aerosol_albedo = 0.476f;     // the share of the aerosol's extinction that scatters; the rest absorbs
    Color aerosol_tint{1, 1, 1, 1};    // multiplies the aerosol's scattering per channel, its extinction stays grey
    float moon_phase = 0.5f;           // 0 new, 0.25 first quarter, 0.5 full, 0.75 last quarter: the moon lags the sun by phase x 24 h
    bool night_sky = true;             // the stars, the Milky Way and the airglow; the moon and its light stay when off
    float airglow = 0.000174f;         // cd/m2 of the moonless night sky's zenith at sea level without stars (Falchi et al. 2016)
    float milky_way = 1;               // multiplies the Milky Way's band; 0 hides it
    float moon_angular_diameter = 0;   // degrees of the moon's disc; 0: as the sun's
    float moon_disc = 1;               // multiplies the disc's luminance alone; its light on the ground stays
    float moon_disc_white = 0;         // above 0: the disc's brightest point in multiples of the exposure's white, in place of moon_disc
    schema::AssetRef<TextureAssetTag> moon_face{};  // the face across the disc, north up, white its brightest; none: the built-in maria
    float moon_sky = 1;                // the moon's share of the sky's, the haze's and the fog's scattering; its light on the ground stays
    bool sun_by_location = false;
    float latitude = 0;               // degrees north
    std::int32_t day_of_year = 80;    // 1 January is 1, no leap day
    float north_degrees = 0;          // from -z towards +x
    bool mirror_east = false;         // east is left when looking north
};

// The snow lying in the world (manual 38, "Lying snow"): one entity carries it. It lies by itself on whatever looks up and takes it.
struct Snow {
    float amount = 1;                  // 0 to 1: the share of level ground it covers above the height
    float height = 0;                  // m in the world, from which the whole amount lies
    float height_band = 80;            // m below the height over which it thins out
    float slope = 50;                  // degrees of the steepest face it lies on; it thins out over the ten degrees before
    float wind_direction = 30;         // degrees the wind blew towards while it fell, as the Weather's: 0 along +z, 90 along +x
};

// The wetness the rain leaves on the world's surfaces (manual 38, "Wetness"): one entity carries the world's, a WeatherZone's entity its
// zone's own. The system weather.wetness moves `level` and `water` each step by the weather over them; without a Weather they stay.
struct Wetness {
    float level = 0;                   // the film on whatever the rain reaches: 0 dry to 1 soaked
    float water = 0;                   // how full the puddles stand, 0 to 1
    float level_gap = 0, water_gap = 0;  // how much less of both the ground between the showers of a broken sky holds, 0 the same everywhere
    float puddles = 0.35f;             // the share of level ground under water when they are full
    float drying = 1;                  // multiplies both drying rates; 0: what is wet stays wet
    // The showers the ground is wet from. The weather writes them, so a machine that joins and a loaded save find the wet places where they are.
    float shower_rain = 0, shower_coverage = 0;  // the hardest rain and the most cover, which go back as fast as the film dries; no rain: none
    Vec2 shower_wind{};                // m/s they drifted with
    Vec2 shower_at{};                  // the place of the clouds' plan over the world's origin when they ended (rain_plan)
    bool shower_falls = false;         // they fall now
};

// A box or sphere of its own weather placed by its entity's world transform (a child zone moves with its parent; manual 38, "Weather
// zones"): its values inside, blended over `blend` metres inside its surface into the weather outside, overlaps by priority, then id.
enum class ZoneShape : std::uint8_t { Box = 0, Sphere = 1 };
struct WeatherZone {
    ZoneShape shape = ZoneShape::Box;
    Vec3 size{400, 200, 400};          // m, the box's edges in the entity's space (times the world transform's scale)
    float radius = 200;                // m, the sphere's (times the world transform's largest scale)
    float blend = 50;                  // m inside the surface over which the zone's values rise from the weather outside to its own
    std::int32_t priority = 0;
    WeatherPreset preset = WeatherPreset::Clear;
    float wind_speed = 5, wind_direction = 30, gustiness = 0.25f;
    float cloud_coverage = 0.25f, cloud_density = 0.5f, rain = 0, fog_density = 0.0002f, cirrus = 0.2f;
    WeatherPreset target = WeatherPreset::Clear;
    float transition_seconds = 0;
    std::uint64_t transition_start = 0;
    float fog_layer_density = 0;       // the fog layer inside the zone (Custom); its height and albedo are the world's
    float sun_light_scale = 1;         // multiplies the frame's directional sun light inside the zone, blended over `blend` m (every preset)
    float cloud_altitude = -1;         // m, the clouds' base over the zone; below 0: the world's (every preset)
    float target_altitude = -1;        // m, the base at the zone's transition's end; below 0: cloud_altitude
    float cloud_terrain = -1;          // the mountains' hold on the clouds and the share of their height in cloud; below 0: the world's
    float cloud_peaks = -1;
    float mist = -1, mist_patches = 0.8f, mist_patch_size = 520;  // the mist inside the zone, below 0 the world's; its other fields are the world's
};

// A place that gives off mist: a fall's spray, a geyser, a breath (manual 38, "Mist sources"). Its entity's Transform places and turns it.
struct MistSource {
    float radius = 2;                  // m, where the mist leaves
    float amount = 8;                  // m2 per second: the extinction per metre over the mouth's cross-section, times the speed that carries it away
    Vec3 velocity{0, 3, 0};            // m/s in the entity's space; the wind adds to it
    float life = 6;                    // seconds until it has dried up
};
inline constexpr float kMistSpread = 0.28f;  // m a source's plume widens per metre of its way

void link_weather_components() noexcept;

// The weather as every consumer sees it at one moment: presets blended, gusts not applied.
struct ResolvedWeather {
    bool present = false;              // false: the world has no Weather (the defaults below)
    float wind_speed = 5, wind_direction = 30, gustiness = 0.25f;
    float cloud_coverage = 0.25f, cloud_density = 0.5f, rain = 0, fog_density = 0.0002f, cirrus = 0.2f;
    float lighting = 1;                // the share of direct sun the clouds let through, 0 to 1
    std::uint32_t seed = 1;
    float cloud_altitude = 1500, cloud_thickness = 1800;
    float cloud_type = 0.62f;          // 0 stratus to 1 cumulonimbus (manual 38, "Cloud types")
    CloudTier cloud_tier = CloudTier::Auto;
    WaterWeatherTier tier = WaterWeatherTier::Auto;
    FogSource fog_source = FogSource::Weather;
    float blend = 0;                   // progress of a running transition, 0 to 1
    float fog_layer_density = 0, fog_layer_height = 150, fog_layer_albedo = 0.99f;  // the low fog layer (manual 38, "The fog layer")
    SunShadow sun_shadow = SunShadow::Mean;
    CloudShading cloud_shading = CloudShading::Shell;
    CloudForm cloud_form = CloudForm::Types;
    float cloud_light = 1;
    float sun_light_scale = 1;
    float gust_size = 40, gust_shelter = 1;
    CloudHeight cloud_altitude_above = CloudHeight::Sea;
    float cloud_day_rise = 0, cloud_spread = 0, cloud_terrain = 1, cloud_peaks = 0.3f;
    float second_coverage = 0, second_density = 0.5f, second_altitude = 3200, second_thickness = 500, second_type = 0.2f;
    float rain_from_clouds = 0;        // the part of `rain` that falls under single clouds alone (rain_here), 0 where it falls all over
    float mist = 0, mist_density = 0.00045f, mist_height = 120, mist_start = 0, mist_gather = 1, mist_patches = 0, mist_patch_size = 520, mist_softness = 1;
};
[[nodiscard]] float cloud_lighting(const ResolvedWeather& weather);
[[nodiscard]] ResolvedWeather preset_weather(WeatherPreset preset, const Weather& custom);
// The preset's values written into the fields and the preset made Custom: a preset's look that takes a value of its own.
void make_custom(Weather& w);
// The mist's ready settings (manual 38, "Mist"), the default first: what each writes into the mist's fields. A mist without strength is given its full one.
struct MistSetting { std::string_view name; float density, height, softness; };
[[nodiscard]] std::span<const MistSetting> mist_settings();
void set_mist(Weather& w, const MistSetting& setting);
[[nodiscard]] ResolvedWeather resolve(const Weather& w, std::uint64_t step, std::uint32_t base_hz);
// The transition blend in exact steps of 1/24, so a sea state rebuilt from it changes at most 24 times per transition.
[[nodiscard]] ResolvedWeather resolve_quantized(const Weather& w, std::uint64_t step, std::uint32_t base_hz);
constexpr std::uint32_t kTransitionSteps = 24;
// The staircase around a step: `lower` resolve_quantized's bits, `upper` the next stair (`lower` on a stair), `fraction` the progress between.
struct Stairs {
    ResolvedWeather lower, upper;
    float fraction = 0;
    ResolvedWeather ahead[2];          // the stairs one and two after `lower` (the last past the end), what `upper` becomes next
};
[[nodiscard]] Stairs resolve_stairs(const Weather& w, std::uint64_t step, std::uint32_t base_hz);
// The world's Weather, Sky, Snow and Wetness (the lowest entity id carrying one, a zone's Wetness aside), null when there is none.
[[nodiscard]] const Weather* find_weather(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity = nullptr);
[[nodiscard]] const Sky* find_sky(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity = nullptr);
[[nodiscard]] const Snow* find_snow(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity = nullptr);
[[nodiscard]] const Wetness* find_wetness(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity = nullptr);
[[nodiscard]] ResolvedWeather resolve(ecs::World& world, std::uint64_t step, std::uint32_t base_hz);

// A zone placed in the world with its own weather at one step: the shape in world metres and its values resolved (its transition;
// the seed, the cloud deck and the tier are the world's). Every consumer blends with zone_weight in the order of zones_at.
struct ResolvedZone {
    ecs::Entity entity{};
    ZoneShape shape = ZoneShape::Box;
    Vec3 centre{}, axis_x{1, 0, 0}, axis_y{0, 1, 0}, axis_z{0, 0, 1};  // the entity's frame in the world
    schema::Vec3d world_centre{};
    bool has_world_centre = false;
    Vec3 half{200, 100, 200};          // the box's half edges along the axes
    float radius = 200;                // the sphere's
    float blend = 50;
    std::int32_t priority = 0;
    ResolvedWeather weather;
};
// A zone's own values at a step: its preset or fields and its own transition (on the staircase with `quantized`, as the sea reads it),
// the seed, the cloud deck and the tier the world's.
[[nodiscard]] ResolvedWeather zone_weather(const WeatherZone& zone, const Weather& world, std::uint64_t step, std::uint32_t base_hz, bool quantized = false);
// A zone's staircase around a step as resolve_stairs gives the world's: `lower` is zone_weather's quantized answer.
[[nodiscard]] Stairs zone_stairs(const WeatherZone& zone, const Weather& world, std::uint64_t step, std::uint32_t base_hz);
// The world's enabled zones (entities with a WeatherZone and a Transform) in blending order: priority, then entity id. `quantized`
// resolves each zone's transition on the 1/24 staircase (the sea states), else continuously. None without a Weather in the world.
[[nodiscard]] std::vector<ResolvedZone> zones_at(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, bool quantized);
// The signed distance from a point to a zone's surface in metres, negative inside.
[[nodiscard]] double zone_distance(const ResolvedZone& zone, double x, double y, double z);
// A scene position in the coordinates the zones stand in: a Flat world's double ones, elsewhere the scene's.
[[nodiscard]] schema::Vec3d zone_position(const ecs::World& world, Vec3 position);
// A zone's weight at a point, 0 outside the shape to 1 at `blend` metres inside its surface (smoothstep of the depth).
[[nodiscard]] double zone_weight(const ResolvedZone& zone, double x, double y, double z);
// The same over the zone's footprint: the point at the zone's centre height (the clouds above it).
[[nodiscard]] double zone_footprint_weight(const ResolvedZone& zone, double x, double z);
// The weather outside blended with each zone in turn by its weight at the point: what resolve answers at a position.
[[nodiscard]] ResolvedWeather blend_zones(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, Vec3 position);
[[nodiscard]] ResolvedWeather blend_zones_world(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, const schema::Vec3d& position);
// The sun's share through the clouds over a point: the cover and density moved towards each zone's by its footprint weight, as the
// clouds' march reads them (the renderer's sun light and shadow strength at the camera).
[[nodiscard]] float zone_cloud_lighting(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, double x, double z);
// The weather at a point of the world: inside a zone its values, outside the world's, monotonic across the blend (manual 38, "Weather zones"), the same
// bits on every worker count. Its `rain` is what falls there (rain_here), 0 between two showers of a broken sky, and rain_from_clouds 0.
[[nodiscard]] ResolvedWeather resolve(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position);
// The same without the look at the clouds, for whoever needs the wind or the light: `rain` is what falls under a cloud that rains.
[[nodiscard]] ResolvedWeather resolve_sky(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position);
// The same on the transition staircase of the world and of every zone (the sea state at a point).
[[nodiscard]] ResolvedWeather resolve_quantized(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position);

// The wetness one step on: the rain wets what is dry, the sun on the ground, the wind and the air dry what is wet, the puddles four times
// slower than the film. `sun` is sun_on_ground's answer.
[[nodiscard]] Wetness wetness_step(Wetness wet, const ResolvedWeather& weather, float sun, float dt, std::array<double, 2> plan = {}) noexcept;
// Where the steps lead while the weather holds: what a still of a rainy day shows.
[[nodiscard]] Wetness wetness_settled(Wetness wet, const ResolvedWeather& weather, float sun) noexcept;
// How much of a clear noon's sun dries the level ground: the sun's height and what the clouds let through; 0 without a Sky.
[[nodiscard]] float sun_on_ground(const Sky* sky, const ResolvedWeather& weather, std::uint64_t step, std::uint32_t base_hz);
// One step of every Wetness of a world, the system weather.wetness: it keeps its queries, so a step allocates nothing.
class WetnessStepper {
public:
    WetnessStepper();
    ~WetnessStepper();
    WetnessStepper(const WetnessStepper&) = delete;
    WetnessStepper& operator=(const WetnessStepper&) = delete;
    void step(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, float dt);

private:
    struct Queries;
    std::unique_ptr<Queries> queries_;
};

// The fog at height y (the audio's weather.fog): the haze at sea level plus the fog layer at y, per metre; 0 where the Environment's fog counts.
[[nodiscard]] float fog_extinction_at(const ResolvedWeather& w, float y);

// Wind without a place, the gusts at large: the mean vector (m/s, horizontal) and the gust envelope, a counter-hash value noise of the
// seed and the time, in [0, 1]. The wind at a place is gusts.hpp's wind_sample.
[[nodiscard]] Vec3 wind_vector(float speed, float direction_degrees);
// The way the mean wind has gone by `seconds`, x and z in metres, over a transition too: what the mist drifts by.
[[nodiscard]] std::array<double, 2> wind_path(const Weather& w, double seconds, std::uint32_t base_hz);
[[nodiscard]] float gust_envelope(std::uint32_t seed, double seconds);
[[nodiscard]] Vec3 wind_at(const ResolvedWeather& w, double seconds);
// The speed of wind_at (the mean times 1 + gustiness (2g - 1), the same bits) and the gust's share of it: gustiness times the envelope.
[[nodiscard]] float wind_speed_at(const ResolvedWeather& w, double seconds);
[[nodiscard]] float gust_at(const ResolvedWeather& w, double seconds);

// How far the wind has carried the clouds at a time, and the air its moisture past the summits, a strong wind counting for less: the same bits
// on every machine that holds the same Weather and WeatherWay (manual 38). Without a held way it counts from step 0.
struct WindWay {
    std::array<double, 2> wind{}, air{};  // m along x and z
    double length = 0;                    // m the wind has blown, whatever its direction: what plants wave by
    std::array<double, 2> velocity{};     // m/s along x and z at that time
};
[[nodiscard]] WindWay wind_way(const Weather& w, const WeatherWay* held, double seconds, std::uint32_t base_hz);
[[nodiscard]] WindWay wind_way(ecs::World& world, double seconds, std::uint32_t base_hz);
// The way after `step`: taken anew where the wind's law is another than the held one, else `held`. The system weather.way runs it.
[[nodiscard]] WeatherWay way_step(const Weather& w, const WeatherWay& held, std::uint64_t step, std::uint32_t base_hz);
[[nodiscard]] Vec3 air_vector(float wind_speed, float wind_direction);

// Time of day and the bodies' directions (unit vectors towards them, +y up).
[[nodiscard]] double hours_at(const Sky& sky, std::uint64_t step, std::uint32_t base_hz);
// The share of cloud_day_rise at an hour: 0 from 04:00 to 07:00, 1 at 15:00
[[nodiscard]] float cloud_day_share(double hours);
enum class SolarDay { Normal, PolarDay, PolarNight };
struct Daylight {
    double sunrise = 6, sunset = 18;  // solar hours, both -1 without a crossing
    double noon_height = 0;           // degrees
    SolarDay state = SolarDay::Normal;
    [[nodiscard]] const char* name() const { return state == SolarDay::PolarDay ? "polar_day" : state == SolarDay::PolarNight ? "polar_night" : "normal"; }
};
[[nodiscard]] Daylight daylight(const Sky& sky);
[[nodiscard]] Vec3 sun_direction(const Sky& sky, double hours);
[[nodiscard]] Vec3 moon_direction(const Sky& sky, double hours);
// The moon's phase angle (sun, moon and earth) in radians from the two directions: 0 full, pi new
[[nodiscard]] float moon_phase_angle(Vec3 sun, Vec3 moon);
// The moon's illuminance at a phase angle over the full moon's: m(a) = -12.73 + 0.026 |a| + 4e-9 a^4, a in degrees (Schaefer 1993)
[[nodiscard]] float moon_brightness(float phase_angle);
// The earthshine on the moon's night side over the sunlight on its day side (Jensen et al. 2001, equation 1, over 1300 W/m2)
[[nodiscard]] float earthshine(float phase_angle);
// The mean of the Lommel-Seeliger law mu0 / (mu0 + mu) over the moon's visible disc at a phase angle: 0.5 full, 0 new
[[nodiscard]] float moon_lit_mean(float phase_angle);
// The moon's disc apart from its light (manual 38, "The moon apart from its light"): its diameter in degrees, the Sky's own or the sun's at 0
[[nodiscard]] float moon_angular_diameter(const Sky& sky);
// The disc's brightest point over its mean at a phase angle, as the sky draws the inner 0.95 of its radius: 1.25 full, 4.9 at a quarter
[[nodiscard]] float moon_disc_peak(float phase_angle);
// The brightest point's luminance in cd/m2 from the moon's illuminance at the eye, the disc's diameter in degrees and moon_disc_peak
[[nodiscard]] float moon_disc_luminance(float illuminance, float diameter, float peak);
// What multiplies the disc's luminance: Sky.moon_disc, or with moon_disc_white what brings `peak` (the brightest point in
// multiples of the exposure's white) down to it, never above 1
[[nodiscard]] float moon_disc_scale(const Sky& sky, float peak);
// The moon's share of the sky's and the haze's scattering: Sky.moon_sky in 0 to 1, 1 when it is not a number
[[nodiscard]] float moon_sky_share(const Sky& sky);
// The star field the sky draws (manual 38, "The stars"): every star's direction in the stars' frame and its V magnitude, the same hashes
struct Star { Vec3 direction{}; float magnitude = 0; std::uint32_t hash = 0; };
[[nodiscard]] std::vector<Star> star_field();
// The cumulative count of stars brighter than a V magnitude over the whole sky the field follows (manual 38, "The stars")
[[nodiscard]] double star_count_brighter(double magnitude);

// The physically based atmosphere (Rayleigh, Mie and ozone with multiple scattering, Hillaire 2020): luminance in cd/m2.
struct Atmosphere {
    double planet_radius = 6360000, top_radius = 6460000;  // m
    Vec3 rayleigh_scattering{5.802e-6f, 13.558e-6f, 33.1e-6f};  // per m at sea level
    double rayleigh_height = 8000;
    double mie_scattering = 3.996e-6, mie_absorption = 4.4e-6, mie_height = 1200, mie_g = 0.8;
    double haze_scattering = 0;        // the Weather's droplets inside mie_scattering: white, they take no tint
    Vec3 mie_tint{1, 1, 1};            // the aerosol's scattering per channel over its grey share
    Vec3 ozone_absorption{0.650e-6f, 1.881e-6f, 0.085e-6f};
    double ozone_center = 25000, ozone_width = 15000;
    Vec3 ground_albedo{0.3f, 0.3f, 0.3f};
    double fog_layer = 0, fog_layer_height = 150, fog_layer_albedo = 0.99;  // the Weather's fog layer: extinction per m at sea level, scale height, albedo
};
// The Weather's one fog medium (manual 38, "The medium"): the extinction per metre at sea level of a height fog with the aerosol's scale
// height, fog_density plus the light the rain that falls all over takes. atmosphere_of adds it to the sky's aerosol; the opaques and the clouds take that air.
[[nodiscard]] float fog_medium(const ResolvedWeather& weather);
// The share of the light reaching the air at sea level that it scatters, the haze and the fog layer in it: the colour of a haze in white light.
[[nodiscard]] Vec3 air_albedo(const Atmosphere& a);
// An atmosphere of that weather without its rain, which falls below the clouds: the air their light comes through.
[[nodiscard]] Atmosphere air_over_rain(Atmosphere a, const ResolvedWeather& weather);
[[nodiscard]] Atmosphere atmosphere_of(const Sky& sky, const ResolvedWeather& weather);
// The clouds' shade on the air beneath them: `light` of the bodies' light below `base`, all of it from `top`; `beam` of the light
// below still comes as a beam, the rest from the whole deck (manual 38)
struct CloudShade { double base = 0, top = 0, light = 1, beam = 1; };
[[nodiscard]] CloudShade cloud_shade(const ResolvedWeather& weather);
// The fog layer's depth per unit density from `altitude` along `direction` to space (manual 38, "The fog layer"); 0 into the ground.
[[nodiscard]] double fog_layer_column(const Atmosphere& a, double altitude, Vec3 direction);
// The fog layer's optical depth per unit density over [s0, s1] metres of a ray from `altitude` with zenith cosine `mu` (s1 may be infinite).
[[nodiscard]] double fog_layer_span(const Atmosphere& a, double altitude, double mu, double s0, double s1);

// Lookup tables of one atmosphere, built on the job system in deterministic arithmetic (the same bits for any worker count).
struct AtmosphereTables {
    static constexpr std::uint32_t kTransmittanceW = 256, kTransmittanceH = 64;
    static constexpr std::uint32_t kMultiW = 32, kMultiH = 32;
    static constexpr std::uint32_t kViewW = 192, kViewH = 108;
    Atmosphere atmosphere;
    std::vector<Vec3> transmittance;   // kTransmittanceW x kTransmittanceH
    std::vector<float> kept;           // the same size, green: the transmittance and the light the aerosol scattered on forwards
    static constexpr std::uint32_t kOnwardN = 32;
    std::vector<float> onward;         // kOnwardN by the body's zenith cosine from 0 to 1: the share of that light one scattering leaves on the way down
    std::vector<Vec3> multiple;        // kMultiW x kMultiH, second and higher orders per unit illuminance without that forward light
    // how that light lies, green, over the light: its mean weighted by the cosine to the zenith and by the second Legendre polynomial of it
    struct Moments { float lean = 0, flat = 0; };
    std::vector<Moments> moments;      // kMultiW x kMultiH
    static constexpr std::uint32_t kGroundSkyN = 32;
    std::vector<Vec3> ground_sky;      // kGroundSkyN by the sun's zenith cosine from -1 to 1: the clear sky's illuminance on level ground per unit illuminance
    [[nodiscard]] Vec3 transmittance_at(float radius, float mu) const;
    [[nodiscard]] Vec3 multiple_at(float radius, float mu_sun) const;
};
[[nodiscard]] AtmosphereTables build_tables(const Atmosphere& atmosphere);
// What cached_tables keeps an atmosphere under.
[[nodiscard]] std::uint64_t atmosphere_cache_key(const Atmosphere& atmosphere);
// The tables of an atmosphere, built once and kept (the last eight atmospheres).
[[nodiscard]] std::shared_ptr<const AtmosphereTables> cached_tables(const Atmosphere& atmosphere);
// The tables of an atmosphere when they are kept already, else null: it never builds and never waits.
[[nodiscard]] std::shared_ptr<const AtmosphereTables> ready_tables(const Atmosphere& atmosphere);
// Builds the tables of an atmosphere on a worker, unless they are kept or on the way: a weather transition's next stairs and an air that
// changed (manual 38, "The table's cadence"); cached_tables waits for one on the way instead of building it again.
void prefetch_tables(const Atmosphere& atmosphere);
[[nodiscard]] std::uint32_t tables_prefetched() noexcept;  // the builds prefetch_tables handed to the workers since the start
// The tables cached_tables built on its caller's thread since the start: a stair a prefetch did not reach in time.
[[nodiscard]] std::uint32_t tables_built_in_frame() noexcept;
[[nodiscard]] std::uint32_t tables_waited_in_frame() noexcept;  // the times a caller found its tables still building and waited

// Luminance seen along `view` from `altitude` metres with the sun towards `sun` at `illuminance` lux (no sun disc).
[[nodiscard]] Vec3 sky_luminance(const AtmosphereTables& t, float altitude, Vec3 view, Vec3 sun, float illuminance, const CloudShade& shade = {});
// The transmittance from `altitude` towards a direction: what reaches the ground of a body's light.
[[nodiscard]] Vec3 transmittance_towards(const AtmosphereTables& t, float altitude, Vec3 direction);
[[nodiscard]] Vec3 transmittance_towards(const Atmosphere& a, float altitude, Vec3 direction);
// The same through the air alone, without the fog layer: the light above the layer at that height (the clouds' bounce off its top).
[[nodiscard]] Vec3 air_transmittance_towards(const Atmosphere& a, float altitude, Vec3 direction);
// A body's first order over the multiple scattering at `altitude` (manual 38, "Light shafts"): Rayleigh's and the aerosol's source per unit phase.
struct SunShare { float rayleigh = 0, aerosol = 0, g = 0.8f; };
[[nodiscard]] SunShare sun_share(const AtmosphereTables& t, float altitude, Vec3 direction);
// The multiple scattering per unit of light up to `top` metres at seven heights, log2 in 16 bits a channel, for the light shafts' volume:
// on the table's first five rows, at the seventh or `top`, whichever is higher, and between. `rest_at` reads it as the shader does.
struct RestCurve { std::uint32_t words[12] = {}; };
[[nodiscard]] RestCurve rest_curve(const AtmosphereTables& t, float sun_y, float top);
[[nodiscard]] Vec3 rest_at(const RestCurve& curve, float altitude);
// The sky-view table (Hillaire's) with the lit planet below the horizon, from 2 m to above the top (manual 38, "The atmosphere");
// the second body adds its sky while it stands above -18 degrees and has light
struct SkyView {
    std::vector<Vec3> luminance;       // cd/m2
    std::vector<Vec3> air;             // the air alone, its in-scatter over its opacity along the ray, which the fog and the clouds read
    float altitude = 0, horizon = 0;   // the camera altitude and the horizon's elevation below 0 in radians
    std::vector<Vec3> ambient;         // the table under a SkyViewAmbient's illuminances; empty without one
};
// The bodies' illuminances the ground's ambient light keeps while the shown sky takes a share of the moon's (manual 38, "The moon apart from its light")
struct SkyViewAmbient { float first = 0, second = 0; };
[[nodiscard]] SkyView build_sky_view(const AtmosphereTables& t, float altitude, Vec3 sun, float sun_illuminance, Vec3 moon, float moon_illuminance, const CloudShade& shade = {}, float airglow = 0,
                                     const SkyViewAmbient* ambient = nullptr);
// The sky-view table's frame (what a GPU build takes too): the camera altitude it is built for (1 m at least), the horizon, the first body at
// azimuth 0 and the second mirrored into the plane of symmetry, and whether the second lights the table
struct SkyViewFrame { float altitude = 2, horizon = 0; double horizon_zenith = 0, first[3] = {0, 1, 0}, second[3] = {0, -1, 0}; bool second_lights = false; };
[[nodiscard]] SkyViewFrame sky_view_frame(const AtmosphereTables& t, float altitude, Vec3 sun, Vec3 moon, float moon_illuminance);
// One texel of build_sky_view's table (cd/m2), `air` the air's own light over the ray's opacity
[[nodiscard]] Vec3 sky_view_texel(const AtmosphereTables& t, const SkyViewFrame& f, float sun_illuminance, float moon_illuminance, const CloudShade& shade, float airglow, std::uint32_t x, std::uint32_t y, Vec3* air = nullptr,
                                  const SkyViewAmbient* ambient = nullptr, Vec3* ambient_out = nullptr);
// The same table on the job pool without a wait: start_sky_view submits nothing, submit_sky_view the next rows as jobs of 24 texels,
// the same bits as build_sky_view; ready once every row is in `view`. The caller keeps the build until then; it keeps its tables.
struct SkyViewBuild {
    SkyView view;
    jobs::Counter done;
    std::shared_ptr<const AtmosphereTables> tables;
    SkyViewFrame frame;
    float first_illuminance = 0, second_illuminance = 0, airglow = 0;
    CloudShade shade;
    bool has_ambient = false;
    SkyViewAmbient ambient;
    std::uint32_t rows_submitted = 0;
    [[nodiscard]] bool ready() const noexcept { return rows_submitted == AtmosphereTables::kViewH && done.done(); }
};
[[nodiscard]] std::unique_ptr<SkyViewBuild> start_sky_view(std::shared_ptr<const AtmosphereTables> t, float altitude, Vec3 sun, float sun_illuminance, Vec3 moon, float moon_illuminance,
                                                           const CloudShade& shade = {}, float airglow = 0, const SkyViewAmbient* ambient = nullptr);
void submit_sky_view(SkyViewBuild& build, std::uint32_t rows);  // the next `rows` rows, at most the rest
[[nodiscard]] float sky_view_v(float elevation, float horizon);    // the table's row coordinate in [0, 1]
[[nodiscard]] float sky_view_u(float azimuth_from_sun);            // radians, 0 to pi

// Display units: luminance times pi times this is the renderer's value; a light of illuminance E gets intensity E times this.
[[nodiscard]] float display_scale(float exposure_ev100);

// The one horizon value (fog, cloud decks and water consume it): the sky's luminance 2 degrees above the horizon, the azimuth mean.
[[nodiscard]] Vec3 horizon_haze(const AtmosphereTables& t, float altitude, Vec3 sun, float illuminance, const CloudShade& shade = {});
// The sky's illuminance (no bodies) on a level surface at `altitude`: its luminance over the hemisphere, cosine weighted, 24 x 32 rays.
[[nodiscard]] Vec3 sky_irradiance(const AtmosphereTables& t, float altitude, Vec3 sun, float illuminance, const CloudShade& shade = {});
// The visibility at a height: 3.912 over the green extinction of the air, the haze and the fog layer there (Koschmieder).
[[nodiscard]] double visibility(const Atmosphere& a, double altitude);

// What the sky and weather resolve to for one frame of a world: the renderer's lights, sky, fog and clouds read it.
struct Frame {
    bool sky = false, weather = false;
    double hours = 0;
    Vec3 sun{}, moon{};                 // towards the bodies
    Vec3 sun_color{}, moon_color{};     // illuminance at the ground times display_scale (the light's colour times intensity)
    float display = 1;                  // display_scale of the sky's exposure
    Vec3 haze{};                        // horizon haze in display units
    ResolvedWeather resolved;
    double seconds = 0;                 // simulated seconds (gusts, cloud drift)
};
// `tables` is the air that lights the frame; null is the stepped weather's own, built when it is missing.
[[nodiscard]] Frame resolved_frame(const Sky* sky, const ResolvedWeather& weather, const ResolvedWeather& stepped, std::uint64_t step,
                                   std::uint32_t base_hz, double seconds, float ev100, const AtmosphereTables* tables = nullptr);
[[nodiscard]] Frame frame(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds);
// The same frame with the atmosphere (the lights' colour, the haze) of the staircase weather: a transition changes the renderer's
// tables at most kTransitionSteps times where `frame` would build new ones every step, `resolved` continuous; `exposure_ev100` the display units (NaN: the Sky's).
[[nodiscard]] Frame frame_staircase(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds, float exposure_ev100 = std::numeric_limits<float>::quiet_NaN());

// `jage weather capture` lives with the renderer (jage::weather_render registers it at static initialisation).
using RenderCommand = int (*)(std::string_view sub, std::span<const std::string_view> args);
void register_render_command(RenderCommand command) noexcept;
// `jage weather land`, which reads a project's world.
using LandCommand = int (*)(std::span<const std::string_view> args);
void register_land_command(LandCommand command) noexcept;

// The weather test (manual 38, "Tests"): resolved values along a transition and the sky at the hours of a day, hashed.
struct ProbeReport { std::uint64_t hash = 0; float noon_illuminance = 0, zenith_luminance = 0, sunset_red_ratio = 0; double build_ms = 0, view_ms = 0; };
[[nodiscard]] ProbeReport run_probe();
// The weather zones' probe (manual 38, "Weather zones"): 1024 points across a row of zones resolved twice, the values inside, outside
// and across each blend, and the CPU cost of resolve at a position, zones_at and blend_zones per point and zone.
struct ZoneProbeReport {
    std::uint64_t hash = 0;
    bool inside = false, outside = false, monotonic = false;
    std::uint32_t zones = 0, points = 0;
    double resolve_us = 0, zones_at_us = 0, blend_ns_per_zone = 0;
};
[[nodiscard]] ZoneProbeReport run_zone_probe(std::uint32_t zones);
// The fog layer's probe (manual 38, "The fog layer"): 1 km of visibility in 150 m against the clear day and the haze, at 2 and 1000 m.
struct FogLayerReport {
    std::uint64_t hash = 0;                                  // the layer's tables and sky view; 0 when two builds differ
    double visibility_m = 0, haze_visibility_m = 0;          // at 2 m: the layer's and the haze's of the same extinction
    double column_error = 0;                                 // fog_layer_column's largest relative error against a 1 m march
    double span_error = 0;                                   // fog_layer_span's, over finite spans from 2 m to 10 km (the short steps' midpoint branch included)
    float clear_lux = 0, layer_lux = 0, haze_lux = 0;        // at 2 m: the sun's and the sky's illuminance on a level surface
    float layer_sun = 0, haze_sun = 0;                       // at 2 m: the sun's transmittance over the clear day's
    float above_sun = 0, above_zenith = 0, above_sky = 0;    // at 1000 m: the sun's transmittance, the zenith's luminance and the sky's illuminance over the clear day's
    double clear_build_ms = 0, layer_build_ms = 0, layer_view_ms = 0;
};
[[nodiscard]] FogLayerReport run_fog_layer_probe();

}  // namespace jage::weather

JAGE_SCHEMA_TRAITS_NAMED(jage::weather::Weather, "Weather");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::Sky, "Sky");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::Snow, "Snow");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::Wetness, "Wetness");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::WeatherWay, "WeatherWay");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::WeatherZone, "WeatherZone");
JAGE_SCHEMA_TRAITS_NAMED(jage::weather::MistSource, "MistSource");

JAGE_FP_STRICT_END
