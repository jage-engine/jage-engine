// The Lit family in one body: Lit, Complex Lit, Simple Lit, Baked Lit, Unlit, Toon, Flat by material flags (manual 15).
// the GL device's texture units by type: the decal buffers are one array (manual 07, "Texture slots")
#ifndef JAGE_SLOTS_2D
#define JAGE_SLOTS_2D 13
#define JAGE_SLOTS_ARRAY 1
#define JAGE_SLOTS_CUBE 0
#endif
// WGSL's units hold the material's textures and the passes' reads not bound by name (manual 07, "Pass textures")
#ifndef JAGE_SLOTS_2D_WGSL
#define JAGE_SLOTS_2D_WGSL 9
#endif
import bindless;
import derivatives;
import common;
import scene_clipmap_lookup;
import lighting;
import sample_share;
import stochastic;
import skin;
import shore_surf;
#if !JAGE_PROFILE_LOW
import water_under;
#endif
#ifdef JAGE_SNOW
import snow;
#endif
#ifdef JAGE_WET
import wet;
#endif
#include "instance_id.slang"
#include "bindless_ops.slang"
#include "records_ops.slang"
#include "covered_inputs.slang"

// ssao, depth, opaque: bindless indices of the ambient occlusion texture and the camera copies, 0xFFFFFFFF when absent
struct DrawPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint pad2; };
ConstantBuffer<DrawPush> gPush;

// The draw's material record: the low profile reads a per-draw constant buffer, the others the storage buffer.
#if JAGE_PROFILE_LOW
ConstantBuffer<Material> gMaterial;
// source: own, manual 15 "Lit and Complex Lit"
Material lit_material() { return gMaterial; }
#else
// source: own, manual 15 "Lit and Complex Lit"
Material lit_material() { return material_at(gPush.material); }
#endif

// The variant bits (LitVariant in gpu.hpp). Feature bits: a path the material can take.
static const uint kLitNormalMap = 1u << 0;     // _NORMALMAP: the bump map or the detail normal map
static const uint kLitDetail = 1u << 1;        // _DETAIL_MULX2, _DETAIL_SCALED
static const uint kLitParallax = 1u << 2;      // _PARALLAXMAP
static const uint kLitClearCoat = 1u << 3;     // _CLEARCOAT
static const uint kLitEmission = 1u << 4;      // _EMISSION: a non-zero emission colour
static const uint kLitAlphaClip = 1u << 5;     // _ALPHATEST_ON
static const uint kLitStylised = 1u << 6;      // Toon ramp, Flat shading, the outline pass
static const uint kLitPbr = 1u << 7;           // Lit, Complex Lit
static const uint kLitSimple = 1u << 8;        // Simple Lit
static const uint kLitBaked = 1u << 9;         // Baked Lit
static const uint kLitUnlit = 1u << 10;        // Unlit
static const uint kLitMaps = 1u << 11;         // _METALLICSPECGLOSSMAP, _OCCLUSIONMAP
static const uint kLitShadows = 1u << 12;      // receives shadows (_RECEIVE_SHADOWS_OFF clears it)
static const uint kLitReflections = 1u << 13;  // environment reflections (_ENVIRONMENTREFLECTIONS_OFF clears it)
static const uint kLitStochastic = 1u << 14;   // _Stochastic: the maps read through two Voronoi cells (stochastic.slang); outside every path
static const uint kLitSkin = 1u << 15;         // skin shading: diffusion lookup, transmission and two-lobe specular (skin.slang); outside every path
// Frame bits: what the renderer has on for the draw
static const uint kLitLodFade = 1u << 16;      // LOD_FADE_CROSSFADE: a bucket of cross-fading instances
static const uint kLitDebug = 1u << 17;        // a debug view
static const uint kLitProbeBlend = 1u << 18;   // _REFLECTION_PROBE_BLENDING: the frame blends reflection probes
static const uint kLitDBuffer = 1u << 19;      // the frame's decals in the decal buffers (decal.slang)
// Mode bits: the specialised variants' forms (zero in the desktop entries)
static const uint kLitReduced = 1u << 20;      // the reduced lighting: main light split from the cluster loop, shadow kernel of the record, selected reflection source
static const uint kLitShVertex = 1u << 21;     // EVALUATE_SH_VERTEX: the ambient probe per vertex
static const uint kLitShMixed = 1u << 22;      // EVALUATE_SH_MIXED: L2 per vertex, L0 and L1 per pixel
static const uint kLitVertexLights = 1u << 23; // the cluster's other lights per vertex
static const uint kLitPcf0 = 1u << 24;         // shadow filter 0 (hard, one 2x2 block), fixed at compile time
static const uint kLitPcf1 = 1u << 25;         // shadow filter 1 (low, four 2x2 blocks), fixed at compile time
static const uint kLitSkinSplit = 1u << 27;    // screen-space skin pass: split diffuse target and prepass slot in normal.a
static const uint kLitShore = 1u << 28;        // the camera has a shore field: the swash on the ground (shore_surf.slang)
// the every-path entries: every feature and frame path but the debug views, the per-pixel forms
static const uint kLitEveryPath = 0x3FFFu | kLitLodFade | kLitProbeBlend | kLitDBuffer | kLitShore;
// The full lighting's form: the suns' shadows apart from the cluster's loop and the indirect light the variant's bits name. The slots and low profiles inline every call and keep one search in one loop.
#if JAGE_BINDLESS_SLOTS || JAGE_PROFILE_LOW
static const bool kLitSunsApart = false;
#else
static const bool kLitSunsApart = true;
#endif
#ifndef JAGE_DEBUG_GROUP
#define JAGE_DEBUG_GROUP 0
#endif

struct VSOut {
    float4 position : SV_Position;
    COVERED_INPUT float3 world_position : TEXCOORD0;
    COVERED_INPUT float3 normal : NORMAL;
    COVERED_INPUT float4 tangent : TANGENT;
    float2 uv : TEXCOORD1;
    COVERED_INPUT float4 color : COLOR0;
    nointerpolation uint4 instance : TEXCOORD2;
    nointerpolation uint ambient : TEXCOORD9;
    float4 clip_now : TEXCOORD3;
    float4 clip_prev : TEXCOORD4;
    float view_depth : TEXCOORD5;
    IF_COVERED(float3 world_centre : TEXCOORD6;)  // the position at the pixel's centre, for its derivatives
};

// Interpolants of the specialised variants: no view depth, the tangent only with a normal or parallax map
struct LitVOut {
    float4 position : SV_Position;
    COVERED_INPUT float3 world_position : TEXCOORD0;
    COVERED_INPUT float3 normal : NORMAL;
    COVERED_INPUT float4 tangent : TANGENT;
    float2 uv : TEXCOORD1;
    COVERED_INPUT float4 color : COLOR0;
    nointerpolation uint ambient : TEXCOORD9;
    nointerpolation uint4 instance : TEXCOORD2;  // the instance's flags, layers, LOD fade and user value (bits): flat, no per-pixel record load
    float4 clip_prev : TEXCOORD3;
    COVERED_INPUT float4 cell_bounce : TEXCOORD7;
    COVERED_INPUT float3 vertex_sh : TEXCOORD4;      // EVALUATE_SH_VERTEX: the ambient probe; EVALUATE_SH_MIXED: its L2 band
    COVERED_INPUT float3 vertex_lights : TEXCOORD5;  // the additional lights per vertex
    float4 clip_now : TEXCOORD6;       // the projected position, for the motion
    IF_COVERED(float3 world_centre : TEXCOORD8;)   // the position at the pixel's centre, for its derivatives
};

// What the shading reads of a fragment, from either entry set
struct LitFrag {
    float2 pixel;
    float3 world_position;
    IF_COVERED(float3 world_centre;)  // the position at the pixel's centre: derivatives are taken of this one
    float3 normal;
    float4 tangent;
    float2 uv;
    float4 color;
    uint ambient;
    uint inst_flags;   // Instance::flags: the outline pass, the reflection probe
    uint inst_layers;  // Instance::layers
    float lod_fade;    // Instance::lod_fade
    uint user_value;   // Instance::bounds_max.w bits (RendererUserValue)
#if defined(JAGE_GI_BOUNCE)
    float4 cell_bounce;
#endif
    float3 vertex_sh;
    float3 vertex_lights;
    float4 splat;      // Lit/GroundSplat: the layer weights (TEXCOORD3)
    float2 ground_uv;  // Lit/GroundSplat: uv channel 0 as the game wrote it (world metres)
};

// Targets: lit colour, screen-space velocity (uv per frame), linear view depth.
struct FSOut {
#if defined(JAGE_LIT_CUTOUT) && !JAGE_BINDLESS_SLOTS
    uint samples : SV_Coverage;
#endif
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    float depth : SV_Target2;
#ifdef JAGE_FORWARD_SKIN
    float4 skin_diffuse : SV_Target3;
    float4 skin_coverage : SV_Target4;
#endif
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#ifdef JAGE_FORWARD_SKIN
    float4 skin_diffuse : SV_Target2;
    float4 skin_coverage : SV_Target3;
#endif
#elif defined(JAGE_FORWARD_SKIN)
    float4 skin_diffuse : SV_Target1;
    float4 skin_coverage : SV_Target2;
#endif
};
#ifdef JAGE_FORWARD_SKIN
static float3 gSkinDiffuseOut;
static float3 gSkinAlbedoOut;
#endif

// _BaseMap_ST counts v from the bottom: tiling and offset apply to 1 - v, JAGE's uv runs top down
// source: unity2026-lit-inspector, own, manual 15 "Lit and Complex Lit"
float2 base_uv(float2 uv, float4 st) {
    float2 tiled = float2(uv.x, 1.0 - uv.y) * st.xy + st.zw;
    return float2(tiled.x, 1.0 - tiled.y);
}
// v of uv channel 0 back from base_uv's tiled v
// Invert the vertical scale and offset. source: own, manual 07 "Shader arithmetic"
float untiled_v(float v, float4 st) { return st.y != 0.0 ? 1.0 - ((1.0 - v) - st.w) / st.y : v; }

// the vertex transform both entry sets share; `prev` the clip position of last frame's transform
// source: cmu2024, own, manual 15 "Lit and Complex Lit"
float4 lit_vertex(Instance inst, Material m, bool stylised, float3 position, float3 normal, out float3 world_position, out float4 prev) {
    float3 p = position;
    if (stylised && m.stylised.y > 0.0 && (inst.flags & 2) != 0) p += normal * m.stylised.y;  // outline pass: inverted hull
    float4 world = mul(inst.world, float4(p, 1.0));
    float4 before = mul(inst.prev_world, float4(p, 1.0));
    if (m.wind.x > 0.0) {
        float3 pivot = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz;
        float2 gust = wind_sway_gust(m.wind, pivot);
        world.xyz += wind_sway(m.wind, gCamera.wind, gCamera.clock, pivot + gCamera.world_origin.xyz, p.y, gust.x);
        before.xyz += wind_sway(m.wind, gCamera.prev_wind, gCamera.prev_clock, mul(inst.prev_world, float4(0.0, 0.0, 0.0, 1.0)).xyz + gCamera.world_origin.xyz, p.y, gust.y);
    }
    world_position = world.xyz;
    prev = mul(gCamera.prev_view_projection, before);
    return mul(gCamera.view_projection, world);
}

// source: own, manual 15 "Lit and Complex Lit"
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = lit_material();
    VSOut o;
    float3 world;
    o.position = lit_vertex(inst, m, true, position, normal, world, o.clip_prev);
    o.clip_now = o.position;
    o.view_depth = -mul(gCamera.view, float4(world, 1.0)).z;
    o.world_position = world;
    IF_COVERED(o.world_centre = world;)
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    float t_sign = (inst.flags & kInstanceNegativeDet) != 0u ? -tangent.w : tangent.w;
    o.tangent = float4(normalize(mul((float3x3)inst.world, tangent.xyz)), t_sign);
    o.uv = base_uv(uv0, m.tiling_offset);
    o.color = instance_color(inst, color);
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), asuint(inst.bounds_max.w));
    o.ambient = inst.ambient;
    return o;
}

// source: own, manual 15 "Lit and Complex Lit"
[shader("vertex")]
LitVOut vsLit<let V : uint>(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = lit_material();
    LitVOut o;
    float3 world;
    o.position = lit_vertex(inst, m, (V & kLitStylised) != 0u, position, normal, world, o.clip_prev);
    o.clip_now = o.position;
    o.world_position = world;
    IF_COVERED(o.world_centre = world;)
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    float t_sign = (inst.flags & kInstanceNegativeDet) != 0u ? -tangent.w : tangent.w;
    o.tangent = (V & (kLitNormalMap | kLitParallax)) != 0u ? float4(normalize(mul((float3x3)inst.world, tangent.xyz)), t_sign) : float4(0.0, 0.0, 0.0, 0.0);
    o.uv = base_uv(uv0, m.tiling_offset);
    o.color = instance_color(inst, color);
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), asuint(inst.bounds_max.w));
    // The ambient term with the vertex normal (a normal map does not reach it)
    o.cell_bounce = (V & kLitShVertex) != 0u ? vertex_bounce(o.world_position, o.normal) : float4(0.0);
    o.ambient = inst.ambient;
    if ((V & kLitShVertex) != 0u) o.vertex_sh = inst.ambient == 0u ? sample_sh(o.normal) : local_ambient(inst.ambient, o.normal).rgb;
    else o.vertex_sh = (V & kLitShMixed) != 0u ? sample_sh_l2(o.normal) : float3(0.0, 0.0, 0.0);
    o.vertex_lights = (V & kLitVertexLights) != 0u ? vertex_lighting(world, o.normal, o.position, inst.layers) : float3(0.0, 0.0, 0.0);
    return o;
}

// source: own, manual 15 "Local ambient records"
float4 frag_bounce(LitFrag i) {
#if defined(JAGE_GI_BOUNCE)
    return i.cell_bounce;
#else
    return 0.0;
#endif
}
// source: own, manual 15 "Lit and Complex Lit"
LitFrag frag_of(VSOut i) {
    LitFrag f;
    f.pixel = i.position.xy; f.world_position = i.world_position; IF_COVERED(f.world_centre = i.world_centre;) f.normal = i.normal; f.tangent = i.tangent; f.uv = i.uv; f.color = i.color;
    f.ambient = i.ambient;
    f.inst_flags = i.instance.x; f.inst_layers = i.instance.y; f.lod_fade = asfloat(i.instance.z); f.user_value = i.instance.w;
#if defined(JAGE_GI_BOUNCE)
    f.cell_bounce = 0.0;
#endif
    f.vertex_sh = float3(0.0, 0.0, 0.0); f.vertex_lights = float3(0.0, 0.0, 0.0);
    f.splat = float4(0.0, 0.0, 0.0, 0.0); f.ground_uv = float2(0.0, 0.0);
    return f;
}
// source: own, manual 15 "Lit and Complex Lit"
LitFrag frag_of(LitVOut i) {
    LitFrag f;
    f.pixel = i.position.xy; f.world_position = i.world_position; IF_COVERED(f.world_centre = i.world_centre;) f.normal = i.normal; f.tangent = i.tangent; f.uv = i.uv; f.color = i.color;
    f.ambient = i.ambient;
    f.inst_flags = i.instance.x; f.inst_layers = i.instance.y; f.lod_fade = asfloat(i.instance.z); f.user_value = i.instance.w;
#if defined(JAGE_GI_BOUNCE)
    f.cell_bounce = i.cell_bounce;
#endif
    f.vertex_sh = i.vertex_sh; f.vertex_lights = i.vertex_lights;
    f.splat = float4(0.0, 0.0, 0.0, 0.0); f.ground_uv = float2(0.0, 0.0);
    return f;
}

// a two-channel normal texel: x from alpha times red, y from green, slope scaled, z from unit length
// source: own, manual 15 "Rules a picture depends on"
float3 unpack_normal(float4 packed, float scale) {
    float2 slope = float2(packed.a * packed.r * 2.0 - 1.0, packed.g * 2.0 - 1.0) * scale;
    return float3(slope, max(1e-16, sqrt(1.0 - saturate(dot(slope, slope)))));
}

// The stochastic variant's two cells of the pixel, found once by surface_inputs
static StochasticCells gLitCells;
static StochasticParams gLitParams;
// source: own, manual 15 "Stochastic sampling"
float4 lit_cell_read(uint t, uint s, StochasticCell c) {
    float2 one = float2(1.0, 1.0);
    return sample_bindless_grad(t, s, stochastic_uv(c, one), stochastic_grad(c, gLitCells.dx, one), stochastic_grad(c, gLitCells.dy, one));
}
// A material map read through the cells of the stochastic variant, around the map's mean where the record holds one
// source: own, manual 15 "Stochastic sampling"
float4 lit_cells_map(uint t, uint s, float4 fallback, bool known, float4 mean) {
    if (t == 0u) return fallback;
    float4 a = lit_cell_read(t, s, gLitCells.a);
    float4 b = a, c = a;
    if (gLitCells.count > 1u) b = lit_cell_read(t, s, gLitCells.b);
    if (gLitCells.count > 2u) c = lit_cell_read(t, s, gLitCells.c);
    return known ? saturate(stochastic_blend(a, b, c, gLitCells, mean)) : stochastic_mix(a, b, c, gLitCells);
}

// reoriented normal mapping: the detail turned by the arc from +z to the base (Barre-Brisebois and Hill 2012)
// source: barrebrisebois2012
float3 blend_normal_rnm(float3 base_normal, float3 detail_normal) {
    float lift = base_normal.z + 1.0;
    float3 flipped = float3(-detail_normal.x, -detail_normal.y, detail_normal.z);
    float projection = dot(float3(base_normal.x, base_normal.y, lift), flipped);
    float bent_x = base_normal.x * projection / lift - flipped.x;
    float bent_y = base_normal.y * projection / lift - flipped.y;
    float bent_z = lift * projection / lift - flipped.z;
    return float3(bent_x, bent_y, bent_z);
}

// Two half floats of a word. The scalar form asks SPIR-V, and with it GLSL ES, for 16 bit types; the vector one is a loop in Metal.
// source: own, manual 15 "The height that lies on the mesh"
float2 halves_of(uint v) {
    __target_switch {
    case spirv: return unpackHalf2x16ToFloat(v);
    default: return float2(f16tof32(v & 0xffffu), f16tof32(v >> 16u));
    }
}

// one-step parallax along the tangent-space view, bounded by the material's bias (Welsh 2004; manual 15)
// source: welsh2004, own, manual 15 "Parallax bias"
float2 parallax_uv<let V : uint>(LitFrag i, Material m) {
    float2 uv = i.uv;
    if ((V & kLitParallax) != 0u && m.parallax_map != 0) {
        float frame_scale = 1.0 / length(i.normal);
        float3 bitangent = sign(i.tangent.w) * cross(i.normal, i.tangent.xyz);
        float3 to_eye = normalize(gCamera.position.xyz - i.world_position);
        float3 view_ts = float3(dot(i.tangent.xyz, to_eye), dot(bitangent, to_eye), dot(i.normal, to_eye)) * frame_scale;
        float4 hsample = sample_material(m.parallax_map, m.parallax_sampler, i.uv);
        float height = (m.features & kFeatureParallaxRed) != 0u ? hsample.r : (m.features & kFeatureParallaxMask) != 0u ? hsample.b : hsample.g;
        float2 place = halves_of(m.control_size);
        height = height * m.parallax - m.parallax * (0.5 + place.x);
        float3 slope = normalize(view_ts);
        slope.z += m.parallax_bias;
        float2 shift = height * (slope.xy / slope.z);
        // the bitangent points up the image, JAGE's v runs down it
        uv += float2(shift.x, -shift.y * (1.0 + place.y));
    }
    return uv;
}

// The Lit family reads no vertex colour; Toon and Flat multiply it into the base colour, a palette material
// (kFlagVertexTint) tints the albedo by it as far as its alpha says.

// source: own, manual 15 "Lit and Complex Lit"
float4 vertex_color<let V : uint>(Material m, float4 color) {
    float4 c = float4(1.0, 1.0, 1.0, 1.0);
    if (m.stylised.x > 0.5 || ((V & kLitStylised) != 0u && m.stylised.w > 0.5)) c = color;
    if ((m.flags & kFlagVertexTint) != 0u) c = float4(lerp(float3(1.0, 1.0, 1.0), color.rgb, color.a), 1.0);
    return c;
}

// The normal map through the cells, each read without the map's own lean (the record's word in wind.w) and turned with its cell
// source: own, manual 15 "Stochastic sampling"
float3 lit_cell_normal(Material m, StochasticCell c, float2 lean) { return stochastic_upright(unpack_normal(lit_cell_read(m.bump_map, m.bump_sampler, c), m.normal_scale), lean); }
// source: own, manual 15 "Stochastic sampling"
float3 lit_cells_normal(Material m) {
    float2 lean = stochastic_scaled_lean(m.wind.w, m.normal_scale);
    float3 a = lit_cell_normal(m, gLitCells.a, lean);
    float3 b = a, c = a;
    if (gLitCells.count > 1u) b = lit_cell_normal(m, gLitCells.b, lean);
    if (gLitCells.count > 2u) c = lit_cell_normal(m, gLitCells.c, lean);
    return stochastic_normals(a, b, c, gLitCells);
}

struct SurfaceInputs { float2 uv; float4 base; float base_map_alpha; float3 normal_ts; float detail_mask; bool has_normal; };
// source: own, manual 15 "Lit and Complex Lit"
SurfaceInputs surface_inputs<let V : uint>(LitFrag i, Material m) {
    SurfaceInputs s;
    s.uv = parallax_uv<V>(i, m);
    if ((V & kLitStochastic) != 0u) {
        gLitParams = stochastic_params(m.fog_pad0);
        gLitCells = stochastic_cells(s.uv, material_gradient(fine_ddx(s.uv)), material_gradient(fine_ddy(s.uv)), gLitParams);
    }
    float4 albedo = straight_base(((V & kLitStochastic) != 0u ? lit_cells_map(m.base_map, m.sampler, 1.0, true, stochastic_mean_rgb(m.fog_pad1)) : sample_or(m.base_map, m.sampler, s.uv, 1.0)), m);
    s.base_map_alpha = albedo.a;
    float4 vertex = vertex_color<V>(m, i.color);
    s.base = albedo * m.base_color * vertex;
    s.base.a *= alpha_gradient(m, untiled_v(i.uv.y, m.tiling_offset));
    // With the smoothness in the base alpha only _BaseColor's alpha counts (Simple Lit differs)
    if ((m.flags & kFlagSmoothnessAlbedoAlpha) != 0u && (m.flags & kFlagSimpleLit) == 0u) s.base.a = m.base_color.a * vertex.a;
    s.has_normal = (V & kLitNormalMap) != 0u && m.bump_map != 0;
    s.normal_ts = s.has_normal ? ((V & kLitStochastic) != 0u ? lit_cells_normal(m) : unpack_normal(sample_material(m.bump_map, m.bump_sampler, s.uv), m.normal_scale)) : float3(0.0, 0.0, 1.0);
    s.detail_mask = 0.0;
    if ((V & kLitDetail) != 0u && (m.flags & kFlagDetail) != 0u) {
        // the detail normal, RNM-blended by the detail mask's alpha
        s.detail_mask = sample_or(m.detail_mask, m.detail_mask_sampler, s.uv, 1.0).a;
        float2 detail_uv = base_uv(s.uv, m.detail_tiling_offset);
        if ((V & kLitNormalMap) != 0u && m.detail_normal_map != 0) {
            float3 dn = normalize(unpack_normal(sample_material(m.detail_normal_map, m.detail_normal_sampler, detail_uv), m.detail_normal_scale));
            s.normal_ts = lerp(s.normal_ts, blend_normal_rnm(s.normal_ts, dn), s.detail_mask);
            s.has_normal = true;
        }
    }
    return s;
}

// source: own, manual 15 "Lit and Complex Lit"
float3 detail_albedo(Material m, float2 uv, float3 albedo, float mask) {
    float3 detail = sample_or(m.detail_albedo_map, m.detail_albedo_sampler, base_uv(uv, m.detail_tiling_offset), float4(0.5, 0.5, 0.5, 0.5)).rgb;
    float strength = mask * m.detail_albedo_scale;
    float3 contrast = 2.0 * detail - 1.0;
    return albedo * max(0.0, 1.0 + strength * contrast);
}

// source: own, manual 15 "Back faces of double-sided materials"
float3 surface_normal<let V : uint>(LitFrag i, bool front, Material m, SurfaceInputs si) {
    float3 n = normalize(i.normal);
    if ((V & kLitStylised) != 0u && m.stylised.w > 0.5) {
        // flat shading: the face normal from derivatives
        n = normalize(cross(fine_ddy(i.WORLD_CENTRE), fine_ddx(i.WORLD_CENTRE)));
    } else if (si.has_normal) {
        float3 t = normalize(i.tangent.xyz);
        float3 b = cross(n, t) * i.tangent.w;
        float3 tn = si.normal_ts;
        n = normalize(t * tn.x + b * tn.y + n * tn.z);
    }
    // a double-sided back face flips its normal unless the material keeps it
    if (!front && (m.flags & 2) != 0 && (m.features & kFeatureKeepBackNormals) == 0u) n = -n;
    return n;
}

// Shadow kernel radius fixed at compile time for PCF 0 or 1, else -1 for the record's kernel
#define LIT_KERNEL(V) ((V & kLitPcf0) != 0u ? 0 : (V & kLitPcf1) != 0u ? 1 : -1)

// the baked GI of the variant: per pixel, per vertex or mixed
// source: own, manual 15 "Local ambient records"
float3 baked_gi<let V : uint>(LitFrag i, float3 n) {
    if ((V & kLitShVertex) != 0u) {
        if (i.ambient == 0u) return i.vertex_sh;
        return (i.ambient & 255u) == 255u ? float3(0.0) : sample_sh(n);
    }
    if ((V & kLitShMixed) != 0u) return max(i.vertex_sh + sample_sh_l0l1(n), float3(0.0, 0.0, 0.0));
    return sample_sh(n);
}

// Whether shade_lit takes a model's path (Unlit, Baked, Simple, Lit in order); a variant's last model skips the test.
// Written in place so the variant's bits fold at every optimization level: a variant holds the paths of its own models only.
#define LIT_MODEL(V, bit, following, flags, flag) ((V & (bit)) != 0u && ((V & (following)) == 0u || ((flags) & (flag)) != 0u))

// WorldContrast's grade of a palette form: darker and desaturated on the ground (layer 8) or track (layer 9) while on (z)
// source: khronos-data-format, own, manual 15 "Lit and Complex Lit"
float3 world_grade(float3 color, uint layers, Material m) {
    float4 g = (layers & (1u << 8)) != 0u ? m.hc_ground : ((layers & (1u << 9)) != 0u ? m.hc_track : float4(1.0, 1.0, 0.0, 0.0));
    if (g.z < 0.5) return color;
    float luma = dot(color, float3(0.2126, 0.7152, 0.0722));
    return lerp(float3(luma, luma, luma), color, g.y) * g.x;
}


// the fog of the air, or for a blended surface under water the water's; the low profile has no room for it
// source: own, manual 15 "Where pre-exposure applies"
float3 lit_medium(float3 color, float view_depth, float3 world_position, uint flags) {
#if JAGE_PROFILE_LOW
    return mix_fog(color, view_depth, world_position);
#else
    return mix_medium(color, view_depth, world_position, 1.0, false, flags);
#endif
}

// Views draw an unlit material as a rough grey dielectric, through the one debug_color call of its stage (a second one holds the lighting twice).
// source: own, manual 15 "Debug views"
bool debug_unlit<let V : uint>(uint flags) { return (V & kLitDebug) != 0u && LIT_MODEL(V, kLitUnlit, kLitBaked | kLitSimple | kLitPbr, flags, 16u); }
// source: own, manual 15 "Debug views"
void unlit_surface(inout Surface s, float3 position, float3 n, float3 plane, float3 albedo) {
    s.position = position; s.normal = n; s.geometric_normal = plane; s.vertex_normal = n; s.view = normalize(gCamera.position.xyz - position);
    init_brdf(s, albedo, 0.0, float3(0.0, 0.0, 0.0), 0.0, false);
}

// Skin shading path of the Lit family (skin.slang): only instantiated when kLitSkin is set on V.
// source: khronos-data-format, own, manual 15 "Skin shading"
float4 shade_lit_skin<let V : uint>(LitFrag i, Material m, SurfaceInputs si, float4 base, float3 n, float3 plane, float3 emission, DecalBuffers dec, float view_depth, float out_alpha, float4 mg, float4 local) {
    Surface s;
    s.position = i.world_position;
    s.normal = n;
    s.geometric_normal = plane;
    s.vertex_normal = on_side_of(normalize(i.normal), plane);
    s.view = normalize(gCamera.position.xyz - i.world_position);
    bool map = (V & kLitMaps) != 0u && m.metallic_gloss_map != 0;
    float gloss = (m.flags & kFlagSmoothnessAlbedoAlpha) != 0u ? si.base_map_alpha : mg.a;
    float metallic = map ? mg.r : m.metallic;
    float smoothness = gloss * m.smoothness;
    if (dec.active) { metallic = under_decals(metallic, dec.maos.a, dec.maos.r); smoothness = under_decals(smoothness, dec.maos.a, dec.maos.b); }
    float3 specular = map ? mg.rgb : m.specular_color.rgb;
    init_brdf(s, base.rgb, metallic, specular, smoothness, (m.flags & 4) != 0);
    specular_aa(s, normalize(i.normal));
    if ((m.flags & kFlagAlphaPremultiply) != 0u) s.diffuse *= base.a;
    s.specular_highlights = (m.flags & 128) != 0 ? 0u : 1u;
    s.occlusion = (V & kLitMaps) != 0u ? lerp(1.0, ((V & kLitStochastic) != 0u ? lit_cells_map(m.occlusion_map, m.occlusion_sampler, 1.0, false, 1.0) : sample_or(m.occlusion_map, m.occlusion_sampler, si.uv, 1.0)).g, m.occlusion_strength) : 1.0;
    if (dec.active) s.occlusion = under_decals(s.occlusion, dec.maos.a, dec.maos.g);
    s.receive_shadows = (V & kLitShadows) != 0u && (m.flags & kFlagReceiveShadowsOff) == 0u && (i.inst_flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.flags & kFlagTransparent) == 0u && (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    float height = i.world_position.y + gCamera.world_origin.y;
    if ((m.flags & kFlagWaterlineShadow) != 0u && height < -0.05) {
        float3 eye = gCamera.position.xyz;
        float eye_height = camera_altitude();
        float3 crossing = eye + (i.world_position - eye) * (eye_height / max(eye_height - height, 1e-3));
        s.shadow_at = eye_height > 0.0 ? float4(crossing, 1.0) : float4(0.0, 0.0, 0.0, 2.0);
    }
    take_sun_visibility(s, i.pixel, view_depth);
    s.ambient = local;
    Skin sk = init_skin(s, m, si.uv, i.world_position, i.normal);
    if (gPush.ssao != 0xFFFFFFFFu && (m.flags & 8) == 0) {
        apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, i.pixel, s, view_depth));
        apply_skin_screen_occlusion(s, sk);
    }
    uint probe = (i.inst_flags >> 8u) & 0xFFu;
    if ((V & kLitDebug) != 0u) {
        bool unlit = debug_unlit<V>(m.flags);
        if (unlit) unlit_surface(s, i.world_position, n, plane, base.rgb);
        if ((V & kLitStochastic) != 0u && !unlit && gCamera.debug_view == 27u) return float4(stochastic_cell_colour(gLitCells), 1.0);
        uint lod = debug_lod(gPush.pad1, i.inst_flags, i.pixel);
        float mip = -1.0;
        float2 td = float2(-1.0, 1.0);
#if JAGE_DEBUG_GROUP == 0
        uint mip_tex = m.base_map != 0u || unlit ? m.base_map : (m.bump_map != 0u ? m.bump_map : m.metallic_gloss_map);
        mip = gCamera.debug_view == 35u ? texture_mip_level(mip_tex, material_gradient(fine_ddx(si.uv)), material_gradient(fine_ddy(si.uv))) : -1.0;
        td = gCamera.debug_view == 39u ? texture_texel_density(mip_tex, si.uv, fine_ddx(si.uv), fine_ddy(si.uv), fine_ddx(i.WORLD_CENTRE), fine_ddy(i.WORLD_CENTRE)) : float2(-1.0, 1.0);
#endif
        return debug_color(s, i.pixel, view_depth, probe, lod, mip, i.inst_layers, td);
    }
#ifdef JAGE_FORWARD_SKIN
    if ((V & kLitSkinSplit) != 0u) {
        float3 skin_albedo = saturate(s.diffuse);
        s.diffuse = float3(1.0, 1.0, 1.0);
        float3 skin_diff = float3(0.0, 0.0, 0.0);
        float3 skin_spec = float3(0.0, 0.0, 0.0);
        if ((V & kLitReduced) != 0u) {
            bool shadows = s.receive_shadows != 0u;
            bool have_main_shadow;
            float main_shadow;
            skin_shade_main_light<true, (V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, sk, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow, skin_diff, skin_spec);
            if ((V & kLitVertexLights) == 0u) skin_shade_additional_lights<true, (V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, sk, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow, skin_diff, skin_spec);
            if ((V & kLitVertexLights) != 0u) skin_diff += i.vertex_lights;
        } else {
            skin_shade_clustered<true>(s, sk, i.pixel, view_depth, i.inst_layers, skin_diff, skin_spec);
        }
        float3 gi_diff = float3(0.0, 0.0, 0.0);
        float3 gi_spec = float3(0.0, 0.0, 0.0);
        if ((V & kLitReduced) != 0u) skin_global_illumination_reduced<true, (V & kLitReflections) != 0u, (V & kLitProbeBlend) != 0u>(s, sk, m.flags, i.pixel, view_depth, probe, baked_gi<V>(i, ambient_normal(s)), frag_bounce(i), gi_diff, gi_spec);
        else skin_global_illumination<true>(s, sk, m.flags, i.pixel, view_depth, probe, gi_diff, gi_spec);
        float3 irr_col = (skin_diff + gi_diff) * gCamera.position.w;
        float3 spec_col = (skin_spec + gi_spec + emission) * gCamera.position.w;
        if (m.world_grade != 0u) {
            float4 wg = (i.inst_layers & (1u << 8)) != 0u ? m.hc_ground : ((i.inst_layers & (1u << 9)) != 0u ? m.hc_track : float4(1.0, 1.0, 0.0, 0.0));
            if (wg.z >= 0.5) {
                float luma_a = dot(skin_albedo, float3(0.2126, 0.7152, 0.0722));
                float3 graded_a = max(lerp(float3(luma_a, luma_a, luma_a), skin_albedo, wg.y), float3(0.0, 0.0, 0.0));
                float mx = max(graded_a.x, max(graded_a.y, graded_a.z));
                if (mx > 1.0) { graded_a /= mx; irr_col *= mx; }
                skin_albedo = graded_a;
                irr_col *= wg.x;
            }
            spec_col = world_grade(spec_col, i.inst_layers, m);
        }
        gSkinDiffuseOut = FINITE_SAMPLE(max(mix_fog_additive(irr_col, view_depth, i.world_position), float3(0.0, 0.0, 0.0)));
        gSkinAlbedoOut = skin_albedo;
        return float4(blend_output(mix_fog(spec_col, view_depth, i.world_position), m.flags), out_alpha);
    }
#endif
    float3 skin_diff = float3(0.0, 0.0, 0.0);
    float3 skin_spec = float3(0.0, 0.0, 0.0);
    if ((V & kLitReduced) != 0u) {
        bool shadows = s.receive_shadows != 0u;
        bool have_main_shadow;
        float main_shadow;
        skin_shade_main_light<false, (V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, sk, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow, skin_diff, skin_spec);
        if ((V & kLitVertexLights) == 0u) skin_shade_additional_lights<false, (V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, sk, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow, skin_diff, skin_spec);
        if ((V & kLitVertexLights) != 0u) skin_diff += i.vertex_lights * s.diffuse;
    } else {
        skin_shade_clustered<false>(s, sk, i.pixel, view_depth, i.inst_layers, skin_diff, skin_spec);
    }
    float3 gi_diff = float3(0.0, 0.0, 0.0);
    float3 gi_spec = float3(0.0, 0.0, 0.0);
    if ((V & kLitReduced) != 0u) skin_global_illumination_reduced<false, (V & kLitReflections) != 0u, (V & kLitProbeBlend) != 0u>(s, sk, m.flags, i.pixel, view_depth, probe, baked_gi<V>(i, ambient_normal(s)), frag_bounce(i), gi_diff, gi_spec);
    else skin_global_illumination<false>(s, sk, m.flags, i.pixel, view_depth, probe, gi_diff, gi_spec);
    float3 color = (skin_diff + skin_spec + gi_diff + gi_spec + emission) * gCamera.position.w;
    if (m.world_grade != 0u) color = world_grade(color, i.inst_layers, m);
    return float4(blend_output(lit_medium(color, view_depth, i.world_position, m.flags), m.flags), out_alpha);
}

// an unlit colour as written, in the medium around it
// source: own, manual 15 "Where pre-exposure applies"
float3 unlit_shown(float3 color, float view_depth, float3 world_position, uint flags) { return blend_output(lit_medium(color * gCamera.position.w, view_depth, world_position, flags), flags); }

#if !JAGE_BINDLESS_SLOTS
// The shore surf's swash and wet sand (manual 37, "Shore surf"), before the maps are read: the film shifts the sand's uv under it, in every stage that clips.
// source: own, manual 37 "Shore surf"
ShoreWet shore_shift<let V : uint>(inout LitFrag i, Material m) {
    ShoreWet shore = shore_none();
    if ((V & kLitShore) != 0u && gCamera.surf_header.x != 0u && !LIT_MODEL(V, kLitUnlit, kLitBaked | kLitSimple | kLitPbr, m.flags, 16u)) {
        float2 px = ddx(i.WORLD_CENTRE.xz), py = ddy(i.WORLD_CENTRE.xz);
        float2 ux = ddx(i.uv), uy = ddy(i.uv), gx = ddx(i.ground_uv), gy = ddy(i.ground_uv);
        float shore_depth = mul(gCamera.view, float4(i.world_position, 1.0)).z * -1.0;
        shore = shore_wet_at(i.world_position, normalize(i.normal), (gCamera.projection[3][3] > 0.5 ? 1.0 : shore_depth) * 2.0 / (gCamera.projection[1][1] * gCamera.viewport.y), px, py);
        // the shift in metres as pixels, then as uv
        float det = px.x * py.y - py.x * px.y;
        if (dot(shore.shift, shore.shift) > 0.0 && abs(det) > 1e-12) {
            float2 pixels = float2(shore.shift.x * py.y - shore.shift.y * py.x, shore.shift.y * px.x - shore.shift.x * px.y) / det;
            i.uv += ux * pixels.x + uy * pixels.y;
            i.ground_uv += gx * pixels.x + gy * pixels.y;
        }
    }
    return shore;
}
#endif

float lit_clip(Material m, SurfaceInputs si, float2 pixel, bool prepass) {  // source: own, manual 15 "Alpha to coverage"
    if ((m.features & kFeatureAlphaToCoverage) == 0u || gCamera.sun_visibility.w <= 1u) {
        if (si.base.a < m.alpha_cutoff) discard;
        return -1.0;
    }
    uint w = 0u, h = 0u;
    if (m.base_map != 0u) bindless_size(m.base_map, w, h);
    float2 dx = ddx(si.uv) * float2(w, h), dy = ddy(si.uv) * float2(w, h);
    float weight = saturate(2.0 * sqrt(max(dot(dx, dx), dot(dy, dy))) - 1.0);
    float share = cutout_share(si.base.a, m.alpha_cutoff, weight);
    if (share <= 0.0) discard;
    if (prepass) {
        uint2 cell = uint2(pixel) & 1u;
        uint rank = ((cell.x ^ cell.y) << 1u) | cell.y;
        if (share < lerp(0.5, (float(rank) + 0.5) * 0.25, weight)) discard;
    }
    return share;
}

#if defined(JAGE_LIT_CUTOUT) && !JAGE_BINDLESS_SLOTS
static uint gFadeKept = 0xFFFFFFFFu;  // the samples the level fade leaves the pixel
#endif

void lit_cover(inout FSOut o, float share, float3 position) {  // source: own, manual 15 "Alpha to coverage"
#if defined(JAGE_LIT_CUTOUT) && !JAGE_BINDLESS_SLOTS
    o.samples = share < 0.0 ? 0xFFFFFFFFu : share_samples(share, gCamera.sun_visibility.w, position + gCamera.world_origin.xyz);
    o.samples &= gFadeKept;
#else
    if (share >= 0.0) o.color.a = share;
#endif
}

// source: khronos-data-format, own, manual 15 "Lit and Complex Lit"
float4 shade_lit<let V : uint>(LitFrag i, bool front, out float share) {
    share = -1.0;
    uint inst_flags = i.inst_flags;
    Material m = lit_material();
    if ((V & kLitStylised) != 0u && (inst_flags & 2) != 0) return float4(0.0, 0.0, 0.0, 1.0);  // outline pass: the hull is the outline colour
#if defined(JAGE_LIT_CUTOUT) && !JAGE_BINDLESS_SLOTS
    if ((V & kLitLodFade) != 0u) gFadeKept = lod_fade_samples(i.pixel, i.lod_fade, gCamera.jitter.z, gCamera.sun_visibility.w);
#else
    if ((V & kLitLodFade) != 0u) lod_fade_clip(i.pixel, i.lod_fade, gCamera.jitter.z);
#endif
    if ((m.flags & kFlagUserValueFade) != 0u) user_value_fade_clip(i.pixel, i.user_value, gCamera.jitter.z);
    ShoreWet shore = shore_none();
#if !JAGE_BINDLESS_SLOTS
    if ((V & kLitShore) != 0u) shore = shore_shift<V>(i, m);
#endif
    SurfaceInputs si = surface_inputs<V>(i, m);
    float4 base = si.base;
#ifdef JAGE_GROUND_SPLAT
    base.rgb = ground_albedo(i, m.form_globals);  // ground_splat.slang
    if ((V & kLitStochastic) != 0u) base.rgb = ground_albedo_cells(i, m.form_globals, gLitParams);
#endif
    if ((V & kLitAlphaClip) != 0u && (m.flags & 1) != 0) share = lit_clip(m, si, i.pixel, false);
    if ((V & kLitStylised) != 0u && (inst_flags & 2) != 0) return float4(m.emission_color.rgb, 1.0);  // the outline pass draws flat in the outline colour
    float3 n = surface_normal<V>(i, front, m, si);
    float3 plane = geometric_normal_of(i.WORLD_CENTRE, normalize(i.normal));
    // Multiply blending (_ALPHAMODULATE_ON): albedo towards white by alpha, before the detail albedo
    if ((m.flags & kFlagAlphaModulate) != 0u) base.rgb = lerp(float3(1.0, 1.0, 1.0), base.rgb, base.a);
    if ((V & kLitDetail) != 0u && (m.flags & kFlagDetail) != 0u) base.rgb = detail_albedo(m, si.uv, base.rgb, si.detail_mask);
    float3 emission = (V & kLitEmission) != 0u ? ((V & kLitStochastic) != 0u ? lit_cells_map(m.emission_map, m.emission_sampler, 1.0, false, 1.0) : sample_or(m.emission_map, m.emission_sampler, si.uv, 1.0)).rgb * m.emission_color.rgb * m.emission_color.a : float3(0.0, 0.0, 0.0);
#if defined(JAGE_SNOW) || defined(JAGE_WET)
    // how deep the point lies in the material's own cracks: they fill first
    float cavity = (V & kLitMaps) != 0u && (V & kLitStochastic) == 0u ? lerp(1.0, sample_or(m.occlusion_map, m.occlusion_sampler, si.uv, 1.0).g, m.occlusion_strength) : 1.0;
#endif
#ifdef JAGE_SNOW
    // the lying snow (manual 38, "Lying snow") lies under the decals and the swash; its share of the surface's own terms goes below
    SnowCover snow = snow_on(i.world_position, on_side_of(normalize(i.normal), plane), n, cavity, snow_takes(inst_flags, m.features), m.wind.x <= 0.0);
    base.rgb = snow_over(base.rgb, kSnowColour, snow.cover);
    emission *= 1.0 - snow.cover;
    n = snow.normal;
#endif
    // The frame's decals (opaques only): the albedo and the emission under it, the normal; MAOS below
    DecalBuffers dec;
    dec.active = false;
    dec.albedo = float4(0.0, 0.0, 0.0, 1.0); dec.normal = float4(0.0, 0.0, 0.0, 1.0); dec.maos = float4(0.0, 0.0, 0.0, 1.0);
    if ((V & kLitDBuffer) != 0u && (m.flags & 8) == 0) dec = decal_buffers(i.pixel);
    if (dec.active) {
        base.rgb = under_decals(base.rgb, dec.albedo);
        emission *= dec.albedo.a;
        if (dec.normal.a < 1.0) n = normalize(under_decals(n, dec.normal));
    }
    float view_depth = mul(gCamera.view, float4(i.WORLD_CENTRE, 1.0)).z * -1.0;
    float out_alpha = (m.flags & 8) != 0 ? base.a : 1.0;  // an opaque surface writes alpha 1
    if ((V & kLitDebug) == 0u && LIT_MODEL(V, kLitUnlit, kLitBaked | kLitSimple | kLitPbr, m.flags, 16u)) {
        return float4(unlit_shown(base.rgb + emission, view_depth, i.world_position, m.flags), out_alpha);  // Unlit takes fog
    }
#if !JAGE_BINDLESS_SLOTS
    if (shore_touches(shore)) { base.rgb = shore_albedo(base.rgb, shore); n = shore_normal(n, shore); }
#endif
#ifdef JAGE_WET
    // the rain's film and puddles (manual 38) lie over the decals, not on the snow and not where the swash wets the sand
    const float2 wet_dx = ddx(i.WORLD_CENTRE.xz), wet_dy = ddy(i.WORLD_CENTRE.xz);
    const float wet_depth = wet_authored(m.holes_map, m.holes_sampler, si.uv);  // Lit's _PuddleMap: the slot of a terrain's holes
    const bool wet_floor = wet_ground(inst_flags, m.features) && m.wind.x <= 0.0;
    float wet_share = wet_takes(m.features);
#ifdef JAGE_SNOW
    wet_share *= 1.0 - snow.cover;
#endif
#if !JAGE_BINDLESS_SLOTS
    if (shore_touches(shore)) wet_share *= 1.0 - saturate(max(shore.wet, shore.level));
#endif
    WetSurface wet;
#endif
    float4 mg = (V & kLitMaps) != 0u ? ((V & kLitStochastic) != 0u ? lit_cells_map(m.metallic_gloss_map, m.metallic_gloss_sampler, float4(1, 1, 1, 1), true, stochastic_mean_rgba(m.fog_pad2)) : sample_or(m.metallic_gloss_map, m.metallic_gloss_sampler, si.uv, float4(1, 1, 1, 1))) : float4(1, 1, 1, 1);
    Surface s;
    s.position = i.world_position;
    s.normal = n;
    s.geometric_normal = plane;
    s.vertex_normal = on_side_of(normalize(i.normal), plane);
    s.view = normalize(gCamera.position.xyz - i.world_position);
    float4 local = (V & kLitShVertex) != 0u ? float4(i.vertex_sh, float(i.ambient & 255u) / 255.0) : local_ambient(i.ambient, n);
    if (LIT_MODEL(V, kLitBaked, kLitSimple | kLitPbr, m.flags, 512u)) {
        // Baked Lit takes the albedo times the ambient probe
        if ((V & kLitDebug) == 0u || !debug_unlit<V>(m.flags)) return float4(unlit_shown(base.rgb * with_ambient(baked_gi<V>(i, n), local) + emission, view_depth, i.world_position, m.flags), out_alpha);
    }
    if ((V & kLitSkin) != 0u) return shade_lit_skin<V>(i, m, si, base, n, plane, emission, dec, view_depth, out_alpha, mg, local);
    if (LIT_MODEL(V, kLitSimple, kLitPbr, m.flags, 64u)) {
        // Simple Lit: _SpecColor times _SpecGlossMap, smoothness in its alpha, no occlusion
        float4 spec = m.specular_color * mg;
        if ((m.flags & kFlagSmoothnessAlbedoAlpha) != 0u) spec.a = base.a;
#ifdef JAGE_SNOW
        spec = lerp(spec, float4(kSnowF0, kSnowSmoothness), snow.cover);
#endif
        if (dec.active) spec.a = under_decals(spec.a, dec.maos.a, dec.maos.b);
#if !JAGE_BINDLESS_SLOTS
        if (shore_touches(shore)) spec.a = shore_smoothness(spec.a, shore);
#endif
#ifdef JAGE_WET
        wet = wet_surface(base.rgb, spec.a, s.normal, 0.0, cavity, i.world_position, s.vertex_normal, wet_dx, wet_dy, wet_depth, wet_share, wet_floor);
        spec.rgb = max(spec.rgb, 0.04 * wet.film);
#endif
        init_brdf(s, base.rgb, 0.0, spec.rgb, spec.a, true);
        s.model = 1;
        s.albedo = base.rgb;
        // Alpha premultiplies the direct diffuse alone
        s.diffuse = (m.flags & kFlagAlphaPremultiply) != 0u ? base.rgb * base.a : base.rgb;
        s.specular = spec.rgb;
        s.specular_highlights = (m.flags & 128) != 0 ? 0u : 1u;
#ifdef JAGE_SNOW
        s.occlusion = snow_over(1.0, snow.occlusion, snow.cover);
        if (dec.active) s.occlusion = under_decals(s.occlusion, dec.maos.a, dec.maos.g);
#else
        s.occlusion = dec.active ? under_decals(1.0, dec.maos.a, dec.maos.g) : 1.0;
#endif
    } else {
        // the metallic or specular map: rgb (metallic in r), alpha times _Smoothness, or the base map's alpha
        bool map = (V & kLitMaps) != 0u && m.metallic_gloss_map != 0;
        float gloss = (m.flags & kFlagSmoothnessAlbedoAlpha) != 0u ? si.base_map_alpha : mg.a;
        float metallic = map ? mg.r : m.metallic;
        float smoothness = gloss * m.smoothness;
#ifdef JAGE_SNOW
        metallic *= 1.0 - snow.cover;
        smoothness = snow_over(smoothness, kSnowSmoothness, snow.cover);
#endif
        if (dec.active) { metallic = under_decals(metallic, dec.maos.a, dec.maos.r); smoothness = under_decals(smoothness, dec.maos.a, dec.maos.b); }
        float3 specular = map ? mg.rgb : m.specular_color.rgb;
#ifdef JAGE_SNOW
        specular = snow_over(specular, kSnowF0, snow.cover);
#endif
#if !JAGE_BINDLESS_SLOTS
        if (shore_touches(shore)) smoothness = shore_smoothness(smoothness, shore);
#endif
#ifdef JAGE_WET
        wet = wet_surface(base.rgb, smoothness, s.normal, (m.flags & 4) != 0 ? 0.0 : metallic, cavity, i.world_position, s.vertex_normal, wet_dx, wet_dy, wet_depth, wet_share, wet_floor);
#endif
        init_brdf(s, base.rgb, metallic, specular, smoothness, (m.flags & 4) != 0);
        if ((m.flags & kFlagAlphaPremultiply) != 0u) s.diffuse *= base.a;  // InitializeBRDFDataDirect with _ALPHAPREMULTIPLY_ON
        if ((V & kLitClearCoat) != 0u && (m.flags & kFlagClearCoat) != 0u) {
            // the clear coat: mask and smoothness times the map's red and green
            float2 coat = float2(m.clear_coat_mask, m.clear_coat_smoothness) * sample_or(m.clear_coat_map, m.clear_coat_sampler, si.uv, 1.0).rg;
#ifdef JAGE_SNOW
            coat.x *= 1.0 - snow.cover;
#endif
            init_clear_coat(s, coat.x, coat.y);
        }
        s.specular_highlights = (m.flags & 128) != 0 ? 0u : 1u;
        s.occlusion = (V & kLitMaps) != 0u ? lerp(1.0, ((V & kLitStochastic) != 0u ? lit_cells_map(m.occlusion_map, m.occlusion_sampler, 1.0, false, 1.0) : sample_or(m.occlusion_map, m.occlusion_sampler, si.uv, 1.0)).g, m.occlusion_strength) : 1.0;
#ifdef JAGE_SNOW
        s.occlusion = snow_over(s.occlusion, snow.occlusion, snow.cover);
#endif
        if (dec.active) s.occlusion = under_decals(s.occlusion, dec.maos.a, dec.maos.g);
    }
    specular_aa(s, normalize(i.normal));
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    s.receive_shadows = (V & kLitShadows) != 0u && (m.flags & kFlagReceiveShadowsOff) == 0u && (inst_flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.flags & kFlagTransparent) == 0u && (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    float height = i.world_position.y + gCamera.world_origin.y;
    if ((m.flags & kFlagWaterlineShadow) != 0u && height < -0.05) {
        // under the water plane (y 0) the shadow of the surface in front: where the view ray crosses it; none from below it
        float3 eye = gCamera.position.xyz;
        float eye_height = camera_altitude();
        float3 crossing = eye + (i.world_position - eye) * (eye_height / max(eye_height - height, 1e-3));
        s.shadow_at = eye_height > 0.0 ? float4(crossing, 1.0) : float4(0.0, 0.0, 0.0, 2.0);
    }
    take_sun_visibility(s, i.pixel, view_depth);
    // the ambient occlusion of opaques: the indirect light's visibility, bent normal and specular occlusion; direct light stays
    if (gPush.ssao != 0xFFFFFFFFu && (m.flags & 8) == 0) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, i.pixel, s, view_depth));
#if !JAGE_BINDLESS_SLOTS
    // the film lies over the sand's relief: the sand's own occlusion does not shut its mirror
    if (s.screen_ao != 0u && shore_touches(shore)) s.specular_ao = lerp(s.specular_ao, 1.0, shore.level);
#endif
#ifdef JAGE_WET
    wet_over(s, wet);
#endif
    s.ambient = local;
    uint probe = (inst_flags >> 8u) & 0xFFu;  // the renderer's reflection probe plus one (blending off)
    if ((V & kLitDebug) != 0u) {
        bool unlit = debug_unlit<V>(m.flags);
        if (unlit) unlit_surface(s, i.world_position, n, plane, base.rgb);
        if ((V & kLitStochastic) != 0u && !unlit && gCamera.debug_view == 27u) return float4(stochastic_cell_colour(gLitCells), 1.0);
        uint lod = debug_lod(gPush.pad1, inst_flags, i.pixel);
        float mip = -1.0;
        float2 td = float2(-1.0, 1.0);
#if JAGE_DEBUG_GROUP == 0
        uint mip_tex = m.base_map != 0u || unlit ? m.base_map : (m.bump_map != 0u ? m.bump_map : m.metallic_gloss_map);
        mip = gCamera.debug_view == 35u ? texture_mip_level(mip_tex, material_gradient(fine_ddx(si.uv)), material_gradient(fine_ddy(si.uv))) : -1.0;
        td = gCamera.debug_view == 39u ? texture_texel_density(mip_tex, si.uv, fine_ddx(si.uv), fine_ddy(si.uv), fine_ddx(i.WORLD_CENTRE), fine_ddy(i.WORLD_CENTRE)) : float2(-1.0, 1.0);
#endif
        return debug_color(s, i.pixel, view_depth, probe, lod, mip, i.inst_layers, td);
    }
    float3 lit;
    if ((V & kLitReduced) != 0u) {
        bool shadows = s.receive_shadows != 0u;
        bool have_main_shadow;
        float main_shadow;
        lit = shade_main_light<false, (V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow);
        if ((V & kLitVertexLights) == 0u) lit += shade_additional_lights<(V & kLitShadows) != 0u, LIT_KERNEL(V)>(s, i.pixel, view_depth, i.inst_layers, shadows, have_main_shadow, main_shadow);
        // the per-vertex additional lights times the diffuse (Simple Lit: the albedo)
        if ((V & kLitVertexLights) != 0u) lit += i.vertex_lights * (s.model == 1u ? s.albedo : s.diffuse);
    } else if (kLitSunsApart) {
        lit = shade_suns_apart(s, i.pixel, view_depth, i.inst_layers);
    } else {
        lit = shade_clustered(s, i.pixel, view_depth, i.inst_layers);
    }
    if (m.stylised.x > 0.5) {
        // toon: quantise the lighting into ramp steps, keep the albedo
        float luminance = dot(lit, float3(0.299, 0.587, 0.114));
        float albedo_lum = max(dot(s.albedo, float3(0.299, 0.587, 0.114)), 1e-3);
        float ratio = luminance / albedo_lum;
        float steps = max(m.stylised.x, 1.0);
        ratio = floor(ratio * steps + 0.5) / steps;
        lit = s.albedo * ratio;
    }
    float3 gi;
    if ((V & kLitReduced) != 0u || kLitSunsApart) gi = global_illumination_reduced<(V & kLitReflections) != 0u, (V & kLitClearCoat) != 0u, (V & kLitProbeBlend) != 0u>(s, m.flags, i.pixel, view_depth, probe, baked_gi<V>(i, ambient_normal(s)), frag_bounce(i));
    else gi = global_illumination(s, m.flags, i.pixel, view_depth, probe);
    float3 color = (lit + gi + emission) * gCamera.position.w;
    if (m.world_grade != 0u) color = world_grade(color, i.inst_layers, m);
    return float4(blend_output(lit_medium(color, view_depth, i.world_position, m.flags), m.flags), out_alpha);
}

#ifdef JAGE_FORWARD_COVERAGE
// The coverage draw's fragment: the forward pass's clips and nothing of its shading
// source: own, manual 15 "Alpha to coverage"
FSOut lit_coverage<let V : uint>(LitFrag i) {
    Material m = lit_material();
#if defined(JAGE_LIT_CUTOUT) && !JAGE_BINDLESS_SLOTS
    if ((V & kLitLodFade) != 0u) gFadeKept = lod_fade_samples(i.pixel, i.lod_fade, gCamera.jitter.z, gCamera.sun_visibility.w);
#else
    if ((V & kLitLodFade) != 0u) lod_fade_clip(i.pixel, i.lod_fade, gCamera.jitter.z);
#endif
    if ((m.flags & kFlagUserValueFade) != 0u) user_value_fade_clip(i.pixel, i.user_value, gCamera.jitter.z);
#if !JAGE_BINDLESS_SLOTS
    if ((V & kLitShore) != 0u) shore_shift<V>(i, m);
#endif
    float share = -1.0;
    if ((V & kLitAlphaClip) != 0u && (m.flags & 1) != 0) share = lit_clip(m, surface_inputs<V>(i, m), i.pixel, false);
    FSOut o;
    o.color = float4(0.0, 0.0, 0.0, 1.0);
    lit_cover(o, share, i.world_position);
    return o;
}
#endif

#ifdef JAGE_FORWARD_MOTION
// source: own, manual 15 "Temporal anti-aliasing"
float4 lit_motion(float4 velocity) {
    static const uint kFeatureMotionReactive = 1u << 3;
    if ((lit_material().features & kFeatureMotionReactive) != 0u) {
        float speed = length(velocity.xy * gCamera.viewport.xy);
        float remaining = saturate((1.0 - speed) / 0.99);
        float square = remaining * remaining;
        velocity.a *= 1.0 - square * square;
    }
    return velocity;
}
#endif

// source: own, manual 15 "Lit and Complex Lit"
[shader("fragment")]
FSOut fsMain(VSOut i, bool front : SV_IsFrontFace) {
#ifdef JAGE_FORWARD_COVERAGE
    return lit_coverage<kLitEveryPath>(frag_of(i));
#else
    FSOut o;
#ifdef JAGE_FORWARD_SKIN
    gSkinDiffuseOut = float3(0.0, 0.0, 0.0);
    gSkinAlbedoOut = float3(1.0, 1.0, 1.0);
#endif
    float share;
    o.color = shade_lit<kLitEveryPath>(frag_of(i), front, share);
    lit_cover(o, share, i.world_position);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = lit_motion(motion_out(i.clip_now, i.clip_prev, material_reactive(lit_material(), o.color)));
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(gSkinDiffuseOut, 0.0);
    o.skin_coverage = float4(sqrt(saturate(gSkinAlbedoOut)), 1.0);
#endif
    return o;
#endif
}

// The specialised fragment: velocity from the interpolated clip position, depth from the world position.
// source: own, manual 15 "Lit and Complex Lit"
[shader("fragment")]
FSOut fsLit<let V : uint>(LitVOut i, bool front : SV_IsFrontFace) {
#ifdef JAGE_FORWARD_COVERAGE
    return lit_coverage<V>(frag_of(i));
#else
    FSOut o;
#ifdef JAGE_FORWARD_SKIN
    gSkinDiffuseOut = float3(0.0, 0.0, 0.0);
    gSkinAlbedoOut = float3(1.0, 1.0, 1.0);
#endif
    float share;
    o.color = shade_lit<V>(frag_of(i), front, share);
    lit_cover(o, share, i.world_position);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = lit_motion(motion_out(i.clip_now, i.clip_prev, material_reactive(lit_material(), o.color)));
    o.depth = -mul(gCamera.view, float4(i.WORLD_CENTRE, 1.0)).z;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = -mul(gCamera.view, float4(i.WORLD_CENTRE, 1.0)).z;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(gSkinDiffuseOut, 0.0);
    o.skin_coverage = float4(sqrt(saturate(gSkinAlbedoOut)), 1.0);
#endif
    return o;
#endif
}

// The depth-normals prepass: world normal, linear eye depth, rendering layers only with JAGE_PREPASS_LAYERS
struct DepthNormalsOut {
    float4 normal : SV_Target0; float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;
#endif
    PREPASS_PLANE_TARGET
};
// The roughness of the lobe the reflections trace (the coat's where there is one); 1 for a model that shows none
// source: own, manual 15 "Depth-normals prepass"
float prepass_roughness<let V : uint>(LitFrag i, Material m, SurfaceInputs si) {
    if ((m.flags & (kFlagUnlit | kFlagBakedLit | kFlagSimpleLit | kFlagEnvironmentReflectionsOff)) != 0u || (V & kLitSkin) != 0u) return 1.0;
    float gloss = si.base_map_alpha;
    if ((m.flags & kFlagSmoothnessAlbedoAlpha) == 0u) {
        gloss = 1.0;
        if ((V & kLitMaps) != 0u) gloss = ((V & kLitStochastic) != 0u ? lit_cells_map(m.metallic_gloss_map, m.metallic_gloss_sampler, float4(1, 1, 1, 1), true, stochastic_mean_rgba(m.fog_pad2)) : sample_or(m.metallic_gloss_map, m.metallic_gloss_sampler, si.uv, float4(1, 1, 1, 1))).a;
    }
    float smoothness = gloss * m.smoothness;
#if !JAGE_BINDLESS_SLOTS
    if (gCamera.surf_header.x != 0u) {
        float depth = -mul(gCamera.view, float4(i.world_position, 1.0)).z;
        ShoreWet shore = shore_wet_at(i.world_position, normalize(i.normal), (gCamera.projection[3][3] > 0.5 ? 1.0 : depth) * 2.0 / (gCamera.projection[1][1] * gCamera.viewport.y), ddx(i.WORLD_CENTRE.xz), ddy(i.WORLD_CENTRE.xz));
        if (shore_touches(shore)) smoothness = shore_smoothness(smoothness, shore);
    }
#endif
    if ((V & kLitClearCoat) != 0u && (m.flags & kFlagClearCoat) != 0u) {
        float2 coat = float2(m.clear_coat_mask, m.clear_coat_smoothness) * sample_or(m.clear_coat_map, m.clear_coat_sampler, si.uv, 1.0).rg;
        if (coat.x > 0.0) smoothness = coat.y;
    }
    return 1.0 - smoothness;
}
// source: own, manual 15 "Depth-normals prepass"
DepthNormalsOut depth_normals<let V : uint>(LitFrag i, bool front) {
    Material m = lit_material();
    if ((V & kLitLodFade) != 0u) lod_fade_clip(i.pixel, i.lod_fade, gCamera.jitter.z);
    if ((m.flags & kFlagUserValueFade) != 0u) user_value_fade_clip(i.pixel, i.user_value, gCamera.jitter.z);
#if !JAGE_BINDLESS_SLOTS
    // a clipped surface reads its alpha where the forward pass does: under the swash's shift
    if ((V & kLitShore) != 0u && (V & kLitAlphaClip) != 0u && (m.flags & 1) != 0) shore_shift<V>(i, m);
#endif
    SurfaceInputs si = surface_inputs<V>(i, m);
    // every pass clips on the forward pass's alpha (surface_inputs)
    if ((V & kLitAlphaClip) != 0u && (m.flags & 1) != 0) lit_clip(m, si, i.pixel, true);
    DepthNormalsOut o;
    o.normal = float4(surface_normal<V>(i, front, m, si), (V & kLitSkinSplit) != 0u ? (2.0 + float(asuint(m.camera_fade.x) & 7u)) : 1.0);
    if ((V & kLitSkinSplit) == 0u && prepass_marks()) o.normal.a = prepass_mark(prepass_roughness<V>(i, m, si), kMarkFogged);
    o.depth = -mul(gCamera.view, float4(i.WORLD_CENTRE, 1.0)).z;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(i.inst_layers);
#endif
#if defined(JAGE_PREPASS_PLANE) && !JAGE_PROFILE_LOW
    const float3 receiver = geometric_normal_of(i.WORLD_CENTRE, normalize(i.normal));
    prepass_sky_out(o, receiver, on_side_of(normalize(i.normal), receiver));
#endif
    return o;
}
// source: own, manual 15 "Depth-normals prepass"
[shader("fragment")]
DepthNormalsOut fsDepthNormals(VSOut i, bool front : SV_IsFrontFace) {
    DepthNormalsOut o = depth_normals<kLitEveryPath>(frag_of(i), front);
    o.depth = i.view_depth;
    return o;
}
// source: own, manual 15 "Depth-normals prepass"
[shader("fragment")]
DepthNormalsOut fsLitDepthNormals<let V : uint>(LitVOut i, bool front : SV_IsFrontFace) { return depth_normals<V>(frag_of(i), front); }

#ifdef JAGE_IMPOSTOR_CAPTURE
struct LitImpostorCaptureOut {
    float4 albedo_cov : SV_Target0;
    float4 normal_occ : SV_Target1;
    float4 emission_smooth : SV_Target2;
    float4 trans_metal : SV_Target3;
    float4 depth_spec : SV_Target4;
    float4 args0 : SV_Target5;
    float4 args1 : SV_Target6;
    float4 args2 : SV_Target7;
};

// source: own, manual 15 "Impostors"
[shader("vertex")]
VSOut vsImpostorCapture(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = lit_material();
    VSOut o;
    float4 world = mul(inst.world, float4(position, 1.0));
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = o.position;
    o.view_depth = -mul(gCamera.view, world).z;
    o.world_position = world.xyz;
    IF_COVERED(o.world_centre = world.xyz;)
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    float t_sign = (inst.flags & kInstanceNegativeDet) != 0u ? -tangent.w : tangent.w;
    o.tangent = float4(normalize(mul((float3x3)inst.world, tangent.xyz)), t_sign);
    o.uv = base_uv(uv0, m.tiling_offset);
    o.color = color;
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), asuint(inst.bounds_max.w));
    o.ambient = inst.ambient;
    return o;
}

// source: own, manual 15 "Impostors"
[shader("fragment")]
LitImpostorCaptureOut fsImpostorCapture(VSOut i, bool front : SV_IsFrontFace) {
    Material m = lit_material();
    LitFrag lf = frag_of(i);
    SurfaceInputs si = surface_inputs<kLitEveryPath>(lf, m);
    float4 base = si.base;
    if ((m.flags & 1u) != 0u && base.a < m.alpha_cutoff) discard;
    float3 n = surface_normal<kLitEveryPath>(lf, front, m, si);
    if ((m.flags & kFlagAlphaModulate) != 0u) base.rgb = lerp(float3(1.0, 1.0, 1.0), base.rgb, base.a);
    if ((m.flags & kFlagDetail) != 0u) base.rgb = detail_albedo(m, si.uv, base.rgb, si.detail_mask);
    float3 emission = sample_or(m.emission_map, m.emission_sampler, si.uv, 1.0).rgb * m.emission_color.rgb * m.emission_color.a;
    float3 albedo = max(base.rgb, float3(0.0, 0.0, 0.0));
    float metallic = 0.0;
    float smoothness = 0.0;
    float occ = 1.0;
    float3 spec_f0 = float3(0.04, 0.04, 0.04);
    if ((m.flags & (16u | 512u)) == 0u) {
        float4 mg = sample_or(m.metallic_gloss_map, m.metallic_gloss_sampler, si.uv, float4(1, 1, 1, 1));
        if ((m.flags & 64u) != 0u) {
            float4 spec = m.specular_color * mg;
            if ((m.flags & kFlagSmoothnessAlbedoAlpha) != 0u) spec.a = base.a;
            spec_f0 = saturate(spec.rgb);
            metallic = -1.0;
            smoothness = saturate(spec.a);
        } else {
            bool has_mg = m.metallic_gloss_map != 0u;
            float gloss = (m.flags & kFlagSmoothnessAlbedoAlpha) != 0u ? si.base_map_alpha : mg.a;
            smoothness = saturate(gloss * m.smoothness);
            if ((m.flags & 4u) != 0u) {
                float3 spec = has_mg ? mg.rgb : m.specular_color.rgb;
                spec_f0 = saturate(spec);
                metallic = -1.0;
            } else {
                metallic = saturate(has_mg ? mg.r : m.metallic);
            }
            occ = saturate(lerp(1.0, sample_or(m.occlusion_map, m.occlusion_sampler, si.uv, 1.0).g, m.occlusion_strength));
        }
    }
    LitImpostorCaptureOut o;
    o.albedo_cov = float4(albedo, 1.0);
    o.normal_occ = float4(n, occ);
    o.emission_smooth = float4(max(emission, float3(0.0, 0.0, 0.0)), smoothness);
    o.trans_metal = float4(0.0, 0.0, 0.0, metallic);
    o.depth_spec = float4(i.view_depth, spec_f0.r, spec_f0.g, spec_f0.b);
    o.args0 = float4(0.0, 0.0, 0.0, 0.0);
    o.args1 = float4(0.0, 0.0, 0.0, 0.0);
    o.args2 = float4(0.0, 0.0, 0.0, 0.0);
    return o;
}
#endif
