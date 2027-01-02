// Shared declarations of the forward renderer: camera, instances, materials, lights and the cluster grid.
module common;
import bindless;
import octahedral;
__exported import records;
#ifdef JAGE_SLOT_SPLIT_ARRAY
#define JAGE_COMMON_SPLIT_ARRAY JAGE_SLOT_SPLIT_ARRAY
#else
#define JAGE_COMMON_SPLIT_ARRAY 0
#endif
#if (JAGE_BINDLESS_SLOTS && JAGE_COMMON_SPLIT_ARRAY > 0) || !(JAGE_BINDLESS_SLOTS || JAGE_PROFILE_LOW)
import bindless_array;
#endif
#ifdef JAGE_SCENE_LDR
import post_common;
#endif
__exported import light_limit;
__exported import aerial;
__exported import jage_shafts;
__exported import cloud_shadow;
__exported import weather_zone;
__exported import shader_clock;
__exported import gusts;
#include "bindless_ops.slang"
#include "records_ops.slang"

public struct CameraData {
    public float4x4 view;
    public float4x4 projection;
    public float4x4 view_projection;
    public float4 position;        // xyz world position, w exposure
    public float4 viewport;        // width, height, near, far
    public float4 cluster;         // grid x, y, z counts; w the temporal method's tile pad in pixels (0 without it)
    public float4 shadow_level_ends;  // the directional shadow levels' radii up to the fitted far end; w that far end
    public float4 shadow_params;   // x atlas size in texels, y the moving tiles' near map as its bindless index + 1 (0 without one), z the far-field cell size (debug view 12), w 1 when shadows are on
    public uint light_count;
    public uint layers;
    public uint shadow_atlas;      // bindless texture index of the R32F shadow atlas
    public uint shadow_sampler;    // bindless sampler index (point, clamp)
    public uint debug_view;        // 0 lit, 1 shadow term, 2 world normals, 3 shadow level, 4 cluster light count, 5 receiver depth, 6 stored shadow depth, 7 tile uv, 8 shadow terms of lights 0..2 as rgb, 9 screen space occlusion
    public uint frame;
    public float shadow_fade_scale;  // the sun shadow's fade over the squared camera distance (shadow_fade)
    public float shadow_fade_bias;
    public float4x4 prev_view_projection;  // last frame's camera (velocity)
    public uint dither_texture;    // LOD cross-fade dither (URP's _DitheringTexture): blue noise 64x64 or Bayer 8x8
    public uint dither_sampler;    // point, repeat
    public float dither_inv_size;  // one over its side
    public uint env_sh;            // bindless index of the bake's ambient probe texture (7 RGBA32F texels, the scales in the eighth); shaders read ambient_sh
    public float4 env_mip[7];      // the environment reflection's padded octahedral mips in its texture: scale xy, offset zw
    public float4 fog_color;       // linear
    public float4 fog_params;      // density / sqrt(ln 2), density / ln 2, -1 / (end - start), end / (end - start)
    public uint env_reflection;    // bindless index of the environment reflection (the padded octahedral chain)
    public uint env_mips;          // its mip count, up to 7
    public float env_intensity;    // RenderSettings.reflectionIntensity (URP's _GlossyEnvironmentCubeMap_HDR multiplier)
    public uint fog_mode;          // 0 off, 1 linear, 2 exponential, 3 exponential squared, 4 the Weather's medium (fog_air)
    public uint env_sampler;       // linear, clamp
    public uint probe_atlas;       // bindless index of the reflection probe atlas
    public uint probe_count;       // reflection prefix of gProbes, before the local ambient records
    public uint probe_flags;       // 1 blending, 2 box projection, 4 rotation, 8 planar mirrors
    public uint main_light;        // the main light (the Environment's sun or the brightest directional): its record in gLights plus one, 0 none
    public uint decal_dbuffer0;    // the decal buffers of the DBuffer technique (decal.slang), kNoDecalBuffer none: albedo
    public uint decal_dbuffer1;    // the world normal
    public uint decal_dbuffer2;    // metallic, occlusion, smoothness
    // the time values: _Time (t / 20, t, 2t, 3t) of t wrapped at the project's period, _SinTime and _CosTime (t / 8, t / 4, t / 2, t)
    public float4 time;
    public float4 sin_time;
    public float4 cos_time;
    public float4 delta_time;       // unity_DeltaTime: dt, 1 / dt, smooth dt, 1 / smooth dt
    public float4 ambient_sh[7];    // ambient probe, three constant and linear rows, three quadratic rows, one RGB row
    public float4 fog_air;          // fog_mode 4 (aerial.slang): rgb Rayleigh's extinction at sea level, a the aerosol's (the Weather's fog in it), per metre
    public float4 fog_heights;      // x Rayleigh's scale height, y the aerosol's in metres, z the sky-view table's horizon below 0 in radians
    public float4 fog_sky_sun;      // xyz the sky-view table's sun, its azimuth origin; w its display units to scene units
    public float4 fog_layer;        // the Weather's fog layer: x extinction per metre at sea level, y scale height, z its depth from sea level along the main light; w the lamps' cookie array's bindless index | their IES profiles' array's << 16 (light_function)
    public uint fog_sky_view;       // bindless index of the sky-view table in display units, kNoSkyView: the in-scatter is fog_color
    public uint fog_sky_sampler;    // linear, clamp
    public uint fog_zone_count;     // fog_mode 4: the weather zones the view rays cross (weather_zone.slang), at most kWeatherZones
    public float fog_zone_base;     // the medium outside every zone the zones' fog blends from, extinction per metre at sea level
    public WeatherZoneRecord fog_zones[kWeatherZones];
    public float4 render_origin;   // xyz what every position here and in the instances is relative to (manual 15)
    public float4 clock;           // the frame's seconds as shader_clock.slang splits them (manual 07)
    public uint4 clipmap_header;   // the scene clipmap (scene_clipmap_lookup.slang): sky, reach and bounce textures, clipmap_header_word | bit 30 loading | bit 31 no-GI hemisphere; x 0 off
    public float4 clipmap_level[16];  // per level: cell transform, wrap and packed lit minimum, valid box low and the level's share of the picture, valid box high
    public uint4 shadow_last;      // x the last record in gShadows (0 with none), y debug view 22: what the first sun's levels did, 8 bits a level (1 drawn, 2 scrolled, 4 moving tile, 8 it drew); z the LDR tonemap; w 1 when a fill takes the main light's shadow
    public uint4 local_shadows;    // the spot and point lights' R32F atlas: x bindless index, y side in texels; z the ambient occlusion's max distance as a float (0 off); w sprite lights | sprite edges << 16
    public uint4 contact_shadows;  // x main texture (kNoContactShadow off), y local texture (kNoContactShadow none), z point sampler, w local light count
    public uint4 contact_shadow_lights;  // light record indices of the up to four local lights in the local contact shadow texture
    public float4 fog_linear;            // x 1/H (0 uniform), y sun in-scatter k (0 off), z HG g, w (1 - g)^2
    public float4 fog_sun_dir;           // xyz unit vector toward the main directional light; w 1: fog mode 1 mixes in display encoding
    public float4 fog_sun_color;         // rgb (1 + k) * fog_color * sun_tint (unexposed)
    public float4 jitter;          // xy this frame's sub-pixel offset in ndc, z the fade phase (0 without the temporal method), w 1 where fragments write a reactive value
    public float4 prev_clock;      // the last frame's clock (prev_frame_phase)
    public float4 wind;            // the air the scenery sways in: xz its horizontal velocity in m/s, w its speed (wind_sway)
    public float4 prev_wind;       // the last frame's wind
    public uint4 terrain_sample;   // x the terrain sample block's bindless buffer index plus 1 (0 none); slots plus 1 of the globals: y _TreeWind, z _TreeWindMatrices; w 0
    public float4 fog_shafts;      // the light shafts' volume (shaft_keep): x slices, y their near end in metres, z 1 / ln(far / near); w the mist's volume (through_mist): its bindless index plus 1, 0 none
    public float4 fog_shafts_grid; // xy its froxels across and down, zw its atlas' tiles across and down
    public uint4 fog_shafts_volume;  // x the atlas' bindless index (kNoShafts none), y its sampler (linear, clamp); the lamps in the fog: z their atlas, w its froxels (fog_lights_at; 0 none)
    public float4 fog_sun_share;   // the light's first order over the multiple scattering at the camera: x Rayleigh's, y the aerosol's, z its g
    public uint4 surf_header;      // the shore surf (shore_surf.slang): x the ground's shore field (0 none), y the water's, z bit 0 wet sand, bits 4 to 16 and 17 to 29 the foam texture's samplers for the ground and the water, w the foam texture
    public float4 surf_ground;     // the ground's field: its corner's xz relative to the render origin, 1 / its side, metres a cell
    public float4 surf_water;      // the water's field, likewise
    public float4 surf_body;       // the surf body's level relative to the render origin, the surf's height, wavelength and speed
    public float4 surf_shape;      // its band, reach and foam, its look (surf_look)
    public float4 surf_clock;      // the water clock (shader_clock_split)
    public float4 surf_phase;      // a step in x and z in the wave phase frame, by rows (surf_turned)
    public float4 surf_place;      // xy the render origin's place in that frame, z twice the specular filter's variance (0: off), w its limit
    public float4 water_medium;    // the water the camera is in (water_under.slang): rgb its extinction per metre, w where the lens is (0 in the air, the rows unset)
    public float4 water_glow;      // rgb the deep colour, w the surface's height at the camera relative to the render origin
    public float4 water_scatter;   // rgb the scatter colour times its strength, w the daylight's loss per metre of depth over the extinction
    public float4 water_tilt;      // xy the surface's slope along x and z at the camera, z the lens map's bindless index (0 none), w half its side in metres
    public uint4 gather;           // result, sampler, bounce direction texture, flags (bit 0: vertex bounce)
    public uint4 reflections;      // x the traced reflections' bindless index (kNoReflections none), y 1 where the prepass writes its marks (prepass_mark), for the reflections or the final gather, z their depth and length, w source pixels a texel
    public uint4 reflections_glass; // the transparents' twin of x and z (kNoReflections none), w marks an already forward projection
    public float4 fog_plane;       // a mirrored camera's mirror (xyz its normal, w its offset): the fog starts behind it; 0 none
    public float4 prev_time;       // the last frame's time, sin_time and cos_time; all zero without a last frame or where no motion is written
    public float4 prev_sin_time;
    public float4 prev_cos_time;
    public float4 snow;            // the lying snow (snow.slang): x its amount (0 none), y the height it lies whole from, over the render origin, z 1 / the band below it, w the cosine of the steepest face
    public float4 snow_wind;       // xy where the wind blew to in xz, z the cosine of the face that takes all of it, w 0
    public float4 snow_place;      // xy the world origin along the wind and across it, in the relief's repeat
    public float4 overhead[3];     // the map from above (overhead.slang): the rows giving u, v and the biased depth of a position relative to the render origin
    public uint4 overhead_map;     // its bindless index (kNoOverheadMap none), sampler; as floats the metres round the camera it holds, one texel in uv
    public float4 rain;            // the rain on water (rain_rings.slang): x its amount outside the weather zones, yz the world origin's xz modulo 700 m, w the seconds modulo 4096 (below 0: no rings)
    public float4 wet;             // the rain's wetness (wet.slang) outside the weather zones: x the film, y the share of level ground under water, z above 0: the fine form, w the zones that wet by their own weather
    public uint4 zone_wet[4];      // a weather zone's film and share, 16 bits each, in fog_zones' order
    public uint4 sun_visibility;   // sun_visibility.slang: x its texture (kNoSunVisibility none), y the main light's shadow entry and z its depth scale as floats, w the frame's samples a pixel (set for every camera, with or without the texture; the screen occlusion's read goes by it too)
    public uint4 cloud_shadow;        // the clouds' shadow map (manual 38): x its bindless index plus 1 (0 none), y its sampler (linear, clamp); while it fades in z the index plus 1 of the map before it (0 none) under its own share of 65535, w how far that map's centre lies from its own in x and z, 16 bits each in eighths of a metre
    public float4 cloud_shadow_map;   // xy its centre relative to the render origin, z the warp's sqrt(a), w 1 / (sqrt(reach + a) - sqrt(a))
    public float4 cloud_shadow_sun;   // xyz towards the light the clouds take, w 1 / the weather's even dimming, which the main light carries
    public float4 cloud_shadow_shell; // x the clouds' lowest base, y their highest top (absolute heights), z their share while they fade in, w the middle of a second layer (0: one layer over level country, the map's first channel alone)
    public GustRows gusts;         // the gust fronts in `wind`, which is the mean wind then (gusts.slang); wind.w 0: none
    public uint4 gust_exposure[64];  // the ground's lee and ridges round the camera: 32 x 32 nodes, a byte each over 170
    public float4 texture_lod;     // the camera's bias on the textures its materials read: x levels, y exp2(x), the factor on explicit gradients
    public float4 world_origin;    // xyz fixed Flat world offset (render_origin + SceneOrigin::ecef); equals render_origin outside Flat (manual 18)
    public float4 showers[9];    // RainField (0 to 2), trail and wetness between showers (3 and 4), land below them (5 to 8)
    public uint4 rain_map;         // x the weather map's bindless index (0 none), y its sampler; as floats z what the camera's own shower takes of the light a metre, w how far
    public float4 rain_aside;      // xy the metres the clouds' plan has gone on since the showers the ground is wet from ended, z their cover
    public uint4 visibility;  // sky and local texture indices plus one, resolved sun flag
#if defined(JAGE_WET) || defined(JAGE_TERRAIN_RELIEF)
    public uint4 banks;           // first wet bank in the probe table, count
    public uint4 bank_dry;        // volumes that exclude the sea
    public float4 bank_dry_place;
#else
    public float4 banks[3];       // keep the wind rows at the same offsets in a dry form
#endif
    public float4 wind_way;        // the metres `wind` has blown up to this frame, split as `clock` is (wind_phase)
    public float4 prev_wind_way;   // and up to the last frame
};
public static const uint kNoReflections = 0xFFFFFFFFu;
public static const uint kNoSkyView = 0xFFFFFFFFu;
public static const uint kNoContactShadow = 0xFFFFFFFFu;
public static const uint kNoOverheadMap = 0xFFFFFFFFu;
public static const uint kNoSunVisibility = 0xFFFFFFFFu;

public struct Instance {
    public float4x4 world;
    public float4x4 world_inverse_transpose;
    public float4x4 prev_world;     // last frame's world matrix (velocity)
    public uint material;
    public uint layers;
    public uint flags;
    public uint ambient;
    public float lod_fade;          // + visible share of the LOD fading out, - of the one fading in, 0 none
    public float4 bounds_min;       // xyz renderer world bounds (unity_RendererBounds_Min); w bit-casts 1-based ShaderGraph per-instance override slot (0 = material block)
    public float4 bounds_max;
};

// the vertex colour of a draw that stores it times a factor (ProceduralDraw::color_scale), the factor taken off
// source: own, manual 15 "Shared shader records"
public float4 instance_color(Instance inst, float4 color) { return (inst.flags & kInstanceColorScale) != 0u ? float4(color.rgb * inst.bounds_max.w, color.a) : color; }

// A material's properties
public struct Material {
    public float4 base_color;       // _BaseColor
    public float4 emission_color;   // _EmissionColor (rgb) and strength (a)
    public float metallic;          // _Metallic
    public float smoothness;        // _Smoothness
    public float occlusion_strength;// _OcclusionStrength
    public float normal_scale;      // _BumpScale
    public float alpha_cutoff;      // _Cutoff
    public uint flags;              // MaterialFlags of gpu.hpp: 1 alpha clip, 2 double sided, 4 specular workflow, 8 transparent, 16 unlit, ...
    public uint base_map;           // bindless texture indices, 0 = none
    public uint metallic_gloss_map;
    public uint bump_map;
    public uint occlusion_map;
    public uint emission_map;
    public uint sampler;
    public float4 specular_color;   // _SpecColor for the specular workflow
    public float4 tiling_offset;    // _BaseMap_ST
    public float4 stylised;         // toon: ramp steps, outline width, outline colour index, flat shading flag
    // Lit and Complex Lit: _DetailAlbedoMap, _DetailNormalMap, _DetailMask, _ParallaxMap
    public uint detail_albedo_map;
    public uint detail_normal_map;
    public uint detail_mask;
    public uint parallax_map;
    public float detail_albedo_scale;   // _DetailAlbedoMapScale
    public float detail_normal_scale;   // _DetailNormalMapScale
    public float parallax;              // _Parallax
    public float clear_coat_mask;       // _ClearCoatMask
    public float4 detail_tiling_offset; // _DetailAlbedoMap_ST
    public float clear_coat_smoothness; // _ClearCoatSmoothness
    public uint clear_coat_map;         // _ClearCoatMap
    public uint features;               // particles: bits 0 to 2 the ParticleColorMode; Lit: bit 4 keeps back normals
    public uint render_state;           // blend and depth state (pipeline only)
    // particles
    public float4 soft_particle_fade;   // _SoftParticleFadeParams: near, 1 / (far - near)
    public float4 camera_fade;          // _CameraFadeParams: near, 1 / (far - near)
    public float4 color_add_sub_diff;   // no reader, keeps the layout
    public float distortion_strength_scaled;  // _DistortionStrengthScaled
    public float distortion_blend;      // _DistortionBlend
    // terrain
    public float height_transition;     // _HeightTransition
    public float basemap_distance;      // _TerrainBasemapDistance
    public uint terrain_layer_first;    // the first record in the terrain layer buffer
    public uint terrain_layer_count;    // _NumLayersCount
    public uint splat_array;            // _Splat0.. as one texture array (sRGB)
    public uint normal_array;           // _Normal0..
    public uint mask_array;             // _Mask0..
    public uint control_array;          // _Control (layer 0), _Control1, ...: four layer weights each
    public uint holes_map;              // _TerrainHolesTexture
    public uint control_size;           // the control maps' size in texels (_Control_TexelSize.z); Lit family: _ParallaxSurface - 0.5 and _ParallaxRatio - 1 as half floats
    // JAGE/Water: the record's byte offset in gMaterialExtensions, the keyword variant, Unity's render queue
    public uint extension;
    public uint variant;
    public uint queue;
    public float parallax_bias;         // Lit's one-step parallax: added to the view's z (_ParallaxBias)
    // bindless sampler of each texture: Unity's sampler state of its map (`sampler` above is sampler_BaseMap's)
    public uint metallic_gloss_sampler;
    public uint bump_sampler;
    public uint occlusion_sampler;
    public uint emission_sampler;
    public uint detail_albedo_sampler;
    public uint detail_normal_sampler;
    public uint detail_mask_sampler;
    public uint parallax_sampler;
    public uint clear_coat_sampler;
    public uint holes_sampler;
    public uint splat_sampler;
    public uint normal_sampler;
    public uint mask_sampler;
    public uint control_sampler;
    // shader graphs (shadergraph.slang): the first float4 of the material's property block in gGraphProperties
    public uint graph_properties;
    public uint form_globals;
    public uint world_grade;
    public float alpha_v0, alpha_v1, alpha_scale;  // kFeatureAlphaGradient (features bit 5)
    public float4 hc_ground;
    public float4 hc_track;
    public float4 wind;  // Lit family: _WindSway in metres (0 off), _WindFrequency in Hz, _WindHeight in object units (wind_sway); w: the stochastic normal map's lean (lit_cells_normal)
    public float fog_max;
    public float fog_pad0, fog_pad1, fog_pad2;
};

// The material flags (MaterialFlags in gpu.hpp)
public static const uint kFlagAlphaClip = 1u, kFlagDoubleSided = 2u, kFlagSpecularWorkflow = 4u, kFlagTransparent = 8u, kFlagUnlit = 16u, kFlagSimpleLit = 64u, kFlagSpecularHighlightsOff = 128u, kFlagEnvironmentReflectionsOff = 256u, kFlagBakedLit = 512u;
public static const uint kFlagAlphaPremultiply = 1u << 10, kFlagAlphaModulate = 1u << 11, kFlagSmoothnessAlbedoAlpha = 1u << 12, kFlagReceiveShadowsOff = 1u << 13, kFlagClearCoat = 1u << 14, kFlagDetail = 1u << 15, kFlagDetailScaled = 1u << 16;
public static const uint kFlagFlipbookBlending = 1u << 17, kFlagSoftParticles = 1u << 18, kFlagCameraFading = 1u << 19, kFlagDistortion = 1u << 20, kFlagHeightBlend = 1u << 21, kFlagMaskMap = 1u << 22, kFlagTerrainHoles = 1u << 23, kFlagParticle = 1u << 24, kFlagTerrain = 1u << 25, kFlagSpecularColor = 1u << 26;
public static const uint kFlagVertexTint = 1u << 29, kFlagUserValueFade = 1u << 30, kFlagWaterlineShadow = 1u << 31;
// Material::features bits of the Lit family (GpuMaterial::kFeature* in gpu.hpp)
public static const uint kFeatureKeepBackNormals = 1u << 4, kFeatureAlphaGradient = 1u << 5, kFeatureBaseMapPremultiplied = 1u << 6, kFeatureParallaxRed = 1u << 7, kFeatureAlphaToCoverage = 1u << 8, kFeatureAdditiveBlend = 1u << 9, kFeatureSpecularOff = 1u << 10, kFeatureSixWaySmoke = 1u << 25, kFeatureNoSnow = 1u << 26, kFeatureNoWet = 1u << 27, kFeatureNoPuddles = 1u << 28, kFeatureParallaxMask = 1u << 30, kFeatureNoDepthNormals = 1u << 31;

// A base map sample as straight colour: a premultiplied one (a render texture) divided by its filtered alpha
// Divide premultiplied RGB by alpha (source: own, manual 15 "Runtime textures")
public float4 straight_base(float4 texel, Material m) {
    if ((m.features & kFeatureBaseMapPremultiplied) == 0u) return texel;
    return float4(texel.a > 0.0 ? texel.rgb / texel.a : float3(0.0, 0.0, 0.0), texel.a);
}

// _AlphaGradient: the alpha factor at v of uv channel 0 (JAGE's convention, 0 at the top), 1 without the feature
// source: own, manual 15 "Alpha gradient"
public float alpha_gradient(Material m, float v) {
    if ((m.features & kFeatureAlphaGradient) == 0u) return 1.0;
    return saturate(lerp(m.alpha_v0, m.alpha_v1, v) * m.alpha_scale);
}

public struct LightData {
    public float4 position_range;   // xyz world position, w range (directional: penumbra tier 0 off, 1 medium, 2 high)
    public float4 direction_type;   // xyz direction (spot, directional), w kind (0 directional, 1 point, 2 spot)
    public float4 color_intensity;  // rgb colour, w intensity
    public float4 spot;             // x cos outer (-2: a fill under the main shadow), y cos inner (directional: tan(source_angle / 2)), z layers as float bits, w shadows
};
// a directional fill that takes the main light's shadow factor: spot.x is -2, below every cosine
// source: own, manual 15 "Shared shader records"
public bool light_uses_main_shadow(LightData light) {
    return light.direction_type.w < 0.5 && light.spot.x < -1.5;
}

// One shadow view: a directional level (a tile of the suns' atlas), a spot light or one cube face of a point light (a tile of the local lights' atlas).
public struct ShadowData {
    public float4x4 view_projection;
    public float4 rect;    // uv in the view's atlas (the suns' or the local lights'): x, y origin, z size; w the light's shadow filter (0 hard, 1 to 3 the soft filters, low to high)
    public float4 params;  // x the receiver's bias toward the light, one texel of the view (a level's in world units, a spot's and a point face's per metre of depth along the view); y a level's blend end (camera distance), a moving tile's pixel (its width a metre away, below 0 at every distance), local: penumbra scale (source_radius / texel_per_meter); z kind (0 level, 1 point face, 2 spot; plus 16 and 32 for what drew while debug view 20 is on; a level with a moving tile: -1 minus that tile's record); w level count (directional), a moving tile: the record of its cells, local: penumbra tier (0 off, 1 medium, 2 high)
    public float4 sphere;  // levels: the level's sphere, xyz its snapped centre, w radius squared; spot and point views: xyz the light, w 0 or a layered view's moving tile (16-texel steps, plus one)
    public float4 forward; // xyz the view's forward direction (world): what a graph's shadow pass reads as the view direction; w the light's shadow strength, a moving tile: its widest penumbra's radius in metres
};

// One reflection probe (GpuReflectionProbe in reflection_probes.hpp).
public struct ProbeData {
    public float4 box_max;           // xyz, w blend distance
    public float4 box_min;           // xyz, w the inverse of the scale the texels are stored at, negated for a mirrored picture
    public float4 position;          // xyz probe position, w signed mip count with half the sky share in the fraction
    public float4 rotation;          // the inverse of the probe's rotation as a quaternion
    public float4 mip_scale_offset[7];  // per mip: scale xy, offset zw in the atlas (no padding); a planar probe's last three: rows from a direction to its picture
};

public static const uint kMaxLightsPerCluster = 64;
// per cluster: count and flags, light indices, folded RGB, centre cutoff, first omitted score
public static const uint kClusterStride = kMaxLightsPerCluster + 6u;
public static const uint kClusterShareBit = 0x40000000u;
public static const uint kClusterFoldBit = 0x80000000u;
public static const uint kMaxProbesPerCluster = 64;  // equals kMaxVisibleReflectionProbes in reflection_probes.hpp

// Visible lists and records in the draw's instance window (manual 15, "Instance store").
public static const uint kVisibleOutline = 0x80000000u;
public static const uint kVisibleNoMotion = 0x40000000u;
public static const uint kVisibleNoProbe = 0x20000000u;
public static const uint kVisibleIndex = 0x1FFFFFFFu;
public static const uint kInstanceColorScale = 0x04u;
public static const uint kInstanceNoSnow = 0x01u;  // a skinned mesh or cloth: the lying snow leaves it bare
public static const uint kInstanceNoReceiveShadows = 0x40u;
public static const uint kInstanceNegativeDet = 0x80u;
public static const uint kInstanceWaterPatch = 0x100000u;  // the water renderer's own lake (manual 37, "Wakes")
// The storage slots of the forward stages' record buffers in the slots profile (manual 07, "Records").
public static const uint kRecordInstances = 0, kRecordMaterials = 1, kRecordLights = 2, kRecordShadows = 3, kRecordClusterLights = 4, kRecordProbes = 5, kRecordClusterProbes = 6;
// the families' own record buffers from slot 7, unique within every entry that reads them together
public static const uint kRecordMaterialExtensions = 7, kRecordGraphGlobals = 7, kRecordDrawBuffer = 8, kRecordTerrainLayers = 9, kRecordGraphProperties = 10;
#ifndef JAGE_TERRAIN_DOMAIN
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordInstances, 2)] public ByteAddressBuffer gInstances;
// source: own, manual 07 "Records"
public uint4 instance_words(uint at) { return record_load4(kRecordInstances, at); }
// source: own, manual 07 "Records"
public uint2 instance_pair(uint at) { return record_load2(kRecordInstances, at); }
#else
public ByteAddressBuffer gInstances;
// source: own, manual 07 "Records"
public uint4 instance_words(uint at) { return gInstances.Load4(at); }
// source: own, manual 07 "Records"
public uint2 instance_pair(uint at) { return gInstances.Load2(at); }
#endif
#if JAGE_RECORD_TEXTURES
// source: own, manual 07 "Records"
float4x4 store_matrix(uint at) {
    float4 c0 = asfloat(instance_words(at)), c1 = asfloat(instance_words(at + 16u)), c2 = asfloat(instance_words(at + 32u)), c3 = asfloat(instance_words(at + 48u));
    return transpose(float4x4(c0, c1, c2, c3));
}
// source: own, manual 07 "Records"
public Instance instance_at(uint at) {
    uint2 v = instance_pair(at * 8u);
    uint base = (v.x & kVisibleIndex) * 16u;
    Instance inst;
    inst.world = store_matrix(base);
    inst.world_inverse_transpose = store_matrix(base + 64u);
    inst.prev_world = (v.x & kVisibleNoMotion) != 0u ? inst.world : store_matrix(base + 128u);
    uint4 w = instance_words(base + 192u);
    inst.material = w.x;
    inst.layers = w.y;
    inst.flags = (v.x & kVisibleNoProbe) != 0u ? (w.z & 0xFFu) : w.z;
    if ((v.x & kVisibleOutline) != 0u) inst.flags |= 2u;
    inst.ambient = w.w;
    inst.lod_fade = asfloat(v.y);
    inst.bounds_min = asfloat(instance_words(base + 208u));
    inst.bounds_max = asfloat(instance_words(base + 224u));
    return inst;
}
#else
// source: own, manual 07 "Records"
float4x4 store_matrix(uint at) {
    float4 c0 = asfloat(gInstances.Load4(at)), c1 = asfloat(gInstances.Load4(at + 16u)), c2 = asfloat(gInstances.Load4(at + 32u)), c3 = asfloat(gInstances.Load4(at + 48u));
    return transpose(float4x4(c0, c1, c2, c3));
}
// source: own, manual 07 "Records"
public Instance instance_at(uint at) {
    uint2 v = gInstances.Load2(at * 8u);
    uint base = (v.x & kVisibleIndex) * 16u;
    Instance inst;
    inst.world = store_matrix(base);
    inst.world_inverse_transpose = store_matrix(base + 64u);
    inst.prev_world = (v.x & kVisibleNoMotion) != 0u ? inst.world : store_matrix(base + 128u);
    uint4 w = gInstances.Load4(base + 192u);
    inst.material = w.x;
    inst.layers = w.y;
    inst.flags = (v.x & kVisibleNoProbe) != 0u ? (w.z & 0xFFu) : w.z;
    if ((v.x & kVisibleOutline) != 0u) inst.flags |= 2u;
    inst.ambient = w.w;
    inst.lod_fade = asfloat(v.y);
    inst.bounds_min = asfloat(gInstances.Load4(base + 208u));
    inst.bounds_max = asfloat(gInstances.Load4(base + 224u));
    return inst;
}
#endif
// The local ambient word alone: read off the whole record it doubles the stack of a graph that lights itself
public uint instance_ambient(uint at) { return instance_words((instance_pair(at * 8u).x & kVisibleIndex) * 16u + 192u).w; }  // source: own, manual 15 "Local ambient records"
#endif
#if !defined(JAGE_TERRAIN_DOMAIN) || !JAGE_PROFILE_LOW
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordMaterials, 2)] public StructuredBuffer<Material> gMaterials;
// source: own, manual 07 "Records"
public Material material_record(uint i) { return record_at<Material, 28>(kRecordMaterials, i); }
#else
public StructuredBuffer<Material> gMaterials;
#endif
#endif
// The light records: a constant buffer of 64 KiB in the low profile, else a storage buffer; the shadow-view records: a storage buffer in every profile.
public static const uint kMaxLightRecords = 1024;
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordLights, 2)] public StructuredBuffer<LightData> gLights;
// source: own, manual 07 "Records"
public LightData light_record(uint i) { return record_at<LightData, 4>(kRecordLights, i); }
#elif JAGE_PROFILE_LOW
public struct LightTable { public LightData records[kMaxLightRecords]; };
public ConstantBuffer<LightTable> gLights;
// A record index is clamped to the buffer's last record: a read the GPU's compiler moves above its caller's test stays inside (manual 08).
// source: own, manual 07 "Records"
public LightData light_record(uint i) { return gLights.records[min(i, kMaxLightRecords - 1u)]; }
#else
public StructuredBuffer<LightData> gLights;
#if JAGE_VULKAN_BINDINGS
// A record index is clamped to the bound range's last record (the renderer binds at least one): a read the GPU's compiler moves
// above its caller's test stays inside (manual 08). Metal has no length to clamp to.
uint lights_last() { uint n, stride; gLights.GetDimensions(n, stride); return n - 1u; }  // source: own, manual 07 "Records"
// source: own, manual 07 "Records"
public LightData light_record(uint i) { return gLights[min(i, lights_last())]; }
#else
// source: own, manual 07 "Records"
public LightData light_record(uint i) { return gLights[i]; }
#endif
#endif
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordShadows, 2)] public StructuredBuffer<ShadowData> gShadows;
// source: own, manual 07 "Records"
public ShadowData shadow_view(uint i) { return record_at<ShadowData, 8>(kRecordShadows, i); }
// source: own, manual 07 "Records"
public ShadowData caster_view(uint i) { return shadow_view(i); }
[vk::binding(kRecordClusterLights, 2)] public StructuredBuffer<uint> gClusterLights;
// source: own, manual 07 "Records"
public uint cluster_light_word(uint i) { return record_load(kRecordClusterLights, i * 4u); }
// source: own, manual 07 "Records"
public uint cluster_light_count(uint base) { return min(cluster_light_word(base) & 0xFFFFu, kMaxLightsPerCluster); }
#else
public StructuredBuffer<ShadowData> gShadows;
// A caster's own view: the index the renderer pushed with the draw.
// source: own, manual 07 "Records"
public ShadowData caster_view(uint i) { return gShadows[i]; }
public StructuredBuffer<uint> gClusterLights;   // per cluster: kClusterStride entries (count, indices, fold)
// source: own, manual 07 "Records"
public uint cluster_light_count(uint base) { return min(gClusterLights[base] & 0xFFFFu, kMaxLightsPerCluster); }
#endif
// a point or spot light's windowed inverse square falloff and squared cone; l towards the light (inventory S3; Lagarde 2014)
// source: lagarde2014, own, manual 15 "Lighting model"
public float punctual_attenuation(LightData light, float3 l, float d2) {
    float range = light.position_range.w;
    float q = d2 / max(range * range, 1e-6);
    float window = saturate(1.0 - q * q);
    float falloff = window * window / max(d2, 6.103515625e-5);
    if (light.direction_type.w > 1.5) {
        float cos_outer = light.spot.x, cos_inner = light.spot.y;
        float cone = saturate((dot(-l, light.direction_type.xyz) - cos_outer) / max(cos_inner - cos_outer, 1e-4));
        falloff *= cone * cone;
    }
    return falloff;
}
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordProbes, 2)] public StructuredBuffer<ProbeData> gProbes;
// source: own, manual 07 "Records"
public ProbeData probe_record(uint i) { return record_at<ProbeData, 11>(kRecordProbes, i); }
// source: own, manual 07 "Records"
public uint probe_inside(uint i) { return i; }
[vk::binding(kRecordClusterProbes, 2)] public StructuredBuffer<uint> gClusterProbes;
// source: own, manual 07 "Records"
public uint cluster_probe_word(uint i) { return record_load(kRecordClusterProbes, i * 4u); }
#else
public StructuredBuffer<ProbeData> gProbes;
#if JAGE_VULKAN_BINDINGS
// source: own, manual 07 "Records"
public uint probe_inside(uint i) { uint n, stride; gProbes.GetDimensions(n, stride); return min(i, n - 1u); }
#else
// source: own, manual 07 "Records"
public uint probe_inside(uint i) { return i; }
#endif
public StructuredBuffer<uint> gClusterProbes;   // per cluster: kMaxProbesPerCluster + 1 entries (count, then probe indices in gProbes order)
#endif
public ConstantBuffer<CameraData> gCamera;
// The drawing camera's view rays: their steps a pixel to the right and a pixel down at unit view depth (w 1: orthographic, the rays' origins step)
// Unit-depth step per pixel (source: own, manual 15 "Camera math")
public float4 camera_pixel_x() { return float4(normalize(gCamera.view[0].xyz) * (2.0 / (gCamera.projection[0][0] * gCamera.viewport.x)), gCamera.projection[3][3] > 0.5 ? 1.0 : 0.0); }
// Unit-depth step per pixel (source: own, manual 15 "Camera math")
public float4 camera_pixel_y() { return float4(normalize(gCamera.view[1].xyz) * (-2.0 / (gCamera.projection[1][1] * gCamera.viewport.y)), 0.0); }
// What a cookie and an IES profile leave of a local light towards l: the second record its kind word's fraction names (manual 15)
public static const float kLightFunctionSteps = 4096.0;
public static const float kLightProfileRows = 721.0;
#if JAGE_BINDLESS_SLOTS || JAGE_PROFILE_LOW || defined(JAGE_PLAIN_LIGHTS)
// source: own, manual 15 "Light cookies"
public float light_function(LightData light, float3 l, float3 position) { return 1.0; }
#else
// source: own, manual 15 "Light cookies"
public float light_function(LightData light, float3 l, float3 position) {
    float slot = frac(light.direction_type.w);
    if (slot <= 0.0) return 1.0;
    LightData f = light_record(uint(slot * kLightFunctionSteps + 0.5));
    float3 d = float3(dot(-l, f.position_range.xyz), dot(-l, f.direction_type.xyz), dot(-l, cross(f.direction_type.xyz, f.position_range.xyz)));
    float value = 1.0;
    // both arrays are the camera's, so one index serves the whole draw; what differs per light is the layer
    uint arrays = asuint(gCamera.fog_layer.w);
    if (f.spot.x > 0.5) {
        // rows from the aim to its opposite, columns around the aim from the light's right towards its up
        float row = acos(clamp(d.z, -1.0, 1.0)) * (1.0 / 3.14159265358979) * (kLightProfileRows - 1.0);
        float around = abs(d.x) + abs(d.y) > 1e-6 ? atan2(d.y, d.x) * (0.5 / 3.14159265358979) : 0.0;
        float column = (around < 0.0 ? around + 1.0 : around) * (f.spot.z - 1.0);
        value = sample_bindless_array_level(arrays >> 16u, gCamera.env_sampler, float2((column + 0.5) * f.spot.y, (row + 0.5) / kLightProfileRows), f.spot.x - 1.0, 0.0).r * f.spot.w;
    }
    if (f.color_intensity.x > 0.5 && d.z > 1e-4) {
        float2 uv = float2(0.5, 0.5) + float2(d.x, -d.y) * (f.position_range.w / d.z);
        // the level at which a pixel's width on the surface is one texel of the cookie, never above the layer's first
        float along = d.z * length(light.position_range.xyz - position);
        float eye = gCamera.projection[3][3] > 0.5 ? 1.0 : length(position - gCamera.position.xyz);
        float texels = eye * 2.0 / (abs(gCamera.projection[1][1]) * gCamera.viewport.y) * f.position_range.w / max(along, 1e-4) * f.color_intensity.z;
        value *= sample_bindless_array_level(arrays & 0xFFFFu, gCamera.env_sampler, uv, f.color_intensity.x - 1.0, max(f.color_intensity.y, log2(max(texels, 1.0)))).r;
    }
    return value;
}
#endif

#if JAGE_SLOT_SEPARATE
// WGSL: the camera's own textures are declared textures its passes bind by name, read without a slot ladder (manual 07, "Pass textures")
public Texture2D gPassShadowAtlas;
public SamplerState gPassShadowAtlasS;
public Texture2D gPassLocalShadows;
public SamplerState gPassLocalShadowsS;
public Texture2D gPassEnvReflection;
public SamplerState gPassEnvReflectionS;
public Texture2D gPassEnvSH;
public Texture2D gPassProbeAtlas;
public SamplerState gPassProbeAtlasS;
public Texture2D gPassFogSky;
public SamplerState gPassFogSkyS;
#endif
public static const uint kShadowLevels = 4u;  // the most levels a directional light has
// A receiver's shadow-view record, clamped to the camera block's last record on every target: a read the GPU's compiler moves above its caller's test stays inside (manual 08).
#if JAGE_RECORD_TEXTURES
// source: own, manual 07 "Records"
public ShadowData shadow_record(uint i) { return shadow_view(min(i, gCamera.shadow_last.x)); }
#else
// source: own, manual 07 "Records"
public ShadowData shadow_record(uint i) { return gShadows[min(i, gCamera.shadow_last.x)]; }
#endif

// The record of a level's moving tile (`kind`: the level's params.z) at a point; 0 without one, off its square or where no moving caster lies near.
// source: own, manual 15 "The moving tile"
public uint shadow_moving_record(float kind, float3 position) {
    if (kind > -1.5) return 0u;
    uint i = uint(-0.5 - kind);
    ShadowData tile = shadow_record(i);
    float2 at = mul(tile.view_projection, float4(position - tile.sphere.xyz, 1.0)).xy * 0.5 + 0.5;
    if (any(at < 0.0) || any(at >= 1.0)) return 0u;
    uint2 cell = uint2(at * 48.0);
    uint word = cell.y * 2u + cell.x / 24u, at_record = uint(tile.params.w) + (word >> 4u);
#if JAGE_RECORD_TEXTURES
    float bits = shadow_record(at_record).view_projection[(word >> 2u) & 3u][word & 3u];
#else
    float bits = gShadows[min(at_record, gCamera.shadow_last.x)].view_projection[(word >> 2u) & 3u][word & 3u];
#endif
    return ((uint(bits) >> (cell.x % 24u)) & 1u) != 0u ? i : 0u;
}
// A level's moving tile at a point: a view and record of its own (manual 15, "The moving tile"); false as above.
// source: own, manual 15 "The moving tile"
public bool shadow_moving_tile(ShadowData level, float3 position, out ShadowData tile) {
    uint i = shadow_moving_record(level.params.z, position);
    tile = level;
    if (i != 0u) tile = shadow_record(i);
    return i != 0u;
}
// Where a point lies in a view's tile of the atlas, for a single read inside its square.
// source: own, manual 15 "The moving tile"
public float2 shadow_tile_uv(ShadowData view, float3 position) {
    return view.rect.xy + (mul(view.view_projection, float4(position - view.sphere.xyz, 1.0)).xy * float2(0.5, -0.5) + 0.5) * view.rect.z;
}

// Decals in the DBuffer (decal.slang): rgb the premultiplied sum, a the share the surface keeps of its own value
public static const uint kNoDecalBuffer = 0xFFFFFFFFu;
public struct DecalBuffers { public bool active; public float4 albedo; public float4 normal; public float4 maos; };
#if !JAGE_BINDLESS_SLOTS || JAGE_COMMON_SPLIT_ARRAY > 0
// source: own, manual 15 "The Decal Renderer Feature"
public DecalBuffers decal_buffers(float2 pixel) {
    DecalBuffers d;
    d.active = gCamera.decal_dbuffer0 != kNoDecalBuffer;
    d.albedo = float4(0.0, 0.0, 0.0, 1.0);
    d.normal = float4(0.0, 0.0, 0.0, 1.0);
    d.maos = float4(0.0, 0.0, 0.0, 1.0);
    if (d.active) {
#if JAGE_BINDLESS_SLOTS
        // the layers of one half-float array (manual 15), clamped as the unorm buffers store them
        int2 at = int2(pixel);
        d.albedo = saturate(load_bindless_array(gCamera.decal_dbuffer0, int4(at, 0, 0)));
        if (gCamera.decal_dbuffer1 != kNoDecalBuffer) d.normal = load_bindless_array(gCamera.decal_dbuffer1, int4(at, 1, 0));
        if (gCamera.decal_dbuffer2 != kNoDecalBuffer) d.maos = saturate(load_bindless_array(gCamera.decal_dbuffer2, int4(at, 2, 0)));
#else
        int3 at = int3(int2(pixel), 0);
        d.albedo = bindless_load(gCamera.decal_dbuffer0, at);
        if (gCamera.decal_dbuffer1 != kNoDecalBuffer) d.normal = bindless_load(gCamera.decal_dbuffer1, at);
        if (gCamera.decal_dbuffer2 != kNoDecalBuffer) d.maos = bindless_load(gCamera.decal_dbuffer2, at);
#endif
    }
    return d;
}
#endif
// The prepass's rendering layers target (decal layers): the 32-bit mask as four bytes of an RGBA8 unorm texel
// Four bytes of a layer mask (source: own, manual 15 "The Decal Renderer Feature")
public float4 layers_target(uint layers) { return float4(float(layers & 0xFFu), float((layers >> 8u) & 0xFFu), float((layers >> 16u) & 0xFFu), float(layers >> 24u)) / 255.0; }
// Four bytes of a layer mask (source: own, manual 15 "The Decal Renderer Feature")
public uint layers_of(float4 texel) {
    uint4 b = uint4(texel * 255.0 + 0.5);
    return b.x | (b.y << 8u) | (b.z << 16u) | (b.w << 24u);
}
// The prepass normal's alpha in a frame that reads marks: the traced lobe's perceptual roughness and how the forward colour is fogged.
// [0, 1] the frame's fog, [-2, -1] none, [-4, -3] the material's own; from 2 up skin's slot, which reads the probes and traces nothing.
public static const uint kMarkFogged = 0u, kMarkUnfogged = 1u, kMarkOwnFog = 2u;
#if JAGE_BINDLESS_SLOTS || JAGE_PROFILE_LOW
// source: own, manual 15 "Shared shader records"
public bool prepass_marks() { return false; }
#else
// source: own, manual 15 "Shared shader records"
public bool prepass_marks() { return gCamera.reflections.y != 0u; }
#endif
// source: own, manual 15 "Shared shader records"
public float prepass_mark(float perceptual_roughness, uint fog) {
    float r = saturate(perceptual_roughness);
    return fog == kMarkFogged ? r : fog == kMarkUnfogged ? -1.0 - r : -3.0 - r;
}
// source: own, manual 15 "Shared shader records"
public uint mark_fog(float mark) { return mark > -0.5 ? kMarkFogged : mark > -2.5 ? kMarkUnfogged : kMarkOwnFog; }
// source: own, manual 15 "Shared shader records"
public float mark_roughness(float mark) {
    if (mark >= 1.5) return 1.0;
    return saturate(mark > -0.5 ? mark : mark > -2.5 ? -1.0 - mark : -3.0 - mark);
}
// The prepass's receiver plane, its side towards +z: octahedral coordinates at sixteen bits each as four unorm bytes, all 0 nothing drawn
// source: own, manual 15 "Shared shader records"
public float4 plane_target(float3 plane, bool sky_plane = false) {
    uint2 c = uint2(octahedral_encode(plane.z < 0.0 ? -plane : plane) * 65535.0 + 0.5);
    if (gCamera.visibility.x != 0u) c.y = (c.y & 0xFFFEu) | (sky_plane ? 1u : 0u);
    return float4(float(c.x >> 8u), float(c.x & 0xFFu), float(c.y >> 8u), float(c.y & 0xFFu)) / 255.0;
}
// source: own, manual 15 "Shared shader records"
public float3 plane_of(float4 texel) {
    uint4 b = uint4(texel * 255.0 + 0.5);
    return octahedral_decode(float2(float((b.x << 8u) | b.y), float((b.z << 8u) | b.w)) / 65535.0);
}
// Premultiplied over (source: own, manual 15 "The Decal Renderer Feature")
public float3 under_decals(float3 surface, float4 buffer) { return surface * buffer.a + buffer.rgb; }
// Premultiplied over (source: own, manual 15 "The Decal Renderer Feature")
public float under_decals(float surface, float a, float decal) { return surface * a + decal; }

// A material's texture under the camera's bias, and the gradients of one read with explicit ones (manual 15)
public float4 sample_material(uint texture, uint sampler, float2 uv) { return sample_bindless_bias(texture, sampler, uv, gCamera.texture_lod.x); }  // source: own, manual 15 "Mip bias"
public float2 material_gradient(float2 d) { return d * gCamera.texture_lod.y; }  // source: own, manual 15 "Mip bias"
// The share of a pixel a cutout covers: its edge one pixel wide, and where `weight` is 1 the filtered alpha
public float cutout_share(float alpha, float cutoff, float weight) {  // source: own, manual 15 "Alpha to coverage"
    float edge = (alpha - cutoff) / max(fwidth(alpha), 1e-4) + 0.5;
    return lerp(saturate(edge), saturate(alpha), weight);
}

// source: own, manual 07 "Bindless table"
public float4 sample_or(uint texture, uint sampler, float2 uv, float4 fallback) {
    if (texture == 0) return fallback;
    return sample_material(texture, sampler, uv);
}

// the cluster of a view-space position: x and y from the pixel, z from a logarithmic depth slice
// source: olsson2012, own, manual 15 "Cluster list buffers"
public uint cluster_index(float2 pixel, float view_depth) {
    float near = gCamera.viewport.z, far = gCamera.viewport.w;
    uint cx = uint(clamp(pixel.x / gCamera.viewport.x * gCamera.cluster.x, 0.0, gCamera.cluster.x - 1));
    uint cy = uint(clamp(pixel.y / gCamera.viewport.y * gCamera.cluster.y, 0.0, gCamera.cluster.y - 1));
    float slice = log(max(view_depth, near) / near) / log(far / near) * gCamera.cluster.z;
    uint cz = uint(clamp(slice, 0.0, gCamera.cluster.z - 1));
    return cx + cy * uint(gCamera.cluster.x) + cz * uint(gCamera.cluster.x) * uint(gCamera.cluster.y);
}

// A grazing sphere gives up priority continuously as its last strip leaves the box.
public float lamp_reach(float d2, float range) {  // source: own, manual 15 "Light fold"
    return saturate(5.0 * (1.0 - d2 / max(range * range, 1e-6)));
}

public float lamp_distance2(float3 position) {  // source: own, manual 15 "Light fold"
    float3 d = position - gCamera.position.xyz;
    return max(dot(d, d), 1e-6);
}

public float lamp_share(float distance2, float reach, float cutoff) {  // source: own, manual 15 "Light fold"
    return saturate(6.0 * (1.0 - cutoff * distance2 / max(reach, 1e-8)));
}

float4 fold_sample(uint base) {  // source: own, manual 15 "Light fold"
    uint f = base + 1u + kMaxLightsPerCluster;
    return asfloat(uint4(cluster_light_at(f), cluster_light_at(f + 1u), cluster_light_at(f + 2u), cluster_light_at(f + 3u)));
}

// source: own, manual 15 "Light fold"
public float3 cluster_fold(uint base) { return fold_sample(base).rgb; }

// Every centre contributing to this pixel covers the cutoff of the pixel's own list.
public float4 cluster_blend(uint base, float2 pixel, float view_depth) {  // source: own, manual 15 "Light fold"
    if ((cluster_light_at(base) & (kClusterFoldBit | kClusterShareBit)) == 0u) return float4(0.0);
    float near = gCamera.viewport.z, far = gCamera.viewport.w;
    float3 g = gCamera.cluster.xyz;
    float3 c = float3(pixel.x / gCamera.viewport.x * g.x, pixel.y / gCamera.viewport.y * g.y, log(max(view_depth, near) / near) / log(far / near) * g.z) - 0.5;
    c = clamp(c, float3(0.0), g - 1.0);
    float3 t = frac(c);
    uint3 stride = uint3(1u, uint(g.x), uint(g.x) * uint(g.y)) * kClusterStride;
    float4 sum = float4(0.0);
    for (uint k = 0u; k < 8u; ++k) {
        uint3 corner = uint3(k, k >> 1u, k >> 2u) & 1u;
        uint3 i = min(uint3(c) + corner, uint3(g) - 1u) * stride;
        float3 w = lerp(1.0 - t, t, float3(corner));
        sum += (w.x * w.y * w.z) * fold_sample(i.x + i.y + i.z);
    }
    return sum;
}

// source: own, manual 15 "Light fold"
public float3 cluster_fold_at(uint base, float2 pixel, float view_depth) { return cluster_blend(base, pixel, view_depth).rgb; }

// a unit quaternion's rotation matrix applied to v; math.cpp's rotate keeps this grouping (Shoemake 1985)
// source: shoemake1985
public float3 rotate_by_quat(float4 q, float3 v) {
    float3 twice = q.xyz * 2.0;
    float xx = q.x * twice.x, yy = q.y * twice.y, zz = q.z * twice.z;
    float xy = q.x * twice.y, xz = q.x * twice.z, yz = q.y * twice.z;
    float wx = q.w * twice.x, wy = q.w * twice.y, wz = q.w * twice.z;
    float3 row0 = float3(1.0 - (yy + zz), xy - wz, xz + wy);
    float3 row1 = float3(xy + wz, 1.0 - (xx + zz), yz - wx);
    float3 row2 = float3(xz - wy, yz + wx, 1.0 - (xx + yy));
    return float3(row0.x * v.x + row0.y * v.y + row0.z * v.z,
                  row1.x * v.x + row1.y * v.y + row1.z * v.z,
                  row2.x * v.x + row2.y * v.y + row2.z * v.z);
}

// Sign with positive zero (source: own, manual 15 "LOD cross-fade")
float sign_or_one(float x) { return x >= 0.0 ? 1.0 : -1.0; }

// LOD cross-fade against the screen-fixed dither: the two LODs of a fade keep complementary pixels, one exit
// source: own, manual 15 "LOD cross-fade"
public void lod_fade_clip(float2 pixel, float fade, float phase) {
    float threshold = abs(sample_bindless_level(gCamera.dither_texture, gCamera.dither_sampler, pixel * gCamera.dither_inv_size, 0.0).a);
    if (phase != 0.0) threshold = frac(threshold + phase);  // the temporal method turns the stipple with its phase (gCamera.jitter.z)
    float keep = fade - sign_or_one(fade) * threshold;
    if (fade != 0.0 && keep < 0.0) discard;
}
// The samples a level of a fade keeps: its share of them in every pixel, the part of one left over by the dither; the other level keeps the rest
public uint lod_fade_samples(float2 pixel, float fade, float phase, uint samples) {  // source: own, manual 15 "LOD cross-fade"
    if (fade == 0.0) return 0xFFFFFFFFu;
    if (samples < 2u) { lod_fade_clip(pixel, fade, phase); return 0xFFFFFFFFu; }
    float threshold = abs(sample_bindless_level(gCamera.dither_texture, gCamera.dither_sampler, pixel * gCamera.dither_inv_size, 0.0).a);
    if (phase != 0.0) threshold = frac(threshold + phase);
    threshold = (threshold * 255.0 + 0.5) / 256.0;
    uint taken = uint(abs(fade) * float(samples) + threshold);
    // Bit-reversed sample order splits every half-covered leaf evenly at four and eight samples.
    uint row = samples > 4u ? (taken < 4u ? 0x15110100u : 0x7F775755u) : 0x07050100u;
    uint all = (1u << samples) - 1u;
    uint kept = taken >= samples ? all : (row >> ((taken & 3u) * 8u)) & 0xFFu;
    if (fade < 0.0) kept = all ^ kept;
    if (kept == 0u) discard;
    return kept;
}

// A renderer dissolving by its user value (bounds_max.w bits): bit 31 set = fading, bits 0..7 = how much shows, 4 x 4 Bayer.
// source: ucsb2011, own, manual 15 "Options of the Lit material"
public void user_value_fade_clip(float2 pixel, uint value, float phase) {
    static const float kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    uint2 p = uint2(pixel) & 3u;
    float threshold = (kBayer[p.y * 4u + p.x] + 0.5) / 16.0;
    if (phase != 0.0) threshold = frac(threshold + phase);
    float shown = (float)(value & 0xFFu) / 255.0;
    if ((value & 0x80000000u) != 0u && shown - threshold < 0.0) discard;
}

// the ambient probe's constant and linear bands from its first three vectors (Sloan 2008)
// source: ramamoorthi2001, sloan2008, own, manual 15 "Lighting model"
float3 ambient_linear(float3 n) {
    float4 affine = float4(n, 1.0);
    return float3(dot(gCamera.ambient_sh[0], affine), dot(gCamera.ambient_sh[1], affine), dot(gCamera.ambient_sh[2], affine));
}
// its quadratic band: xy, yz, zz, zx against vectors 3 to 5, x^2 - y^2 against vector 6 (Ramamoorthi and Hanrahan 2001)
// source: ramamoorthi2001, sloan2008, own, manual 15 "Lighting model"
float3 ambient_quadratic(float3 n) {
    float4 pairs = float4(n.x * n.y, n.y * n.z, n.z * n.z, n.z * n.x);
    float3 mixed = float3(dot(gCamera.ambient_sh[3], pairs), dot(gCamera.ambient_sh[4], pairs), dot(gCamera.ambient_sh[5], pairs));
    return mixed + gCamera.ambient_sh[6].rgb * (n.x * n.x - n.y * n.y);
}
// the irradiance of every band, kept non-negative
// source: ramamoorthi2001, sloan2008, own, manual 15 "Lighting model"
public float3 sample_sh(float3 n) {
    float3 irradiance = ambient_linear(n) + ambient_quadratic(n);
    return float3(max(irradiance.r, 0.0), max(irradiance.g, 0.0), max(irradiance.b, 0.0));
}
// the mixed form's per vertex half: the quadratic band, not clamped
// source: ramamoorthi2001, sloan2008, own, manual 15 "Lighting model"
public float3 sample_sh_l2(float3 n) { return ambient_quadratic(n); }
// the mixed form's per pixel half: the constant and linear bands, clamped by the caller after the sum
// source: ramamoorthi2001, sloan2008, own, manual 15 "Lighting model"
public float3 sample_sh_l0l1(float3 n) { return ambient_linear(n); }

// the camera's weather zones (fog_zones)
public struct CameraZones : IWeatherZones {
    // source: own, manual 38 "The zones on the GPU"
    public uint zone_count() { return gCamera.fog_zone_count; }
    // source: own, manual 38 "The zones on the GPU"
    public WeatherZoneRecord zone(uint i) { return gCamera.fog_zones[i]; }
};
// the air's light towards a direction per opacity (the sky-view table's air), fog_color without a table
// source: own, manual 38 "The sky-view table on the GPU"
float3 fog_sky_radiance(float3 dir) {
    if (gCamera.fog_sky_view == kNoSkyView) return gCamera.fog_color.rgb;
#if JAGE_SLOT_SEPARATE
    return gPassFogSky.SampleLevel(gPassFogSkyS, sky_table_uv(dir, gCamera.fog_sky_sun.xyz, gCamera.fog_heights.z), 0.0).rgb * gCamera.fog_sky_sun.w;
#else
    return sample_bindless_level(gCamera.fog_sky_view, gCamera.fog_sky_sampler, sky_table_uv(dir, gCamera.fog_sky_sun.xyz, gCamera.fog_heights.z), 0.0).rgb * gCamera.fog_sky_sun.w;
#endif
}
// the camera's height above sea level, and its place in the zones' frame (x and z relative to the render origin, heights the world's)
// rate times the frame's seconds as whole cycles and fraction, and its fraction alone (shader_clock.slang)
public ClockCycles frame_cycles(float rate) { return clock_cycles(gCamera.clock, rate); }  // source: own, manual 07 "Shader clock"
// source: own, manual 07 "Shader clock"
public float frame_phase(float rate) { return clock_phase(gCamera.clock, rate); }
// frame_phase at the last frame's time: a vertex stage's displacement for the previous position of its motion
// source: own, manual 07 "Shader clock"
public float prev_frame_phase(float rate) { return clock_phase(gCamera.prev_clock, rate); }
// The phase of what the wind drives, `rate` cycles a metre it blows: a wind that changes speeds it up or slows it down, never jumps it.
public float wind_phase(float rate) { return clock_phase(gCamera.wind_way, rate); }  // source: own, manual 38 "The way of the wind"
public float prev_wind_phase(float rate) { return clock_phase(gCamera.prev_wind_way, rate); }  // source: own, manual 38 "The way of the wind"

// The ground's exposure at a place relative to the render origin: 1 on level ground, without ground and past the lattice's rim.
float gust_node(uint2 n) {
    // source: own, manual 38 "Gust fronts"
    uint at = n.y * 32u + n.x;
    return float((gCamera.gust_exposure[at >> 4u][(at >> 2u) & 3u] >> ((at & 3u) * 8u)) & 0xFFu) / 170.0;
}
float gust_open(float2 xz) {
    // source: own, manual 38 "Gust fronts"
    if (gCamera.gusts.ground.z == 0.0) return 1.0;
    float2 p = (xz - gCamera.gusts.ground.xy) * gCamera.gusts.ground.z;
    float rim = saturate(0.5 * min(min(p.x, p.y), min(31.0 - p.x, 31.0 - p.y)));
    if (rim <= 0.0) return 1.0;
    uint2 n = min(uint2(p), uint2(30u, 30u));
    float2 f = p - float2(n);
    float open = lerp(lerp(gust_node(n), gust_node(n + uint2(1u, 0u)), f.x), lerp(gust_node(n + uint2(0u, 1u)), gust_node(n + uint2(1u, 1u)), f.x), f.y);
    return lerp(1.0, open, rim);
}
// The wind's speed over its mean at a place relative to the render origin, as a thing of `period` seconds and `damping` answers it, now and
// in the last frame (manual 38); 1 without a gust field.
public float2 gust_speeds(float3 place, float period, float damping) {
    // source: own, manual 38 "Gust fronts"
    if (gCamera.gusts.wind.w <= 0.0) return float2(1.0, 1.0);
    float2 share = gust_shares(gust_fronts(gCamera.gusts, place.xz, period, damping), gust_open(place.xz));
    return max(1.0 + gCamera.gusts.wind.w * (2.0 * share - 1.0), 0.0);
}

// The Lit family's wind sway (manual 15, "Wind sway"): the world offset of a vertex `height` object units above its pivot, `gust` gust_speeds'
// answer at the pivot.
public float3 wind_sway(float4 params, float4 wind, float4 clock, float3 pivot, float height, float gust) {
    // source: own, manual 15 "Wind sway"
    float k = saturate(height / max(params.z, 1e-4));
    float speed = wind.w;
    float response = speed * gust / (speed * gust + 10.0);
    float seed = frac(dot(pivot.xz, float2(0.071, 0.053)));
    float wave = 0.35 * sin(6.2831853 * frac(clock_phase(clock, params.y) + seed)) + 0.15 * sin(6.2831853 * frac(clock_phase(clock, params.y * 2.37) + 1.7 * seed));
    float2 along = speed > 0.0 ? wind.xz / speed : float2(0.0, 0.0);
    float2 offset = along * (params.x * response * k * k * (1.0 + wave));
    return float3(offset.x, 0.0, offset.y);
}
// The gust at a swaying pivot for a material's sway: its period is the wave's own
public float2 wind_sway_gust(float4 params, float3 pivot) { return gust_speeds(pivot, 1.0 / max(params.y, 0.05), 0.15); }  // source: own, manual 15 "Wind sway"
// The forward pass's motion target: uv per frame, current minus previous, y down, without the jitter; a the reactive value.
public float4 motion_of_ndc(float2 ndc_now, float2 ndc_prev, float reactive) { return float4(((ndc_now - gCamera.jitter.xy) - ndc_prev) * float2(0.5, -0.5), 0.0, reactive); }  // source: own, manual 15 "Temporal anti-aliasing"
// source: own, manual 15 "Temporal anti-aliasing"
public float4 motion_out(float4 clip_now, float4 clip_prev, float reactive) { return float4(((clip_now.xy / max(clip_now.w, 1e-5) - gCamera.jitter.xy) - clip_prev.xy / max(clip_prev.w, 1e-5)) * float2(0.5, -0.5), 0, reactive); }
// A clip position without this frame's jitter: for geometry a feature draws after the temporal resolve.
// source: own, manual 15 "Temporal anti-aliasing"
public float4 unjittered_clip(float4 clip) { return float4(clip.xy - gCamera.jitter.xy * clip.w, clip.zw); }
// rhi::BlendFactor and TemporalResponse, as the packed render state and the record hold them
static const uint kBlendOne = 1u, kBlendSrcColor = 2u, kBlendSrcAlpha = 4u, kBlendDstColor = 6u;
static const uint kResponseAuto = 0u, kResponseSurface = 1u, kResponseReactive = 2u, kResponseSurfaceReactive = 5u;
// The reactive value a material's fragment writes beside its motion, from its response and its blend (manual 15).
// source: own, manual 15 "Temporal anti-aliasing"
public float material_reactive(Material m, float4 color) {
    if (gCamera.jitter.w == 0.0) return 0.0;  // a device that blends every target alike: the value would blend the motion as alpha
    uint response = (m.features >> 14u) & 7u;
    float scale = 1.0 - float((m.features >> 17u) & 255u) / 255.0;
    bool stated = (m.render_state & (1u << 20u)) != 0u;
    if (response == kResponseAuto) response = (m.flags & kFlagTransparent) != 0u ? kResponseReactive : kResponseSurface;
    if (response == kResponseSurfaceReactive) return scale;
    if (response != kResponseReactive) return 0.0;
    uint src = m.render_state & 15u, dst = (m.render_state >> 4u) & 15u;
    float value = color.a;
    if (stated && dst == kBlendOne) {
        float3 added = color.rgb * (src == kBlendSrcAlpha ? color.a : 1.0);
        value = max(added.r, max(added.g, added.b));
    } else if (stated && (src == kBlendDstColor || dst == kBlendSrcColor)) {
        value = 1.0 - saturate(min(color.r, min(color.g, color.b)));
    }
    return min(saturate(value) * scale, 0.9);
}
// where the fog of a point starts: the camera, for a mirrored one the mirror, up to which the surface that shows the picture is fogged itself
// source: own, manual 38 "Fog: the Weather's medium"
public float3 fog_start(float3 world_position) {
    // the camera's height over the plane is 0 without one
    return lerp(gCamera.position.xyz, world_position, saturate(dot(gCamera.fog_plane, float4(gCamera.position.xyz, 1.0)) / min(dot(gCamera.fog_plane.xyz, gCamera.position.xyz - world_position), -1e-5)));
}
// Relative height plus origin (source: own, manual 15 "Camera-relative positions")
public float camera_altitude() { return gCamera.position.y + gCamera.world_origin.y; }
// the light a fog bank blends towards: the sky's in the haze direction, the table's light times that ray's opacity
// source: own, manual 38 "Fog: the Weather's medium"
float3 fog_zone_radiance(float3 dir) {
    float3 h = zone_haze_direction(dir), light = fog_sky_radiance(h);
    if (gCamera.fog_sky_view == kNoSkyView) return light;
    return light * aerial_round_opacity(camera_altitude(), h.y, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy);
}
// source: own, manual 38 "The zones on the GPU"
public float3 camera_zone_position() { return float3(gCamera.position.x, camera_altitude(), gCamera.position.z); }
// the optical depth the camera's zones add to the medium over a view ray's first t metres (manual 38, "Weather zones")
// source: own, manual 38 "The zones on the GPU"
public float camera_zone_fog(float3 dir, float t) { return camera_zone_fog_from(gCamera.position.xyz, dir, t); }
float zones_fog(float3 from, float3 dir, float t) {
    // source: own, manual 38 "The zones on the GPU"
    if (gCamera.fog_mode != 4u || gCamera.fog_zone_count == 0u) return 0.0;
    CameraZones zones;
    return zone_fog_depth(zones, gCamera.fog_zone_base, gCamera.fog_heights.y, gCamera.fog_layer.xy, float3(from.x, from.y + gCamera.world_origin.y, from.z), dir, t);
}
// source: own, manual 38 "The zones on the GPU"
public float camera_zone_fog_from(float3 from, float3 dir, float t) {
    // without a cloud volume the shower the camera stands in is a haze about it
    float shower = gCamera.fog_mode != 4u ? 0.0 : asfloat(gCamera.rain_map.z) * min(t, asfloat(gCamera.rain_map.w));
    return shower + zones_fog(from, dir, t);
}
// the same for a ray to the sky: the camera's shower is in the veil before the clouds
public float camera_zone_fog_sky(float3 dir) {
    // source: own, manual 38 "The showers of a broken sky"
    return zones_fog(gCamera.position.xyz, dir, 1e30);
}
// what the camera's zones of less fog leave of the sky's haze over the zenith towards dir, `zone` their depth along it: the share an
// opaque where the ray leaves the last zone keeps of its in-scatter (1 where no zone thins it)
public float3 camera_zone_sky_keep(float3 dir, float zone) {
    // source: own, manual 38 "The zones on the GPU"
    if (zone >= 0.0) return float3(1.0, 1.0, 1.0);
    CameraZones zones;
    float t = zone_ray_extent(zones, camera_zone_position(), dir);
    return zone_haze_keep(aerial_transmittance(camera_altitude(), dir.y, t, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy), zone);
}
// the sky behind the zones' fog, `zone` their depth along dir: a fog bank hides the sky as it hides what stands behind it (a zone of
// less fog thins the sky's haze in the sky itself, camera_zone_sky_keep)
public float3 sky_through_zones(float3 radiance, float3 dir, float zone, float3 shafts = float3(1.0, 1.0, 1.0)) {
    // source: own, manual 38 "The zones on the GPU"
    if (zone <= 0.0) return radiance;
    float t = exp(-zone);
    return radiance * t + fog_zone_radiance(dir) * (1.0 - t) * shafts;
}

// the low profile writes no volume and carries no read of one
// source: own, manual 38 "Light shafts"
public bool camera_has_shafts() {
#if JAGE_PROFILE_LOW
    return false;
#else
    return gCamera.fog_mode == 4u && gCamera.fog_shafts_volume.x != kNoShafts;
#endif
}
#if JAGE_PROFILE_LOW
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_keep(float3 world_position, float t, float lost) { return float3(1.0, 1.0, 1.0); }
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_sky_keep(float2 pixel, float3 dir) { return float3(1.0, 1.0, 1.0); }
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_haze_keep(float3 dir, float t) { return float3(1.0, 1.0, 1.0); }
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_bank_keep(float3 dir) { return float3(1.0, 1.0, 1.0); }
#else
// what the sun's shadows leave of the in-scatter in front of a point t metres out, `lost` the ray's green extinction up to it (manual 38)
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_keep(float3 world_position, float t, float lost) {
    float4 clip = mul(gCamera.view_projection, float4(world_position, 1.0));
    if (clip.w <= 1e-5) return float3(1.0, 1.0, 1.0);
    float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    return shaft_keep(gCamera.fog_shafts_volume, gCamera.fog_shafts, gCamera.fog_shafts_grid, uv, t, lost);
}
// what the shafts leave of a fog bank's haze t metres out: its colour is the haze direction's, so is its shade
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_haze_keep(float3 dir, float t) {
    float3 h = zone_haze_direction(dir);
    float lost = 1.0 - aerial_transmittance(camera_altitude(), h.y, t, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy).g;
    return camera_shaft_keep(gCamera.position.xyz + h * t, t, lost);
}
// the same for the sky, whose bank ends where the ray leaves the last zone
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_bank_keep(float3 dir) {
    CameraZones zones;
    return camera_shaft_haze_keep(dir, zone_ray_extent(zones, camera_zone_position(), dir));
}
// the sky ray ends at the ground or at the volume's far end
// source: own, manual 38 "Light shafts"
public float3 camera_shaft_sky_keep(float2 pixel, float3 dir) {
    float lost = 1.0 - aerial_column(camera_altitude(), dir.y, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy).g;
    float end = dir.y < -1e-4 ? max(camera_altitude(), 0.0) / -dir.y : 1e30;
    return shaft_keep(gCamera.fog_shafts_volume, gCamera.fog_shafts, gCamera.fog_shafts_grid, pixel / gCamera.viewport.xy, end, lost);
}
#endif

// the lamps' light in the fog (manual 15) in front of a point and in front of the sky, exposed
#if JAGE_PROFILE_LOW
#define JAGE_FOG_LIT(c, p) (c)
#define JAGE_FOG_LIT_CAPPED(c, p, cap) (c)
// source: own, manual 15 "Lights in the fog"
public float3 camera_fog_lights(float3 world_position) { return float3(0.0, 0.0, 0.0); }
// source: own, manual 15 "Lights in the fog"
public float3 camera_fog_lights_behind(float2 pixel) { return float3(0.0, 0.0, 0.0); }
#else
// source: own, manual 15 "Lights in the fog"
public bool camera_has_fog_lights() { return gCamera.fog_shafts_volume.w != 0u; }
// source: own, manual 15 "Lights in the fog"
public float3 camera_fog_lights(float3 world_position) {
    if (!camera_has_fog_lights()) return float3(0.0, 0.0, 0.0);
    float4 clip = mul(gCamera.view_projection, float4(world_position, 1.0));
    if (clip.w <= 1e-5) return float3(0.0, 0.0, 0.0);
    float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    return fog_lights_at(gCamera.fog_shafts_volume.z, gCamera.fog_shafts_volume.y, gCamera.fog_shafts_volume.w, uv, length(world_position - gCamera.position.xyz));
}
// source: own, manual 15 "Lights in the fog"
public float3 camera_fog_lights_behind(float2 pixel) {
    if (!camera_has_fog_lights()) return float3(0.0, 0.0, 0.0);
    return fog_lights_at(gCamera.fog_shafts_volume.z, gCamera.fog_shafts_volume.y, gCamera.fog_shafts_volume.w, pixel / gCamera.viewport.xy, 1e30);
}
#define JAGE_FOG_LIT(c, p) ((c) + camera_fog_lights(p))
#define JAGE_FOG_LIT_CAPPED(c, p, cap) ((c) + camera_fog_lights(p) * saturate(cap))
#endif

// a blended surface's exposed colour behind the mist (manual 38), which the opaques take from its composite; `additive` adds no light
// source: own, manual 38 "Mist"
public float3 through_mist(float3 color, float3 world_position, bool additive) {
#if !JAGE_PROFILE_LOW
    if (gCamera.fog_shafts.w <= 0.0) return color;
    float4 clip = mul(gCamera.view_projection, float4(world_position, 1.0));
    if (clip.w <= 1e-5) return color;
    float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    float4 mist = mist_to(uint(gCamera.fog_shafts.w) - 1u, gCamera.fog_sky_sampler, uv, length(world_position - gCamera.position.xyz));
    return color * mist.a + (additive ? float3(0.0, 0.0, 0.0) : mist.rgb);
#else
    return color;
#endif
}

// The share of the main light that reaches the receiver through the fog layer.
// source: own, manual 38 "Cloud shadows"
public float fog_layer_light(float y) {
    if (gCamera.fog_mode != 4u || gCamera.fog_layer.z <= 0.0) return 1.0;
    return exp(-gCamera.fog_layer.z * exp(-max(y + gCamera.world_origin.y, 0.0) / gCamera.fog_layer.y));
}

// the Weather's medium in front of a point t metres out
// source: own, manual 38 "Fog: the Weather's medium"
Aerial camera_aerial(float from_y, float3 dir, float t) {
    return aerial(from_y + gCamera.world_origin.y, dir.y, t, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy);
}

// the main light at p over its colour: the fog layer between p and 2 m up, and the clouds' shadow over the weather's even dimming (manual 38)
#if JAGE_BINDLESS_SLOTS
public float main_light_through(float3 p) { return fog_layer_light(p.y); }  // source: own, manual 38 "Cloud shadows"
#else
// the map before a step of its middle, while the new one fades in (manual 38): its index and place, and the new one's share of the light
public bool cloud_map_fades() { return gCamera.cloud_shadow.z != 0u; }  // source: own, manual 38 "Cloud shadows"
public uint cloud_last_map() { return (gCamera.cloud_shadow.z & 0xFFFFu) - 1u; }  // source: own, manual 38 "Cloud shadows"
// source: own, manual 38 "Cloud shadows"
public float4 cloud_last_at() { return gCamera.cloud_shadow_map + float4(float2(int2(int(gCamera.cloud_shadow.w << 16), int(gCamera.cloud_shadow.w)) >> 16) * 0.125, 0.0, 0.0); }
public float cloud_new_share() { return float(gCamera.cloud_shadow.z >> 16) * (1.0 / 65535.0); }  // source: own, manual 38 "Cloud shadows"
// source: own, manual 38 "Cloud shadows"
public float cloud_shadow_light(float3 p) {
    if (gCamera.cloud_shadow.x == 0u) return 1.0;
    float3 at = float3(p.x, p.y + gCamera.world_origin.y, p.z);
    float light = cloud_transmission(gCamera.cloud_shadow.x - 1u, gCamera.cloud_shadow.y, gCamera.cloud_shadow_map, gCamera.cloud_shadow_sun.xyz, gCamera.cloud_shadow_shell, at);
    if (cloud_map_fades()) light = lerp(cloud_transmission(cloud_last_map(), gCamera.cloud_shadow.y, cloud_last_at(), gCamera.cloud_shadow_sun.xyz, gCamera.cloud_shadow_shell, at), light, cloud_new_share());
    return lerp(1.0, light * gCamera.cloud_shadow_sun.w, gCamera.cloud_shadow_shell.z);
}
public float main_light_through(float3 p) { return fog_layer_light(p.y) * cloud_shadow_light(p); }  // source: own, manual 38 "Cloud shadows"
#endif

// Weather medium transmittance, unexposed in-scatter and sky radiance along the ray from the camera to world_position, zones included
// source: own, manual 38 "Fog: the Weather's medium"
public void weather_fog_terms(float3 world_position, out float3 transmittance, out float3 inscatter, out float3 sky) {
    float3 from = fog_start(world_position);
    float3 d = world_position - from;
    float t = length(d);
    float3 dir = t > 1e-4 ? d / t : float3(0.0, 0.0, -1.0);
    Aerial a = camera_aerial(from.y, dir, t);
    sky = fog_sky_radiance(dir);
    float zone = camera_zone_fog_from(from, dir, t);
    bool shafts = camera_has_shafts();
    if (shafts) sky *= camera_shaft_keep(world_position, t, 1.0 - a.transmittance.g);
    if (zone == 0.0) {
        transmittance = a.transmittance;
        inscatter = sky * a.share;
        return;
    }
    if (zone >= 0.0) {
        float zt = exp(-zone);
        transmittance = a.transmittance * zt;
        float3 haze = fog_zone_radiance(dir);
        if (shafts) haze *= camera_shaft_haze_keep(dir, t);
        inscatter = sky * a.share * zt + haze * (1.0 - zt);
        return;
    }
    transmittance = min(a.transmittance * exp(-zone), float3(1.0, 1.0, 1.0));
    inscatter = sky * a.share * zone_haze_keep(a.transmittance, zone);
}

// Environment fog colour (unexposed) and visibility for modes 1 to 3, with linear height factor and HG sun in-scatter
// source: own, manual 15 "Environment"
public void environment_fog_terms(float view_depth, float3 world_position, out float3 fog_col, out float visible) {
    environment_fog_terms(fog_start(world_position), view_depth, world_position, fog_col, visible);
}
// source: sgi2006, henyey1941, own, manual 15 "Fog on surfaces"
public void environment_fog_terms(float3 from, float view_depth, float3 world_position, out float3 fog_col, out float visible) {
    float z = max(view_depth + dot(gCamera.view[2].xyz, from - gCamera.position.xyz) - gCamera.viewport.z, 0.0);
    visible = 1.0;
    if (gCamera.fog_mode == 1u) {
        visible = saturate(z * gCamera.fog_params.z + gCamera.fog_params.w);
        if (gCamera.fog_linear.x > 0.0) {
            float c = 1.0 - visible;
            float hf = clamp(exp(clamp(-(world_position.y - from.y) * gCamera.fog_linear.x, -10.0, 10.0)), 0.5, 1.5);
            visible = 1.0 - saturate(c * hf);
        }
    } else if (gCamera.fog_mode == 2u) {
        visible = saturate(exp2(-gCamera.fog_params.y * z));
    } else if (gCamera.fog_mode == 3u) {
        float factor = gCamera.fog_params.x * z;
        visible = saturate(exp2(-factor * factor));
    }
    fog_col = gCamera.fog_color.rgb;
    if (gCamera.fog_mode != 0u && gCamera.fog_linear.y > 0.0) {
        float3 d = world_position - gCamera.position.xyz;
        float dist = length(d);
        float3 view = dist > 1e-4 ? d / dist : float3(0.0, 0.0, -1.0);
        float mu = clamp(dot(view, gCamera.fog_sun_dir.xyz), -1.0, 1.0);
        float g = gCamera.fog_linear.z;
        float denom = max(1.0 + g * g - 2.0 * g * mu, 1e-4);
        float phase = saturate(pow(max(gCamera.fog_linear.w / denom, 0.0), 1.5));
        fog_col = lerp(fog_col, gCamera.fog_sun_color.rgb, phase);
    }
}

// fog mode 1 under the Environment's fog_display_mix: exposed colours are lerped in display (sRGB) encoding
// source: own, manual 15 "Display-encoded fog"
public bool fog_mixes_in_display() { return gCamera.fog_mode == 1u && gCamera.fog_sun_dir.w != 0.0; }
// source: w3c2026
public float3 fog_display_encode(float3 c) { float3 v = max(c, 0.0); return select(v > 0.0031308, 1.055 * pow(v, 1.0 / 2.4) - 0.055, 12.92 * v); }
// source: w3c2026
public float3 fog_display_decode(float3 c) { float3 v = max(c, 0.0); return select(v > 0.04045, pow((v + 0.055) / 1.055, 2.4), v / 12.92); }
// an exposed surface colour behind the exposed fog colour, `visible` of it left
// source: own, manual 15 "Display-encoded fog"
public float3 fog_lerp(float3 fog, float3 color, float visible) {
    if (fog_mixes_in_display()) return fog_display_decode(lerp(fog_display_encode(fog), fog_display_encode(color), visible));
    return lerp(fog, color, visible);
}

// mix_fog taken apart: the shown colour is color * keep + add, in display encoding where the fog mixes there
// source: own, manual 15 "Fog on surfaces"
public void fog_terms(float view_depth, float3 world_position, out float3 keep, out float3 add) {
    keep = float3(1.0, 1.0, 1.0);
    add = float3(0.0, 0.0, 0.0);
    if (gCamera.fog_mode == 0u) return;
    if (gCamera.fog_mode == 4u) {
        float3 sky;
        weather_fog_terms(world_position, keep, add, sky);
        add *= gCamera.position.w;
        return;
    }
    float3 col;
    float visible;
    environment_fog_terms(view_depth, world_position, col, visible);
    col *= gCamera.position.w;
    keep = float3(visible, visible, visible);
    add = (fog_mixes_in_display() ? fog_display_encode(col) : col) * (1.0 - visible);
}

// a fogged colour of the frame without its fog and the lamps' light in it; false where too little of the surface is left to tell
// source: own, manual 15 "Fog on surfaces"
public bool without_fog(inout float3 c, float view_depth, float3 world_position) {
    float3 keep, add;
    fog_terms(view_depth, world_position, keep, add);
    if (min(keep.x, min(keep.y, keep.z)) < 0.0625) return false;
    c = max(c - camera_fog_lights(world_position), 0.0);  // mix_fog adds it last
    if (fog_mixes_in_display()) c = fog_display_decode((fog_display_encode(c) - add) / keep);
    else c = (c - add) / keep;
    return true;
}

// fog_terms for a path that starts at a point of the scene; the shafts are the camera's and stay out
// source: own, manual 15 "Fog on surfaces"
public void fog_terms_from(float3 from, float3 dir, float t, out float3 keep, out float3 add) {
    if (gCamera.fog_mode != 4u) { fog_terms(t + gCamera.viewport.z, gCamera.position.xyz + dir * t, keep, add); return; }
    Aerial a = camera_aerial(from.y, dir, t);
    float zone = camera_zone_fog_from(from, dir, t);
    keep = a.transmittance;
    add = fog_sky_radiance(dir) * a.share * gCamera.position.w;
    if (zone > 0.0) {
        float through = exp(-zone);
        keep *= through;
        add = add * through + fog_zone_radiance(dir) * gCamera.position.w * (1.0 - through);
    } else if (zone < 0.0) {
        keep = min(keep * exp(-zone), float3(1.0, 1.0, 1.0));
        add *= zone_haze_keep(a.transmittance, zone);
    }
}

// Mode 4 integrates the weather medium and zones along the ray. Modes 1 to 3 use view depth.
public float3 mix_fog(float3 color, float view_depth, float3 world_position) {
    // source: own, manual 15 "Fog on surfaces"
    if (gCamera.fog_mode == 0u) return color;
    float3 from = fog_start(world_position);
    if (gCamera.fog_mode == 4u) {
        float3 d = world_position - from;
        float t = length(d);
        float3 dir = t > 1e-4 ? d / t : float3(0.0, 0.0, -1.0);
        Aerial a = camera_aerial(from.y, dir, t);
        float3 sky = fog_sky_radiance(dir) * gCamera.position.w;
        float zone = camera_zone_fog_from(from, dir, t);
        bool shafts = camera_has_shafts();
        if (shafts) sky *= camera_shaft_keep(world_position, t, 1.0 - a.transmittance.g);
        if (zone == 0.0) return JAGE_FOG_LIT((color * a.transmittance + sky * a.share), world_position);
        float3 haze = fog_zone_radiance(dir) * gCamera.position.w;
        if (shafts) haze *= camera_shaft_haze_keep(dir, t);
        return JAGE_FOG_LIT((through_zones(color, sky, a.transmittance, a.share, zone, haze)), world_position);
    }
    float3 fog_col;
    float visible;
    environment_fog_terms(from, view_depth, world_position, fog_col, visible);
    return JAGE_FOG_LIT((fog_lerp(fog_col * gCamera.position.w, color, visible)), world_position);
}

// source: own, manual 15 "Fog on surfaces"
public float3 mix_fog(float3 color, float view_depth, float3 world_position, float fog_max) {
    if (gCamera.fog_mode == 0u) return color;
    float3 from = fog_start(world_position);
    if (gCamera.fog_mode == 4u) {
        float3 d = world_position - from;
        float t = length(d);
        float3 dir = t > 1e-4 ? d / t : float3(0.0, 0.0, -1.0);
        Aerial a = camera_aerial(from.y, dir, t);
        float3 sky = fog_sky_radiance(dir) * gCamera.position.w;
        float zone = camera_zone_fog_from(from, dir, t);
        bool shafts = camera_has_shafts();
        if (shafts) sky *= camera_shaft_keep(world_position, t, 1.0 - a.transmittance.g);
        if (fog_max >= 1.0) {
            if (zone == 0.0) return JAGE_FOG_LIT_CAPPED((color * a.transmittance + sky * a.share), world_position, fog_max);
            float3 whole = fog_zone_radiance(dir) * gCamera.position.w;
            if (shafts) whole *= camera_shaft_haze_keep(dir, t);
            return JAGE_FOG_LIT_CAPPED((through_zones(color, sky, a.transmittance, a.share, zone, whole)), world_position, fog_max);
        }
        float3 trans = a.transmittance;
        float3 inscatter = sky * a.share;
        if (zone > 0.0) {
            float zt = exp(-zone);
            float3 haze = fog_zone_radiance(dir) * gCamera.position.w;
            if (shafts) haze *= camera_shaft_haze_keep(dir, t);
            trans = trans * zt;
            inscatter = inscatter * zt + haze * (1.0 - zt);
        } else if (zone < 0.0) {
            trans = min(trans * exp(-zone), float3(1.0, 1.0, 1.0));
            inscatter = inscatter * zone_haze_keep(a.transmittance, zone);
        }
        float cap = saturate(fog_max);
        float3 amount = float3(1.0, 1.0, 1.0) - trans;
        float3 keep = max(trans, float3(1.0 - cap, 1.0 - cap, 1.0 - cap));
        float3 scale = float3(
            amount.x > cap ? cap / amount.x : 1.0,
            amount.y > cap ? cap / amount.y : 1.0,
            amount.z > cap ? cap / amount.z : 1.0);
        return JAGE_FOG_LIT_CAPPED((color * keep + inscatter * scale), world_position, fog_max);
    }
    float3 fog_col;
    float visible;
    environment_fog_terms(from, view_depth, world_position, fog_col, visible);
    float keep = fog_max >= 1.0 ? visible : max(visible, 1.0 - saturate(fog_max));
    return JAGE_FOG_LIT_CAPPED((fog_lerp(fog_col * gCamera.position.w, color, keep)), world_position, fog_max);
}

// Additive blends fade toward black in fog instead of adding the fog colour onto the scene behind.
// source: own, manual 15 "Fog on surfaces"
public float3 mix_fog_additive(float3 color, float view_depth, float3 world_position) {
    if (gCamera.fog_mode == 0u) return color;
    if (gCamera.fog_mode == 4u) {
        float3 trans, inscatter, sky;
        weather_fog_terms(world_position, trans, inscatter, sky);
        return color * trans;
    }
    float3 fog_col;
    float visible;
    environment_fog_terms(view_depth, world_position, fog_col, visible);
    if (fog_mixes_in_display()) return fog_display_decode(fog_display_encode(color) * visible);
    return color * visible;
}

// source: own, manual 15 "Fog on surfaces"
public float3 mix_fog_additive(float3 color, float view_depth, float3 world_position, float fog_max) {
    if (gCamera.fog_mode == 0u) return color;
    float cap = saturate(fog_max);
    if (gCamera.fog_mode == 4u) {
        float3 trans, inscatter, sky;
        weather_fog_terms(world_position, trans, inscatter, sky);
        float3 keep = fog_max >= 1.0 ? trans : max(trans, float3(1.0 - cap, 1.0 - cap, 1.0 - cap));
        return color * keep;
    }
    float3 fog_col;
    float visible;
    environment_fog_terms(view_depth, world_position, fog_col, visible);
    float keep = fog_max >= 1.0 ? visible : max(visible, 1.0 - cap);
    if (fog_mixes_in_display()) return fog_display_decode(fog_display_encode(color) * keep);
    return color * keep;
}

#if JAGE_SHADOW_PENUMBRA
// Rotated grid over two shadow texels, shared by built-in and graph cutouts.
// source: own, manual 15 "Cutouts in a soft sun shadow"
public float2 sun_cutout_offset(uint tap) {
    float2 axis = tap < 2u ? float2(0.75, 0.25) : float2(0.25, -0.75);
    return (tap & 1u) == 0u ? -axis : axis;
}

// source: own, manual 15 "Cutouts in a soft sun shadow"
public bool sun_cutout_kept(float2 pixel, uint phase, float2 bounds, bool half_mip) {
    bool keep = ((uint(pixel.x) ^ uint(pixel.y) ^ phase) & 1u) != 0u;
    if (half_mip) return keep;
    return (keep ? bounds.y : bounds.x) >= 0.0;
}

// Both roundings of half coverage in an eight-bit mip represent the same split.
// source: own, manual 15 "Cutouts in a soft sun shadow"
public bool sun_half_mip(float alpha, float cutoff) {
    return abs(alpha - 0.5) <= 0.5 / 255.0 + 1e-5 && abs(cutoff - 0.5) < 1e-5;
}
#endif

// Shadow atlas colour output: R32Float writes depth; R16Float adds one half-ULP against self-shadowing; RGBA8Unorm packs 24-bit depth.
// source: own, manual 15 "Shared shader records"
public float4 pack_shadow_depth(float d) {
#ifdef JAGE_SHADOW_PACKED
    uint v = min(uint(round(saturate(d) * 16777215.0)), 16777215u);
    return float4(float((v >> 16u) & 255u) / 255.0, float((v >> 8u) & 255u) / 255.0, float(v & 255u) / 255.0, 1.0);
#elif defined(JAGE_SHADOW_HALF)
    return float4(min(d + 0.0005, 1.0), 0.0, 0.0, 1.0);
#else
    return float4(d, 0.0, 0.0, 1.0);
#endif
}

#ifdef JAGE_COVERED_INPUTS
// One infinite or undefined sample would take its pixel with it in the resolve. By the bits, which no float rule of a target touches; every finite light passes as it is.
// source: own, manual 15 "Specular anti-aliasing"
public float3 finite_sample(float3 c) {
    uint3 bits = asuint(c), size = bits & 0x7FFFFFFFu;
    float3 beyond = select(bits <= 0x7F800000u, float3(65504.0), float3(0.0));  // infinite light the most a target holds, less than nothing and no number none
    return select(size >= asuint(65504.0), beyond, c);
}
#endif
// Forward LDR display transform (scene.hdr off): exposure is already in `c`, applied before writing RGBA8Srgb.
// source: hable2010, own, manual 15 "Shared shader records"
public float3 ldr_display_transform(float3 c) {
#ifdef JAGE_SCENE_LDR
    c = max(c, 0.0);
    uint mode = gCamera.shadow_last.z;
    if (mode == 1u) c = neutral_tonemap(c);
    else if (mode == 2u) c = aces_tonemap(srgb_to_aces(c));
    else if (mode == 3u) c = filmic_tonemap(c, float4(0.15, 0.50, 0.10, 0.20), float4(0.02, 0.30, 11.2, 2.0));
    else if (mode == 4u) c = agx_tonemap(c);
    return saturate(c);
#elif defined(JAGE_COVERED_INPUTS)
    return finite_sample(light_within(c, kMostLight));
#else
    return light_within(c, kMostLight);
#endif
}

// A forward colour as written: exposed and fogged; a Multiply blend's colour stays a factor on the exposed scene, so the frame scales once.
#ifdef JAGE_COVERED_INPUTS
public float3 blend_output(float3 shown, uint flags) { return (flags & kFlagAlphaModulate) != 0u ? finite_sample(shown / gCamera.position.w) : ldr_display_transform(shown); }  // source: own, manual 15 "Specular anti-aliasing"
#else
// source: own, manual 15 "Shared shader records"
public float3 blend_output(float3 shown, uint flags) { return (flags & kFlagAlphaModulate) != 0u ? shown / gCamera.position.w : ldr_display_transform(shown); }
#endif
// source: own, manual 15 "Shared shader records"
public float3 unlit_output(float3 color, float view_depth, float3 world_position, uint flags) { return blend_output(mix_fog(color * gCamera.position.w, view_depth, world_position), flags); }
