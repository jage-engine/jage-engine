// Far-field proxies (manual 15, "Far-field proxies"): a cell's merged mesh with its material in the vertices, lit as Lit.
// WGSL's units hold the material's textures and the passes' reads not bound by name (manual 07, "Pass textures")
#define JAGE_SLOTS_2D_WGSL 10
import bindless;
import derivatives;
import common;
import scene_clipmap_lookup;
import lighting;
#ifdef JAGE_SNOW
import snow;
#endif
#ifdef JAGE_WET
import wet;
#endif
#include "instance_id.slang"
#include "records_ops.slang"
#include "covered_inputs.slang"

// DrawPush of lit.slang
struct HlodPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint pad2; };
ConstantBuffer<HlodPush> gPush;

#if JAGE_PROFILE_LOW
ConstantBuffer<Material> gMaterial;
// source: own, manual 15 "Far-field proxies"
Material hlod_material() { return gMaterial; }
#else
// source: own, manual 15 "Far-field proxies"
Material hlod_material() { return material_at(gPush.material); }
#endif

// LitVariant bits the proxy takes (lit.slang)
static const uint kLitShadows = 1u << 12;
static const uint kLitReflections = 1u << 13;
static const uint kLitLodFade = 1u << 16;
static const uint kLitDebug = 1u << 17;
static const uint kLitProbeBlend = 1u << 18;
static const uint kLitReduced = 1u << 20;
static const uint kLitShVertex = 1u << 21;
static const uint kLitVertexLights = 1u << 23;
static const uint kLitPcf0 = 1u << 24;
static const uint kLitPcf1 = 1u << 25;

// source: khronos-data-format
float hlod_srgb_decode(float c) { float lo = c / 12.92; float hi = pow(abs((c + 0.055) / 1.055), 2.4); return c <= 0.04045 ? lo : hi; }

// The vertex: COLOR0 the sRGB base colour, TEXCOORD0 metallic and smoothness, TANGENT the linear emission and the occlusion
struct HlodVOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    IF_COVERED(centroid float3 covered_position : TEXCOORD9;)  // the position inside the covered part, for the lookups of light and shadow
    COVERED_INPUT float3 normal : NORMAL;
    COVERED_INPUT float3 base : COLOR0;
    COVERED_INPUT float3 surface : TEXCOORD1;   // metallic, smoothness, occlusion
    COVERED_INPUT float3 emission : TEXCOORD2;
    nointerpolation uint4 instance : TEXCOORD3;  // the instance's flags, layers and LOD fade (bits), w bit 0: its material takes the lying snow, bit 1: the rain
    float4 clip_prev : TEXCOORD4;
    COVERED_INPUT float4 cell_bounce : TEXCOORD8;
    COVERED_INPUT float3 vertex_sh : TEXCOORD5;
    COVERED_INPUT float3 vertex_lights : TEXCOORD6;
    float4 clip_now : TEXCOORD7;  // the projected position, for the motion
};

// source: own, manual 15 "Far-field proxies"
[shader("vertex")]
HlodVOut vsHlod<let V : uint>(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    HlodVOut o;
    float4 world = mul(inst.world, float4(position, 1.0));
    o.world_position = world.xyz;
    IF_COVERED(o.covered_position = world.xyz;)
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(position, 1.0)));
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    o.base = float3(hlod_srgb_decode(color.r), hlod_srgb_decode(color.g), hlod_srgb_decode(color.b));
    o.surface = float3(uv0.x, uv0.y, tangent.w);
    o.emission = tangent.xyz;
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), ((uint(color.a * 255.0 + 0.5) >> 7u) & 1u) | ((uint(color.a * 255.0 + 0.5) >> 2u) & 2u));
    o.cell_bounce = (V & kLitShVertex) != 0u ? vertex_bounce(o.world_position, o.normal) : float4(0.0);
    o.vertex_sh = (V & kLitShVertex) != 0u ? sample_sh(o.normal) : float3(0.0, 0.0, 0.0);
    o.vertex_lights = (V & kLitVertexLights) != 0u ? vertex_lighting(o.world_position, o.normal, o.position, inst.layers) : float3(0.0, 0.0, 0.0);
    return o;
}

#define HLOD_KERNEL(V) ((V & kLitPcf0) != 0u ? 0 : (V & kLitPcf1) != 0u ? 1 : -1)

struct HlodOut {
    float4 color : SV_Target0;
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    uint samples : SV_Coverage;
#endif
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
};

// source: own, manual 15 "Far-field proxies"
[shader("fragment")]
HlodOut fsHlod<let V : uint>(HlodVOut i) {
    Material m = hlod_material();
    float2 pixel = i.position.xy;
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    const uint kept = lod_fade_samples(pixel, asfloat(i.instance.z), gCamera.jitter.z, gCamera.sun_visibility.w);
#else
    if ((V & kLitLodFade) != 0u) lod_fade_clip(pixel, asfloat(i.instance.z), gCamera.jitter.z);
#endif
    uint inst_flags = i.instance.x, layers = i.instance.y;
    Surface s;
    s.position = i.COVERED_POSITION;
    s.normal = normalize(i.normal);
    s.geometric_normal = s.vertex_normal = s.normal;
    s.view = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - i.world_position);
#ifdef JAGE_SNOW
    // the lying snow (manual 38, "Lying snow") on what the proxy's vertices hold
    SnowCover snow = snow_on(i.world_position, s.vertex_normal, s.normal, saturate(i.surface.z), float(i.instance.w & 1u));
    i.base = snow_over(i.base, kSnowColour, snow.cover);
    i.surface = float3(saturate(i.surface.x) * (1.0 - snow.cover), snow_over(saturate(i.surface.y), kSnowSmoothness, snow.cover), snow_over(saturate(i.surface.z), snow.occlusion, snow.cover));
    i.emission *= 1.0 - snow.cover;
    s.normal = snow.normal;
#endif
#ifdef JAGE_WET
    // the rain's film and puddles (manual 38), as the near surfaces show them
#ifdef JAGE_SNOW
    const float wet_share = float(i.instance.w >> 1u) * (1.0 - snow.cover);
#else
    const float wet_share = float(i.instance.w >> 1u);
#endif
    float wet_smooth = saturate(i.surface.y);
    WetSurface wet = wet_surface(i.base, wet_smooth, s.normal, saturate(i.surface.x), saturate(i.surface.z), i.world_position, s.vertex_normal, ddx(i.world_position.xz), ddy(i.world_position.xz), -1.0, wet_share, true);
    i.surface.y = wet_smooth;
#endif
    init_brdf(s, i.base, saturate(i.surface.x), float3(0.0, 0.0, 0.0), saturate(i.surface.y), false);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    specular_aa(s, s.vertex_normal);
    s.occlusion = saturate(i.surface.z);
    s.receive_shadows = (V & kLitShadows) != 0u && (inst_flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    float view_depth = -mul(gCamera.view, float4(i.world_position, 1.0)).z;
    take_sun_visibility(s, pixel, view_depth);
    if (gPush.ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, pixel, s, view_depth));
#ifdef JAGE_WET
    wet_over(s, wet);
#endif
    uint probe = (inst_flags >> 8u) & 0xFFu;
    HlodOut r;
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    r.samples = kept;
#endif
#ifdef JAGE_FORWARD_MOTION
    r.velocity = motion_out(i.clip_now, i.clip_prev, 0.0);
    r.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    r.depth = view_depth;
#endif
    if ((V & kLitDebug) != 0u) {
        r.color = gCamera.debug_view == 12u ? float4(hlod_cell_color(i.world_position), 1.0) : debug_color(s, pixel, view_depth, probe, debug_lod(gPush.pad1, inst_flags, pixel), -1.0, layers);
        return r;
    }
    float3 lit;
    float3 gi;
    if ((V & kLitReduced) != 0u) {
        bool shadows = s.receive_shadows != 0u;
        bool have_main_shadow;
        float main_shadow;
        lit = shade_main_light<false, (V & kLitShadows) != 0u, HLOD_KERNEL(V)>(s, pixel, view_depth, layers, shadows, have_main_shadow, main_shadow);
        if ((V & kLitVertexLights) == 0u) lit += shade_additional_lights<(V & kLitShadows) != 0u, HLOD_KERNEL(V)>(s, pixel, view_depth, layers, shadows, have_main_shadow, main_shadow);
        if ((V & kLitVertexLights) != 0u) lit += i.vertex_lights * s.diffuse;
        float3 baked = (V & kLitShVertex) != 0u ? i.vertex_sh : sample_sh(ambient_normal(s));
        gi = global_illumination_reduced<(V & kLitReflections) != 0u, false, (V & kLitProbeBlend) != 0u>(s, m.flags, pixel, view_depth, probe, baked, i.cell_bounce);
    } else {
        lit = shade_clustered(s, pixel, view_depth, layers);
        gi = global_illumination(s, m.flags, pixel, view_depth, probe);
    }
    // Lit's order: the lighting, the global illumination and the emission, times the exposure
    float3 color = (lit + gi + i.emission) * gCamera.position.w;
    r.color = float4(ldr_display_transform(mix_fog(color, view_depth, i.world_position)), 1.0);
    return r;
}

// The depth-normals prepass: the vertex normal and the linear depth
struct HlodDepthNormalsOut {
    float4 normal : SV_Target0; float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;
#endif
    PREPASS_PLANE_TARGET
};
// source: own, manual 15 "Far-field proxies"
[shader("fragment")]
HlodDepthNormalsOut fsHlodDepthNormals<let V : uint>(HlodVOut i) {
    if ((V & kLitLodFade) != 0u) lod_fade_clip(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z);
    HlodDepthNormalsOut o;
    o.normal = float4(normalize(i.normal), 1.0);
    if (prepass_marks()) o.normal.a = prepass_mark(1.0 - saturate(i.surface.y), kMarkFogged);
    o.depth = -mul(gCamera.view, float4(i.world_position, 1.0)).z;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(i.instance.y);
#endif
    prepass_plane_out(o, normalize(i.normal));
    return o;
}
