// Shared CDLOD terrain surface evaluation and vertex helpers (manual 15; manual 42).
module terrain_cdlod_common;
__exported import bindless;
__exported import bindless_array;
__exported import common;
__exported import lighting;
__exported import terrain_surface_core;
__exported import shore_surf;
#ifdef JAGE_TERRAIN_RELIEF
__exported import terrain_relief;
#endif
#include "jage_terrain_cells.slang"
#include "bindless_ops.slang"
#include "records_ops.slang"

#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordTerrainLayers, 2)] public StructuredBuffer<TerrainLayerData> gTerrainLayers;
#define terrain_layer_at(i) record_at<TerrainLayerData, 7>(kRecordTerrainLayers, i)
#else
public StructuredBuffer<TerrainLayerData> gTerrainLayers;
#define terrain_layer_at(i) gTerrainLayers[i]
#endif

#if JAGE_PROFILE_LOW
public ConstantBuffer<Material> gMaterial;
// source: own, manual 42 "Material"
public Material terrain_material(uint material_index) { return gMaterial; }
#else
// source: own, manual 42 "Material"
public Material terrain_material(uint material_index) { return gMaterials[material_index]; }
#endif

#if JAGE_BINDLESS_SLOTS
// GLSL ES 3.00 has no findLSB: the lowest set bit of the low byte, 8 when the byte is clear
// source: own, manual 42 "Drawing"
uint low_bit8(uint v) { for (uint b = 0u; b < 8u; ++b) if ((v & (1u << b)) != 0u) return b; return 8u; }
#define terrain_low_bit(v) low_bit8(v)
#else
#define terrain_low_bit(v) firstbitlow(v)
#endif

#if JAGE_RECORD_TEXTURES
struct DrawBufferWords : ITerrainWords {
    // source: own, manual 42 "Drawing"
    uint word(uint index) { return draw_word(0, index); }
};
// source: own, manual 42 "Drawing"
public TerrainFrame terrain_frame(StructuredBuffer<uint> draw_buffer) {
    DrawBufferWords w;
    return terrain_frame_of(w);
}
#else
struct DrawBufferWords : ITerrainWords {
    StructuredBuffer<uint> buffer;
    // source: own, manual 42 "Drawing"
    uint word(uint index) { return buffer[index]; }
};
// source: own, manual 42 "Drawing"
public TerrainFrame terrain_frame(StructuredBuffer<uint> draw_buffer) {
    DrawBufferWords w = { draw_buffer };
    return terrain_frame_of(w);
}
#endif

// source: own, manual 42 "Material"
public TerrainLayers terrain_layers(Material m) {
    TerrainLayers l;
    l.albedo = m.splat_array; l.normal = m.normal_array; l.layer_sampler = m.splat_sampler;
    l.colour = m.base_map; l.colour_sampler = m.sampler; l.first = m.terrain_layer_first; l.count = m.terrain_layer_count;
#if !defined(JAGE_TERRAIN_NO_MASKS) || defined(JAGE_RELIEF_FLAT)
    l.mask = (m.flags & kFlagMaskMap) != 0u ? m.mask_array : 0u;
    l.height_blend = (m.flags & kFlagHeightBlend) != 0u ? m.height_transition : 0.0;
#endif
#ifdef JAGE_TERRAIN_CELLS
    l.cells = m.fog_pad0; l.cell_wrap = m.fog_pad1;
#elif defined(JAGE_TERRAIN_HAS_CELLS)
    l.cells = 0.0; l.cell_wrap = 0.0;
#endif
#ifdef JAGE_TERRAIN_RELIEF
    l.relief_share = 0.0; l.relief_texel = 0.0;
#endif
    return l;
}

struct GlobalTerrainLayers : ITerrainLayerRecords {
    // source: own, manual 42 "Drawing"
    TerrainLayerData record(uint index) { return terrain_layer_at(index); }
};

// source: own, manual 42 "Material"
public TerrainSurfaceOut terrain_surface(TerrainFrame f, TerrainLayers l, uint slot, float2 local, float2 grid, float2 position, float2 dpdx, float2 dpdy, float distance, float3 n) {
    GlobalTerrainLayers r;
    return terrain_surface_of(r, f, l, slot, local, grid, position, dpdx, dpdy, distance, n);
}

public struct TerrainVertex {
    public float3 position;
    public float2 local;
    public float2 grid;
    public uint slot;
    public uint level;
    public bool drawn;
};

// A CDLOD grid point: a sample of its level collapsed level by level toward the coarser grids, each step by its own sample's 3D distance
// source: strugar2010, own, manual 42 "Drawing"
TerrainVertex terrain_collapse(StructuredBuffer<uint> draw_buffer, TerrainFrame f, uint slot, uint level, int2 chunk, int2 local) {
    TerrainVertex v;
    v.slot = slot; v.level = level; v.drawn = true;
    // the samples an odd vertex collapses through while each one morphs, up to the first that does not
    int2 chain[7] = { int2(0, 0), int2(0, 0), int2(0, 0), int2(0, 0), int2(0, 0), int2(0, 0), int2(0, 0) };
    float ks[7] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
    float hs[7] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
    uint n = 0u;
    int2 c = local;
    if ((f.flags & kFlagNoMorph) == 0u) {
        uint top = min(7u, terrain_low_bit(f.quads));
        for (uint l = v.level; l < top; ++l) {
            int2 odd = (c >> int(l)) & int2(1, 1);
            if (odd.x == 0 && odd.y == 0) continue;
            float2 rel = float2(chunk + c - f.origin);
            float h0 = terrain_height(f, v.slot, c);
            float d = length(float3(rel.x * f.spacing + f.offset.x, h0, rel.y * f.spacing + f.offset.y) - f.camera);
            float k = saturate((d - asfloat(draw_word(draw_buffer, kMorphWord + 2u * l))) * asfloat(draw_word(draw_buffer, kMorphWord + 2u * l + 1u)));
            if (!(k > 0.0)) break;
            chain[n] = c; ks[n] = k; hs[n] = h0; ++n;
            c -= odd * (1 << int(l));
        }
    }
    float2 s = float2(chunk + c - f.origin), lc = float2(c), gc = float2(chunk + c);
    float h = terrain_height(f, v.slot, c);
    for (int i = int(n) - 1; i >= 0; --i) {
        float2 rel = float2(chunk + chain[i] - f.origin);
        float k = ks[i];
        if (k >= 1.0) continue;
        s = rel - (rel - s) * k;
        lc = float2(chain[i]) - (float2(chain[i]) - lc) * k;
        gc = float2(chunk + chain[i]) - (float2(chunk + chain[i]) - gc) * k;
        h = hs[i] + (h - hs[i]) * k;
    }
    v.position = float3(s.x * f.spacing + f.offset.x, h, s.y * f.spacing + f.offset.y);
    v.local = lc;
    v.grid = gc;
    return v;
}

#ifdef JAGE_TERRAIN_RELIEF
// A node of the relief's draws, its level counted from the finest ring: a point on the terrain's own triangles, lifted, that collapses ring by ring
// source: strugar2010, own, manual 42 "Relief"
public TerrainVertex terrain_vertex(StructuredBuffer<uint> draw_buffer, TerrainFrame f, uint draw_base, uint draw_stride, float3 patch, uint instance_id) {
    uint at = (draw_base + instance_id) * draw_stride;
    uint packed = draw_word(draw_buffer, at), corner = draw_word(draw_buffer, at + 3u);
    int2 chunk = int2(asint(draw_word(draw_buffer, at + 1u)), asint(draw_word(draw_buffer, at + 2u)));
    uint slot = packed & 0xFFFFu, level = (packed >> 16u) & 0xFu, rings = f.relief.rings;
    bool drawn = ((packed >> (20u + (uint(patch.y) & 3u))) & 1u) != 0u;
    int2 c = (int2(int(corner & 0xFFFFu), int(corner >> 16u)) * 8 + int2(int(patch.x), int(patch.z))) << int(level);
    TerrainVertex v;
    if (level >= rings) {
        v = terrain_collapse(draw_buffer, f, slot, level - rings, chunk, c >> int(rings));
        v.drawn = drawn;
        return v;
    }
    float3 p0 = float3(0.0, 0.0, 0.0);
    float2 l0 = float2(0.0, 0.0);
    float3 ps[7] = { p0, p0, p0, p0, p0, p0, p0 };
    float2 ls[7] = { l0, l0, l0, l0, l0, l0, l0 };
    float ks[7] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
    float scale = 1.0 / float(1 << int(rings));
    uint n = 0u;
    bool open = true;
    for (uint l = level; l < rings; ++l) {
        float base = relief_base_height(terrain_array_texels(f), f, slot, c);
        float2 rel = float2(((chunk - f.origin) << int(rings)) + c);
        float3 p = float3(rel.x * f.relief.fine + f.offset.x, base, rel.y * f.relief.fine + f.offset.y);
        float d = length(p - f.camera), k = relief_morph(f.relief, l, d);
        if (k < 1.0) p.y += relief_load(f.relief, l, ((chunk << int(rings)) + c) >> int(l)) * relief_fade(f.relief, d);
        ps[n] = p; ls[n] = float2(c) * scale; ks[n] = k; ++n;
        if (!(k > 0.0)) { open = false; break; }
        c -= ((c >> int(l)) & int2(1, 1)) << int(l);
    }
    if (open) v = terrain_collapse(draw_buffer, f, slot, 0u, chunk, c >> int(rings));
    else {
        --n;
        v.slot = slot;
        v.position = ps[n]; v.local = ls[n];
    }
    for (int i = int(n) - 1; i >= 0; --i) {
        float k = ks[i];
        if (k >= 1.0) continue;
        v.position = ps[i] + (v.position - ps[i]) * k;
        v.local = ls[i] + (v.local - ls[i]) * k;
    }
    v.grid = float2(chunk) + v.local;
    v.level = 0u;
    v.drawn = drawn;
    return v;
}
#else
// source: strugar2010, own, manual 42 "Drawing"
public TerrainVertex terrain_vertex(StructuredBuffer<uint> draw_buffer, TerrainFrame f, uint draw_base, uint draw_stride, float3 patch, uint instance_id) {
    uint at = (draw_base + instance_id) * draw_stride;
    uint packed = draw_word(draw_buffer, at), corner = draw_word(draw_buffer, at + 3u);
    int2 chunk = int2(asint(draw_word(draw_buffer, at + 1u)), asint(draw_word(draw_buffer, at + 2u)));
    uint level = (packed >> 16u) & 0xFu, quadrant = uint(patch.y) & 3u;
    int2 ij = int2(int(patch.x), int(patch.z));
    TerrainVertex v = terrain_collapse(draw_buffer, f, packed & 0xFFFFu, level, chunk, int2(int(corner & 0xFFFFu), int(corner >> 16u)) + ij * (1 << int(level)));
    v.drawn = ((packed >> (20u + quadrant)) & 1u) != 0u;
    return v;
}
#endif

public struct TerrainShadowVOut {
    public float4 position : SV_Position;
    public float3 world_position : TEXCOORD0;
    public float4 local_grid : TEXCOORD1;
    public nointerpolation uint2 slot_level : TEXCOORD2;
    public float4 clip_prev : TEXCOORD3;
};
public struct TerrainVOut {
    public float4 position : SV_Position;
    public float3 world_position : TEXCOORD0;
    public float4 local_grid : TEXCOORD1;
    public nointerpolation uint2 slot_level : TEXCOORD2;
    public float4 clip_prev : TEXCOORD3;
    public nointerpolation float3 face : TEXCOORD4;
    public float4 clip_now : TEXCOORD5;  // the projection before a skipped vertex's replacement, for the motion
};

// source: own, manual 42 "Drawing"
public TerrainShadowVOut terrain_out(TerrainVertex v, float4 clip) {
    TerrainShadowVOut o;
    o.position = v.drawn ? clip : float4(0.0, 0.0, 2.0, 1.0);
    o.world_position = v.position;
    o.local_grid = float4(v.local, v.grid);
    o.slot_level = uint2(v.slot, v.level);
    o.clip_prev = mul(gCamera.prev_view_projection, float4(v.position, 1.0));
    return o;
}

// The plane of the triangle a face patch vertex leads (kind 1 the quad's (a, c, b), 2 its (a, d, c)), turned up, zero where it degenerates
// source: own, manual 42 "Drawing"
public float3 terrain_face(StructuredBuffer<uint> draw_buffer, TerrainFrame f, uint draw_base, uint draw_stride, int2 own, float3 pb, uint quadrant, uint kind, uint instance_id) {
    int2 third = kind == 1u ? int2(1, 0) : int2(0, 1);
    int2 a = own - third;
    float q = float(quadrant);
    float3 pa = terrain_vertex(draw_buffer, f, draw_base, draw_stride, float3(float(a.x), q, float(a.y)), instance_id).position;
    float3 pc = terrain_vertex(draw_buffer, f, draw_base, draw_stride, float3(float(a.x + 1), q, float(a.y + 1)), instance_id).position;
    float3 e1 = pc - pa, e2 = pb - pa;
    float3 face = cross(e1, e2);
    float face2 = dot(face, face);
    return face2 > 1e-8 * dot(e1, e1) * dot(e2, e2) ? face * (rsqrt(face2) * (face.y < 0.0 ? -1.0 : 1.0)) : float3(0.0, 0.0, 0.0);
}

// source: own, manual 42 "Drawing"
public TerrainVOut terrain_vs(StructuredBuffer<uint> draw_buffer, uint draw_base, uint draw_stride, float3 position, uint instance_id) {
    TerrainFrame f = terrain_frame(draw_buffer);
    uint code = uint(position.y), quadrant = code & 3u;
    TerrainVertex v = terrain_vertex(draw_buffer, f, draw_base, draw_stride, position, instance_id);
    float4 clip = mul(gCamera.view_projection, float4(v.position, 1.0));
    TerrainShadowVOut b = terrain_out(v, clip);
    TerrainVOut o;
    o.position = b.position; o.world_position = b.world_position; o.local_grid = b.local_grid; o.slot_level = b.slot_level; o.clip_prev = b.clip_prev;
    o.clip_now = clip;
#ifdef JAGE_TERRAIN_RELIEF
    o.face = float3(0.0, 0.0, 0.0);
#else
    o.face = code >= 4u ? terrain_face(draw_buffer, f, draw_base, draw_stride, int2(int(position.x), int(position.z)), v.position, quadrant, code >> 2u, instance_id) : float3(0.0, 0.0, 0.0);
#endif
    return o;
}

// source: own, manual 42 "Drawing"
public TerrainShadowVOut terrain_shadow_vs(StructuredBuffer<uint> draw_buffer, uint draw_base, uint draw_stride, uint view_index, float3 position, uint instance_id) {
    TerrainFrame f = terrain_frame(draw_buffer);
    TerrainVertex v = terrain_vertex(draw_buffer, f, draw_base, draw_stride, position, instance_id);
    ShadowData sv = caster_view(view_index);
    return terrain_out(v, mul(sv.view_projection, float4(v.position - sv.sphere.xyz, 1.0)));
}

public static const float3 kLevelTints[7] = { float3(1.0, 0.45, 0.4), float3(1.0, 0.8, 0.35), float3(0.55, 1.0, 0.4), float3(0.35, 0.95, 0.95), float3(0.45, 0.6, 1.0), float3(0.8, 0.5, 1.0), float3(0.95, 0.95, 0.95) };

// The normal of the ground's heights at a pixel, the relief's slope in it; it keeps the relief's point for the read of the layers
// source: own, manual 42 "Relief"
public float3 terrain_pixel_normal(TerrainFrame f, TerrainVOut i) {
    float3 n = terrain_normal(f, i.slot_level.x, i.local_grid.xy);
#if defined(JAGE_TERRAIN_RELIEF) && !defined(JAGE_RELIEF_FLAT)
    relief_keep(relief_point(f, i.local_grid.xy, i.local_grid.zw, length(i.world_position - f.camera)));
    n = relief_normal(n, relief_kept());
#endif
    return n;
}
// The plane of the drawn triangle: the face patch's own, a relief's from the pixel's neighbours; `n` where it degenerates
// source: own, manual 42 "Relief"
public float3 terrain_plane(TerrainVOut i, float3 n) {
#ifdef JAGE_TERRAIN_RELIEF
    return relief_plane(ddx(i.world_position), ddy(i.world_position), n);
#else
    return dot(i.face, i.face) > 0.0 ? i.face : n;
#endif
}

// `n` the height normal at the point from terrain_pixel_normal, `shift` metres the layers are read off it (the shore surf's film, manual 37)
// source: own, manual 42 "Material"
public TerrainSurfaceOut terrain_eval_surface_at(TerrainFrame f, Material m, TerrainVOut i, float3 height_normal, float2 film, bool steps = true) {
    float3 n = height_normal;
    float2 shift = film;
    float2 dpdx = material_gradient(ddx(i.world_position.xz)), dpdy = material_gradient(ddy(i.world_position.xz));
    TerrainSurfaceOut o;
#ifdef JAGE_TERRAIN_RELIEF
    ReliefPoint relief = relief_kept();
#ifndef JAGE_RELIEF_FLAT
    const float to_camera = length(i.world_position - f.camera);
    if (steps && f.detail.steps != 0u) {
        const float3 to_eye = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - i.world_position);
        const float3 to_sun = gCamera.main_light != 0u ? -normalize(light_record(gCamera.main_light - 1u).direction_type.xyz) : float3(0.0, 0.0, 0.0);
        const float rained = (f.detail.flags & 2u) != 0u ? 0.0 : gCamera.wet.y * relief.puddles;  // 2: the graph has its own word on puddles
        const float over = relief.low > 0.0 ? smoothstep(-0.05, 0.05, relief.low + max(relief.water, rained) - 1.0) : 0.0;
        const ReliefHit hit = relief_hit(f, relief, i.local_grid.xy, i.local_grid.zw, dpdx, dpdy, to_camera, -n.xz / max(n.y, 1e-3), to_eye, to_sun, over);
        shift += hit.shift;
        relief.sun = hit.sun;
        n = normalize(float3(n.x / max(n.y, 1e-3) - hit.slope.x, 1.0, n.z / max(n.y, 1e-3) - hit.slope.y));
    }
#endif
#endif
    bool covered = false;
#ifdef JAGE_TERRAIN_RELIEF
    const PatchSpot spot = relief_patch_spot(f, i.local_grid.xy, i.local_grid.zw, shift);
    covered = spot.whole;
#endif
    if (!covered && m.terrain_layer_count != 0u && ((f.flags & kFlagNoLayers) == 0u || m.base_map != 0u)) {
        TerrainLayers layers = terrain_layers(m);
#ifdef JAGE_TERRAIN_RELIEF
        layers.relief_share = relief.share; layers.relief_texel = relief.texel;
#endif
        o = terrain_surface(f, layers, i.slot_level.x, i.local_grid.xy, i.local_grid.zw, i.world_position.xz + shift, dpdx, dpdy, length(i.world_position - gCamera.position.xyz), n);
    } else {
        o.albedo = m.base_color.rgb;
        float2 uv = i.local_grid.zw * f.spacing * m.tiling_offset.xy + m.tiling_offset.zw;
        if (m.base_map != 0u && !covered) o.albedo *= sample_material(m.base_map, m.sampler, uv).rgb;
        o.normal = n; o.normal_ts = float3(0.0, 0.0, 1.0); o.height_normal = n;
        o.specular = 0.0; o.smoothness = m.smoothness; o.metallic = m.metallic;
        o.far_blend = 0.0;
        o.specular_off = (m.features & kFeatureSpecularOff) != 0u ? 1.0 : 0.0;
#ifndef JAGE_TERRAIN_NO_MASKS
        o.occlusion = 1.0;
#endif
#ifdef JAGE_TERRAIN_RELIEF
        o.relief = 0.0; o.soil = o.albedo;
#endif
    }
#ifdef JAGE_TERRAIN_RELIEF
    if (f.relief.patches != 0u) relief_patch_surface(f, spot, i.local_grid.xy, i.local_grid.zw, shift, dpdx, dpdy, relief, n, o);
    o.height_normal = height_normal;
    relief.soil = o.soil;
    relief_keep(relief);
#endif
    float3 abs_pos = i.world_position + gCamera.world_origin.xyz;
    o.planar_uv = float2(abs_pos.x, -abs_pos.z);
    if ((f.flags & kFlagLevelTint) != 0u) o.albedo *= kLevelTints[min(i.slot_level.y, 6u)];
    return o;
}
// The shore surf's swash on the terrain at a fragment (manual 37, "Shore surf"; manual 42, the wetness attach point): none without a field
// source: own, manual 42 "Drawing"
public ShoreWet terrain_shore(float3 position, float3 height_normal) {
    ShoreWet shore = shore_none();
#if !JAGE_BINDLESS_SLOTS
    if (gCamera.surf_header.x != 0u) {
        float shore_depth = -mul(gCamera.view, float4(position, 1.0)).z;
        shore = shore_wet_at(position, normalize(height_normal), (gCamera.projection[3][3] != 0.0 ? 1.0 : shore_depth) * 2.0 / (gCamera.projection[1][1] * gCamera.viewport.y), ddx(position.xz), ddy(position.xz));
    }
#endif
    return shore;
}
// a surface graph's read of the layers: the swash is found before them, shifts them under its film and is kept for the lighting
// source: own, manual 42 "Material"
public TerrainSurfaceOut terrain_eval_surface(TerrainFrame f, Material m, TerrainVOut i) {
    float3 n = terrain_pixel_normal(f, i);
    ShoreWet shore = terrain_shore(i.world_position, n);
    shore_keep(shore);
    return terrain_eval_surface_at(f, m, i, n, shore.shift);
}

// the forward forms of lit.slang's FSOut: velocity and depth only with the targets that read them
public struct TerrainOut {
    public float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    public float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    public float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    public float depth : SV_Target1;
#endif
};

public struct TerrainDepthNormalsOut {
    public float4 normal : SV_Target0; public float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    public float4 layers : SV_Target2;
#endif
    PUBLIC_PREPASS_PLANE_TARGET
};

// The built-in terrain's mark: its layers' smoothness under the shore's film
// source: own, manual 42 "Drawing"
public float terrain_prepass_mark(TerrainFrame f, Material m, TerrainVOut i) {
    float3 n = terrain_pixel_normal(f, i);
    ShoreWet shore = terrain_shore(i.world_position, n);
    float smoothness = saturate(terrain_eval_surface_at(f, m, i, n, shore.shift, false).smoothness);
    return prepass_mark(1.0 - (shore_touches(shore) ? shore_smoothness(smoothness, shore) : smoothness), kMarkFogged);
}
// source: own, manual 42 "Drawing"
public TerrainDepthNormalsOut terrain_depth_normals(StructuredBuffer<uint> draw_buffer, TerrainVOut i) {
    TerrainFrame f = terrain_frame(draw_buffer);
    TerrainDepthNormalsOut o;
    const float3 height_normal = terrain_pixel_normal(f, i);
    o.normal = float4(height_normal, 1.0);
    o.depth = -mul(gCamera.view, float4(i.world_position, 1.0)).z;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(f.layers);
#endif
#if defined(JAGE_PREPASS_PLANE) && !JAGE_PROFILE_LOW
    const float3 receiver = terrain_plane(i, height_normal);
    prepass_sky_out(o, receiver, height_normal);
#endif
    return o;
}
