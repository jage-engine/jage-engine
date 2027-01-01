// Pure CDLOD terrain frame, height, normal, quad and layer-blend helpers with no parameter declarations (manual 42).
module terrain_surface_core;
import bindless;
import bindless_array;
#include "jage_terrain_cells.slang"
#ifdef JAGE_TERRAIN_HAS_CELLS
import stochastic;
#endif
#include "bindless_ops.slang"

// The world layers' records (GpuTerrainLayer): splat_st holds 1 / tile on x and z
public struct TerrainLayerData {
    public float4 splat_st;
    public float4 diffuse_remap_scale;
    public float4 mask_remap_offset;
    public float4 mask_remap_scale;
    public float metallic;
    public float smoothness;
    public float normal_scale;
    public float smoothness_source;
    public float has_mask;
    public uint splat_sampler;
    public uint normal_sampler;
    public uint mask_sampler;
    public float specular_off;
    public float pad0;
    public float pad1;
    public float level;  // the mask height that lies on the terrain's own surface
};

public static const uint kHeaderWords = 40u;
public static const uint kMorphWord = 18u;
public static const uint kFlagLevelTint = 1u;
public static const uint kFlagNoMorph = 2u;
public static const uint kFlagNoLayers = 4u;
public static const uint kFlagNoNormalMaps = 8u;
public static const uint kFlagMixedSpecularOff = 16u;
public static const uint kFlagAllSpecularOff = 32u;
public static const uint kFlagNoMasks = 64u;
public static const uint kFlagSoft = 128u;
public static const uint kCutQuad = 255u;

#ifdef JAGE_TERRAIN_RELIEF
public static const uint kReliefWord = kHeaderWords;  // the relief's words follow the header
public static const uint kReliefRings = 7u;
// The field around the camera (manual 42): one array layer per ring, `fine` metres between the points of the first
public struct ReliefFrame {
    public uint heights;       // R16F: metres over the terrain's own surface, standing water levelled
    public uint surface;       // RGBA16F: the slope along x and z, how low the ground lies, the patches' own water
    public uint field_sampler;
    public uint rings;
    public uint patches;       // the patches' buffer by table index plus one, 0 without one
    public uint side;
    public float fine;
    public float fade_start, fade_inverse;
    public float water;        // how much of the ground's puddles the field's low places take over, 0 before they are known
    public float2 morph[7];    // per ring where its points begin to collapse, and one over the way
};
public static const uint kDetailWord = kReliefWord + 24u;  // the fine field's words follow the relief's
public static const uint kDetailSide = 1024u;
// The fine field a pixel steps through (manual 42): stones and cracks smaller than the drawn points
public struct DetailFrame {
    public uint heights;       // R16F: metres over the terrain's own surface, one array layer per level
    public uint levels, first; // the first level that is filled
    public uint below;         // how often the terrain's quads are halved for the first level
    public float fine;         // metres between its points
    public uint steps, sun_steps;
    public float reach, above;  // metres the steps search under and over the drawn ground
    public float weight, fade_start, fade_inverse;
    public uint flags;         // 1: the pixel's tilt comes from the field, no normal map is read
};
#endif

public struct TerrainFrame {
#ifdef JAGE_TERRAIN_RELIEF
    public ReliefFrame relief;
    public DetailFrame detail;
#endif
    public uint heights;
    public uint stride;
    public uint quads;
    public uint flags;
    public float spacing, quantum, base, rise;
    public int2 origin;
    public float2 offset;
    public float3 camera;
    public uint surface;
    public uint blends;
    public float colour_start, colour_inverse;
    public float2 world_inverse;
    public uint layers;
#ifdef JAGE_TERRAIN_HAS_CELLS
    public int2 cells_origin;  // the stochastic cells between the world's origin and the render origin (manual 15, "Stochastic sampling")
#endif
};

public interface ITerrainWords {
    public uint word(uint index);
}

public interface ITerrainLayerRecords {
    public TerrainLayerData record(uint index);
}

// source: own, manual 42 "Drawing"
public TerrainFrame terrain_frame_of<W : ITerrainWords>(W words) {
    TerrainFrame f;
    f.heights = words.word(0u); f.stride = words.word(1u); f.quads = words.word(2u); f.flags = words.word(3u);
    f.spacing = asfloat(words.word(4u)); f.quantum = asfloat(words.word(5u)); f.base = asfloat(words.word(6u)); f.rise = asfloat(words.word(7u));
    f.origin = int2(asint(words.word(8u)), asint(words.word(9u)));
    f.offset = float2(asfloat(words.word(10u)), asfloat(words.word(11u)));
    f.camera = float3(asfloat(words.word(12u)), asfloat(words.word(13u)), asfloat(words.word(14u)));
    f.surface = words.word(32u);
    f.blends = words.word(16u);
    f.colour_start = asfloat(words.word(33u)); f.colour_inverse = asfloat(words.word(34u));
    f.world_inverse = float2(asfloat(words.word(35u)), asfloat(words.word(36u)));
    f.layers = words.word(37u);
#ifdef JAGE_TERRAIN_HAS_CELLS
    f.cells_origin = int2(asint(words.word(38u)), asint(words.word(39u)));
#endif
#ifdef JAGE_TERRAIN_RELIEF
    f.relief.heights = words.word(kReliefWord); f.relief.surface = words.word(kReliefWord + 1u); f.relief.field_sampler = words.word(kReliefWord + 2u);
    f.relief.rings = min(words.word(kReliefWord + 3u), kReliefRings); f.relief.patches = words.word(kReliefWord + 4u); f.relief.side = words.word(kReliefWord + 5u);
    f.relief.fine = asfloat(words.word(kReliefWord + 6u));
    f.relief.fade_start = asfloat(words.word(kReliefWord + 7u)); f.relief.fade_inverse = asfloat(words.word(kReliefWord + 8u));
    f.relief.water = asfloat(words.word(kReliefWord + 23u));
    for (uint k = 0u; k < kReliefRings; ++k) f.relief.morph[k] = float2(asfloat(words.word(kReliefWord + 9u + 2u * k)), asfloat(words.word(kReliefWord + 10u + 2u * k)));
    f.detail.heights = words.word(kDetailWord); f.detail.levels = words.word(kDetailWord + 1u); f.detail.first = words.word(kDetailWord + 2u);
    f.detail.below = words.word(kDetailWord + 3u); f.detail.fine = asfloat(words.word(kDetailWord + 4u));
    f.detail.steps = min(words.word(kDetailWord + 5u), 256u); f.detail.sun_steps = (f.detail.steps + 1u) / 2u; f.detail.above = asfloat(words.word(kDetailWord + 6u)); f.detail.reach = asfloat(words.word(kDetailWord + 7u));
    f.detail.weight = asfloat(words.word(kDetailWord + 8u)); f.detail.fade_start = asfloat(words.word(kDetailWord + 9u)); f.detail.fade_inverse = asfloat(words.word(kDetailWord + 10u));
    f.detail.flags = words.word(kDetailWord + 11u);
#endif
    return f;
}

// Where a slot's texels come from: the slot arrays of the frame, or the sample records of a device without a buffer table (manual 42)
public interface ITerrainTexels {
    public uint code(uint slot, int2 local);
    public uint quad(uint slot, int2 q);
    public uint2 blend(uint slot, int2 q);  // the quad's second layer and its share of 510 (0: none); under kFlagSoft alone
}

// A sample's code in its slot: texel (x + 1, z + 1) holds sample (x, z), the apron around it
// source: own, manual 42 "Drawing"
public uint terrain_code(uint heights, uint slot, int2 local) {
    float2 v = bindless_array_load(heights, int4(local.x + 1, local.y + 1, int(slot), 0)).rg;
    return uint(round(v.x * 255.0)) * 256u + uint(round(v.y * 255.0));
}
// A quad's world layer from the slot's surface map: texel (q + 1) holds quad q, the apron around it
// source: own, manual 42 "Drawing"
public uint terrain_quad(uint surface, uint slot, int2 q) {
    return uint(round(bindless_array_load(surface, int4(q.x + 1, q.y + 1, int(slot), 0)).r * 255.0));
}
// source: own, manual 42 "Drawing"
public uint2 terrain_quad_blend(uint blends, uint slot, int2 q) {
    return uint2(round(bindless_array_load(blends, int4(q.x + 1, q.y + 1, int(slot), 0)).rg * 255.0));
}
public struct TerrainArrayTexels : ITerrainTexels {
    public uint heights;
    public uint surface;
    public uint blends;
    // source: own, manual 42 "Drawing"
    public uint code(uint slot, int2 local) { return terrain_code(heights, slot, local); }
    // source: own, manual 42 "Drawing"
    public uint quad(uint slot, int2 q) { return terrain_quad(surface, slot, q); }
    // source: own, manual 42 "Drawing"
    public uint2 blend(uint slot, int2 q) { return terrain_quad_blend(blends, slot, q); }
};
// source: own, manual 42 "Drawing"
public TerrainArrayTexels terrain_array_texels(TerrainFrame f) { TerrainArrayTexels t; t.heights = f.heights; t.surface = f.surface; t.blends = f.blends; return t; }

// Height from base and step (source: own, manual 42 "Material")
public float terrain_height_of<T : ITerrainTexels>(T texels, TerrainFrame f, uint slot, int2 local) { return f.base + float(texels.code(slot, local)) * f.quantum; }
// source: own, manual 42 "Material"
public float terrain_height(TerrainFrame f, uint slot, int2 local) { return terrain_height_of(terrain_array_texels(f), f, slot, local); }

// The unnormalised normal at a sample: code differences times the quantum, so both tiles of a border compute the same bits
// source: own, manual 42 "Drawing"
public float3 terrain_sample_normal(TerrainFrame f, uint slot, int2 s) {
    int dx = int(terrain_code(f.heights, slot, s - int2(1, 0))) - int(terrain_code(f.heights, slot, s + int2(1, 0)));
    int dz = int(terrain_code(f.heights, slot, s - int2(0, 1))) - int(terrain_code(f.heights, slot, s + int2(0, 1)));
    return float3(float(dx) * f.quantum, f.rise, float(dz) * f.quantum);
}

// The per-pixel normal: the four sample normals around `local` (chunk samples) blended bilinearly
// source: own, manual 42 "Drawing"
public float3 terrain_normal_of<T : ITerrainTexels>(T texels, TerrainFrame f, uint slot, float2 local) {
    float2 cell = clamp(floor(local), float2(0.0, 0.0), float2(float(f.quads) - 1.0, float(f.quads) - 1.0));
    float2 t = saturate(local - cell);
    int2 c = int2(cell);
    // the twelve codes around the four samples, each loaded once: the same differences terrain_sample_normal takes
    int a10 = int(texels.code(slot, c + int2(0, -1))), a20 = int(texels.code(slot, c + int2(1, -1)));
    int a01 = int(texels.code(slot, c + int2(-1, 0))), a11 = int(texels.code(slot, c)), a21 = int(texels.code(slot, c + int2(1, 0))), a31 = int(texels.code(slot, c + int2(2, 0)));
    int a02 = int(texels.code(slot, c + int2(-1, 1))), a12 = int(texels.code(slot, c + int2(0, 1))), a22 = int(texels.code(slot, c + int2(1, 1))), a32 = int(texels.code(slot, c + int2(2, 1)));
    int a13 = int(texels.code(slot, c + int2(0, 2))), a23 = int(texels.code(slot, c + int2(1, 2)));
    float3 n00 = float3(float(a01 - a21) * f.quantum, f.rise, float(a10 - a12) * f.quantum), n10 = float3(float(a11 - a31) * f.quantum, f.rise, float(a20 - a22) * f.quantum);
    float3 n01 = float3(float(a02 - a22) * f.quantum, f.rise, float(a11 - a13) * f.quantum), n11 = float3(float(a12 - a32) * f.quantum, f.rise, float(a21 - a23) * f.quantum);
    float3 n = lerp(lerp(n00, n10, t.x), lerp(n01, n11, t.x), t.y);
    return normalize(n);
}
// source: own, manual 42 "Drawing"
public float3 terrain_normal(TerrainFrame f, uint slot, float2 local) { return terrain_normal_of(terrain_array_texels(f), f, slot, local); }

// The pixel's own quad is cut (the holes variant reads it first and discards last)
// source: own, manual 42 "Drawing"
public bool terrain_cut_of<T : ITerrainTexels>(T texels, TerrainFrame f, uint slot, float2 local) {
    int2 q = int2(clamp(floor(local), float2(0.0, 0.0), float2(float(f.quads) - 1.0, float(f.quads) - 1.0)));
    return texels.quad(slot, q) == kCutQuad;
}
// source: own, manual 42 "Drawing"
public bool terrain_cut(TerrainFrame f, uint slot, float2 local) { return terrain_cut_of(terrain_array_texels(f), f, slot, local); }

// What the material reads besides the frame: the material record's arrays, samplers and layer records
public struct TerrainLayers { public uint albedo; public uint normal; public uint layer_sampler; public uint colour; public uint colour_sampler; public uint first; public uint count;
#if !defined(JAGE_TERRAIN_NO_MASKS) || defined(JAGE_RELIEF_FLAT)
    public uint mask;            // the mask array, 0 without one
    public float height_blend;   // the height blend's depth in the masks' height units, 0: the bilinear blend
#endif
#ifdef JAGE_TERRAIN_RELIEF
    public float relief_share;   // how much of the field stands at the point: its slopes leave the layers' normal maps by it
    public float relief_texel;   // metres between the field's points there
#endif
#ifdef JAGE_TERRAIN_HAS_CELLS
    public float cells;      // JAGE/TerrainCells: the material's stochastic parameter word (manual 15, "Stochastic sampling")
    public float cell_wrap;  // the cells in 1024 m, a whole number, so a move of the render origin moves whole cells
#endif
};

public struct TerrainSurfaceOut {
    public float3 albedo;
    public float3 normal;
    public float3 normal_ts;
    public float3 height_normal;
    public float specular;
    public float smoothness;
    public float metallic;
    public float2 planar_uv;
    public float far_blend;
    public float specular_off;
#ifndef JAGE_TERRAIN_NO_MASKS
    public float occlusion;  // the layers' mask occlusion: indirect light only
#endif
#ifdef JAGE_TERRAIN_RELIEF
    public float relief;     // metres the layers' heights lie over the terrain's own surface
    public float3 soil;      // the layers' mean colour
#endif
};

#ifdef JAGE_TERRAIN_HAS_CELLS
// source: own, manual 15 "Stochastic sampling"
float4 terrain_cell_read(uint t, uint s, float slice, StochasticCells c, StochasticCell at, float2 k) {
    return bindless_array_sample_grad(t, s, float3(stochastic_uv(at, k), slice), stochastic_grad(at, c.dx, k), stochastic_grad(at, c.dy, k));
}
// a layer through the cells around its mean colour and alpha (the record's diffuse_remap_scale)
// source: own, manual 15 "Stochastic sampling"
float4 terrain_cells_read(uint t, uint s, float slice, StochasticCells c, float2 k, float4 mean) {
    float4 a = terrain_cell_read(t, s, slice, c, c.a, k);
    if (c.count == 1u) return a;
    float4 b = terrain_cell_read(t, s, slice, c, c.b, k);
    float4 e = c.count > 2u ? terrain_cell_read(t, s, slice, c, c.c, k) : a;
    return saturate(stochastic_blend(a, b, e, c, mean));
}
// source: own, manual 15 "Stochastic sampling"
float3 terrain_cell_normal(uint t, uint s, float slice, StochasticCells c, StochasticCell at, float2 k, float scale, float2 lean) {
    float2 xy = (terrain_cell_read(t, s, slice, c, at, k).rg * 2.0 - 1.0) * scale;
    return stochastic_upright(float3(xy, sqrt(saturate(1.0 - dot(xy, xy)))), lean);
}
// a layer's normal xy through the cells, without the map's lean, as an unrotated read of the same slope would give it
// source: own, manual 15 "Stochastic sampling"
float2 terrain_cells_normal(uint t, uint s, float slice, StochasticCells c, float2 k, float scale, float2 lean) {
    float3 a = terrain_cell_normal(t, s, slice, c, c.a, k, scale, lean);
    if (c.count == 1u) return normalize(float3(stochastic_rotate(a.xy, c.a.turn), a.z) + float3(0.0, 0.0, 1e-5)).xy;
    float3 b = terrain_cell_normal(t, s, slice, c, c.b, k, scale, lean);
    float3 e = c.count > 2u ? terrain_cell_normal(t, s, slice, c, c.c, k, scale, lean) : a;
    return stochastic_normals(a, b, e, c).xy;
}
#ifdef JAGE_TERRAIN_RELIEF
// The cells with other shares; none given: their own
// source: own, manual 42 "Relief"
StochasticCells terrain_cells_shared(StochasticCells c, float4 shares) {
    if (shares.x + shares.y + shares.z <= 0.0) return c;
    c.a.weight = shares.x; c.b.weight = shares.y; c.c.weight = shares.z;
    c.norm = rsqrt(max(dot(shares.xyz, shares.xyz), 1e-6));
    return c;
}
#endif
#endif

// a corner's lane by selects, never a vector indexed by the loop counter (manual 07)
float corner(float4 v, uint k) { return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w)); }  // source: own, manual 42 "Material"
// source: own, manual 42 "Material"
uint corner(uint4 v, uint k) { return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w)); }
// source: own, manual 42 "Material"
float4 corner(float4 a, float4 b, float4 c, float4 d, uint k) { return k == 0u ? a : (k == 1u ? b : (k == 2u ? c : d)); }

static const float kCellCrest = 1.0 / 8.0;

// Mishkinis (2013) with a paint bound (source: own, manual 42 "Mask maps and the height blend")
// `plain`: the share of each layer without heights of its own; those stand as one ground, divided by paint
public float4 terrain_blend_band(float4 paint, float4 height, float4 plain, float depth) {
    float4 even = paint * plain, own = paint - even, capacity = 4.0 * own;
    float whole = even.x + even.y + even.z + even.w, room = 4.0 * whole;
    float level = dot(even, height) / max(whole, 1e-6);
    float4 top = own + clamp(height, 0.0, capacity);
    float ground = whole + clamp(level, 0.0, room);
    float deep = max(depth, 1.0 / 255.0) - max(max(max(top.x, top.y), max(top.z, top.w)), ground);
    float4 lift = select(even > 0.0, min(height - level, 4.0 * even), float4(-1e6));
    float over = max(max(lift.x, lift.y), max(lift.z, lift.w));
    float4 split = select(even > 0.0, max(even + lift - over, 0.0), float4(0.0));
    float sum = split.x + split.y + split.z + split.w;
    return clamp(top + deep, 0.0, capacity) + split * (clamp(ground + deep, 0.0, room) / max(sum, 1e-6));
}

// source: own, manual 42 "Mask maps and the height blend"
float4 terrain_height_blend(float4 w, float4 h, float4 plain, float depth) {
    float4 band = terrain_blend_band(w, h, plain, depth);
    float sum = band.x + band.y + band.z + band.w;
    return band / (sum > 0.0 ? sum : 1.0);
}

// source: own, manual 42 "Mask maps and the height blend"
float4 terrain_lifted_weights(float4 w, float4 h, float depth) { return terrain_height_blend(w, h, float4(0.0), depth); }

#if !JAGE_PROFILE_LOW
// source: own, manual 42 "Material"
float4 with_corner(float4 v, uint k, float x) { return float4(k == 0u ? x : v.x, k == 1u ? x : v.y, k == 2u ? x : v.z, k == 3u ? x : v.w); }
// source: own, manual 42 "Material"
uint4 with_corner(uint4 v, uint k, uint x) { return uint4(k == 0u ? x : v.x, k == 1u ? x : v.y, k == 2u ? x : v.z, k == 3u ? x : v.w); }
// source: own, manual 42 "Material"
uint corner_of(uint4 v, uint x) { return v.x == x ? 0u : (v.y == x ? 1u : (v.z == x ? 2u : (v.w == x ? 3u : 4u))); }

// The four corners' first and second layers as the four that hold most here; each layer's weight stays continuous in `t`,
// also where a border changes its pair of layers: what the fifth holds is taken off the four, so a swap happens at weight 0.
void terrain_soft_corners(inout uint4 idx, inout float4 w, uint4 second, float4 rest) {
    // source: own, manual 42 "Material"
    for (uint k = 0u; k < 4u; ++k) {
        float x = corner(rest, k);
        uint layer = corner(second, k), at = corner_of(idx, layer);
        if (x <= 0.0) continue;
        if (at < 4u) { w = with_corner(w, at, corner(w, at) + x); rest = with_corner(rest, k, 0.0); continue; }
        for (uint j = k + 1u; j < 4u; ++j)
            if (corner(second, j) == layer) { x += corner(rest, j); rest = with_corner(rest, j, 0.0); }
        rest = with_corner(rest, k, x);
    }
    float fifth = 0.0;
    for (uint k = 0u; k < 4u; ++k) {
        float x = corner(rest, k);
        if (x <= 0.0) continue;
        float least = min(min(w.x, w.y), min(w.z, w.w));
        fifth = max(fifth, min(x, least));
        if (x <= least) continue;
        uint at = w.x == least ? 0u : (w.y == least ? 1u : (w.z == least ? 2u : 3u));
        idx = with_corner(idx, at, corner(second, k));
        w = with_corner(w, at, x);
    }
    w = max(w - fifth, 0.0);
}

// source: reed2021
uint soft_hash(uint v) { uint s = v * 747796405u + 2891336453u; uint x = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u; return (x >> 22u) ^ x; }
// source: own, manual 42 "Material"
float soft_lattice(int2 c, uint seed) { return float(soft_hash(uint(c.x) + soft_hash(uint(c.y) + soft_hash(seed))) & 65535u) * (1.0 / 65535.0); }
// source: gonzalez2015, own, manual 42 "Material"
float soft_noise(float2 at, uint seed) {
    float2 c = floor(at), t = at - c;
    int2 i = int2(c);
    t = t * t * (3.0 - 2.0 * t);
    return lerp(lerp(soft_lattice(i, seed), soft_lattice(i + int2(1, 0), seed), t.x), lerp(soft_lattice(i + int2(0, 1), seed), soft_lattice(i + int2(1, 1), seed), t.x), t.y);
}
// Heights of a layer without a mask map in a soft border, 0 to 1 around 0.5: patches of 1.1 m, clumps of 0.31 m and grit of 0.09 m,
// each gone before a pixel holds half of it.
float soft_height(float2 metres, float pixel, uint layer, bool fine) {
    // source: own, manual 42 "Material"
    float h = 0.5 + 0.30 * (soft_noise(metres * (1.0 / 1.1), layer * 3u) - 0.5) * saturate(2.0 - pixel * (4.0 / 1.1));
    if (!fine) return h;
    float clumps = saturate(2.0 - pixel * (4.0 / 0.31)), grit = saturate(2.0 - pixel * (4.0 / 0.09));
    if (clumps > 0.0) h += 0.40 * (soft_noise(metres * (1.0 / 0.31), layer * 3u + 1u) - 0.5) * clumps;
    if (grit > 0.0) h += 0.30 * (soft_noise(metres * (1.0 / 0.09), layer * 3u + 2u) - 0.5) * grit;
    return h;
}
// Handfuls and single stones of a place, one hash a corner of the lattice: every layer reads bits of its own
struct LooseGrain { uint4 hands; uint4 stones; float2 hand; float2 stone; float hands_by; float stones_by; };
// source: xxhash-spec, own, manual 42 "Relief"
uint4 loose_lattice(float2 at, out float2 t) {
    float2 c = floor(at);
    t = at - c;
    t = t * t * (3.0 - 2.0 * t);
    uint base = uint(int(c.x)) * 2654435761u + uint(int(c.y)) * 2246822519u;
    uint4 h = uint4(base, base + 2654435761u, base + 2246822519u, base + 2654435761u + 2246822519u);
    h = (h ^ (h >> 15u)) * 3266489917u;
    return h ^ (h >> 16u);
}
// source: own, manual 42 "Relief"
LooseGrain loose_grain(float2 metres, float pixel) {
    LooseGrain g;
    g.hands_by = 0.9 * saturate(2.0 - pixel * (4.0 / 0.25));
    g.stones_by = 1.3 * saturate(2.0 - pixel * (4.0 / 0.06));
    g.hands = uint4(0u, 0u, 0u, 0u); g.stones = g.hands;
    g.hand = float2(0.0, 0.0); g.stone = g.hand;
    if (g.hands_by > 0.0) g.hands = loose_lattice(metres * (1.0 / 0.25), g.hand);
    if (g.stones_by > 0.0) g.stones = loose_lattice(metres * (1.0 / 0.06) + 911.0, g.stone);
    return g;
}
// source: own, manual 42 "Relief"
float loose_noise(uint4 h, float2 t, uint layer) {
    float4 v = float4((h >> ((layer * 7u) % 25u)) & 255u) * (1.0 / 255.0);
    return lerp(lerp(v.x, v.y, t.x), lerp(v.z, v.w, t.x), t.y) - 0.5;
}
// How high a layer stands where layers of a table with depths meet, `over` its image's height over the ground: drawn far apart, with a grain of loose stones
// source: own, manual 42 "Relief"
float loose_height(float over, LooseGrain g, uint layer) {
    float h = 0.5 + 7.0 * over / (1.0 + 3.5 * abs(over));
    if (g.hands_by > 0.0) h += g.hands_by * loose_noise(g.hands, g.hand, layer);
    if (g.stones_by > 0.0) h += g.stones_by * loose_noise(g.stones, g.stone, layer);
    return max(h, 0.02);
}
// The depth of their blend: a pixel that averages the stones away takes the layers' plain shares
// source: own, manual 42 "Relief"
float loose_depth(float depth, float pixel) { return max(depth, min(pixel * 8.0, 0.8)); }
// The depth of a soft border's height blend: near, a stone stays whole; a pixel that averages the heights away gets it back as depth.
// source: own, manual 42 "Material"
float soft_depth(float2 dpdx, float2 dpdy) { return clamp(0.06 + 0.026 * log2(max(abs(dpdx.x * dpdy.y - dpdx.y * dpdy.x), 1e-9) * (1.0 / 6.4e-5)), 0.06, 0.268); }
#endif

#ifdef JAGE_TERRAIN_HAS_CELLS
// source: own, manual 42 "Sampling the surface from a mesh graph"
StochasticCells terrain_cells_at<R : ITerrainLayerRecords>(R records, TerrainLayers l, uint4 idx, float4 w, bool parted, float2 position, float2 dpdx, float2 dpdy, int2 origin) {
    StochasticCells cells = {};
    float per_metre = l.cell_wrap * (1.0 / 1024.0);
    if (per_metre <= 0.0) return cells;
    bool read = parted;
    for (uint k = 0u; k < 4u && !read; ++k) {
        if (corner(w, k) <= 0.0) continue;
        TerrainLayerData d = records.record(l.first + min(corner(idx, k), l.count - 1u));
        float2 gx = dpdx * d.splat_st.xy, gy = dpdy * d.splat_st.xy;
        read = d.pad0 != 0.0 && log2(max(max(length(gx), length(gy)) * d.mask_remap_offset.x, 1e-6)) - d.mask_remap_offset.y < 1.0;
    }
    if (read) {
        StochasticParams sp = stochastic_params(l.cells);
        sp.scale = 1.0;
        cells = stochastic_cells_at(position * per_metre, dpdx * per_metre, dpdy * per_metre, sp, origin);
    }
    return cells;
}
#endif

// The four quads around `local` blended bilinearly, each layer at `position` over its repeat, the colour map beyond the colour distance.
// source: own, manual 42 "Material"
public TerrainSurfaceOut terrain_surface_with<R : ITerrainLayerRecords, T : ITerrainTexels>(R records, T texels, TerrainFrame f, TerrainLayers l, uint slot, float2 local, float2 grid, float2 position, float2 dpdx, float2 dpdy, float distance, float3 n) {
    TerrainSurfaceOut o;
    o.albedo = float3(0.0, 0.0, 0.0); o.normal = n; o.normal_ts = float3(0.0, 0.0, 1.0); o.height_normal = n;
    o.specular = 0.0; o.smoothness = 0.0; o.metallic = 0.0; o.specular_off = 0.0;
#ifndef JAGE_TERRAIN_NO_MASKS
    o.occlusion = 1.0;
#endif
#ifdef JAGE_TERRAIN_RELIEF
    o.relief = 0.0; o.soil = float3(0.0, 0.0, 0.0);
#endif
    o.planar_uv = float2(0.0, 0.0);
    float far = l.colour != 0u ? saturate((distance - f.colour_start) * f.colour_inverse) : 0.0;
    if ((f.flags & kFlagNoLayers) != 0u && l.colour != 0u) far = 1.0;
    o.far_blend = far;
    bool all_spec_off = (f.flags & kFlagAllSpecularOff) != 0u;
    bool mixed_spec_off = (f.flags & kFlagMixedSpecularOff) != 0u;
    if (all_spec_off) o.specular_off = 1.0;
    if (far < 1.0 || (mixed_spec_off && l.count != 0u)) {
        float2 p = local - 0.5;
        float2 c = floor(p);
        float2 t = p - c;
        int2 ci = int2(c);
        uint4 idx = uint4(texels.quad(slot, ci), texels.quad(slot, ci + int2(1, 0)), texels.quad(slot, ci + int2(0, 1)), texels.quad(slot, ci + int2(1, 1)));
#if !JAGE_PROFILE_LOW
        uint2 qa = uint2(0u, 0u), qb = qa, qc = qa, qd = qa;
#if !JAGE_BINDLESS_SLOTS
        if ((f.flags & kFlagSoft) != 0u) {
            qa = texels.blend(slot, ci); qb = texels.blend(slot, ci + int2(1, 0)); qc = texels.blend(slot, ci + int2(0, 1)); qd = texels.blend(slot, ci + int2(1, 1));
        }
#endif
        float soft = 0.0;  // how much of a soft border this place is: 0 at its edge
#endif
        float4 w = float4((1.0 - t.x) * (1.0 - t.y), t.x * (1.0 - t.y), (1.0 - t.x) * t.y, t.x * t.y);
        if (idx.x == kCutQuad) w.x = 0.0;
        if (idx.y == kCutQuad) w.y = 0.0;
        if (idx.z == kCutQuad) w.z = 0.0;
        if (idx.w == kCutQuad) w.w = 0.0;
#if !JAGE_PROFILE_LOW
        float4 share = float4(uint4(qa.y, qb.y, qc.y, qd.y)) * (1.0 / 510.0);
        float4 rest = w * share;
        w -= rest;
#endif
        // equal layers merge into the first corner that holds them, so a pixel inside one layer samples it once
        if (idx.y == idx.x) { w.x += w.y; w.y = 0.0; }
        if (idx.z == idx.x) { w.x += w.z; w.z = 0.0; } else if (idx.z == idx.y) { w.y += w.z; w.z = 0.0; }
        if (idx.w == idx.x) { w.x += w.w; w.w = 0.0; } else if (idx.w == idx.y) { w.y += w.w; w.w = 0.0; } else if (idx.w == idx.z) { w.z += w.w; w.w = 0.0; }
#if !JAGE_PROFILE_LOW
        if ((qa.y | qb.y | qc.y | qd.y) != 0u) {
            soft = saturate(12.0 * (rest.x + rest.y + rest.z + rest.w));
            terrain_soft_corners(idx, w, uint4(qa.x, qb.x, qc.x, qd.x), rest);
        }
#endif
        float painted = w.x + w.y + w.z + w.w;
        w /= (painted > 0.0 ? painted : 1.0);
        if (far < 1.0) {
            float3 albedo = float3(0.0, 0.0, 0.0), tn = float3(0.0, 0.0, 0.0), tn_raw = float3(0.0, 0.0, 0.0);
            float spec = 0.0, smooth = 0.0, metal = 0.0, spec_off = 0.0;
            bool maps = l.normal != 0u && (f.flags & kFlagNoNormalMaps) == 0u;
#ifdef JAGE_TERRAIN_HAS_CELLS
            float per_metre = l.cell_wrap * (1.0 / 1024.0);
            bool parted = false;
#if !JAGE_PROFILE_LOW && !defined(JAGE_TERRAIN_NO_MASKS) && defined(JAGE_TERRAIN_RELIEF) && !defined(JAGE_RELIEF_FLAT)
            // where the relief alone parts the cells, one layer's count of them is read
            parted = l.mask != 0u && (f.flags & kFlagNoMasks) != 0u && f.detail.steps != 0u && (distance - f.detail.fade_start) * f.detail.fade_inverse < 1.0;
#endif
            StochasticCells cells = terrain_cells_at(records, l, idx, w, parted, position, dpdx, dpdy, f.cells_origin);
#endif
#if !JAGE_PROFILE_LOW
            bool broken = false;
            float pixel = max(length(dpdx), length(dpdy));
#endif
#if !JAGE_PROFILE_LOW && defined(JAGE_RELIEF_FLAT) && defined(JAGE_TERRAIN_NO_MASKS)
            // a tier without the masks' looks: layers meet by the grain of a soft border and, near, by the metres they stand over the ground; one alone reads no height
            float met = max(max(w.x, w.y), max(w.z, w.w));
            float t = saturate((distance - f.detail.fade_start) * f.detail.fade_inverse);
            float near = l.mask != 0u && f.detail.steps != 0u ? saturate((0.999 - met) * 20.0) * (1.0 - t * t * (3.0 - 2.0 * t)) : 0.0;
            if (met < 0.999 && max(soft, near) > 0.0) {
                float4 grain = float4(0.5, 0.5, 0.5, 0.5), height = grain;
                float round_pixel = sqrt(length(dpdx) * length(dpdy));  // one probe a height, however flat the view
                LooseGrain lies = loose_grain(grid * f.spacing, near > 0.0 ? round_pixel : 1.0);
                for (uint k = 0u; k < 4u; ++k) {
                    if (corner(w, k) <= 0.0) continue;
                    if (soft > 0.0 && near < 1.0) grain = with_corner(grain, k, lerp(0.5, soft_height(grid * f.spacing, pixel, corner(idx, k), true), soft));
                    if (near <= 0.0) continue;
                    TerrainLayerData d = records.record(l.first + min(corner(idx, k), l.count - 1u));
                    bool read = d.has_mask != 0.0;
#ifdef JAGE_TERRAIN_HAS_CELLS
                    read = read && (d.pad0 == 0.0 || per_metre <= 0.0);  // a pattern shifted cell by cell keeps the grain alone
#endif
                    float over = read ? (bindless_array_sample_grad(l.mask, l.layer_sampler, float3(position * d.splat_st.xy, d.mask_remap_offset.z), float2(round_pixel, 0.0) * d.splat_st.xy, float2(0.0, round_pixel) * d.splat_st.xy).b - d.level) * (d.mask_remap_offset.w > 0.0 ? 1.0 : 0.5) : 0.0;
                    height = with_corner(height, k, loose_height(over, lies, corner(idx, k)));
                }
                float4 plain = near < 1.0 && soft > 0.0 ? lerp(w, terrain_lifted_weights(w, grain, soft_depth(dpdx, dpdy)), soft) : w;
                w = near > 0.0 ? lerp(plain, terrain_lifted_weights(w, height, loose_depth(l.height_blend, round_pixel)), near) : plain;
            }
            broken = true;
#endif
#if !JAGE_PROFILE_LOW && !defined(JAGE_TERRAIN_NO_MASKS)
#if defined(JAGE_TERRAIN_RELIEF) && defined(JAGE_TERRAIN_HAS_CELLS)
            float4 share0 = float4(0.0, 0.0, 0.0, 0.0), share1 = share0, share2 = share0, share3 = share0;
#endif
            // the corners' mask heights reweight the corners first; masked metallic, smoothness and occlusion add as offsets after the loop
            float3 masked_by = float3(0.0, 0.0, 0.0);
#ifdef JAGE_TERRAIN_RELIEF
            bool looks = (f.flags & kFlagNoMasks) == 0u;
            float apart = l.mask != 0u && looks ? 1.0 : 0.0;
            // a tier without the masks' looks still parts its layers by height, and its cells where its pixels step through the field
            if (l.mask != 0u && !looks && f.detail.steps != 0u) {
                float t = saturate((distance - f.detail.fade_start) * f.detail.fade_inverse);
                apart = 1.0 - t * t * (3.0 - 2.0 * t);
                bool alone = max(max(w.x, w.y), max(w.z, w.w)) > 0.999;
#if defined(JAGE_TERRAIN_HAS_CELLS) && !defined(JAGE_RELIEF_FLAT)
                if (apart > 0.0 && per_metre > 0.0) alone = alone && cells.count == 1u;
#endif
                if (alone) apart = 0.0;
            }
            if (apart > 0.0) {
                float deep = 0.0;
#else
            if (l.mask != 0u && (f.flags & kFlagNoMasks) == 0u) {
#endif
                float4 mk0 = float4(0.0, 1.0, 0.5, 0.0), mk1 = mk0, mk2 = mk0, mk3 = mk0;
                float4 height = float4(0.5, 0.5, 0.5, 0.5), plain = float4(1.0);
                for (uint k = 0u; k < 4u; ++k) {
                    float wk = corner(w, k);
                    if (wk <= 0.0) continue;
                    TerrainLayerData d = records.record(l.first + min(corner(idx, k), l.count - 1u));
                    if (d.has_mask == 0.0) continue;
                    if (d.has_mask == 1.0) plain = with_corner(plain, k, 0.0);
#ifdef JAGE_TERRAIN_RELIEF
                    deep = max(deep, d.mask_remap_offset.w);
#endif
                    float2 gx = dpdx * d.splat_st.xy, gy = dpdy * d.splat_st.xy;
                    float fade = saturate(log2(max(max(length(gx), length(gy)) * d.mask_remap_offset.x, 1e-6)) - d.mask_remap_offset.y);
                    float4 mk;
                    if (fade >= 1.0) {
                        mk = d.mask_remap_scale;
                    } else {
#ifdef JAGE_TERRAIN_HAS_CELLS
                        float4 t;
                        if (d.pad0 != 0.0 && per_metre > 0.0) {
#ifdef JAGE_TERRAIN_RELIEF
                            float2 mk_scale = d.splat_st.xy / per_metre;
                            if (d.mask_remap_offset.w > 0.0 && cells.count > 1u && f.detail.steps != 0u) {
                                // a stone at a cell's border belongs to one cell: the higher ground shows
                                float4 ta = terrain_cell_read(l.mask, l.layer_sampler, d.mask_remap_offset.z, cells, cells.a, mk_scale);
                                float4 tb = terrain_cell_read(l.mask, l.layer_sampler, d.mask_remap_offset.z, cells, cells.b, mk_scale);
                                float4 tc = cells.count > 2u ? terrain_cell_read(l.mask, l.layer_sampler, d.mask_remap_offset.z, cells, cells.c, mk_scale) : ta;
                                float4 mix = float4(cells.a.weight, cells.b.weight, cells.c.weight, 0.0);
                                // far away, where a pixel holds a stone, the cells mix as every other layer's do
                                float4 share = lerp(terrain_lifted_weights(mix, float4(ta.b, tb.b, tc.b, 0.0), kCellCrest), mix, 1.0 - (d.has_mask == 1.0 ? apart : 0.0) * saturate(2.0 - min(length(dpdx), length(dpdy)) * 50.0));
                                t = saturate(ta * share.x + tb * share.y + tc * share.z);
                                if (k == 0u) share0 = share;
                                else if (k == 1u) share1 = share;
                                else if (k == 2u) share2 = share;
                                else share3 = share;
                            } else
#endif
                            t = terrain_cells_read(l.mask, l.layer_sampler, d.mask_remap_offset.z, cells, d.splat_st.xy / per_metre, d.mask_remap_scale);
                        } else {
                            t = bindless_array_sample_grad(l.mask, l.layer_sampler, float3(position * d.splat_st.xy, d.mask_remap_offset.z), gx, gy);
                        }
#else
                        float4 t = bindless_array_sample_grad(l.mask, l.layer_sampler, float3(position * d.splat_st.xy, d.mask_remap_offset.z), gx, gy);
#endif
                        mk = t + fade * (d.mask_remap_scale - t);
                    }
                    height = float4(k == 0u ? mk.b : height.x, k == 1u ? mk.b : height.y, k == 2u ? mk.b : height.z, k == 3u ? mk.b : height.w);
                    if (k == 0u) mk0 = mk;
                    else if (k == 1u) mk1 = mk;
                    else if (k == 2u) mk2 = mk;
                    else mk3 = mk;
                }
#ifdef JAGE_TERRAIN_RELIEF
                // near, where a layer has a depth, they meet by the metres they stand over the ground, half of it by their own contrast: short grass has edges, too
                float near = 0.0;
                float4 loose = w;
                if (deep > 0.0 && f.detail.steps != 0u && max(max(w.x, w.y), max(w.z, w.w)) < 0.999) {
                    float t = saturate((distance - f.detail.fade_start) * f.detail.fade_inverse);
                    near = 1.0 - t * t * (3.0 - 2.0 * t);
                }
                if (near > 0.0) {
                    float4 stands = height;
                    LooseGrain lies = loose_grain(grid * f.spacing, pixel);
                    for (uint k = 0u; k < 4u; ++k) {
                        if (corner(w, k) <= 0.0) continue;
                        TerrainLayerData d = records.record(l.first + min(corner(idx, k), l.count - 1u));
                        float over = d.has_mask == 0.0 ? 0.0 : d.mask_remap_offset.w > 0.0 ? (corner(height, k) - d.level) * (0.5 + 0.5 * d.mask_remap_offset.w / deep) : corner(height, k) - d.mask_remap_scale.b;
                        stands = with_corner(stands, k, loose_height(over, lies, corner(idx, k)));
                    }
                    loose = terrain_lifted_weights(w, stands, loose_depth(l.height_blend, pixel));
                }
#endif
                if (soft > 0.0) {
                    for (uint k = 0u; k < 4u; ++k) {
                        if (corner(w, k) <= 0.0) continue;
                        bool masked = records.record(l.first + min(corner(idx, k), l.count - 1u)).has_mask != 0.0;
                        float grain = soft_height(grid * f.spacing, pixel, corner(idx, k), !masked);
                        height = with_corner(height, k, lerp(corner(height, k), masked ? saturate(corner(height, k) + grain - 0.5) : grain, soft));
                    }
                }
#ifdef JAGE_TERRAIN_RELIEF
                float4 whole = w;
#endif
                if (l.height_blend > 0.0) w = terrain_height_blend(w, height, plain * (1.0 - soft), soft > 0.0 ? lerp(l.height_blend, min(l.height_blend, soft_depth(dpdx, dpdy)), soft) : l.height_blend);
                else if (soft > 0.0) w = lerp(w, terrain_lifted_weights(w, height, soft_depth(dpdx, dpdy)), soft);
#ifdef JAGE_TERRAIN_RELIEF
                w = lerp(w, loose, near);
                if (!looks) {
                    if (soft > 0.0 && apart < 1.0) {
                        float4 grain = float4(0.5, 0.5, 0.5, 0.5);
                        for (uint k = 0u; k < 4u; ++k)
                            if (corner(whole, k) > 0.0) grain = with_corner(grain, k, lerp(0.5, soft_height(grid * f.spacing, pixel, corner(idx, k), true), soft));
                        whole = lerp(whole, terrain_lifted_weights(whole, grain, soft_depth(dpdx, dpdy)), soft);
                    }
                    w = lerp(whole, w, apart);
                }
#endif
                broken = true;
                for (uint k = 0u; k < 4u; ++k) {
#ifdef JAGE_TERRAIN_RELIEF
                    if (!looks) break;
#endif
                    float wk = corner(w, k);
                    if (wk <= 0.0) continue;
                    TerrainLayerData d = records.record(l.first + min(corner(idx, k), l.count - 1u));
                    float4 mk = corner(mk0, mk1, mk2, mk3, k);
                    if (d.has_mask != 0.0) masked_by += wk * float3(mk.r - d.metallic, mk.a - d.smoothness, mk.g - 1.0);
#ifdef JAGE_TERRAIN_RELIEF
                    if (d.has_mask != 0.0) o.relief += wk * (mk.b - d.level) * d.mask_remap_offset.w;
#endif
                }
            }
#endif
#if !JAGE_PROFILE_LOW
            if (soft > 0.0 && !broken) {
                float4 height = float4(0.5, 0.5, 0.5, 0.5);
                for (uint k = 0u; k < 4u; ++k)
                    if (corner(w, k) > 0.0) height = with_corner(height, k, lerp(0.5, soft_height(grid * f.spacing, pixel, corner(idx, k), true), soft));
                w = lerp(w, terrain_lifted_weights(w, height, soft_depth(dpdx, dpdy)), soft);
            }
#endif
            for (uint k = 0u; k < 4u; ++k) {
                float wk = corner(w, k);
                if (wk <= 0.0) continue;
                uint li = min(corner(idx, k), l.count - 1u);
                TerrainLayerData d = records.record(l.first + li);
#ifdef JAGE_TERRAIN_RELIEF
                o.soil += wk * d.diffuse_remap_scale.rgb;
#endif
                float3 uvw = float3(position * d.splat_st.xy, float(li));
                float2 gx = dpdx * d.splat_st.xy, gy = dpdy * d.splat_st.xy;
                // past the arrays' last level the layer fades into its mean colour and a flat normal, the limit of its chain
                float fade = saturate(log2(max(max(length(gx), length(gy)) * d.mask_remap_offset.x, 1e-6)) - d.mask_remap_offset.y);
                if (fade >= 1.0) {
                    albedo += wk * d.diffuse_remap_scale.rgb;
                    spec += wk * d.diffuse_remap_scale.a;
                    smooth += wk * d.smoothness;
                    metal += wk * d.metallic;
                    spec_off += wk * d.specular_off;
#if !JAGE_PROFILE_LOW
                    if (maps) {
                        tn_raw += wk * float3(0.0, 0.0, 1.0);
                        tn += wk * float3(0.0, 0.0, 1.0);
                    }
#endif
                    continue;
                }
#ifdef JAGE_TERRAIN_HAS_CELLS
                bool on = d.pad0 != 0.0 && per_metre > 0.0;
                float2 kk = float2(0.0, 0.0);
#ifdef JAGE_TERRAIN_RELIEF
                StochasticCells mine = cells;
#else
#define mine cells
#endif
                float4 tex;
                if (on) {
                    kk = d.splat_st.xy / per_metre;
#ifdef JAGE_TERRAIN_RELIEF
                    mine = cells;
#if !JAGE_PROFILE_LOW && !defined(JAGE_TERRAIN_NO_MASKS)
                    mine = terrain_cells_shared(cells, corner(share0, share1, share2, share3, k));
#endif
#endif
                    tex = terrain_cells_read(l.albedo, l.layer_sampler, float(li), mine, kk, d.diffuse_remap_scale);
                } else {
                    tex = bindless_array_sample_grad(l.albedo, l.layer_sampler, uvw, gx, gy);
                }
#else
                float4 tex = bindless_array_sample_grad(l.albedo, l.layer_sampler, uvw, gx, gy);
#endif
                albedo += wk * lerp(tex.rgb, d.diffuse_remap_scale.rgb, fade);
                spec += wk * lerp(tex.a, d.diffuse_remap_scale.a, fade);
                smooth += wk * d.smoothness;
                metal += wk * d.metallic;
                spec_off += wk * d.specular_off;
#if !JAGE_PROFILE_LOW
                if (maps) {
#ifdef JAGE_TERRAIN_HAS_CELLS
                    float2 raw_xy;
                    if (on) raw_xy = terrain_cells_normal(l.normal, l.layer_sampler, float(li), mine, kk, d.normal_scale, stochastic_lean(d.pad0)) * (1.0 - fade);
                    else raw_xy = (bindless_array_sample_grad(l.normal, l.layer_sampler, uvw, gx, gy).rg * 2.0 - 1.0) * d.normal_scale * (1.0 - fade);
#ifndef JAGE_TERRAIN_RELIEF
#undef mine
#endif
#else
                    float2 raw_xy = (bindless_array_sample_grad(l.normal, l.layer_sampler, uvw, gx, gy).rg * 2.0 - 1.0) * d.normal_scale * (1.0 - fade);
#endif
#ifdef JAGE_TERRAIN_RELIEF
                    // the slopes the field's points hold already leave the map: what stays is finer than they are
                    float held = d.mask_remap_offset.w != 0.0 && d.has_mask != 0.0 ? l.relief_share : 0.0;
                    if (held > 0.0) {
                        if (l.relief_texel <= pixel) raw_xy *= 1.0 - held;
                        else {
                            float2 fx = float2(l.relief_texel, 0.0) * d.splat_st.xy, fy = float2(0.0, l.relief_texel) * d.splat_st.xy;
                            float gone = saturate(log2(max(max(length(fx), length(fy)) * d.mask_remap_offset.x, 1e-6)) - d.mask_remap_offset.y);
#ifdef JAGE_TERRAIN_HAS_CELLS
                            float2 coarse;
                            if (on) {
                                StochasticCells wide = mine;
                                wide.dx = float2(l.relief_texel * per_metre, 0.0); wide.dy = float2(0.0, l.relief_texel * per_metre);
                                coarse = terrain_cells_normal(l.normal, l.layer_sampler, float(li), wide, kk, d.normal_scale, stochastic_lean(d.pad0));
                            } else coarse = (bindless_array_sample_grad(l.normal, l.layer_sampler, uvw, fx, fy).rg * 2.0 - 1.0) * d.normal_scale;
#else
                            float2 coarse = (bindless_array_sample_grad(l.normal, l.layer_sampler, uvw, fx, fy).rg * 2.0 - 1.0) * d.normal_scale;
#endif
                            raw_xy -= held * (1.0 - gone) * coarse;
                        }
                    }
#endif
                    float2 raw_signed = raw_xy * float2(sign(d.splat_st.x), sign(d.splat_st.y));
                    tn_raw += wk * float3(raw_signed, sqrt(saturate(1.0 - dot(raw_signed, raw_signed))));
                    // x along +u, y toward the image's top row: +x and -z for a positive repeat, each mirrored with its sign
                    float2 xy = raw_xy * float2(sign(d.splat_st.x), -sign(d.splat_st.y));
                    tn += wk * float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
                }
#endif
            }
            o.albedo = albedo; o.specular = spec; o.smoothness = smooth; o.metallic = metal;
#if !JAGE_PROFILE_LOW && !defined(JAGE_TERRAIN_NO_MASKS)
            o.metallic += masked_by.x; o.smoothness += masked_by.y; o.occlusion = 1.0 + masked_by.z;
#endif
            if (!all_spec_off) o.specular_off = spec_off;
#if !JAGE_PROFILE_LOW
            if (maps) {
                o.normal_ts = dot(tn_raw, tn_raw) > 0.0 ? normalize(tn_raw) : float3(0.0, 0.0, 1.0);
                float3 tx = normalize(float3(1.0, 0.0, 0.0) - n * n.x);
                float3 tz = cross(tx, n);
                o.normal = normalize(tx * tn.x + tz * tn.y + n * max(tn.z, 1e-4));
            }
#endif
        } else {
            float spec_off = 0.0;
            for (uint k = 0u; k < 4u; ++k) {
                float wk = corner(w, k);
                if (wk <= 0.0) continue;
                uint li = min(corner(idx, k), l.count - 1u);
                spec_off += wk * records.record(l.first + li).specular_off;
            }
            o.specular_off = spec_off;
        }
    }
    if (far > 0.0) {
        float2 uv = grid * f.world_inverse;
        float4 cm = bindless_array_sample_grad(l.colour, l.colour_sampler, float3(uv, 0.0), dpdx * f.world_inverse / f.spacing, dpdy * f.world_inverse / f.spacing);
        o.albedo = lerp(o.albedo, cm.rgb, far);
        o.specular = lerp(o.specular, 0.0, far);
        o.smoothness = lerp(o.smoothness, cm.a, far);
        o.metallic = lerp(o.metallic, 0.0, far);
#ifndef JAGE_TERRAIN_NO_MASKS
        o.occlusion = o.occlusion + far * (1.0 - o.occlusion);
#endif
        o.normal = normalize(lerp(o.normal, n, far));
        o.normal_ts = normalize(lerp(o.normal_ts, float3(0.0, 0.0, 1.0), far));
    }
    return o;
}
// source: own, manual 42 "Material"
public TerrainSurfaceOut terrain_surface_of<R : ITerrainLayerRecords>(R records, TerrainFrame f, TerrainLayers l, uint slot, float2 local, float2 grid, float2 position, float2 dpdx, float2 dpdy, float distance, float3 n) {
    return terrain_surface_with(records, terrain_array_texels(f), f, l, slot, local, grid, position, dpdx, dpdy, distance, n);
}
