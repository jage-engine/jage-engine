#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/weather/gusts.hpp"

// JAGE's sky materials and the GPU block the sky shaders read (manual chapter 15, "Environment").
namespace jage::weather { struct Atmosphere; struct AtmosphereTables; struct SkyView; struct SkyViewBuild; }

namespace jage::renderer {

// The sky families: the physical sky after Hillaire 2020 (manual 38) and three textured skies.
inline constexpr std::string_view kPhysicalSky = "JAGE/PhysicalSky";
inline constexpr std::string_view kCubeSky = "JAGE/CubeSky";        // texture `cube`
inline constexpr std::string_view kFaceSky = "JAGE/FaceSky";        // textures `pos_x`, `neg_x`, `pos_y`, `neg_y`, `pos_z`, `neg_z`
inline constexpr std::string_view kPanoramaSky = "JAGE/PanoramaSky";  // texture `panorama`

// A sky material asset: JAGE's shader and property names, colours linear (manual 15, "Sky materials").
struct SkyboxMaterial {
    std::string name;
    std::string shader{kPhysicalSky};
    std::map<std::string, float> floats;
    std::map<std::string, std::array<float, 4>> colors;
    std::map<std::string, std::string> textures;
    [[nodiscard]] float number(std::string_view key) const;               // the value or the shader's default
    [[nodiscard]] std::array<float, 4> color(std::string_view key) const;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    [[nodiscard]] static bool is_skybox_shader(std::string_view shader) noexcept;
};

// JAGE's default sky: the physical sky with its defaults, what a scene without an Environment draws
[[nodiscard]] SkyboxMaterial default_sky();
// A physical sky no presenter fills: its atmosphere's tables are built on a worker, ahead of the first frame that draws it
void prefetch_physical_sky(const SkyboxMaterial& sky);

// the sky kinds, flags and panorama layouts of SkyParams in sky.slang
enum SkyKind : std::uint32_t { kSkyClear = 0, kSkyPhysical = 1, kSkyCube = 2, kSkyFaces = 3, kSkyPanorama = 4 };
enum SkyFlag : std::uint32_t { kSkySunDisc = 1, kSkyCloudLayer = 2, kSkyHalf = 4, kSkyMirrorBack = 8, kSkyMap = 16, kSkyNight = 32, kSkyMilkyWay = 64, kSkyCirrusVolume = 128, kSkyCloudsOff = 256, kSkyLayerPixels = 512, kSkyMoonFace = 1024 };
enum SkyLayout : std::uint32_t { kSkyLatLong = 0, kSkyStripAcross = 1, kSkyStripDown = 2, kSkyCrossAcross = 3, kSkyCrossDown = 4 };

// mirrors SkyParams in sky.slang
struct GpuSkyParams {
    float tint[4] = {1, 1, 1, 1};            // rgb times the sky's radiance; kind 0: the clear colour
    float ground[4] = {0, 0, 0, 0};          // physical: rgb the ground albedo; presented: w the air's depth over the cloud layer by the clouds' mean sunlight
    float sun_direction[4] = {0, 1, 0, 0};   // xyz towards the sun (JAGE world), w 1 when there is one
    float sun_irradiance[4] = {0, 0, 0, 0};  // rgb the sun's irradiance at the ground in display units (the light's colour times intensity); presented: the cloud layer's light, w the air's extinction per metre under it, below 0 when it is the moon's
    float render_origin[4] = {0, 0, 0, 0};   // physical: what the camera in physical[1] is relative to; w the low tier's map: 1 / its scale
    float shape[4] = {0, 0, 1, 1};           // panorama: the left eye's frame (u, v of its corner, its width, height); physical: star axis, hour angle
    float exposure = 1, rotation = 0;        // rotation: degrees the content turns about +y, -z towards +x
    float map_width = 0, map_height = 0;     // kSkyMap: the low tier's map in texels (texture[7], sampler[7])
    std::uint32_t kind = kSkyClear, flags = 0, seed = 0, layout = kSkyLatLong;  // layout: physical, the moon face's width in texels
    std::uint32_t texture[8] = {};           // faces: +x, -x, +y, -y, +z, -z; cube, panorama, physical: [0]; the clouds' map [2] and relief [3]
    std::uint32_t sampler[8] = {};           // the bindless sampler of each texture
    float physical[10][4] = {};              // the physical sky's table, clouds, moon, fog layer, sun disc and night: manual 38 names them
    float cloud_map[4] = {};                 // physical: the weather map's corner in the drifted plan, the volumetric clouds' share while they fade in, 1 with the map (texture[2]), 2 the field form
    float cloud_land[7][4] = {};             // physical: CloudLandBlock of cloud_ground.slang, absolute; its map is texture[5]
    float rain[4][4] = {};                   // physical: RainField's rows for positions relative to the render origin, the rain that falls all over
};
static_assert(sizeof(GpuSkyParams) == 544, "GpuSkyParams layout");

// The records a frame holds: the zones within its reach (manual 38, "Weather zones"), the nearest when more; and the water's zone seas
// beside the world's, one table set each (water's kMaxSeas less the world's).
constexpr std::uint32_t kWeatherZones = 16;
constexpr std::uint32_t kZoneSeaSets = 15;

// A weather zone as the shaders read it (WeatherZoneRecord of weather_zone.slang, manual 38 "Weather zones"): its shape in the world
// and the values the view rays' fog, the clouds, the rain and the sea blend from it.
struct WeatherZoneGpu {
    float centre[4] = {0, 0, 0, 0};    // xyz the centre, w the shape: 0 box, 1 sphere
    float axis_x[4] = {1, 0, 0, 0};    // xyz the zone's x axis, w the box's half edge along it or the sphere's radius
    float axis_z[4] = {0, 0, 1, 0};    // xyz its z axis, w the box's half edge along it
    float extent[4] = {0, 0, 0, 0};    // x the box's half edge along y, y the blend width, z the sea set it reads (0 the world's, k a zone sea's)
    float values[4] = {0, 0, 0, 0};    // fog medium (extinction per metre at sea level), cloud coverage, cloud density, rain
    float clouds[4] = {0, 0, 0, 0};    // x the cloud type (0 stratus to 1 cumulonimbus), yzw 0
};
static_assert(sizeof(WeatherZoneGpu) == 96, "WeatherZoneGpu mirrors WeatherZoneRecord in weather_zone.slang");

// Where the rain of a broken sky's single clouds falls (manual 38, "Rain from the clouds"), as rain_clouds.slang reads it: `from_clouds` 0 without any.
struct RainShowers {
    double corner[2] = {0, 0};          // the weather map's corner in the drifted plan
    double drift[2] = {0, 0};           // the way the sky has moved in metres
    float trail[2] = {0, 0};            // the metres a shower's foot trails behind its cloud a metre under it
    float base = 0, coverage = 0, from_clouds = 0;  // the height the rain comes from, the cover outside the zones, the rain
    std::uint32_t seed = 0;             // the folds', below 2^24
    float at_camera = 1;                // the share of from_clouds that falls at the camera
    std::uint32_t map = 0;              // the weather map's bindless index, 0 none: at_camera then counts everywhere
    // the wet ground between the showers: its film (below 0: as under them) and its puddles' share, a second's wetting and drying of the film, the trail at the camera
    float between[2] = {-1, 0}, soaks = 0, dries = 0, trail_at_camera[2] = {1, 1};
    float wet_wind[2] = {0, 0}, wet_coverage = 0, wet_aside[2] = {0, 0};  // of its showers, and the metres the clouds' plan has gone on since they ended
    // without a cloud volume: what the shower the camera stands in takes of the light a metre, and how far
    float haze = 0, haze_reach = 0;
    // the land under the clouds for positions relative to the render origin (CloudLandBlock's first rows, its strength, the peaks' share, the bases' set
    // height); its map's bindless index in the last, 0 none
    float land[4][4] = {};
    float most_coverage = 0, highest_base = 0;  // the most cover the sky has anywhere, and the greatest height its rain comes from
    struct Rows { float place[4], fall[4], fold[4], bounds[4]; };  // bounds: x left to the pass, y and z the most cover and the highest base
    // for positions relative to an origin in the world
    [[nodiscard]] Rows rows(double x, double y, double z) const noexcept;
};

// A subsystem's presentation of one frame's sun, sky and fog (the weather renderer, manual 38): it aims and colours one extracted
// directional light, replaces the environment's skybox (the bake keys on `sky_key`) and sets the fog; the world is never written.
struct FrameOverride {
    bool active = false;
    bool light = false;                        // aim and colour the sun below
    std::uint64_t sun_entity = 0;              // the directional light it owns; 0: the Environment's sun, else the brightest directional light
    float light_direction[3] = {0, -1, 0};     // the direction the light travels
    float light_color[3] = {1, 1, 1};          // the Light's colour and intensity
    float light_intensity = 1;
    float shadow_strength = 1;
    float ambient_scale = 1;
    float exposure_ev100 = 15;                 // the EV100 the light, sky and fog values are display-scaled for (manual 15, "Light units and exposure")
    bool sky = false;                          // draw `skybox` and bake the ambient probe and reflections from it
    bool sky_clouds = false;                   // the presented layer, volume or high veil draws in the picture
    std::uint32_t sky_cuts = 0;                // raised with a sky_key whose sky does not follow from the one before (a jump of the sun or the camera): no fade between them
    SkyboxMaterial skybox;
    std::uint64_t sky_key = 0;                 // what the environment bake keys on while `sky` is set
    std::uint32_t sky_fade_frames = 0;         // when whole bakes arrive in bands, frames over which the next one takes over
    std::uint32_t environment_air = 0, environment_air_shown = 0;  // the change of air this frame asks for and the one its sky shows, behind it while that air builds
    bool fog = false;                          // exponential fog
    float fog_color[3] = {0, 0, 0};
    float fog_density = 0;                     // extinction per metre
    bool fog_scene_light = false;              // no sky lights the fog: its colour is the scene's sun and ambient light times `fog_albedo`, not `fog_color`
    float fog_albedo[3] = {1, 1, 1};           // the share of the light in it the fog scatters

    // with `fog`: the Weather's medium in place of the exponential fog (fog_mode 4, aerial.slang): the extinction along the ray through
    // Rayleigh's and the aerosol's layers, the in-scatter the sky-view table's radiance in the ray's direction (0: `fog_color`)
    bool fog_medium = false;
    float fog_air[4] = {0, 0, 0, 0};           // rgb Rayleigh's extinction at sea level, a the aerosol's, per metre
    float fog_heights[2] = {8000, 1200};       // their scale heights in metres
    float fog_layer[4] = {0, 150, 0, 0};       // the fog layer (manual 38): density, scale height, depth along the light, unused
    std::uint64_t fog_sky_view = 0;            // the sky-view table's runtime texture
    float fog_sky_sun[3] = {0, 1, 0};          // its sun, the azimuth origin
    float fog_sky_horizon = 0;                 // its horizon below 0 in radians
    // with `fog_medium`: the weather zones the view rays cross, their fog blended from `fog_zone_base` (the medium outside them)
    std::uint32_t fog_zone_count = 0;
    float fog_zone_base = 0;
    WeatherZoneGpu fog_zones[kWeatherZones];
    // with `fog_medium`: the light shafts' froxel grid (manual 38, "Light shafts"): 0 none, 1 the medium grid, 2 the high one
    std::uint8_t fog_shafts = 0;
    std::uint32_t mist_volume = 0;             // the mist's volume the blended surfaces read (manual 38, "Mist"): its bindless index plus 1, 0 none
    // the light's first order over the multiple scattering at the camera: Rayleigh's source, the aerosol's, the aerosol's g
    float fog_sun_share[3] = {0, 0, 0.8f};
    struct ShaftClouds {
        float cover[4] = {};  // coverage, density, drift in x and z
        float slab[4] = {};   // base, thickness, the field forms' seed or the bindless index of the layer's relief, light already in the air table
        float window[2] = {};    // the layer's weather map's corner in the drifted plan; the field forms' lean over their slab
        std::uint16_t form = 0;  // 0 none, 1 the sky's layer, 2 the clouds' shadow map (Renderer::CloudShadow), 3 to 5 the field form's layer, shell, volume
        std::uint16_t beam = 65535;  // how much of the light under the deck the air table holds as a beam (weather::CloudShade), of 65535
        float open = 1;          // the mean of the sunlight the clouds let through, over the whole deck
        std::uint32_t rest[12] = {};  // the multiple scattering per unit of light over height (weather::RestCurve)
    } shaft_clouds;
    std::uint32_t shaft_layer_map = 0;  // the layer's weather map's bindless index, 0 without one
    // with shaft_clouds' form 1: the layer over the land and the second layer (cloud_ground.slang's CloudLandBlock, positions in the world)
    struct ShaftLand {
        float land[7][4] = {};
        std::uint32_t ground[4] = {};  // x the land's map's bindless index, 0 without one
    } shaft_land;

    // whatever `active` says: the lying snow of the world (manual 38, "Lying snow"), none with an amount of 0
    struct LyingSnow {
        float amount = 0;               // 0 to 1
        float height = 0, band = 1;     // the world height it lies whole from, and the metres below it over which it thins out
        float steepest = 0, whole = 1;  // the cosines of the steepest face it lies on and of the steepest that takes all of it
        float towards[2] = {0, 1};      // where the wind blew to in x and z, of length 1
    } snow;
    // whatever `active` says: the wetness the rain left (manual 38, "Wetness"), dry with every number 0
    struct Wet {
        float film = 0, share = 0;            // outside the zones below: the film and the share of level ground under water, 0 to 1
        bool fine = false;                    // the high tier's form: the puddles' second wave and the rings' second grid
        std::uint32_t zones = 0;              // how many of fog_zones the surfaces blend in, 0 when none wets by its own weather
        float zone[kWeatherZones][2] = {};    // each one's film and share, in fog_zones' order
        [[nodiscard]] bool any() const noexcept { return film > 0 || share > 0 || zones > 0; }
    } wet;
    // whatever `active` says: the rain outside the weather zones that water shows in rings (manual 37, "Rain rings"), below 0 none
    float rain_rings = -1;
    RainShowers showers;

    // with `wind`, whatever `active` says: the air the Lit family's wind sway follows, m/s (manual 15, "Wind sway"); y is not read
    bool wind = false;
    float wind_velocity[3] = {0, 0, 0};
    double wind_way = -1;  // m that wind has blown up to this frame, which plants wave by; below 0: its speed times the frame's seconds
    // the gust fronts in that wind (manual 38, "Gust fronts"): active, `wind_velocity` is the mean wind; inactive, all of it
    weather::GustField gusts;
    // the ground's lee and ridges round the camera, the gusts' share times 170 in a byte, rows along +z; without `present` it is 1 everywhere
    struct GustGround {
        static constexpr std::uint32_t kSide = 32;
        bool present = false;
        double first[2] = {0, 0};                       // the first node's x and z in the world, m
        std::uint8_t exposure[kSide * kSide] = {};
        [[nodiscard]] float at(double x, double z) const noexcept;
    } gust_ground;
};

// The air the scenery sways in: the horizontal velocity in m/s and its speed.
struct SceneWind { float velocity[3] = {0, 0, 0}; float speed = 0; };
// Without a presenter's wind: the Weather component's default, 5 m/s towards 30 degrees (0 along +z, 90 along +x)
inline constexpr SceneWind kDefaultSceneWind{{2.5f, 0.0f, 4.33012702f}, 5.0f};
// The override's wind when it has one, else kDefaultSceneWind.
[[nodiscard]] SceneWind scene_wind(const FrameOverride& o) noexcept;
// The metres that wind has blown up to the frame at `seconds`: the override's `wind_way`, else its speed times them.
[[nodiscard]] double scene_wind_way(const FrameOverride& o, double seconds) noexcept;
// That air at a place of the world, with the gust front over it (manual 38, "Gust fronts")
[[nodiscard]] SceneWind scene_wind_at(const FrameOverride& o, double x, double z);
// The same as gusts.slang's rows, relative to the world's origin
[[nodiscard]] weather::GustRows scene_gusts(const FrameOverride& o);

// The Weather's medium as the opaques take it (manual 38, "The medium"): `fog_medium`, Rayleigh's and the aerosol's extinctions and
// heights and the fog layer of `medium`; the weather renderer and the GI fog scene set it so.
void set_fog_medium(FrameOverride& o, const weather::Atmosphere& medium) noexcept;

// texture and sampler indices by property (bindless), the main light (towards it, linear colour times intensity)
struct SkyInputs {
    std::map<std::string, std::uint32_t> textures;
    std::map<std::string, std::array<std::uint32_t, 2>> sizes;  // width, height
    float sun_direction[3] = {0, 1, 0};
    float sun_color[3] = {1, 1, 1};
    bool has_sun = false;
    std::uint32_t sampler = 0;                              // the engine's sampler: textures without an entry in `samplers`
    std::map<std::string, std::uint32_t> samplers;          // bindless sampler indices by property: each texture's own sampler state
    float clear_color[4] = {0, 0, 0, 1};
    // an authored physical sky: the renderer's sky-view table, its sampler, the sun it was built for, its horizon and the sun's
    // illuminance above the atmosphere the table's values are per unit of
    std::uint32_t physical_table = 0, physical_sampler = 0;
    float physical_sun[3] = {0, 1, 0};
    float physical_horizon = 0;
    float physical_illuminance = 1;
    // a presented sky's clouds above the horizon for the bake (Renderer::SkyDeck): bindless, 0 none, its sampler and the scale to the sky's units
    std::uint32_t cloud_deck = 0, cloud_deck_sampler = 0;
    float cloud_deck_scale = 1;
};
[[nodiscard]] GpuSkyParams sky_params(const SkyboxMaterial* material, const SkyInputs& in);

// The baked environment read back from the GPU (tests, `jage render environment`): seven SH vectors and the atlas.
struct EnvironmentReadback {
    float sh[7][4] = {};
    std::uint32_t atlas_width = 0, atlas_height = 0, mips = 0;
    float mip_scale_offset[7][4] = {};
    std::vector<std::uint16_t> atlas;
    float atlas_scale = 1;  // the atlas holds the reflection times it (the bake's scale, manual 15 "Environment")
};
// the ambient probe's seven vectors (Sloan 2008) evaluated on the CPU towards the unit direction n (JAGE world)
[[nodiscard]] std::array<float, 3> evaluate_sh(const float sh[7][4], float x, float y, float z) noexcept;

}  // namespace jage::renderer
