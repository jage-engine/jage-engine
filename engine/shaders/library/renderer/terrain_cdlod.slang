// The world terrain (manual 15; manual 42): CDLOD nodes from the slot pool, one instanced draw per pass, the layer material.
// the GL device's texture units by type (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 9
#define JAGE_SLOTS_2D_WGSL 6
#define JAGE_SLOTS_ARRAY 4
#define JAGE_SLOTS_CUBE 1
// the relief's own form near the camera; JAGE_RELIEF_FLAT keeps the layers' joins and the patches alone
#if defined(JAGE_TERRAIN_RELIEF) && !defined(JAGE_RELIEF_FLAT)
#define JAGE_RELIEF_FIELD 1
#endif
import terrain_cdlod_common;
import records;
#include "jage_terrain_cells.slang"
#include "records_ops.slang"
#if !JAGE_BINDLESS_SLOTS
import terrain_sample;
#endif
#ifdef JAGE_SNOW
import snow;
#endif
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
import wet;
#endif

// GpuDrawPush of jage/renderer/gpu.hpp (48 bytes on every target); the shadow pass puts the view in `view_or_sampler`
struct TerrainPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint view_or_sampler; uint draw_base; uint draw_stride; uint pad2; uint pad3; };
ConstantBuffer<TerrainPush> gPush;
// The frame's header (kHeaderWords words), then four words per node (TerrainNode in jage/terrain/render.hpp)
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordDrawBuffer, 2)] StructuredBuffer<uint> gDrawBuffer;
#else
StructuredBuffer<uint> gDrawBuffer;
#endif

// The camera passes draw the face patch (face_patch_mesh), whose flat plane comes from the vertex that leads each triangle
// source: own, manual 42 "Drawing"
[shader("vertex")]
TerrainVOut vsTerrain(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    return terrain_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, position, instance_id);
}

// source: own, manual 42 "Drawing"
[shader("vertex")]
TerrainShadowVOut vsTerrainShadow(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    return terrain_shadow_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, gPush.view_or_sampler, position, instance_id);
}

// The frame's reduced lighting (manual 15): the main light apart from the cluster loop, the shadow kernel fixed at compile time
#ifdef JAGE_TERRAIN_REDUCED
static const bool kTerrainReduced = true;
#else
static const bool kTerrainReduced = false;
#endif
#ifdef JAGE_TERRAIN_PCF
static const int kTerrainKernel = JAGE_TERRAIN_PCF;
#else
static const int kTerrainKernel = -1;
#endif

// The forward pass of both variants: the layers when the material has them, else its one colour and image
// source: own, manual 42 "Drawing"
TerrainOut terrain_forward<let V : uint>(TerrainVOut i) {
    TerrainFrame f = terrain_frame(gDrawBuffer);
    Material m = terrain_material(gPush.material);
    float2 pixel = i.position.xy;
    float3 height_normal = terrain_pixel_normal(f, i);
    float2 shift = float2(0.0, 0.0);
#if !JAGE_BINDLESS_SLOTS
    // the shore surf's swash and wet sand (manual 37, "Shore surf"; manual 42, the wetness attach point), before the layers are read
    ShoreWet shore = terrain_shore(i.world_position, height_normal);
    shift = shore.shift;
#endif
    TerrainSurfaceOut o = terrain_eval_surface_at(f, m, i, height_normal, shift);
    Surface s;
    s.position = i.world_position;
    s.normal = o.normal;
    // a heightfield triangle faces up, however far the per-pixel normal tilts from it
    s.geometric_normal = terrain_plane(i, o.height_normal);
    s.vertex_normal = o.height_normal;
    s.view = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - i.world_position);
#ifdef JAGE_SNOW
    // the lying snow (manual 38, "Lying snow"), under the swash
#ifdef JAGE_TERRAIN_NO_MASKS
    SnowCover snow = snow_on(i.world_position, o.height_normal, s.normal, 1.0);
#else
    SnowCover snow = snow_on(i.world_position, o.height_normal, s.normal, saturate(o.occlusion));
#endif
    o.albedo = snow_over(o.albedo, kSnowColour, snow.cover);
    o.metallic *= 1.0 - snow.cover;
    o.specular_off *= 1.0 - snow.cover;
    o.smoothness = snow_over(saturate(o.smoothness), kSnowSmoothness, snow.cover);
    s.normal = snow.normal;
#endif
#if !JAGE_BINDLESS_SLOTS
    if (shore_touches(shore)) {
        o.albedo = shore_albedo(o.albedo, shore);
        o.smoothness = shore_smoothness(saturate(o.smoothness), shore);
        s.normal = shore_normal(s.normal, shore);
    }
#endif
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
    // the rain's film and puddles (manual 38), not on the snow and not where the swash wets the sand
    float wet_share = wet_takes(m.features), wet_cracks = 1.0;
#ifndef JAGE_TERRAIN_NO_MASKS
    wet_cracks = saturate(o.occlusion);
#endif
#ifdef JAGE_SNOW
    wet_share *= 1.0 - snow.cover;
#endif
#if !JAGE_BINDLESS_SLOTS
    if (shore_touches(shore)) wet_share *= 1.0 - saturate(max(shore.wet, shore.level));
#endif
    o.smoothness = saturate(o.smoothness);
#ifdef JAGE_RELIEF_FIELD
    // standing water fills the relief's low places, a patch's own in dry weather too
    ReliefPoint low = relief_kept();
    WetSurface wet = wet_relief_surface(o.albedo, o.smoothness, s.normal, saturate(o.metallic), wet_cracks, i.world_position, o.height_normal, ddx(i.world_position.xz), ddy(i.world_position.xz), low.low, low.water, low.puddles, low.soil, -1.0, wet_share, wet_ground(0u, m.features));
#else
    WetSurface wet = wet_surface(o.albedo, o.smoothness, s.normal, saturate(o.metallic), wet_cracks, i.world_position, o.height_normal, ddx(i.world_position.xz), ddy(i.world_position.xz), -1.0, wet_share, wet_ground(0u, m.features));
#endif
    o.specular_off *= 1.0 - wet.film;
#endif
    init_brdf(s, o.albedo, saturate(o.metallic), float3(0.0, 0.0, 0.0), saturate(o.smoothness), false);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    specular_aa(s, o.height_normal);
    apply_specular_off(s, o.specular_off, saturate(o.metallic));
#ifdef JAGE_TERRAIN_NO_MASKS
    s.occlusion = 1.0;
#else
    s.occlusion = saturate(o.occlusion);
#endif
#ifdef JAGE_SNOW
    s.occlusion = snow_over(s.occlusion, snow.occlusion, snow.cover);
#endif
    s.receive_shadows = (m.flags & kFlagReceiveShadowsOff) != 0u ? 0u : 1u;
    s.contact_shadow = 1u;
    float view_depth = -mul(gCamera.view, float4(i.world_position, 1.0)).z;
    take_sun_visibility(s, pixel, view_depth);
#ifdef JAGE_RELIEF_FIELD
    take_ground_shadow(low.sun);
#endif
    // the ambient occlusion: the indirect light's visibility, bent normal and specular occlusion; direct light stays (lit.slang)
    if (gPush.ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, pixel, s, view_depth));
#if !JAGE_BINDLESS_SLOTS
    // the film lies over the sand's relief: the sand's own occlusion does not shut its mirror
    if (s.screen_ao != 0u && shore_touches(shore)) s.specular_ao = lerp(s.specular_ao, 1.0, shore.level);
#endif
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
    wet_over(s, wet);
#endif
    TerrainOut r;
#ifdef JAGE_FORWARD_MOTION
    r.velocity = motion_out(i.clip_now, i.clip_prev, 0.0);
    r.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    r.depth = view_depth;
#endif
    // V = 1: the debug views, compiled into the Debug entries only
    if (V != 0u) { r.color = debug_color(s, pixel, view_depth, 0u); return r; }
    float3 lit, gi;
    if (kTerrainReduced) {
        bool shadows = s.receive_shadows != 0u;
        bool have_main_shadow;
        float main_shadow;
        lit = shade_main_light<false, true, kTerrainKernel>(s, pixel, view_depth, f.layers, shadows, have_main_shadow, main_shadow);
        lit += shade_additional_lights<true, kTerrainKernel>(s, pixel, view_depth, f.layers, shadows, have_main_shadow, main_shadow);
        gi = global_illumination_reduced<true, false, true>(s, m.flags, pixel, view_depth, 0u, sample_sh(ambient_normal(s)));
    } else {
        lit = shade_clustered(s, pixel, view_depth, f.layers);
        gi = global_illumination(s, m.flags, pixel, view_depth, 0u);
    }
    r.color = float4(ldr_display_transform(mix_fog((lit + gi) * gCamera.position.w, view_depth, i.world_position)), 1.0);
    return r;
}

// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainOut fsTerrain(TerrainVOut i) { return terrain_forward<0>(i); }
// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainOut fsTerrainDebug(TerrainVOut i) { return terrain_forward<1>(i); }

// The holes variant (nodes that hold a cut quad): the quad read first, the discard last, as Apple M1 GPUs need
// source: own, manual 42 "Drawing"
TerrainOut terrain_forward_holes<let V : uint>(TerrainVOut i) {
    bool cut = terrain_cut(terrain_frame(gDrawBuffer), i.slot_level.x, i.local_grid.xy);
    TerrainOut r = terrain_forward<V>(i);
    if (cut) discard;
    return r;
}
// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainOut fsTerrainHoles(TerrainVOut i) { return terrain_forward_holes<0>(i); }
// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainOut fsTerrainHolesDebug(TerrainVOut i) { return terrain_forward_holes<1>(i); }

// source: own, manual 42 "Drawing"
TerrainDepthNormalsOut depth_normals_marked(TerrainVOut i) {
    TerrainDepthNormalsOut o = terrain_depth_normals(gDrawBuffer, i);
    if (prepass_marks()) o.normal.a = terrain_prepass_mark(terrain_frame(gDrawBuffer), terrain_material(gPush.material), i);
    return o;
}
// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainDepthNormalsOut fsTerrainDepthNormals(TerrainVOut i) { return depth_normals_marked(i); }
// source: own, manual 42 "Drawing"
[shader("fragment")]
TerrainDepthNormalsOut fsTerrainHolesDepthNormals(TerrainVOut i) {
    bool cut = terrain_cut(terrain_frame(gDrawBuffer), i.slot_level.x, i.local_grid.xy);
    TerrainDepthNormalsOut o = depth_normals_marked(i);
    if (cut) discard;
    return o;
}

// The plain casters never clip: no discard, so the GPU keeps its early depth test
// source: own, manual 42 "Drawing"
[shader("fragment")]
float4 fsTerrainShadow(TerrainShadowVOut i) : SV_Target0 { return pack_shadow_depth(i.position.z); }
// source: own, manual 42 "Drawing"
[shader("fragment")]
float4 fsTerrainHolesShadow(TerrainShadowVOut i) : SV_Target0 {
    bool cut = terrain_cut(terrain_frame(gDrawBuffer), i.slot_level.x, i.local_grid.xy);
    float4 r = pack_shadow_depth(i.position.z);
    if (cut) discard;
    return r;
}

// The tests' probes read their words through gDrawBuffer and write here (12 buffers a stage)
#if JAGE_RECORD_TEXTURES
[vk::binding(11, 0)] RWStructuredBuffer<float> gNormalsOut;  // past the record slots, which set 0 shares on GL
#else
RWStructuredBuffer<float> gNormalsOut;
#endif
#if JAGE_GLSL_ES_COMPUTE
Texture2DArray<float4> gTerrainHeights;
// source: own, manual 42 "Drawing"
uint terrain_code_direct(uint slot, int2 local) {
    float2 v = gTerrainHeights.Load(int4(local.x + 1, local.y + 1, int(slot), 0)).rg;
    return uint(round(v.x * 255.0)) * 256u + uint(round(v.y * 255.0));
}
#endif

// The sample normals of listed samples: the array, stride, quads, spacing, quantum, rise, count, then x, z and slot from word 8
// source: own, manual 42 "Probes and tests"
[shader("compute")]
[numthreads(64, 1, 1)]
void csTerrainNormals(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gDrawBuffer[6]) return;
    TerrainFrame f;
    f.heights = gDrawBuffer[0]; f.stride = gDrawBuffer[1]; f.quads = gDrawBuffer[2]; f.flags = 0u;
    f.spacing = asfloat(gDrawBuffer[3]); f.quantum = asfloat(gDrawBuffer[4]); f.base = 0.0; f.rise = asfloat(gDrawBuffer[5]);
    f.origin = int2(0, 0); f.offset = float2(0.0, 0.0); f.camera = float3(0.0, 0.0, 0.0);
    uint at = 8u + id.x * 3u;
#if JAGE_GLSL_ES_COMPUTE
    int2 s = int2(int(gDrawBuffer[at]), int(gDrawBuffer[at + 1u]));
    uint slot = gDrawBuffer[at + 2u];
    int dx = int(terrain_code_direct(slot, s - int2(1, 0))) - int(terrain_code_direct(slot, s + int2(1, 0)));
    int dz = int(terrain_code_direct(slot, s - int2(0, 1))) - int(terrain_code_direct(slot, s + int2(0, 1)));
    float3 n = float3(float(dx) * f.quantum, f.rise, float(dz) * f.quantum);
#else
    float3 n = terrain_sample_normal(f, gDrawBuffer[at + 2u], int2(int(gDrawBuffer[at]), int(gDrawBuffer[at + 1u])));
#endif
    gNormalsOut[id.x * 3u] = n.x; gNormalsOut[id.x * 3u + 1u] = n.y; gNormalsOut[id.x * 3u + 2u] = n.z;
}

// csTerrainNormals where compute writes no buffer: entry x + 64 y into texel (x, y) of an RGBA32Uint target, the normal's float bits
// source: own, manual 42 "Probes and tests"
[shader("vertex")]
float4 vsTerrainProbe(uint v : SV_VertexID) : SV_Position {
    float2 p = float2(float((v << 1u) & 2u), float(v & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

// source: own, manual 42 "Probes and tests"
[shader("fragment")]
uint4 fsTerrainNormals(float4 position : SV_Position) : SV_Target0 {
    uint e = uint(position.x) + uint(position.y) * 64u;
    if (e >= draw_word(gDrawBuffer, 6u)) return uint4(0u, 0u, 0u, 0u);
    TerrainFrame f;
    f.heights = draw_word(gDrawBuffer, 0u); f.stride = draw_word(gDrawBuffer, 1u); f.quads = draw_word(gDrawBuffer, 2u); f.flags = 0u;
    f.spacing = asfloat(draw_word(gDrawBuffer, 3u)); f.quantum = asfloat(draw_word(gDrawBuffer, 4u)); f.base = 0.0; f.rise = asfloat(draw_word(gDrawBuffer, 5u));
    f.origin = int2(0, 0); f.offset = float2(0.0, 0.0); f.camera = float3(0.0, 0.0, 0.0);
    uint at = 8u + e * 3u;
    float3 n = terrain_sample_normal(f, draw_word(gDrawBuffer, at + 2u), int2(int(draw_word(gDrawBuffer, at)), int(draw_word(gDrawBuffer, at + 1u))));
    return uint4(asuint(n.x), asuint(n.y), asuint(n.z), 0u);
}

// The layer blend at listed points into gNormalsOut; gDrawBuffer: header, layer set at 40, gradient at 45, count at 47, entries from 48
// source: own, manual 42 "Probes and tests"
[shader("compute")]
[numthreads(64, 1, 1)]
void csTerrainSurface(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gDrawBuffer[51]) return;
    TerrainFrame f;
    f.heights = gDrawBuffer[0]; f.stride = gDrawBuffer[1]; f.quads = gDrawBuffer[2]; f.flags = gDrawBuffer[3];
    f.spacing = asfloat(gDrawBuffer[4]); f.quantum = asfloat(gDrawBuffer[5]); f.base = 0.0; f.rise = asfloat(gDrawBuffer[7]);
    f.origin = int2(asint(gDrawBuffer[8]), asint(gDrawBuffer[9]));
    f.offset = float2(asfloat(gDrawBuffer[10]), asfloat(gDrawBuffer[11]));
    f.camera = float3(0.0, 0.0, 0.0);
    f.surface = gDrawBuffer[32]; f.blends = gDrawBuffer[16];
    f.colour_start = asfloat(gDrawBuffer[33]); f.colour_inverse = asfloat(gDrawBuffer[34]);
    f.world_inverse = float2(asfloat(gDrawBuffer[35]), asfloat(gDrawBuffer[36]));
    TerrainLayers l = {};
#ifdef JAGE_TERRAIN_HAS_CELLS
    f.cells_origin = int2(asint(gDrawBuffer[38]), asint(gDrawBuffer[39]));
    l.cells = asfloat(gDrawBuffer[46]); l.cell_wrap = asfloat(gDrawBuffer[47]);
#endif
    l.albedo = gDrawBuffer[40]; l.normal = gDrawBuffer[41]; l.layer_sampler = gDrawBuffer[42]; l.first = gDrawBuffer[43]; l.count = gDrawBuffer[44];
    l.colour = 0u; l.colour_sampler = 0u;
#ifndef JAGE_TERRAIN_NO_MASKS
    l.mask = gDrawBuffer[48]; l.height_blend = asfloat(gDrawBuffer[49]);
#endif
    float g = asfloat(gDrawBuffer[45]);
    uint at = 52u + id.x * 4u;
    uint slot = gDrawBuffer[at + 2u];
    float2 local = float2(float(gDrawBuffer[at]), float(gDrawBuffer[at + 1u])) / 64.0;
    int2 first = int2(int(gDrawBuffer[at + 3u] & 0xFFFFu), int(gDrawBuffer[at + 3u] >> 16u));
    float2 rel = float2(first - f.origin) + local;
    float2 position = rel * f.spacing + f.offset;
    float3 n = terrain_normal(f, slot, local);
    TerrainSurfaceOut o = terrain_surface(f, l, slot, local, float2(first) + local, position, float2(g, 0.0), float2(0.0, g), 0.0, n);
    uint w = id.x * 6u;
    gNormalsOut[w] = o.albedo.x; gNormalsOut[w + 1u] = o.albedo.y; gNormalsOut[w + 2u] = o.albedo.z;
    gNormalsOut[w + 3u] = o.normal.x; gNormalsOut[w + 4u] = o.normal.y; gNormalsOut[w + 5u] = o.normal.z;
}

#if !JAGE_BINDLESS_SLOTS
// World-space sample probe into gNormalsOut (10 floats a point: source, height, albedo, normal, smoothness, valid); gDrawBuffer: block+1, gradient, count, pad, entries from word 8
// source: own, manual 42 "Sampling the surface from a mesh graph"
[shader("compute")]
[numthreads(64, 1, 1)]
void csTerrainSampleAt(uint3 id : SV_DispatchThreadID) {
    uint count = gDrawBuffer[2];
    if (id.x >= count) return;
    uint block = gDrawBuffer[0];
    float g = asfloat(gDrawBuffer[1]);
    uint at = 8u + id.x * 3u;
    float3 pos = float3(asfloat(gDrawBuffer[at]), asfloat(gDrawBuffer[at + 1u]), asfloat(gDrawBuffer[at + 2u]));
    uint mode = terrain_sample_mode(block);
    TerrainSampleSite site = terrain_sample_locate(block, pos);
    uint w = id.x * 10u;
    if (mode == 0u || site.source == 0u) {
        gNormalsOut[w] = 0.0;
        gNormalsOut[w + 1u] = -1.0e9;
        gNormalsOut[w + 2u] = 0.5; gNormalsOut[w + 3u] = 0.5; gNormalsOut[w + 4u] = 0.5;
        gNormalsOut[w + 5u] = 0.0; gNormalsOut[w + 6u] = 1.0; gNormalsOut[w + 7u] = 0.0;
        gNormalsOut[w + 8u] = 0.0;
        gNormalsOut[w + 9u] = 0.0;
        return;
    }
    TerrainSurfaceOut o = terrain_sample_surface(block, site, pos.xz, float2(g, 0.0), float2(0.0, g), 0.0);
    gNormalsOut[w] = float(site.source);
    gNormalsOut[w + 1u] = site.height;
    gNormalsOut[w + 2u] = o.albedo.x; gNormalsOut[w + 3u] = o.albedo.y; gNormalsOut[w + 4u] = o.albedo.z;
    gNormalsOut[w + 5u] = o.normal.x; gNormalsOut[w + 6u] = o.normal.y; gNormalsOut[w + 7u] = o.normal.z;
    gNormalsOut[w + 8u] = o.smoothness;
    gNormalsOut[w + 9u] = (site.source == 2u && mode == 2u) ? 1.0 : 0.0;
}
#endif
