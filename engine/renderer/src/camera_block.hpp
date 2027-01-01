// source: own, manual 15 "Cameras and render targets"
#pragma once
#include <cstddef>
#include <cstdint>

#include "jage/renderer/renderer.hpp"
#include "jage/weather/gusts.hpp"

namespace jage::renderer {

struct CameraBlock {
    float view[16], projection[16], view_projection[16];
    float position[4], viewport[4], cluster[4], shadow_level_ends[4], shadow_params[4];
    std::uint32_t light_count, layers, shadow_atlas, shadow_sampler;
    std::uint32_t debug_view, frame;
    float shadow_fade_scale, shadow_fade_bias;
    float prev_view_projection[16];
    std::uint32_t dither_texture, dither_sampler;
    float dither_inv_size;
    std::uint32_t env_sh;
    float env_mip[7][4];
    float fog_color[4], fog_params[4];
    std::uint32_t env_reflection, env_mips;
    float env_intensity;
    std::uint32_t fog_mode, env_sampler, probe_atlas, probe_count, probe_flags;
    std::uint32_t main_light;
    std::uint32_t decal_dbuffer[3];  // the decal buffers Lit reads (albedo, normal, MAOS), 0xFFFFFFFF none
    float time[4], sin_time[4], cos_time[4], delta_time[4];  // what a graph reads as _Time, _SinTime, _CosTime, unity_DeltaTime (manual 07, "Shader clock")
    float ambient_sh[7][4];  // the ambient probe as constants, seven rows of SH
    float fog_air[4], fog_heights[4], fog_sky_sun[4], fog_layer[4];  // fog_mode 4: the Weather's medium and its fog layer (common.slang); fog_layer[3] the light arrays' indices
    std::uint32_t fog_sky_view, fog_sky_sampler, fog_zone_count;
    float fog_zone_base;
    WeatherZoneGpu fog_zones[kWeatherZones];  // the weather zones the view rays cross (weather_zone.slang)
    float render_origin[4];  // Renderer::render_origin: what every position in the block and the instances is relative to
    float clock[4];          // shader_clock_split of the frame's seconds
    ClipmapLookupBlock clipmap;  // the scene clipmap's lookup (scene_clipmap_lookup.slang)
    std::uint32_t shadow_last[4];  // x the last shadow-view record, the receivers' bound (common.slang shadow_record); y debug view 22's level states; z the LDR tonemap; w a fill takes the main light's shadow
    std::uint32_t local_shadows[4];  // the spot and point lights' atlas: bindless index, side in texels; w sprite lights | sprite edges << 16
    ContactShadowCameraBlock contact_shadows;  // screen-space contact shadows (common.slang)
    float fog_linear[4], fog_sun_dir[4], fog_sun_color[4];  // linear fog height factor and HG sun in-scatter (modes 1-3)
    float jitter[4];      // xy the frame's sub-pixel offset in ndc, z the fade phase (manual 15, "Temporal anti-aliasing")
    float prev_clock[4];  // the last frame's clock
    float wind[4], prev_wind[4];  // the air the Lit family sways in (xz m/s, w speed), this frame's and the last frame's
    std::uint32_t terrain_sample[4];  // common.slang
    LightShaftsBlock light_shafts;  // the light shafts' volume and the light's first order share (common.slang)
    // the shore surf (common.slang, shore_surf.slang): the fields' indices, their rectangles, the body, the water clock
    std::uint32_t surf_header[4];
    float surf_ground[4], surf_water[4], surf_body[4], surf_shape[4], surf_clock[4], surf_phase[4], surf_place[4];
    float water_medium[4], water_glow[4], water_scatter[4], water_tilt[4];  // the water the camera is in (common.slang, water_under.slang)
    std::uint32_t gather[4];  // the cell bounce's direction texture and flags (common.slang)
    std::uint32_t reflections[4];  // the traced reflections' result, the prepass marks (common.slang)
    std::uint32_t reflections_glass[4];  // the transparents' result, w marks an already forward projection
    float fog_plane[4];  // a mirrored camera's mirror, where its fog starts
    float prev_time[4], prev_sin_time[4], prev_cos_time[4];  // the last frame's time rows (common.slang)
    float snow[4], snow_wind[4], snow_place[4];  // the lying snow (common.slang, snow.slang)
    float overhead[3][4];            // the map from above for it: rows giving u, v and the depth of a position
    std::uint32_t overhead_map[4];   // bindless index (0xFFFFFFFF none), sampler; as floats the metres round the camera it holds, a texel
    float rain[4];                   // the rain on water (common.slang, rain_rings.slang)
    float wet[4];                    // the rain's wetness (common.slang, wet.slang)
    std::uint32_t zone_wet[4][4];    // each weather zone's own of it, in fog_zones' order
    std::uint32_t sun_visibility[4] = {0xFFFFFFFFu, 0u, 0u, 0u};  // the resolved sun shadow's texture, the main light's shadow entry, the depth scale; the frame's samples a pixel, with or without that texture (common.slang)
    std::uint32_t cloud_shadow[4];  // the clouds' shadow map (Renderer::CloudShadow): its index plus 1 (0 none), its sampler, the map before it (common.slang)
    float cloud_shadow_map[4], cloud_shadow_sun[4], cloud_shadow_shell[4];
    weather::GustRows gusts;         // the gust fronts, wind[3] 0 without them (common.slang, gusts.slang)
    std::uint32_t gust_exposure[64][4];  // the ground's lee and ridges round the camera, a byte a node
    float texture_lod[4] = {0, 1, 0, 0};  // the bias on the materials' textures, and its factor on explicit gradients
    float world_origin[4];    // Renderer::world_origin_double: render_origin + SceneOrigin::ecef in Flat worlds, render_origin elsewhere (manual 18)
    float rain_place[4], rain_fall[4], rain_fold[4];  // where the rain of single clouds falls (common.slang, rain_clouds.slang)
    float rain_trail[4], rain_between[4] = {-1.0f, 0.0f, 1.0f, 1.0f};  // the ground its showers left wet
    float rain_land[4][4];  // the land under the clouds, for the rain alone
    std::uint32_t rain_map[4];
    float rain_aside[4];  // the sky the wet ground is from
    std::uint32_t visibility[4]{};  // sky and local texture indices plus one, resolved sun flag
    std::uint32_t banks[4]{}, bank_dry[4]{};
    float bank_dry_place[4]{};
    float wind_way[4], prev_wind_way[4];  // shader_clock_split of the metres `wind` has blown, now and by the last frame
};
static_assert(sizeof(weather::GustRows) == 128 && offsetof(CameraBlock, visibility) == 4880 && offsetof(CameraBlock, banks) == 4896 &&
              offsetof(CameraBlock, bank_dry) == 4912 && offsetof(CameraBlock, bank_dry_place) == 4928 &&
              offsetof(CameraBlock, wind_way) == 4944 && offsetof(CameraBlock, prev_wind_way) == 4960 && sizeof(CameraBlock) == 4976, "CameraBlock mirrors CameraData in common.slang");
static_assert(offsetof(CameraBlock, fog_linear) == 2736 && offsetof(CameraBlock, jitter) == 2784 && offsetof(CameraBlock, prev_clock) == 2800 && offsetof(CameraBlock, wind) == 2816 && offsetof(CameraBlock, prev_wind) == 2832 &&
              offsetof(CameraBlock, terrain_sample) == 2848 && offsetof(CameraBlock, light_shafts) == 2864 && offsetof(CameraBlock, surf_header) == 2928 && offsetof(CameraBlock, water_medium) == 3056 && offsetof(CameraBlock, gather) == 3120 && offsetof(CameraBlock, reflections) == 3136 && offsetof(CameraBlock, reflections_glass) == 3152 && offsetof(CameraBlock, fog_plane) == 3168 && offsetof(CameraBlock, prev_time) == 3184 && offsetof(CameraBlock, snow) == 3232 && offsetof(CameraBlock, overhead) == 3280 && offsetof(CameraBlock, rain) == 3344 && offsetof(CameraBlock, wet) == 3360 && offsetof(CameraBlock, sun_visibility) == 3440 && offsetof(CameraBlock, cloud_shadow) == 3456 && offsetof(CameraBlock, gusts) == 3520 && offsetof(CameraBlock, texture_lod) == 4672 && offsetof(CameraBlock, world_origin) == 4688,
              "fields on main keep their offsets; a new field is appended");

}  // namespace jage::renderer
