// The Weather and Sky components, the resolved weather with its transition staircase, wind and gusts, time of day (manual 38).
#include "jage/weather/weather.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/regions.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

using WeatherPreset = jage::weather::WeatherPreset;
using CloudTier = jage::weather::CloudTier;
using WaterWeatherTier = jage::weather::WaterWeatherTier;
using SunShadow = jage::weather::SunShadow;
using CloudShading = jage::weather::CloudShading;
using CloudForm = jage::weather::CloudForm;
using CloudHeight = jage::weather::CloudHeight;
using RainSource = jage::weather::RainSource;
using FogSource = jage::weather::FogSource;
using Weather = jage::weather::Weather;
using Sky = jage::weather::Sky;
using Snow = jage::weather::Snow;
JAGE_ENUM(WeatherPreset, {"Clear", 0}, {"Overcast", 1}, {"Rain", 2}, {"Storm", 3}, {"Custom", 4}, {"Scattered", 5});
JAGE_ENUM(CloudTier, {"Auto", 0}, {"Layer", 1}, {"Volumetric", 2}, {"Off", 3});
JAGE_ENUM(WaterWeatherTier, {"Auto", 0}, {"Low", 1}, {"Medium", 2}, {"High", 3});
JAGE_ENUM(SunShadow, {"Mean", 0}, {"Disc", 1});
JAGE_ENUM(CloudShading, {"Shell", 0}, {"Volume", 1});
JAGE_ENUM(CloudForm, {"Types", 0}, {"Field", 1});
JAGE_ENUM(CloudHeight, {"Sea", 0}, {"Ground", 1});
JAGE_ENUM(RainSource, {"Clouds", 0}, {"Everywhere", 1});
JAGE_ENUM(FogSource, {"Weather", 0}, {"Environment", 1});
JAGE_COMPONENT_IMPL(Weather, 3) {
    b.doc("the world's one weather state: wind, clouds, rain, the haze and the low fog layer, and the sea state the ocean derives from its wind (manual 38)");
    JAGE_FIELD(preset).replicated().doc("Clear, Scattered, Overcast, Rain or Storm supply the values; Custom reads the fields");
    JAGE_FIELD(wind_speed).replicated().range(0, 60).doc("m/s at 10 m (Custom)");
    JAGE_FIELD(wind_direction).replicated().range(-360, 360).doc("degrees the wind blows towards: 0 along +z, 90 along +x (every preset)");
    JAGE_FIELD(gustiness).replicated().range(0, 1).doc("0 steady, 1 gusts double the mean (Custom)");
    JAGE_FIELD(cloud_coverage).replicated().range(0, 1).doc("share of the sky the clouds cover (Custom)");
    JAGE_FIELD(cloud_density).replicated().range(0, 1).doc("how thick and dark the clouds are (Custom)");
    JAGE_FIELD(rain).replicated().range(0, 1).doc("precipitation, 1 a downpour (Custom)");
    JAGE_FIELD(fog_density).replicated().range(0, 0.1).doc("extinction per metre at sea level of the haze, the aerosol's 1.2 km scale height (Custom)");
    JAGE_FIELD(cirrus).replicated().range(0, 1).doc("high cloud amount (Custom)");
    JAGE_FIELD(seed).replicated().doc("gusts and cloud placement");
    JAGE_FIELD(target).replicated().doc("the preset a transition blends towards");
    JAGE_FIELD(transition_seconds).replicated().range(0, 86400).doc("length of the transition; 0: none");
    JAGE_FIELD(transition_start).replicated().doc("the simulation step the transition starts at");
    JAGE_FIELD(cloud_altitude).replicated().range(0, 20000).doc("m, base of the cloud layer");
    JAGE_FIELD(cloud_thickness).replicated().range(10, 10000).doc("m, a typical cumulus; every cloud type's thickness scales with it");
    JAGE_FIELD(cloud_tier).doc("Layer: the sky-plane deck; Volumetric: the raymarched clouds; Off: none, the sun dimmed by the weather's lighting; Auto: the quality key weather.clouds, else by the tier (Layer at Low, else Volumetric); not replicated, each machine keeps its own");
    JAGE_FIELD(cloud_type).replicated().range(0, 1).doc("the clouds' type: 0 stratus, 1/3 stratocumulus, 2/3 cumulus, 1 cumulonimbus with towers and anvils (Custom)");
    JAGE_FIELD(fog_layer_density).replicated().range(0, 0.1).doc("extinction per metre at sea level of the low fog layer, a sea fog under a clear sky; 0.0039: 1 km visibility (Custom)");
    JAGE_FIELD(fog_layer_height).replicated().range(1, 5000).doc("m, the fog layer's scale height (every preset)");
    JAGE_FIELD(fog_layer_albedo).replicated().range(0, 1).doc("the share of the fog layer's extinction that scatters: near 1 a white fog (every preset)");
    JAGE_FIELD(fog_source).replicated().doc("whose fog lies over the surfaces: Weather the weather's haze, fog layer and mist; Environment the fog set in the scene's Environment, for a scene with a sky and a fog of its own: the rain falls as before, and the weather draws no haze, fog layer, mist or light shafts (every preset)");
    JAGE_FIELD(tier).doc("the water and weather tier: Low (probe reflections, quarter resolution volumetric clouds), Medium, High; Auto: the platform profile's; not replicated, each machine keeps its own");
    JAGE_FIELD(sun_shadow).replicated().doc("what sets the sun's shadow strength: Mean the cover's mean lighting; Disc full shadows while no cloud stands before the sun's disc as the camera sees it, the mean lighting under a covered disc");
    JAGE_FIELD(cloud_shading).replicated().doc("how fine the volumetric clouds' outline is: Shell the weather map's cells, Volume the same broken into lobes by a warp, in the Field form and on a closing deck (single clouds have lobes of their own); the light inside is one for both");
    JAGE_FIELD(cloud_light).replicated().range(0, 4).doc("multiplies the volumetric clouds' own light (sun and sky in them), not the air in front of them: a look value; 1 as lit");
    JAGE_FIELD(sun_light_scale).replicated().range(0, 4).doc("multiplies the frame's directional sun light and the volumetric clouds' sun irradiance without rekeying the sky table, aerial in-scatter or IBL bake; 1 as lit");
    JAGE_FIELD(rain_impact_effect).doc("a particle effect of the scene (Play On Awake off): its bursts fire where the rain hits, tilted onto the surface; none: the built-in splash (every preset); not replicated, each machine keeps its own");
    JAGE_FIELD(cloud_form).replicated().doc("which clouds the weather draws: Types the cloud types' map with cirrus and cloud shadows; Field the one form of before, from coverage, density, altitude and thickness alone, which a Custom weather saved before the types keeps");
    JAGE_FIELD(gust_size).replicated().range(2, 1000).doc("m between the gust fronts that travel over the ground with the wind; a front is 0.8 to 1.6 times as long across it (every preset)");
    JAGE_FIELD(gust_shelter).replicated().range(0, 1).doc("how much the ground shapes the gusts: lee behind hills, more on ridges; 0 the same everywhere (every preset)");
    JAGE_FIELD(cloud_altitude_above).replicated().doc("what cloud_altitude and second_altitude count from: Sea the world's height 0, Ground the valley line under the clouds (every preset)");
    JAGE_FIELD(target_altitude).replicated().range(-1, 20000).doc("m, the base of the clouds at the transition's end; below 0: cloud_altitude stays");
    JAGE_FIELD(cloud_day_rise).replicated().range(0, 5000).doc("m the clouds' bases lie higher at 15:00 than from 04:00 to 07:00 of the Sky's day (every preset)");
    JAGE_FIELD(cloud_spread).replicated().range(0, 5000).doc("m between the lowest and the highest base of neighbouring clouds; the clouds of a group lie close together, and mountains add a spread of their own (every preset)");
    JAGE_FIELD(cloud_terrain).replicated().range(0, 1).doc("how far mountains gather clouds, lower their bases to the summits and hold caps and banners there; 0: the land does nothing (every preset)");
    JAGE_FIELD(cloud_peaks).replicated().range(0, 1).doc("the share of the mountains' height that stands in cloud where they come near the set base; 0: the set height counts and the land shapes the cover alone (Custom)");
    JAGE_FIELD(second_coverage).replicated().range(0, 1).doc("a second layer of clouds, the share of the sky it covers; 0: none (every preset)");
    JAGE_FIELD(second_density).replicated().range(0, 1).doc("how thick and dark the second layer is");
    JAGE_FIELD(second_altitude).replicated().range(0, 20000).doc("m, the base of the second layer, under or over the first one");
    JAGE_FIELD(second_thickness).replicated().range(10, 10000).doc("m, a typical cumulus of the second layer; every cloud type's thickness scales with it");
    JAGE_FIELD(second_type).replicated().range(0, 1).doc("the second layer's type: 0 stratus, 1/3 stratocumulus, 2/3 cumulus, 1 cumulonimbus");
    JAGE_FIELD(rain_source).replicated().doc("where the rain of a broken sky comes down: Clouds under the clouds large enough to rain, soft at their rims and dry between them; Everywhere all over, which a Custom weather saved before this field keeps. Under a cover of 0.9 it rains all over either way, under one of 0.25 and less too, where no cloud is large enough, and a warning says so (every preset)");
    JAGE_FIELD(mist).replicated().range(0, 1).doc("strength of the mist, a thin haze over the low ground (what a new Weather has) or a body of fog; 0: none (every preset; Overcast draws 0.8 of it, Rain 0.45, Storm 0.12)");
    JAGE_FIELD(mist_density).replicated().range(0, 0.2).doc("extinction per metre near the mist's ground; 0.00045 a thin haze, 0.012 a morning fog (every preset)");
    JAGE_FIELD(mist_height).replicated().range(1, 500).doc("m the mist rises; soft, it falls by e every 0.3 of it (every preset)");
    JAGE_FIELD(mist_start).replicated().range(-100, 500).doc("m above the ground the mist's base stands (every preset)");
    JAGE_FIELD(mist_gather).replicated().range(0, 1).doc("0: the mist follows the ground everywhere; 1: it pools in the low ground and over water (every preset)");
    JAGE_FIELD(mist_patches).replicated().range(0, 1).doc("0: closed; 1: drawn back to the water with open ground between (every preset)");
    JAGE_FIELD(mist_patch_size).replicated().range(10, 5000).doc("m, the extent of a swell or a bank of the mist (every preset)");
    JAGE_FIELD(mist_softness).replicated().range(0, 1).doc("how softly the mist ends upwards; 0: a body of fog with a level, as over a lake in the morning; 1: a haze that thins out with the height and has no top (every preset)");
}
// a Custom weather saved before the cloud types keeps the clouds it was made with; one that names a type or a form was written for them
namespace {
bool is_custom(const jage::core::json::Value* p) {
    return p != nullptr && ((p->type() == jage::core::json::Type::String && p->as_string() == "Custom") || (p->is_number() && p->as_double() == static_cast<double>(WeatherPreset::Custom)));
}
// Scene format 4 to 5: a prefab instance whose override makes its Weather Custom keeps the clouds of before the types, as Weather 1 migrates
void migrate_weather_overrides(jage::core::json::Value& v) {
    using jage::core::json::Type;
    if (v.type() != Type::Object) return;
    jage::core::json::Value* prefab = v.find("prefab");
    if (jage::core::json::Value* overrides = prefab != nullptr ? prefab->find("overrides") : nullptr; overrides != nullptr && overrides->type() == Type::Object) {
        std::vector<std::string> bases;
        for (const auto& [path, value] : overrides->as_object()) {
            for (const std::string_view field : {std::string_view("Weather/preset"), std::string_view("Weather/target")}) {
                if (!path.ends_with(field) || (path.size() > field.size() && path[path.size() - field.size() - 1] != '/') || !is_custom(&value)) continue;
                const std::string base = path.substr(0, path.size() - 6);
                if (std::find(bases.begin(), bases.end(), base) == bases.end()) bases.push_back(base);
            }
        }
        for (const std::string& base : bases)
            if (overrides->find(base + "cloud_form") == nullptr && overrides->find(base + "cloud_type") == nullptr) overrides->set(base + "cloud_form", jage::core::json::Value("Field"));
    }
    if (jage::core::json::Value* children = v.find("children"); children != nullptr && children->type() == Type::Array)
        for (jage::core::json::Value& c : children->as_array()) migrate_weather_overrides(c);
}
[[maybe_unused]] const bool kWeatherOverridesMigrate = (jage::scene::register_format_migration(4, [](jage::core::json::Value& file, bool is_scene_file) { if (!is_scene_file) migrate_weather_overrides(file); }), true);
}  // namespace
JAGE_MIGRATION(Weather, 1)(jage::core::json::Value& v) {
    if (v.find("cloud_form") != nullptr || v.find("cloud_type") != nullptr) return;
    if (is_custom(v.find("preset")) || is_custom(v.find("target"))) v.set("cloud_form", jage::core::json::Value("Field"));
}
// a weather saved before version 3: its clouds hang over mountains where they did, a Custom one rained all over whatever its clouds, none had the haze, and a mist saved before its softness
// keeps the body and the values it left out
JAGE_MIGRATION(Weather, 2)(jage::core::json::Value& v) {
    if (v.find("rain_source") == nullptr && (is_custom(v.find("preset")) || is_custom(v.find("target")))) v.set("rain_source", jage::core::json::Value("Everywhere"));
    const auto keep = [&](const char* field, double value) { if (v.find(field) == nullptr) v.set(field, jage::core::json::Value(value)); };
    keep("cloud_terrain", 0);
    keep("mist", 0);
    if (v.find("mist_gather") == nullptr) return;
    keep("mist_density", 0.009);
    keep("mist_height", 28);
    keep("mist_patches", 0.8);
    keep("mist_softness", 0);
}
using ZoneShape = jage::weather::ZoneShape;
using WeatherZone = jage::weather::WeatherZone;
JAGE_ENUM(ZoneShape, {"Box", 0}, {"Sphere", 1});
JAGE_COMPONENT_IMPL(WeatherZone, 1) {
    b.doc("a region of its own weather placed by the entity's Transform: inside it its values replace the weather outside, blended over its blend width (manual 38, \"Weather zones\")");
    JAGE_FIELD(shape).replicated().doc("Box: the size's edges in the entity's space; Sphere: the radius");
    JAGE_FIELD(size).replicated().doc("m, the box's edges (times the Transform's scale)");
    JAGE_FIELD(radius).replicated().range(0.1, 100000).doc("m, the sphere's (times the Transform's largest scale)");
    JAGE_FIELD(blend).replicated().range(0, 10000).doc("m inside the surface over which the zone's values rise from the weather outside to its own");
    JAGE_FIELD(priority).replicated().range(-1000, 1000).doc("overlapping zones blend in order of priority, then entity id: the higher one wins");
    JAGE_FIELD(preset).replicated().doc("Clear, Scattered, Overcast, Rain or Storm supply the values; Custom reads the fields");
    JAGE_FIELD(wind_speed).replicated().range(0, 60).doc("m/s at 10 m (Custom); the ocean's sea state under the zone follows it");
    JAGE_FIELD(wind_direction).replicated().range(-360, 360).doc("degrees the wind blows towards: 0 along +z, 90 along +x (every preset)");
    JAGE_FIELD(gustiness).replicated().range(0, 1).doc("0 steady, 1 gusts double the mean (Custom)");
    JAGE_FIELD(cloud_coverage).replicated().range(0, 1).doc("share of the sky the clouds over the zone cover (Custom)");
    JAGE_FIELD(cloud_density).replicated().range(0, 1).doc("how thick and dark the clouds over the zone are (Custom)");
    JAGE_FIELD(rain).replicated().range(0, 1).doc("precipitation, 1 a downpour (Custom)");
    JAGE_FIELD(fog_density).replicated().range(0, 0.1).doc("extinction per metre at sea level of the haze inside the zone, 1.2 km scale height (Custom)");
    JAGE_FIELD(cirrus).replicated().range(0, 1).doc("high cloud amount (Custom)");
    JAGE_FIELD(target).replicated().doc("the preset the zone's transition blends towards");
    JAGE_FIELD(transition_seconds).replicated().range(0, 86400).doc("length of the zone's transition; 0: none");
    JAGE_FIELD(transition_start).replicated().doc("the simulation step the zone's transition starts at");
    JAGE_FIELD(fog_layer_density).replicated().range(0, 0.1).doc("extinction per metre at sea level of the fog layer inside the zone, the world's height and albedo (Custom)");
    JAGE_FIELD(sun_light_scale).replicated().range(0, 4).doc("multiplies the frame's directional sun light inside the zone, blended over the blend width (every preset); 1 as lit");
    JAGE_FIELD(cloud_altitude).replicated().range(-1, 20000).doc("m, the base of the clouds over the zone; below 0: the world's (every preset)");
    JAGE_FIELD(target_altitude).replicated().range(-1, 20000).doc("m, the base at the end of the zone's transition; below 0: cloud_altitude stays");
    JAGE_FIELD(cloud_terrain).replicated().range(-1, 1).doc("how far mountains gather and hold the clouds over the zone; below 0: the world's (every preset)");
    JAGE_FIELD(cloud_peaks).replicated().range(-1, 1).doc("the share of the mountains' height that stands in cloud over the zone; below 0: the world's (every preset)");
    JAGE_FIELD(mist).replicated().range(-1, 1).doc("strength of the mist inside the zone; 0: none (every preset); below 0: the mist the world has outside");
    JAGE_FIELD(mist_patches).replicated().range(0, 1).doc("0: closed; 1: drawn back to the water with open ground between (every preset)");
    JAGE_FIELD(mist_patch_size).replicated().range(10, 5000).doc("m, the extent of a swell or a bank of the mist inside the zone (every preset)");
}
using MistSource = jage::weather::MistSource;
JAGE_COMPONENT_IMPL(MistSource, 1) {
    b.doc("a place that gives off mist, a fall's spray, a geyser or a breath, whether the Weather's mist draws or not (manual 38, \"Mist over water and in valleys\"); from the Medium tier up");
    JAGE_FIELD(radius).replicated().range(0.01, 200).doc("m, the mouth the mist leaves by");
    JAGE_FIELD(amount).replicated().range(0, 100000).doc("m2 per second: the extinction per metre over the mouth's cross-section, times the speed that carries it away; 0.02 a breath, 8 a small geyser, 200 a fall");
    JAGE_FIELD(velocity).replicated().doc("m/s in the entity's space; the wind adds to it");
    JAGE_FIELD(life).replicated().range(0.1, 120).doc("seconds until it has dried up");
}
JAGE_COMPONENT_IMPL(Sky, 1) {
    b.doc("the procedural photometric sky: owns the sun, the moon and the image-based light; time of day from the step counter (manual 38)");
    JAGE_FIELD(time_of_day).replicated().range(0, 24).doc("hours at step 0, true solar time at a real place (highest at 12)");
    JAGE_FIELD(day_length_minutes).replicated().range(0, 100000).doc("real minutes of a 24 hour day; 0: the sky holds the authored hour");
    JAGE_FIELD(sun_azimuth).replicated().range(-360, 360).doc("degrees the sun's arc turns about +y");
    JAGE_FIELD(sun_peak_elevation).replicated().range(0, 90).doc("degrees above the horizon at noon");
    JAGE_FIELD(sun_illuminance).replicated().range(0, 200000).doc("lux facing the sun above the atmosphere");
    JAGE_FIELD(sun_angular_diameter).replicated().range(0.05, 20).doc("degrees");
    JAGE_FIELD(moon_illuminance).replicated().range(0, 10).doc("lux of the full moon above the atmosphere; the phase dims it");
    JAGE_FIELD(exposure_ev100).replicated().range(-10, 20).doc("the EV100 of the display units frame() and jage weather sky state (15); the renderer presents at its frame camera's");
    JAGE_FIELD(turbidity).replicated().range(0, 20).doc("multiplies the aerosol density: haze");
    JAGE_FIELD(rayleigh).replicated().range(0, 10).doc("multiplies the air density: the blue");
    JAGE_FIELD(ozone).replicated().range(0, 10).doc("multiplies the ozone absorption");
    JAGE_FIELD(ground_albedo).replicated().doc("the planet's ground below the horizon and its bounce");
    JAGE_FIELD(star_brightness).replicated().range(0, 10).doc("the night sky's stars");
    JAGE_FIELD(sun).doc("the directional light the sky aims; none: the Environment's sun or the brightest directional light");
    JAGE_FIELD(aerosol_height).replicated().range(100, 20000).doc("metres: the aerosol's scale height, which the Weather's haze shares");
    JAGE_FIELD(aerosol_anisotropy).replicated().range(0, 0.95).doc("the aerosol's forward scattering g: 0 even, towards 1 a bright aureole about the sun and the moon");
    JAGE_FIELD(aerosol_albedo).replicated().range(0, 1).doc("the share of the aerosol's extinction that scatters; the rest absorbs (soot low, sea salt high)");
    JAGE_FIELD(aerosol_tint).replicated().doc("multiplies the aerosol's scattering per channel; its extinction stays grey");
    JAGE_FIELD(moon_phase).replicated().range(0, 1).doc("0 new, 0.25 first quarter, 0.5 full, 0.75 last quarter: the moon lags the sun by the phase times 24 hours");
    JAGE_FIELD(night_sky).replicated().doc("the stars, the Milky Way and the airglow; the moon and its light stay when off");
    JAGE_FIELD(airglow).replicated().range(0, 0.01).doc("cd/m2 of the moonless zenith at sea level without stars (0.000174: a dark site)");
    JAGE_FIELD(milky_way).replicated().range(0, 10).doc("multiplies the Milky Way's band; 0 hides it");
    JAGE_FIELD(moon_angular_diameter).replicated().range(0, 20).doc("degrees of the moon's disc; 0: as large as the sun's (the real moon: 0.52)");
    JAGE_FIELD(moon_disc).replicated().range(0, 4).doc("multiplies the disc's luminance alone: below 1 a moon a night's exposure can look at; its light on the ground stays");
    JAGE_FIELD(moon_disc_white).replicated().range(0, 64).doc("above 0: the disc's brightest point in multiples of the camera exposure's white at every phase, in place of moon_disc (0: off)");
    JAGE_FIELD(moon_face).replicated().doc("a texture across the disc, north up, white its brightest point; none: the built-in maria");
    JAGE_FIELD(moon_sky).replicated().range(0, 1).doc("the moon's share of the sky's, the haze's and the fog's scattering: below 1 a darker sky about the moon; its light on the ground stays");
    JAGE_FIELD(sun_by_location).replicated().doc("Real Place uses latitude and day of year in place of the free arc");
    JAGE_FIELD(latitude).replicated().range(-90, 90).doc("degrees north, negative south");
    JAGE_FIELD(day_of_year).replicated().range(1, 365).step(1).doc("1 is 1 January in a year without a leap day. The date stays fixed at midnight.");
    JAGE_FIELD(north_degrees).replicated().range(-360, 360).doc("degrees from -Z towards +X to point north");
    JAGE_FIELD(mirror_east).replicated().group("Advanced").doc("Use East is Left when your scene is mirrored and east lies to your left as you face north.");
}
JAGE_COMPONENT_IMPL(Snow, 1) {
    b.doc("the snow lying in the world: by itself on the terrain, rocks, trees and roofs that look up, with drifts along the wind; a material's lying_snow keeps it off (manual 38, \"Lying snow\")");
    JAGE_FIELD(amount).replicated().range(0, 1).doc("the share of level ground it covers above the height: 0 none, 1 closed");
    JAGE_FIELD(height).replicated().range(-100000, 100000).doc("m in the world, from which the whole amount lies");
    JAGE_FIELD(height_band).replicated().range(0, 100000).doc("m below the height over which it thins out to none");
    JAGE_FIELD(slope).replicated().range(10, 90).doc("degrees of the steepest face it lies on; it thins out over the ten degrees before");
    JAGE_FIELD(wind_direction).replicated().range(-360, 360).doc("degrees the wind blew towards while it fell: 0 along +z, 90 along +x; the drifts lie along it, more on the lee side");
}

namespace jage::weather {

namespace dm = core::detmath;

// the share of the sun's light the clouds let through
float cloud_lighting(const ResolvedWeather& r) {
    const float second = 1.0f - r.second_coverage * (0.25f + 0.65f * r.second_density);
    return std::clamp((1.0f - r.cloud_coverage * (0.25f + 0.65f * r.cloud_density)) * second, 0.05f, 1.0f);
}

void link_region_component() noexcept;
void link_wetness_component() noexcept;
void link_way_component() noexcept;
void link_weather_components() noexcept { link_region_component(); link_wetness_component(); link_way_component(); }

namespace {
constexpr double kPi = 3.14159265358979323846;

ResolvedWeather row(float wind, float gust, float coverage, float density, float rain, float fog, float cirrus, float type, float fog_layer = 0) {
    ResolvedWeather r;
    r.present = true;
    r.cloud_type = type;
    r.wind_speed = wind; r.gustiness = gust; r.cloud_coverage = coverage; r.cloud_density = density; r.rain = rain; r.fog_density = fog; r.cirrus = cirrus;
    r.fog_layer_density = fog_layer;
    return r;
}
float lerp(float a, float b, float t) { return a + (b - a) * t; }
float lerp_angle(float a, float b, float t) {
    float d = std::fmod(b - a, 360.0f);
    if (d > 180) d -= 360;
    if (d < -180) d += 360;
    return a + d * t;
}
ResolvedWeather mix(const ResolvedWeather& a, const ResolvedWeather& b, float t) {
    ResolvedWeather r = a;
    r.wind_speed = lerp(a.wind_speed, b.wind_speed, t);
    r.wind_direction = lerp_angle(a.wind_direction, b.wind_direction, t);
    r.gustiness = lerp(a.gustiness, b.gustiness, t);
    r.cloud_coverage = lerp(a.cloud_coverage, b.cloud_coverage, t);
    r.cloud_density = lerp(a.cloud_density, b.cloud_density, t);
    r.rain = lerp(a.rain, b.rain, t);
    r.rain_from_clouds = lerp(a.rain_from_clouds, b.rain_from_clouds, t);
    r.fog_density = lerp(a.fog_density, b.fog_density, t);
    r.cirrus = lerp(a.cirrus, b.cirrus, t);
    r.cloud_type = lerp(a.cloud_type, b.cloud_type, t);
    r.fog_layer_density = lerp(a.fog_layer_density, b.fog_layer_density, t);
    r.sun_light_scale = lerp(a.sun_light_scale, b.sun_light_scale, t);
    r.cloud_peaks = lerp(a.cloud_peaks, b.cloud_peaks, t);
    r.cloud_terrain = lerp(a.cloud_terrain, b.cloud_terrain, t);
    r.cloud_altitude = lerp(a.cloud_altitude, b.cloud_altitude, t);
    r.mist = lerp(a.mist, b.mist, t);
    r.mist_patches = lerp(a.mist_patches, b.mist_patches, t);
    r.mist_patch_size = lerp(a.mist_patch_size, b.mist_patch_size, t);
    r.blend = t;
    return r;
}
float transition_progress(const Weather& w, std::uint64_t step, std::uint32_t base_hz) {
    if (w.transition_seconds <= 0 || step <= w.transition_start) return 0.0f;
    const double t = static_cast<double>(step - w.transition_start) / static_cast<double>(std::max<std::uint32_t>(1, base_hz)) / static_cast<double>(w.transition_seconds);
    return static_cast<float>(std::clamp(t, 0.0, 1.0));
}
ResolvedWeather finish(ResolvedWeather r, const Weather& w, float t) {
    r.present = true;
    r.seed = w.seed;
    r.cloud_altitude = w.target_altitude >= 0 && w.transition_seconds > 0 ? lerp(w.cloud_altitude, w.target_altitude, t * t * (3.0f - 2.0f * t)) : w.cloud_altitude;
    r.cloud_thickness = w.cloud_thickness;
    r.cloud_tier = w.cloud_tier;
    r.fog_layer_height = w.fog_layer_height;
    r.fog_layer_albedo = w.fog_layer_albedo;
    r.tier = w.tier;
    r.fog_source = w.fog_source;
    r.sun_shadow = w.sun_shadow;
    r.cloud_shading = w.cloud_shading;
    r.cloud_form = w.cloud_form;
    r.cloud_light = w.cloud_light;
    r.sun_light_scale = w.sun_light_scale;
    r.gust_size = w.gust_size;
    r.gust_shelter = w.gust_shelter;
    r.cloud_altitude_above = w.cloud_altitude_above;
    r.cloud_day_rise = w.cloud_day_rise;
    r.cloud_spread = w.cloud_spread;
    r.cloud_terrain = w.cloud_terrain;
    r.second_coverage = w.second_coverage; r.second_density = w.second_density; r.second_altitude = w.second_altitude;
    r.second_thickness = w.second_thickness; r.second_type = w.second_type;
    r.lighting = cloud_lighting(r);
    r.mist_density = w.mist_density; r.mist_height = w.mist_height; r.mist_start = w.mist_start; r.mist_gather = w.mist_gather; r.mist_softness = w.mist_softness;
    return r;
}
ResolvedWeather resolve_at(const Weather& w, float t) {
    ResolvedWeather from = preset_weather(w.preset, w);
    if (w.transition_seconds > 0 && t > 0) from = mix(from, preset_weather(w.target, w), t);
    return finish(from, w, t);
}

std::uint32_t squirrel3(std::uint32_t position, std::uint32_t seed) {
    std::uint32_t m = position * 0xB5297A4Du;
    m += seed;
    m ^= m >> 8;
    m += 0x68E31DA4u;
    m ^= m << 8;
    m *= 0x1B56C4E9u;
    m ^= m >> 8;
    return m;
}
double value_noise(std::uint32_t seed, double x) {
    const double f = std::floor(x);
    const auto i = static_cast<std::int64_t>(f);
    const double t = x - f;
    const double s = t * t * (3 - 2 * t);
    const double a = static_cast<double>(squirrel3(static_cast<std::uint32_t>(i), seed)) / 4294967296.0;
    const double b = static_cast<double>(squirrel3(static_cast<std::uint32_t>(i + 1), seed)) / 4294967296.0;
    return a + (b - a) * s;
}
}  // namespace

ResolvedWeather preset_weather(WeatherPreset preset, const Weather& custom) {
    ResolvedWeather r;
    // wind and rain clear the mist away
    constexpr float kMistShare[] = {1.0f, 0.8f, 0.45f, 0.12f, 1.0f};
    const bool field = custom.cloud_form == CloudForm::Field;  // the decks' values of before
    switch (preset) {
        case WeatherPreset::Clear: r = row(5, 0.25f, 0.2f, 0.4f, 0, 0.00015f, 0.3f, 0.62f); break;
        case WeatherPreset::Scattered: r = row(5, 0.25f, field ? 0.4f : 0.3f, 0.4f, 0, 0.00015f, 0.3f, 0.62f); break;
        case WeatherPreset::Overcast: r = row(9, 0.35f, field ? 0.85f : 1.0f, 0.7f, 0, 0.0006f, 0.5f, 0.2f); break;
        case WeatherPreset::Rain: r = row(13, 0.45f, field ? 0.95f : 1.0f, 0.85f, 0.6f, 0.0015f, 0.3f, 0.15f); break;
        case WeatherPreset::Storm: r = row(24, 0.7f, field ? 1.0f : 0.95f, 1.0f, 1.0f, 0.003f, 0.2f, 0.9f); break;
        case WeatherPreset::Custom: r = row(custom.wind_speed, custom.gustiness, custom.cloud_coverage, custom.cloud_density, custom.rain, custom.fog_density, custom.cirrus, custom.cloud_type, custom.fog_layer_density); break;
    }
    r.wind_direction = custom.wind_direction;
    // a storm and a closed deck stand at their own height, a rainy sky hangs in the mountains
    constexpr float kPeaks[6] = {0.3f, 0.25f, 0.25f, 0.0f, 0.3f, 0.3f};
    r.cloud_peaks = preset == WeatherPreset::Custom ? custom.cloud_peaks : kPeaks[std::min<std::size_t>(static_cast<std::size_t>(preset), std::size(kPeaks) - 1)];
    // under a cover too thin for a cloud that rains the rain falls all over (manual 38, "Rain from the clouds")
    if (!field && custom.rain_source == RainSource::Clouds && custom.cloud_tier != CloudTier::Off) {
        const float t = std::clamp((r.cloud_coverage - kRainThin[0]) / (kRainThin[1] - kRainThin[0]), 0.0f, 1.0f);
        r.rain_from_clouds = r.rain * (t * t * (3.0f - 2.0f * t));
    }
    r.mist = std::isfinite(custom.mist) ? std::clamp(custom.mist, 0.0f, 1.0f) * kMistShare[std::min<std::size_t>(static_cast<std::size_t>(preset), std::size(kMistShare) - 1)] : 0.0f;
    r.mist_patches = custom.mist_patches; r.mist_patch_size = custom.mist_patch_size;
    return r;
}

Vec3 air_vector(float speed, float direction) { return wind_vector(speed / (1.0f + std::max(speed, 0.0f) / 6.0f), direction); }
std::array<double, 2> wind_path(const Weather& w, double seconds, std::uint32_t base_hz) {
    const auto wind = [](const ResolvedWeather& r) { return wind_vector(r.wind_speed, r.wind_direction); };
    const ResolvedWeather from = preset_weather(w.preset, w), to = preset_weather(w.target, w);
    const double begins = w.transition_seconds > 0 ? static_cast<double>(w.transition_start) / static_cast<double>(std::max<std::uint32_t>(1, base_hz)) : seconds;
    const double before = std::clamp(begins, 0.0, std::max(seconds, 0.0)), blending = std::clamp(seconds - begins, 0.0, static_cast<double>(std::max(w.transition_seconds, 0.0f)));
    const double after = std::max(0.0, seconds - before - blending);
    double x = 0, z = 0;
    const auto add = [&](const Vec3& v, double span) { x += static_cast<double>(v.x) * span; z += static_cast<double>(v.z) * span; };
    add(wind(from), before);
    constexpr int kParts = 64;
    if (blending > 0) for (int k = 0; k < kParts; ++k) add(wind(mix(from, to, static_cast<float>((k + 0.5) / kParts * blending / static_cast<double>(w.transition_seconds)))), blending / kParts);
    if (after > 0) add(wind(to), after);
    return {x, z};
}

std::span<const MistSetting> mist_settings() {
    constexpr Weather plain;
    static constexpr MistSetting settings[] = {{"Thin Haze", plain.mist_density, plain.mist_height, plain.mist_softness}, {"Morning Fog", 0.012f, 44, 0}, {"Thick Valley Fog", 0.014f, 88, 0}};
    return settings;
}
void set_mist(Weather& w, const MistSetting& setting) {
    constexpr Weather plain;
    if (!(w.mist > 0)) w.mist = 1;
    w.mist_density = setting.density; w.mist_height = setting.height; w.mist_softness = setting.softness;
    w.mist_start = plain.mist_start; w.mist_gather = plain.mist_gather; w.mist_patches = plain.mist_patches; w.mist_patch_size = plain.mist_patch_size;
}

void make_custom(Weather& w) {
    const ResolvedWeather r = preset_weather(w.preset, w);
    w.wind_speed = r.wind_speed; w.gustiness = r.gustiness; w.cloud_coverage = r.cloud_coverage; w.cloud_density = r.cloud_density;
    w.rain = r.rain; w.fog_density = r.fog_density; w.cirrus = r.cirrus; w.fog_layer_density = r.fog_layer_density; w.cloud_type = r.cloud_type;
    w.cloud_peaks = r.cloud_peaks;
    w.mist = r.mist;
    w.preset = WeatherPreset::Custom;
}

ResolvedWeather resolve(const Weather& w, std::uint64_t step, std::uint32_t base_hz) { return resolve_at(w, transition_progress(w, step, base_hz)); }

ResolvedWeather resolve_quantized(const Weather& w, std::uint64_t step, std::uint32_t base_hz) {
    const float t = transition_progress(w, step, base_hz);
    return resolve_at(w, std::floor(t * static_cast<float>(kTransitionSteps)) / static_cast<float>(kTransitionSteps));
}

Stairs resolve_stairs(const Weather& w, std::uint64_t step, std::uint32_t base_hz) {
    const float t = transition_progress(w, step, base_hz);
    const float n = static_cast<float>(kTransitionSteps);
    const float k = std::floor(t * n);
    Stairs s;
    s.lower = resolve_at(w, k / n);
    s.fraction = std::clamp(t * n - k, 0.0f, 1.0f);
    s.upper = s.fraction > 0 ? resolve_at(w, (k + 1) / n) : s.lower;
    s.ahead[0] = s.fraction > 0 ? s.upper : resolve_at(w, std::min(k + 1, n) / n);
    s.ahead[1] = resolve_at(w, std::min(k + 2, n) / n);
    return s;
}

namespace {
template <typename T>
const T* find_lowest(ecs::World& world, ecs::Entity* entity) {
    const T* best = nullptr;
    ecs::Entity best_e{};
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<T>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const T> rows = v.get_read<T>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            if (best == nullptr || v.entities()[r].id() < best_e.id()) { best = &rows[r]; best_e = v.entities()[r]; }
        }
    }
    if (entity != nullptr) *entity = best_e;
    return best;
}
}  // namespace

const Weather* find_weather(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity) { return find_lowest<Weather>(world, entity); }
const Sky* find_sky(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity) { return find_lowest<Sky>(world, entity); }
const Snow* find_snow(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity) { return find_lowest<Snow>(world, entity); }

ResolvedWeather resolve(ecs::World& world, std::uint64_t step, std::uint32_t base_hz) {
    const Weather* w = find_weather(world);
    return w != nullptr ? resolve(*w, step, base_hz) : ResolvedWeather{};
}

namespace {
// a zone as a Weather: its preset or fields and its own transition, the world's seed, deck and tier; Custom's type the world's resolved one
Weather zone_as_weather(const WeatherZone& z, const Weather& world, float world_type, float world_altitude) {
    Weather w = world;
    w.preset = z.preset;
    w.cloud_type = world_type;
    w.rain_source = RainSource::Everywhere;  // a zone is the place of its own rain
    w.wind_speed = z.wind_speed; w.wind_direction = z.wind_direction; w.gustiness = z.gustiness;
    w.cloud_coverage = z.cloud_coverage; w.cloud_density = z.cloud_density; w.rain = z.rain; w.fog_density = z.fog_density; w.cirrus = z.cirrus;
    w.fog_layer_density = z.fog_layer_density;
    w.sun_light_scale = z.sun_light_scale;
    if (z.mist >= 0) { w.mist = z.mist; w.mist_patches = z.mist_patches; w.mist_patch_size = z.mist_patch_size; }
    w.target = z.target;
    w.transition_seconds = z.transition_seconds;
    w.transition_start = z.transition_start;
    w.cloud_altitude = z.cloud_altitude >= 0 ? z.cloud_altitude : world_altitude;
    w.target_altitude = z.target_altitude;
    if (z.cloud_terrain >= 0) w.cloud_terrain = z.cloud_terrain;
    return w;
}
ResolvedWeather zone_values(const WeatherZone& z, const Weather& world, std::uint64_t step, std::uint32_t base_hz, bool quantized) {
    const ResolvedWeather outside = quantized ? resolve_quantized(world, step, base_hz) : resolve(world, step, base_hz);
    const Weather w = zone_as_weather(z, world, outside.cloud_type, outside.cloud_altitude);
    ResolvedWeather r = quantized ? resolve_quantized(w, step, base_hz) : resolve(w, step, base_hz);
    r.cloud_peaks = z.cloud_peaks >= 0 ? z.cloud_peaks : outside.cloud_peaks;
    if (!(z.mist >= 0)) { r.mist = outside.mist; r.mist_patches = outside.mist_patches; r.mist_patch_size = outside.mist_patch_size; }
    r.blend = 0;
    return r;
}
Vec3 rotated(double qx, double qy, double qz, double qw, double vx, double vy, double vz) {
    const double cx = qy * vz - qz * vy, cy = qz * vx - qx * vz, cz = qx * vy - qy * vx;
    const double dx = qy * cz - qz * cy, dy = qz * cx - qx * cz, dz = qx * cy - qy * cx;
    return {static_cast<float>(vx + 2.0 * (qw * cx + dx)), static_cast<float>(vy + 2.0 * (qw * cy + dy)), static_cast<float>(vz + 2.0 * (qw * cz + dz))};
}
double depth_weight(double sdf, double blend) {
    const double depth = -sdf;
    if (!(depth > 0)) return 0.0;
    if (!(blend > 0)) return 1.0;
    const double t = std::min(depth / blend, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
}  // namespace

std::vector<ResolvedZone> zones_at(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, bool quantized) {
    std::vector<ResolvedZone> out;
    const Weather* we = find_weather(world);
    if (we == nullptr) return out;
    struct Found { ecs::Entity e; const WeatherZone* z; scene::Transform t; };
    std::vector<Found> found;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<WeatherZone>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const WeatherZone> zs = v.get_read<WeatherZone>();
        const std::span<const scene::Transform> ts = v.get_read<scene::Transform>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) found.push_back({v.entities()[r], &zs[r], ts[r]});
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.z->priority != b.z->priority ? a.z->priority < b.z->priority : a.e.id() < b.e.id(); });
    const scene::SceneOrigin* scene_origin = scene::find_scene_origin(world);
    const bool flat = scene::world_space(world) == scene::WorldSpace::Flat, flat_origin = flat && scene_origin != nullptr;
    out.reserve(found.size());
    for (const Found& f : found) {
        ResolvedZone z;
        z.entity = f.e;
        z.shape = f.z->shape;
        Vec3 s{std::fabs(f.t.scale.x), std::fabs(f.t.scale.y), std::fabs(f.t.scale.z)};
        if (ecs::parent_of(world, f.e).valid()) {
            // a child zone: its world matrix (LocalToWorld after the transform system), the axes its columns, the scale their lengths
            const scene::Mat4 m = scene::world_of(world, f.e);
            z.centre = {m.m[12], m.m[13], m.m[14]};
            z.world_centre = flat_origin
                ? schema::Vec3d{scene_origin->ecef.x + static_cast<double>(z.centre.x), scene_origin->ecef.y + static_cast<double>(z.centre.y), scene_origin->ecef.z + static_cast<double>(z.centre.z)}
                : schema::Vec3d{static_cast<double>(z.centre.x), static_cast<double>(z.centre.y), static_cast<double>(z.centre.z)};
            z.has_world_centre = true;
            Vec3* const axes[3] = {&z.axis_x, &z.axis_y, &z.axis_z};
            float* const lengths[3] = {&s.x, &s.y, &s.z};
            for (int c = 0; c < 3; ++c) {
                const double ax = static_cast<double>(m.m[c * 4]), ay = static_cast<double>(m.m[c * 4 + 1]), az = static_cast<double>(m.m[c * 4 + 2]);
                const double l = std::sqrt(ax * ax + ay * ay + az * az);
                const bool ok = std::isfinite(l) && l > 0;
                *axes[c] = ok ? Vec3{static_cast<float>(ax / l), static_cast<float>(ay / l), static_cast<float>(az / l)} : Vec3{c == 0 ? 1.0f : 0.0f, c == 1 ? 1.0f : 0.0f, c == 2 ? 1.0f : 0.0f};
                *lengths[c] = ok ? static_cast<float>(l) : 1.0f;
            }
        } else {
            if (const scene::WorldPosition* wp = flat ? world.get_read<scene::WorldPosition>(f.e) : nullptr) {
                z.world_centre = wp->ecef;
                z.has_world_centre = true;
                z.centre = flat_origin ? scene::to_local(*scene_origin, wp->ecef) : f.t.position;
            } else {
                z.centre = f.t.position;
                z.world_centre = flat_origin
                    ? schema::Vec3d{scene_origin->ecef.x + static_cast<double>(z.centre.x), scene_origin->ecef.y + static_cast<double>(z.centre.y), scene_origin->ecef.z + static_cast<double>(z.centre.z)}
                    : schema::Vec3d{static_cast<double>(z.centre.x), static_cast<double>(z.centre.y), static_cast<double>(z.centre.z)};
                z.has_world_centre = true;
            }
            const schema::Quat& rq = f.t.rotation;
            double qx = static_cast<double>(rq.x), qy = static_cast<double>(rq.y), qz = static_cast<double>(rq.z), qw = static_cast<double>(rq.w);
            const double n = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
            if (std::isfinite(n) && n > 0) { qx /= n; qy /= n; qz /= n; qw /= n; } else { qx = qy = qz = 0; qw = 1; }
            z.axis_x = rotated(qx, qy, qz, qw, 1, 0, 0);
            z.axis_y = rotated(qx, qy, qz, qw, 0, 1, 0);
            z.axis_z = rotated(qx, qy, qz, qw, 0, 0, 1);
        }
        z.half = {std::fabs(f.z->size.x) * 0.5f * s.x, std::fabs(f.z->size.y) * 0.5f * s.y, std::fabs(f.z->size.z) * 0.5f * s.z};
        z.radius = std::fabs(f.z->radius) * std::max({s.x, s.y, s.z});
        z.blend = std::max(0.0f, f.z->blend);
        z.priority = f.z->priority;
        z.weather = zone_values(*f.z, *we, step, base_hz, quantized);
        out.push_back(z);
    }
    return out;
}

ResolvedWeather zone_weather(const WeatherZone& zone, const Weather& world, std::uint64_t step, std::uint32_t base_hz, bool quantized) { return zone_values(zone, world, step, base_hz, quantized); }

Stairs zone_stairs(const WeatherZone& zone, const Weather& world, std::uint64_t step, std::uint32_t base_hz) {
    const ResolvedWeather outside = resolve(world, step, base_hz);
    Stairs s = resolve_stairs(zone_as_weather(zone, world, outside.cloud_type, outside.cloud_altitude), step, base_hz);
    for (ResolvedWeather* r : {&s.lower, &s.upper, &s.ahead[0], &s.ahead[1]}) {
        r->blend = 0;
        r->cloud_peaks = zone.cloud_peaks >= 0 ? zone.cloud_peaks : outside.cloud_peaks;
    }
    return s;
}

double zone_distance(const ResolvedZone& z, double x, double y, double zz) {
    const double cx = z.has_world_centre ? z.world_centre.x : static_cast<double>(z.centre.x);
    const double cy = z.has_world_centre ? z.world_centre.y : static_cast<double>(z.centre.y);
    const double cz = z.has_world_centre ? z.world_centre.z : static_cast<double>(z.centre.z);
    const double dx = x - cx, dy = y - cy, dz = zz - cz;
    const auto along = [&](Vec3 a) { return dx * static_cast<double>(a.x) + dy * static_cast<double>(a.y) + dz * static_cast<double>(a.z); };
    const double lx = along(z.axis_x), ly = along(z.axis_y), lz = along(z.axis_z);
    double sdf = 0;
    if (z.shape == ZoneShape::Sphere) {
        sdf = std::sqrt(lx * lx + ly * ly + lz * lz) - static_cast<double>(z.radius);
    } else {
        const double qx = std::fabs(lx) - static_cast<double>(z.half.x), qy = std::fabs(ly) - static_cast<double>(z.half.y), qz = std::fabs(lz) - static_cast<double>(z.half.z);
        const double ox = std::max(qx, 0.0), oy = std::max(qy, 0.0), oz = std::max(qz, 0.0);
        sdf = std::sqrt(ox * ox + oy * oy + oz * oz) + std::min(std::max(qx, std::max(qy, qz)), 0.0);
    }
    return sdf;
}

double zone_weight(const ResolvedZone& z, double x, double y, double zz) { return depth_weight(zone_distance(z, x, y, zz), static_cast<double>(z.blend)); }

double zone_footprint_weight(const ResolvedZone& z, double x, double zz) {
    const double cy = z.has_world_centre ? z.world_centre.y : static_cast<double>(z.centre.y);
    return zone_weight(z, x, cy, zz);
}

ResolvedWeather blend_zones_world(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, const schema::Vec3d& position) {
    ResolvedWeather r = outside;
    bool touched = false;
    for (const ResolvedZone& z : zones) {
        const double w = zone_weight(z, position.x, position.y, position.z);
        if (!(w > 0)) continue;
        const float t = static_cast<float>(w);
        const float blend = r.blend;
        r = mix(r, z.weather, t);
        r.blend = blend;
        touched = true;
    }
    if (touched) r.lighting = cloud_lighting(r);
    return r;
}

ResolvedWeather blend_zones(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, Vec3 position) {
    return blend_zones_world(outside, zones, {static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)});
}

float zone_cloud_lighting(const ResolvedWeather& outside, std::span<const ResolvedZone> zones, double x, double zz) {
    float coverage = outside.cloud_coverage, density = outside.cloud_density;
    bool touched = false;
    for (const ResolvedZone& z : zones) {
        const double w = zone_footprint_weight(z, x, zz);
        if (!(w > 0)) continue;
        coverage = lerp(coverage, z.weather.cloud_coverage, static_cast<float>(w));
        density = lerp(density, z.weather.cloud_density, static_cast<float>(w));
        touched = true;
    }
    if (!touched) return outside.lighting;
    ResolvedWeather r = outside;
    r.cloud_coverage = coverage;
    r.cloud_density = density;
    return cloud_lighting(r);
}

schema::Vec3d zone_position(const ecs::World& world, Vec3 position) {
    const schema::Vec3d p{static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)};
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    if (so == nullptr || so->space != scene::WorldSpace::Flat) return p;
    return {so->ecef.x + p.x, so->ecef.y + p.y, so->ecef.z + p.z};
}

ResolvedWeather resolve_sky(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position) {
    const Weather* w = find_weather(world);
    ResolvedWeather outside = w ? resolve(*w, step, base_hz) : ResolvedWeather{};
    regions_at(world, position).apply(outside);
    return blend_zones_world(outside, zones_at(world, step, base_hz, false), zone_position(world, position));
}

ResolvedWeather resolve(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position) {
    const Weather* w = find_weather(world);
    ResolvedWeather outside = w ? resolve(*w, step, base_hz) : ResolvedWeather{};
    const RegionBlend regions = regions_at(world, position);
    regions.apply(outside);
    const schema::Vec3d place = zone_position(world, position);
    ResolvedWeather here = blend_zones_world(outside, zones_at(world, step, base_hz, false), place);
    if (here.rain_from_clouds > 0) {
        CloudMoment moment = cloud_moment(world, step, base_hz);
        if (regions.present) {
            const Sky* sky = find_sky(world);
            moment.weather = outside;
            raise_clouds(moment.weather, {}, sky != nullptr ? cloud_day_share(hours_at(*sky, step, base_hz)) : 0.0f);
        }
        here.rain = rain_here(moment.sky(), here, place);
        here.rain_from_clouds = 0;
    }
    return here;
}

ResolvedWeather resolve_quantized(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position) {
    const Weather* w = find_weather(world);
    ResolvedWeather outside = w ? resolve_quantized(*w, step, base_hz) : ResolvedWeather{};
    regions_at(world, position).quantized().apply(outside);
    return blend_zones_world(outside, zones_at(world, step, base_hz, true), zone_position(world, position));
}

float fog_extinction_at(const ResolvedWeather& w, float y) {
    if (w.fog_source == FogSource::Environment) return 0;
    if (!(w.fog_layer_density > 0)) return w.fog_density;
    const double layer = static_cast<double>(w.fog_layer_density) * dm::exp(-std::max(0.0, static_cast<double>(y)) / std::max(1.0, static_cast<double>(w.fog_layer_height)));
    return static_cast<float>(static_cast<double>(w.fog_density) + layer);
}

Vec3 wind_vector(float speed, float direction_degrees) {
    const double a = static_cast<double>(direction_degrees) * kPi / 180.0;
    return {static_cast<float>(dm::sin(a) * static_cast<double>(speed)), 0, static_cast<float>(dm::cos(a) * static_cast<double>(speed))};
}

float gust_envelope(std::uint32_t seed, double seconds) {
    const double g = 0.65 * value_noise(seed, seconds / 2.3) + 0.35 * value_noise(seed ^ 0x9E3779B9u, seconds / 0.7);
    return static_cast<float>(std::clamp(g, 0.0, 1.0));
}

float wind_speed_at(const ResolvedWeather& w, double seconds) {
    const float g = gust_envelope(w.seed, seconds);
    return w.wind_speed * (1.0f + w.gustiness * (2.0f * g - 1.0f));
}

float gust_at(const ResolvedWeather& w, double seconds) { return w.gustiness * gust_envelope(w.seed, seconds); }

Vec3 wind_at(const ResolvedWeather& w, double seconds) { return wind_vector(wind_speed_at(w, seconds), w.wind_direction); }

double hours_at(const Sky& sky, std::uint64_t step, std::uint32_t base_hz) {
    double h = static_cast<double>(sky.time_of_day);
    if (sky.day_length_minutes > 0) h += static_cast<double>(step) / static_cast<double>(std::max<std::uint32_t>(1, base_hz)) / (static_cast<double>(sky.day_length_minutes) * 60.0) * 24.0;
    h = std::fmod(h, 24.0);
    return h < 0 ? h + 24.0 : h;
}

float cloud_day_share(double hours) {
    const double after = hours < 7.0 ? hours + 24.0 : hours;   // 7 to 31
    const double t = after < 15.0 ? (after - 7.0) / 8.0 : after < 28.0 ? (28.0 - after) / 13.0 : 0.0;
    return static_cast<float>(t * t * (3.0 - 2.0 * t));
}

namespace {
// NOAA General Solar Position Calculations, fractional year at solar noon.
double solar_declination(const Sky& sky) {
    const double g = 2 * kPi * static_cast<double>(std::clamp(sky.day_of_year, 1, 365) - 1) / 365;
    double s1, c1, s2, c2, s3, c3;
    dm::sincos(g, s1, c1);
    dm::sincos(2 * g, s2, c2);
    dm::sincos(3 * g, s3, c3);
    return 0.006918 - 0.399912 * c1 + 0.070257 * s1 - 0.006758 * c2 + 0.000907 * s2 - 0.002697 * c3 + 0.001480 * s3;
}

double latitude_radians(const Sky& sky) {
    return static_cast<double>(std::clamp(sky.latitude, -90.0f, 90.0f)) * kPi / 180;
}

Vec3 local_body(const Sky& sky, double hours, double declination) {
    double sh, ch, sd, cd, sl, cl, s, c;
    dm::sincos((hours - 12) * kPi / 12, sh, ch);
    dm::sincos(declination, sd, cd);
    dm::sincos(latitude_radians(sky), sl, cl);
    dm::sincos(static_cast<double>(sky.north_degrees) * kPi / 180, s, c);
    const double meridian = cd * ch, east = (sky.mirror_east ? cd : -cd) * sh;
    const double up = sl * sd + cl * meridian, north = cl * sd - sl * meridian;
    return {static_cast<float>(north * s + east * c), static_cast<float>(up), static_cast<float>(east * s - north * c)};
}
}  // namespace

Daylight daylight(const Sky& sky) {
    if (!sky.sun_by_location) return {6, 18, static_cast<double>(sky.sun_peak_elevation)};
    const double lat = latitude_radians(sky), dec = solar_declination(sky);
    const double noon = 90 - std::abs(lat - dec) * 180 / kPi;
    const double offset = dm::sin(lat) * dm::sin(dec), swing = dm::cos(lat) * dm::cos(dec);
    if (offset >= swing) return {-1, -1, noon, SolarDay::PolarDay};
    if (offset <= -swing) return {-1, -1, noon, SolarDay::PolarNight};
    const double half = dm::acos(-offset / swing) * 12 / kPi;
    return {12 - half, 12 + half, noon};
}

Vec3 sun_direction(const Sky& sky, double hours) {
    if (sky.sun_by_location) return local_body(sky, hours, solar_declination(sky));
    const double theta = (hours - 6.0) / 12.0 * kPi;
    const double peak = static_cast<double>(sky.sun_peak_elevation) * kPi / 180.0;
    const double c = dm::cos(theta), s = dm::sin(theta);
    // east +x, up +y, the noon sun towards -z, then the arc turned about +y
    const double x = c, y = s * dm::sin(peak), z = -s * dm::cos(peak);
    const double az = static_cast<double>(sky.sun_azimuth) * kPi / 180.0;
    const double ca = dm::cos(az), sa = dm::sin(az);
    return {static_cast<float>(x * ca + z * sa), static_cast<float>(y), static_cast<float>(-x * sa + z * ca)};
}

Vec3 moon_direction(const Sky& sky, double hours) {
    // a phase that is not a number is the full moon, the default
    const double phase = std::isnan(sky.moon_phase) ? 0.5 : static_cast<double>(std::clamp(sky.moon_phase, 0.0f, 1.0f));
    if (phase == 0.5) {
        const Vec3 s = sun_direction(sky, hours);
        return {-s.x, -s.y, -s.z};
    }
    if (sky.sun_by_location) {
        if (phase == 0 || phase == 1) return sun_direction(sky, hours);
        return local_body(sky, hours - 24 * phase, solar_declination(sky) * dm::cos(2 * kPi * phase));
    }
    return sun_direction(sky, hours - 24.0 * phase);
}

float moon_phase_angle(Vec3 sun, Vec3 moon) {
    const double c = -(static_cast<double>(sun.x) * static_cast<double>(moon.x) + static_cast<double>(sun.y) * static_cast<double>(moon.y) + static_cast<double>(sun.z) * static_cast<double>(moon.z));
    return static_cast<float>(dm::acos(std::clamp(c, -1.0, 1.0)));
}

float moon_brightness(float phase_angle) {
    const double a = std::fabs(static_cast<double>(phase_angle)) * 180.0 / kPi;
    return static_cast<float>(dm::pow(10.0, -0.4 * (0.026 * a + 4e-9 * a * a * a * a)));
}

float earthshine(float phase_angle) {
    // the earth's phase seen from the moon is pi minus the moon's: full earth at new moon
    const double x = kPi - std::clamp(static_cast<double>(phase_angle), 0.0, kPi);
    if (x > kPi - 1e-3) return 0.0f;
    const double bracket = x < 1e-6 ? 1.0 : 1.0 - dm::sin(x / 2) * dm::tan(x / 2) * dm::log(1.0 / dm::tan(x / 4));
    return static_cast<float>(0.19 * 0.5 * std::max(0.0, bracket) / 1300.0);
}

float moon_lit_mean(float phase_angle) {
    const double a = std::clamp(static_cast<double>(phase_angle), 0.0, kPi), sa = dm::sin(a), ca = dm::cos(a);
    constexpr int kN = 64;
    double sum = 0;
    int n = 0;
    for (int j = 0; j < kN; ++j) {
        for (int i = 0; i < kN; ++i) {
            const double x = (i + 0.5) / kN * 2 - 1, y = (j + 0.5) / kN * 2 - 1, rr = x * x + y * y;
            if (rr >= 1) continue;
            const double mu = std::sqrt(1 - rr), mu0 = x * sa + mu * ca;
            sum += mu0 > 0 ? mu0 / (mu0 + mu) : 0.0;
            ++n;
        }
    }
    return static_cast<float>(sum / n);
}

float moon_angular_diameter(const Sky& sky) {
    return sky.moon_angular_diameter > 0 ? sky.moon_angular_diameter : sky.sun_angular_diameter;
}

float moon_disc_peak(float phase_angle) {
    const double a = std::clamp(static_cast<double>(phase_angle), 0.0, kPi), sa = dm::sin(a), ca = dm::cos(a);
    const double mean = std::max(static_cast<double>(moon_lit_mean(phase_angle)), 1e-6);
    const double night = static_cast<double>(earthshine(phase_angle)) / std::max(static_cast<double>(moon_brightness(phase_angle)), 1e-9);
    // along the inner 0.95 of the radius towards the sun, under the sky shader's soft edge from 0.94 of it: no step at full
    constexpr int kN = 64;
    double peak = 0;
    for (int i = 0; i <= kN; ++i) {
        const double x = 0.95 * static_cast<double>(i) / kN, mu = std::sqrt(std::max(0.0, 1 - x * x)), mu0 = x * sa + mu * ca;
        const double t = std::clamp((x * x - 0.94 * 0.94) / (1.08 * 1.08 - 0.94 * 0.94), 0.0, 1.0), soft = 1 - t * t * (3 - 2 * t);
        peak = std::max(peak, ((mu0 > 0 ? mu0 / (mu0 + mu) : 0.0) / mean + night) * soft);
    }
    return static_cast<float>(1.25 * peak);
}

float moon_disc_luminance(float illuminance, float diameter, float peak) {
    const double half = dm::sin(0.25 * static_cast<double>(diameter) * kPi / 180.0);
    const double solid_angle = 4.0 * kPi * half * half;
    if (!(solid_angle > 0)) return 0;
    return static_cast<float>(static_cast<double>(illuminance) / solid_angle * static_cast<double>(peak));
}

float moon_disc_scale(const Sky& sky, float peak) {
    if (sky.moon_disc_white > 0) return peak > sky.moon_disc_white ? sky.moon_disc_white / peak : 1.0f;
    return std::isnan(sky.moon_disc) ? 1.0f : std::clamp(sky.moon_disc, 0.0f, 4.0f);
}

float moon_sky_share(const Sky& sky) {
    return std::isnan(sky.moon_sky) ? 1.0f : std::clamp(sky.moon_sky, 0.0f, 1.0f);
}

namespace {
// the cumulative counts brighter than each magnitude over the whole sky: to 6 the catalogue table of manual 38, at 6.5 the Bright Star Catalogue's 9110
constexpr double kStarMag[9] = {-1.0, 0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 6.5};
constexpr double kStarLogCount[9] = {0.0, 0.47712, 1.11394, 1.69020, 2.24551, 2.72016, 3.21722, 3.70978, 3.95952};
// the shader's hash (sky_clouds.slang's hash_u32) and its 24-bit unit
std::uint32_t star_hash(std::uint32_t x) {
    x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u; x *= 0x846ca68bu; x ^= x >> 16u;
    return x;
}
float star_unit(std::uint32_t x) { return static_cast<float>(star_hash(x) >> 8u) * (1.0f / 16777216.0f); }
float star_magnitude(float u) {
    const float lc = static_cast<float>(dm::log(std::max(static_cast<double>(u) * dm::pow(10.0, kStarLogCount[8]), 1.0)) / dm::log(10.0));
    float m = static_cast<float>(kStarMag[0]) - 0.46f;
    for (int k = 0; k < 8; ++k)
        if (lc >= static_cast<float>(kStarLogCount[k])) m = static_cast<float>(kStarMag[k]) + (static_cast<float>(kStarMag[k + 1]) - static_cast<float>(kStarMag[k])) * std::clamp((lc - static_cast<float>(kStarLogCount[k])) / static_cast<float>(kStarLogCount[k + 1] - kStarLogCount[k]), 0.0f, 1.0f);
    return m;
}
}  // namespace

double star_count_brighter(double magnitude) {
    if (magnitude < kStarMag[0]) return magnitude < -1.46 ? 0.0 : 1.0;
    for (int k = 0; k < 8; ++k)
        if (magnitude <= kStarMag[k + 1]) return dm::pow(10.0, kStarLogCount[k] + (kStarLogCount[k + 1] - kStarLogCount[k]) * (magnitude - kStarMag[k]) / (kStarMag[k + 1] - kStarMag[k]));
    return dm::pow(10.0, kStarLogCount[8]);
}

std::vector<Star> star_field() {
    std::vector<Star> stars;
    const float total = static_cast<float>(dm::pow(10.0, kStarLogCount[8]));
    for (std::uint32_t face = 0; face < 6; ++face) {
        for (int cy = 0; cy < 180; ++cy) {
            for (int cx = 0; cx < 180; ++cx) {
                const std::uint32_t h = star_hash(static_cast<std::uint32_t>(cx) * 73856093u ^ static_cast<std::uint32_t>(cy) * 19349663u ^ (face + 1u) * 83492791u);
                const float u = (static_cast<float>(cx) + 0.5f) / 90.0f - 1.0f, v = (static_cast<float>(cy) + 0.5f) / 90.0f - 1.0f;
                const float q = 1.0f + u * u + v * v;
                const float omega = (1.0f / 8100.0f) / (q * std::sqrt(q));
                if (star_unit(h) >= total * omega / (4.0f * static_cast<float>(kPi))) continue;
                const float px = (static_cast<float>(cx) + 0.35f + 0.3f * star_unit(h ^ 0x68bc21ebu)) / 90.0f - 1.0f;
                const float py = (static_cast<float>(cy) + 0.35f + 0.3f * star_unit(h ^ 0x02e5be93u)) / 90.0f - 1.0f;
                Vec3 d;
                const float sign = (face & 1u) == 0 ? 1.0f : -1.0f;
                if (face < 2) d = {sign, px, py};
                else if (face < 4) d = {px, sign, py};
                else d = {px, py, sign};
                const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                stars.push_back({{d.x / l, d.y / l, d.z / l}, star_magnitude(star_unit(h ^ 0x967a889bu)), h});
            }
        }
    }
    return stars;
}

float display_scale(float exposure_ev100) {
    return static_cast<float>(1.0 / (kPi * 1.2 * dm::pow(2.0, static_cast<double>(exposure_ev100))));
}

}  // namespace jage::weather
