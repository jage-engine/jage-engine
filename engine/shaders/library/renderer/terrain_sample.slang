// World-space CDLOD terrain sampling from the per-frame slot directory block (manual 42).
module terrain_sample;
import bindless;
import bindless_array;
__exported import terrain_surface_core;
import records;
#include "jage_terrain_cells.slang"
#include "bindless_ops.slang"

static const uint kSampleVersion = 1u;
static const uint kSampleFlagFar = 1u;
static const uint kSampleFlagLayers = 2u;
static const uint kSampleFlagColourMap = 4u;
static const uint kSampleFeatureSpecularOff = 1u << 10;
static const uint kSampleHeaderWords = 112u;
static const uint kSampleNearHeaderWord = 32u;
static const uint kSampleFarHeaderWord = 72u;
static const uint kSampleEmptyEntry = 0xFFFFFFFFu;

public struct TerrainSampleSite {
    public uint source;  // 0 none, 1 far, 2 near
    public uint slot;
    public float2 local;
    public float2 grid;
    public float height;
    public float3 face;  // unit face normal of the sampled triangle
};

#if JAGE_BINDLESS_SLOTS
// The slots profile reads no buffer by table index: the block, the layer records and the slots' texels are one record buffer (manual 42)
public static const uint kRecordTerrainSample = 11u;
[vk::binding(kRecordTerrainSample, 2)] public StructuredBuffer<uint> gTerrainSample;
static uint terrain_sample_splat = 0u;
static uint terrain_sample_colour = 0u;
static uint terrain_sample_image = 0u;
// The draw's units of the layer array, the colour map and the unlayered image: handles of the material's own window
// source: own, manual 42 "Sampling the surface from a mesh graph"
public void terrain_sample_textures(uint splat, uint colour, uint image) { terrain_sample_splat = splat; terrain_sample_colour = colour; terrain_sample_image = image; }
#if JAGE_RECORD_TEXTURES
#define terrain_sample_word(byte_offset) record_load(kRecordTerrainSample, byte_offset)
#else
// WGSL reads the record buffer itself: WebGPU binds storage buffers in every stage
#define terrain_sample_word(byte_offset) gTerrainSample[(byte_offset) >> 2u]
#endif
struct SampleBlock {
    uint base;
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint Load(uint at) { return terrain_sample_word(base + at); }
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint2 Load2(uint at) { return uint2(Load(at), Load(at + 4u)); }
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint4 Load4(uint at) {
#if JAGE_RECORD_TEXTURES
        if (((base + at) & 15u) == 0u) return record_load4(kRecordTerrainSample, base + at);
#endif
        return uint4(Load(at), Load(at + 4u), Load(at + 8u), Load(at + 12u));
    }
};
// source: own, manual 42 "Sampling the surface from a mesh graph"
SampleBlock sample_block(uint index) { SampleBlock b; b.base = 0u; return b; }
// source: own, manual 42 "Sampling the surface from a mesh graph"
SampleBlock sample_layer_block(uint word) { SampleBlock b; b.base = word * 4u; return b; }
// A slot's texels in the record buffer: (stride * stride + 1) / 2 words of two codes, then the quads' bytes four a word
struct SampleTexels : ITerrainTexels {
    uint first;
    uint words;
    uint stride;
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint code(uint slot, int2 local) {
        uint i = uint(local.y + 1) * stride + uint(local.x + 1);
        return (terrain_sample_word((first + slot * words + (i >> 1u)) * 4u) >> ((i & 1u) * 16u)) & 0xFFFFu;
    }
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint quad(uint slot, int2 q) {
        uint i = uint(q.y + 1) * (stride - 1u) + uint(q.x + 1);
        return (terrain_sample_word((first + slot * words + (stride * stride + 1u) / 2u + (i >> 2u)) * 4u) >> ((i & 3u) * 8u)) & 0xFFu;
    }
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint2 blend(uint slot, int2 q) { return uint2(0u, 0u); }
};
// source: own, manual 42 "Sampling the surface from a mesh graph"
SampleTexels sample_texels(TerrainFrame f) { SampleTexels t; t.first = f.heights; t.words = f.surface; t.stride = f.stride; return t; }
#else
// source: own, manual 42 "Sampling the surface from a mesh graph"
public void terrain_sample_textures(uint splat, uint colour, uint image) {}
#define SampleBlock ByteAddressBuffer
#define sample_block(index) bindless_buffer(index)
#define sample_layer_block(index) bindless_buffer(index)
#define sample_texels(f) terrain_array_texels(f)
#endif

struct BlockWords : ITerrainWords {
    uint buffer_index;
    uint word_base;
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    uint word(uint index) { return sample_block(buffer_index).Load((word_base + index) * 4u); }
};

struct BindlessTerrainLayers : ITerrainLayerRecords {
    uint buffer_index;
    // source: own, manual 42 "Sampling the surface from a mesh graph"
    TerrainLayerData record(uint index) {
        SampleBlock buf = sample_layer_block(buffer_index);
        uint o = index * 112u;
        uint4 w0 = buf.Load4(o);
        uint4 w1 = buf.Load4(o + 16u);
        uint4 w2 = buf.Load4(o + 32u);
        uint4 w3 = buf.Load4(o + 48u);
        uint4 w4 = buf.Load4(o + 64u);
        uint4 w5 = buf.Load4(o + 80u);
        uint4 w6 = buf.Load4(o + 96u);
        TerrainLayerData d;
        d.splat_st = asfloat(w0);
        d.diffuse_remap_scale = asfloat(w1);
        d.mask_remap_offset = asfloat(w2);
        d.mask_remap_scale = asfloat(w3);
        d.metallic = asfloat(w4.x); d.smoothness = asfloat(w4.y); d.normal_scale = asfloat(w4.z); d.smoothness_source = asfloat(w4.w);
        d.has_mask = asfloat(w5.x); d.splat_sampler = w5.y; d.normal_sampler = w5.z; d.mask_sampler = w5.w;
        d.specular_off = asfloat(w6.x); d.pad0 = asfloat(w6.y); d.pad1 = asfloat(w6.z); d.level = asfloat(w6.w);
        return d;
    }
};

// Signed floor division (source: own, manual 42 "Sampling the surface from a mesh graph")
int sample_floor_div(int a, int b) {
    return a >= 0 ? (a / b) : ((a - b + 1) / b);
}

// source: own, manual 42 "Sampling the surface from a mesh graph"
public uint terrain_sample_mode(uint block) {
    if (block == 0u) return 0u;
    SampleBlock buf = sample_block(block - 1u);
    uint4 head = buf.Load4(0u);
    return head.x == kSampleVersion ? head.y : 0u;
}

// source: own, manual 42 "Sampling the surface from a mesh graph"
TerrainSampleSite sample_triangle(TerrainFrame f, uint source, uint slot, int2 li, float2 fr, float2 grid) {
    TerrainSampleSite s;
    s.source = source;
    s.slot = slot;
    s.local = float2(li) + fr;
    s.grid = grid;
    float a = terrain_height_of(sample_texels(f), f, slot, li);
    float c = terrain_height_of(sample_texels(f), f, slot, li + int2(1, 1));
    float3 face;
    if (fr.x >= fr.y) {
        float b = terrain_height_of(sample_texels(f), f, slot, li + int2(1, 0));
        s.height = a + (b - a) * fr.x + (c - b) * fr.y;
        face = float3(a - b, f.spacing, b - c);
    } else {
        float d = terrain_height_of(sample_texels(f), f, slot, li + int2(0, 1));
        s.height = a + (d - a) * fr.y + (c - d) * fr.x;
        face = float3(d - c, f.spacing, a - d);
    }
    s.face = normalize(face);
    return s;
}

// The place in the terrain's square nearest to one in x and z; the place itself where the block holds no terrain.
// source: own, manual 38 "Mist"
public float2 terrain_sample_inside(uint block, float2 position) {
    if (block == 0u) return position;
    SampleBlock buf = sample_block(block - 1u);
    uint grids = buf.Load(16u);
    BlockWords words = { block - 1u, kSampleNearHeaderWord };
    TerrainFrame f = terrain_frame_of(words);
    if (buf.Load(0u) != kSampleVersion || buf.Load(4u) == 0u || grids == 0u || f.spacing <= 0.0) return position;
    float2 low = f.offset - float2(f.origin) * f.spacing, high = low + float2(float(grids & 0xFFFFu), float(grids >> 16u)) * (float(f.quads) * f.spacing);
    return clamp(position, low + 0.5 * f.spacing, high - 0.5 * f.spacing);
}

// source: own, manual 42 "Sampling the surface from a mesh graph"
public TerrainSampleSite terrain_sample_locate(uint block, float3 position) {
    TerrainSampleSite empty;
    empty.source = 0u; empty.slot = 0u; empty.local = float2(0.0, 0.0); empty.grid = float2(0.0, 0.0);
    empty.height = 0.0; empty.face = float3(0.0, 1.0, 0.0);
    if (block == 0u) return empty;
    if (!isfinite(position.x) || !isfinite(position.y) || !isfinite(position.z)) return empty;
    if (max(abs(position.x), max(abs(position.y), abs(position.z))) > 1.0e7) return empty;

    uint buf_idx = block - 1u;
    SampleBlock buf = sample_block(buf_idx);
    uint4 w0 = buf.Load4(0u);
    if (w0.x != kSampleVersion || w0.y == 0u) return empty;
    uint flags = w0.z;
    uint dir_w = w0.w;
    uint2 grids = buf.Load2(16u);
    uint near_nx = grids.x & 0xFFFFu;
    uint near_nz = grids.x >> 16u;

    // Near directory lookup with its own uniform header handles
    if (dir_w != 0u && near_nx != 0u && near_nz != 0u) {
        BlockWords nw = { buf_idx, kSampleNearHeaderWord };
        TerrainFrame nf = terrain_frame_of(nw);
        if (nf.spacing > 0.0 && nf.quads != 0u) {
            float2 rel = (position.xz - nf.offset) / nf.spacing;
            float2 ri = floor(rel);
            float2 fr = rel - ri;
            int2 gi = int2(ri) + nf.origin;
            int q = int(nf.quads);
            int2 chunk = int2(sample_floor_div(gi.x, q), sample_floor_div(gi.y, q));
            if (chunk.x >= 0 && chunk.y >= 0 && uint(chunk.x) < near_nx && uint(chunk.y) < near_nz) {
                uint entry = (uint(chunk.y) & (dir_w - 1u)) * dir_w + (uint(chunk.x) & (dir_w - 1u));
                uint2 dir_entry = buf.Load2((kSampleHeaderWords + entry * 2u) * 4u);
                uint key = uint(chunk.x) | (uint(chunk.y) << 16u);
                if (dir_entry.x == key && dir_entry.y != kSampleEmptyEntry) {
                    int2 li = gi - chunk * q;
                    float2 local = float2(li) + fr;
                    if (nf.surface != 0u && terrain_cut_of(sample_texels(nf), nf, dir_entry.y, local)) return empty;
                    return sample_triangle(nf, 2u, dir_entry.y, li, fr, float2(gi) + fr);
                }
            }
        }
    }

    // Far directory lookup with its own uniform header handles
    if ((flags & kSampleFlagFar) != 0u) {
        uint far_nx = grids.y & 0xFFFFu;
        uint far_nz = grids.y >> 16u;
        if (far_nx != 0u && far_nz != 0u) {
            BlockWords fw = { buf_idx, kSampleFarHeaderWord };
            TerrainFrame ff = terrain_frame_of(fw);
            if (ff.spacing > 0.0 && ff.quads != 0u) {
                float2 rel = (position.xz - ff.offset) / ff.spacing;
                float2 ri = floor(rel);
                float2 fr = rel - ri;
                int2 gi = int2(ri) + ff.origin;
                int q = int(ff.quads);
                int2 chunk = int2(sample_floor_div(gi.x, q), sample_floor_div(gi.y, q));
                if (chunk.x >= 0 && chunk.y >= 0 && uint(chunk.x) < far_nx && uint(chunk.y) < far_nz) {
                    uint far_word = kSampleHeaderWords + 2u * dir_w * dir_w + uint(chunk.y) * far_nx + uint(chunk.x);
                    uint slot = buf.Load(far_word * 4u);
                    if (slot != kSampleEmptyEntry) {
                        int2 li = gi - chunk * q;
                        float2 local = float2(li) + fr;
                        if (ff.surface != 0u && terrain_cut_of(sample_texels(ff), ff, slot, local)) return empty;
                        return sample_triangle(ff, 1u, slot, li, fr, float2(gi) + fr);
                    }
                }
            }
        }
    }
    return empty;
}

// source: own, manual 42 "Sampling the surface from a mesh graph"
TerrainSurfaceOut eval_sample_branch(uint buf_idx, uint mode, uint flags, TerrainFrame f, TerrainSampleSite site, float2 position_xz, float2 dpdx, float2 dpdy, float distance, float3 n) {
    SampleBlock buf = sample_block(buf_idx);
    uint4 lbuf = buf.Load4(24u);  // words 6..9: layer_buf+1, first, count, splat_array
    uint4 ltex = buf.Load4(40u);  // words 10..13: normal_array, splat_sampler, colour_array, colour_sampler
    TerrainLayers l = {};
    l.albedo = lbuf.w;
    l.normal = ltex.x;
    l.layer_sampler = ltex.y;
    l.colour = ltex.z;
    l.colour_sampler = ltex.w;
    l.first = lbuf.y;
    l.count = lbuf.z;
#ifndef JAGE_TERRAIN_NO_MASKS
    uint2 lmask = buf.Load2(56u);  // words 14..15: mask_array, height blend depth
    l.mask = lmask.x;
    l.height_blend = asfloat(lmask.y);
#endif
#ifdef JAGE_TERRAIN_HAS_CELLS
    float2 cells = asfloat(buf.Load2(112u));
    l.cells = cells.x;
    l.cell_wrap = cells.y;
#endif
#if JAGE_BINDLESS_SLOTS
    l.albedo = terrain_sample_splat; l.normal = 0u; l.colour = terrain_sample_colour;
#ifndef JAGE_TERRAIN_NO_MASKS
    l.mask = 0u; l.height_blend = 0.0;
#endif
#endif

    if (mode == 1u) {
        f.flags = (f.flags | kFlagNoLayers) & ~kFlagMixedSpecularOff;
    }

    bool has_layers = (flags & kSampleFlagLayers) != 0u && l.count != 0u && lbuf.x != 0u;
    if (has_layers && ((f.flags & kFlagNoLayers) == 0u || l.colour != 0u)) {
        BindlessTerrainLayers recs = { lbuf.x - 1u };
        return terrain_surface_with(recs, sample_texels(f), f, l, site.slot, site.local, site.grid, position_xz, dpdx, dpdy, distance, n);
    }

    // Unlayered terrain or layered terrain without a colour map under kFlagNoLayers: mirror terrain_eval_surface fallback
    uint4 base_col = buf.Load4(64u);   // words 16..19
    uint4 mat_s = buf.Load4(80u);      // words 20..23: smoothness, metallic, features, 2D base_map
    uint4 tiling = buf.Load4(96u);     // words 24..27: tiling_offset
    uint image = mat_s.w;
#if JAGE_BINDLESS_SLOTS
    image = terrain_sample_image;
#endif
    float4 t_off = asfloat(tiling);
    TerrainSurfaceOut o;
    o.albedo = asfloat(base_col.xyz);
    if (image != 0u) {
        float2 uv = site.grid * f.spacing * t_off.xy + t_off.zw;
        o.albedo *= bindless_sample_grad(image, ltex.w, uv, dpdx * t_off.xy, dpdy * t_off.xy).rgb;
    }
    o.normal = n;
    o.normal_ts = float3(0.0, 0.0, 1.0);
    o.height_normal = n;
    o.specular = 0.0;
    o.smoothness = asfloat(mat_s.x);
    o.metallic = asfloat(mat_s.y);
    o.planar_uv = float2(0.0, 0.0);
    o.far_blend = 0.0;
    o.specular_off = (mat_s.z & kSampleFeatureSpecularOff) != 0u ? 1.0 : 0.0;
#ifndef JAGE_TERRAIN_NO_MASKS
    o.occlusion = 1.0;
#endif
    return o;
}

// source: own, manual 42 "Sampling the surface from a mesh graph"
public TerrainSurfaceOut terrain_sample_surface(uint block, TerrainSampleSite site, float2 position_xz, float2 dpdx, float2 dpdy, float distance) {
    TerrainSurfaceOut empty;
    empty.albedo = float3(0.5, 0.5, 0.5); empty.normal = float3(0.0, 1.0, 0.0); empty.normal_ts = float3(0.0, 0.0, 1.0); empty.height_normal = float3(0.0, 1.0, 0.0);
    empty.specular = 0.0; empty.smoothness = 0.0; empty.metallic = 0.0; empty.planar_uv = float2(0.0, 0.0); empty.far_blend = 0.0; empty.specular_off = 0.0;
#ifndef JAGE_TERRAIN_NO_MASKS
    empty.occlusion = 1.0;
#endif
    if (block == 0u || site.source == 0u) return empty;

    uint buf_idx = block - 1u;
    SampleBlock buf = sample_block(buf_idx);
    uint4 w0 = buf.Load4(0u);
    if (w0.x != kSampleVersion || w0.y == 0u) return empty;
    uint mode = w0.y;
    uint flags = w0.z;

    // Separate call sites for near and far headers keep resource indices dynamically uniform
    if (site.source == 2u) {
        BlockWords nw = { buf_idx, kSampleNearHeaderWord };
        TerrainFrame nf = terrain_frame_of(nw);
        float3 n = mode == 2u ? terrain_normal_of(sample_texels(nf), nf, site.slot, site.local) : site.face;
        return eval_sample_branch(buf_idx, mode, flags, nf, site, position_xz, dpdx, dpdy, distance, n);
    }
    BlockWords fw = { buf_idx, kSampleFarHeaderWord };
    TerrainFrame ff = terrain_frame_of(fw);
    float3 n = mode == 2u ? terrain_normal_of(sample_texels(ff), ff, site.slot, site.local) : site.face;
    return eval_sample_branch(buf_idx, mode, flags, ff, site, position_xz, dpdx, dpdy, distance, n);
}

// Deterministic world-xz value noise for terrain base blend when no height texture is supplied.
// source: gonzalez2015, mikkelsen2022, own, manual 42 "Sampling the surface from a mesh graph"
public float terrain_base_blend_noise(float2 xz) {
    float2 i = floor(xz);
    float2 f = frac(xz);
    f = f * f * (3.0 - 2.0 * f);
    float a = frac(sin(dot(i, float2(127.1, 311.7))) * 43758.5453);
    float b = frac(sin(dot(i + float2(1.0, 0.0), float2(127.1, 311.7))) * 43758.5453);
    float c = frac(sin(dot(i + float2(0.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
    float d = frac(sin(dot(i + float2(1.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Shared prop-to-terrain base blend weight from height above ground, world normal and material parameters.
// source: own, manual 42 "Sampling the surface from a mesh graph"
public float terrain_base_blend_weight(float above, float3 normal_ws, float height, float falloff, float up_param, float noise, float height_tex) {
    if (height <= 0.0) return 0.0;
    float reach = height + 0.5;
    if (abs(above) > reach) return 0.0;
    float hw = saturate((height - above) / max(falloff, 1e-3));
    hw = saturate(hw + (0.5 - height_tex) * noise * hw * (1.0 - hw) * 4.0);
    float up = smoothstep(0.0, 0.8, normal_ws.y);
    float up_mask = (up_param >= 0.0) ? lerp(1.0, saturate(0.35 + up), up_param) : lerp(1.0, 1.0 - up, -up_param);
    return hw * up_mask;
}

public struct TerrainRootSample {
    public float4 plane;  // xyz unit ground normal, w dot(normal, ground_point)
    public float4 color;  // rgb ground colour at root, a 1 when valid else 0
};

// source: own, manual 42 "Sampling the surface from a mesh graph"
float3 sample_root_colour_branch(uint buf_idx, uint flags, TerrainFrame f, TerrainSampleSite site) {
    SampleBlock buf = sample_block(buf_idx);
    uint4 lbuf = buf.Load4(24u);
    uint4 ltex = buf.Load4(40u);
    uint colour = ltex.z;
    uint colour_sampler = ltex.w;
#if JAGE_BINDLESS_SLOTS
    colour = terrain_sample_colour;
#endif
    bool has_layers = (flags & kSampleFlagLayers) != 0u && lbuf.z != 0u && lbuf.x != 0u;
    if (has_layers && colour != 0u) {
        float2 uv = site.grid * f.world_inverse;
        return bindless_array_sample_level(colour, colour_sampler, float3(uv, 0.0), 0.0).rgb;
    }
    uint4 base_col = buf.Load4(64u);
    float3 col = asfloat(base_col.xyz);
#if !JAGE_BINDLESS_SLOTS
    uint4 mat_s = buf.Load4(80u);
    uint4 tiling = buf.Load4(96u);
    if (mat_s.w != 0u) {
        float4 t_off = asfloat(tiling);
        float2 uv = site.grid * f.spacing * t_off.xy + t_off.zw;
        col *= bindless_sample_level(mat_s.w, colour_sampler, uv, 0.0).rgb;
    }
#endif
    return col;
}

// Vertex-stage ground plane and root colour (three height reads and one colour-map sample).
// source: own, manual 42 "Sampling the surface from a mesh graph"
public TerrainRootSample terrain_sample_root(uint block, float3 root) {
    TerrainRootSample o;
    o.plane = float4(0.0, 1.0, 0.0, 0.0);
    o.color = float4(0.0, 0.0, 0.0, 0.0);
    if (block == 0u) return o;
    TerrainSampleSite site = terrain_sample_locate(block, root);
    if (site.source == 0u) return o;
    uint buf_idx = block - 1u;
    SampleBlock buf = sample_block(buf_idx);
    uint4 w0 = buf.Load4(0u);
    if (w0.x != kSampleVersion || w0.y == 0u) return o;
    float3 col;
    if (site.source == 2u) {
        BlockWords nw = { buf_idx, kSampleNearHeaderWord };
        col = sample_root_colour_branch(buf_idx, w0.z, terrain_frame_of(nw), site);
    } else {
        BlockWords fw = { buf_idx, kSampleFarHeaderWord };
        col = sample_root_colour_branch(buf_idx, w0.z, terrain_frame_of(fw), site);
    }
    o.plane = float4(site.face, dot(site.face, float3(root.x, site.height, root.z)));
    o.color = float4(col, 1.0);
    return o;
}
