// The field of the terrain's relief around a camera (manual 42): the layers' and the patches' heights, then the water and the slopes.
// source: asirvatham2005, own, manual 42 "Relief"
#include "jage_terrain_cells.slang"
import terrain_cdlod_common;
import terrain_relief;
import bindless_array;
#include "bindless_ops.slang"

// The terrain's header with the relief's words, the kComposeWords below, then four words a tile of 8 x 8 points
StructuredBuffer<uint> gDrawBuffer;
[format("rg16f")] RWTexture2DArray<float2> gGroundOut;
[format("r16f")] RWTexture2DArray<float> gHeightOut;
[format("rgba16f")] RWTexture2DArray<float4> gSurfaceOut;
[format("r16f")] RWTexture2DArray<float> gDetailOut;

// A compile without the terrain's relief, as a sweep of the library makes in the low profile, has empty kernels
#ifdef JAGE_TERRAIN_RELIEF
static const uint kCompose = kDetailWord + 12u;
static const uint kComposeTiles = kCompose + 20u;

struct ReliefTile { uint ring; uint near; uint slot; int2 at; };
ReliefTile relief_tile(uint index) {
    uint w = kComposeTiles + index * 4u, packed = gDrawBuffer[w];
    ReliefTile t;
    t.ring = packed & 0xFu; t.near = (packed >> 4u) & 0xFFu; t.slot = packed >> 16u;
    t.at = int2(asint(gDrawBuffer[w + 1u]), asint(gDrawBuffer[w + 2u])) * 8;
    return t;
}

// 1 where the relief stands, 0 at a cut quad and at a border no other tile draws: it runs out over the quad before
float relief_taper(TerrainFrame f, ReliefTile t, float2 local) {
    int2 q = clamp(int2(local), int2(0, 0), int2(int(f.quads) - 1, int(f.quads) - 1));
    float2 r = local - float2(q);
    float keep = 1.0;
    for (int z = -1; z <= 1; ++z)
        for (int x = -1; x <= 1; ++x) {
            int2 at = q + int2(x, z);
            int2 out2 = int2(at.x < 0 ? -1 : at.x >= int(f.quads) ? 1 : 0, at.y < 0 ? -1 : at.y >= int(f.quads) ? 1 : 0);
            bool gone = false;
            if (out2.x != 0 || out2.y != 0) {
                uint side = uint((out2.y + 1) * 3 + out2.x + 1);
                gone = ((t.near >> (side > 4u ? side - 1u : side)) & 1u) == 0u;
            }
            if (!gone) gone = terrain_quad(f.surface, t.slot, at) == kCutQuad;
            if (!gone) continue;
            float2 d = max(max(float2(float(x), float(z)) - r, r - float2(float(x) + 1.0, float(z) + 1.0)), float2(0.0, 0.0));
            keep = min(keep, max(d.x, d.y));
        }
    return saturate(keep);
}

// The heights of the layers and the patches at point `p` of a grid that halves the quads `below` times, and the patches' water
float2 relief_ground(TerrainFrame f, ReliefTile t, int2 p, int below) {
    int span = int(f.quads) << below;
    int2 chunk = p / int2(span, span), first = chunk * int(f.quads);
    float2 local = float2(p - chunk * span) * (1.0 / float(1 << below));
    float texel = f.spacing / float(1 << below);
    float height = 0.0, water = 0.0;
    if (gDrawBuffer[kCompose + 4u] != 0u) {
        TerrainLayers l = {};
        l.albedo = gDrawBuffer[kCompose]; l.normal = 0u; l.layer_sampler = gDrawBuffer[kCompose + 2u];
        l.first = gDrawBuffer[kCompose + 3u]; l.count = gDrawBuffer[kCompose + 4u];
#ifndef JAGE_TERRAIN_NO_MASKS
        l.mask = gDrawBuffer[kCompose + 1u]; l.height_blend = asfloat(gDrawBuffer[kCompose + 5u]);
#endif
#ifdef JAGE_TERRAIN_HAS_CELLS
        l.cells = asfloat(gDrawBuffer[kCompose + 6u]); l.cell_wrap = asfloat(gDrawBuffer[kCompose + 7u]);
#endif
        float2 rel = float2(first - f.origin) + local;
        TerrainSurfaceOut o = terrain_surface(f, l, t.slot, local, float2(first) + local, rel * f.spacing + f.offset, float2(texel, 0.0), float2(0.0, texel), 0.0, terrain_normal(f, t.slot, local));
        height = o.relief;
    }
    relief_patch_heights(f, patch_place(f, local, float2(first) + local), texel, height, water);
    float keep = relief_taper(f, t, local);
    return float2(height, water) * keep;
}
#endif

[shader("compute")]
[numthreads(8, 8, 1)]
void csCompose(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
#ifdef JAGE_TERRAIN_RELIEF
    if (group.x >= gDrawBuffer[kCompose + 9u]) return;
    TerrainFrame f = terrain_frame(gDrawBuffer);
    ReliefTile t = relief_tile(group.x);
    int2 p = t.at + int2(thread.xy);
    uint3 to = uint3(uint2(p & int2(int(f.relief.side) - 1, int(f.relief.side) - 1)), t.ring);
    if (t.slot == 0xFFFFu) { gGroundOut[to] = float2(0.0, 0.0); return; }
    gGroundOut[to] = relief_ground(f, t, p, int(f.relief.rings - t.ring));
#endif
}

// The fine field's tiles: the heights alone
[shader("compute")]
[numthreads(8, 8, 1)]
void csDetail(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
#ifdef JAGE_TERRAIN_RELIEF
    if (group.x >= gDrawBuffer[kCompose + 9u]) return;
    TerrainFrame f = terrain_frame(gDrawBuffer);
    ReliefTile t = relief_tile(group.x);
    int2 p = t.at + int2(thread.xy);
    uint3 to = uint3(uint2(p & int2(int(kDetailSide) - 1, int(kDetailSide) - 1)), t.ring);
    if (t.slot == 0xFFFFu) { gDetailOut[to] = 0.0; return; }
    gDetailOut[to] = relief_ground(f, t, p, int(f.detail.below - t.ring)).x;
#endif
}

#ifdef JAGE_TERRAIN_RELIEF
// The ground at a point of a ring with the water that stands over it: the height drawn, how low the ground lies in its hollow, the water its patches bring
float3 relief_level(TerrainFrame f, ReliefTile t, int2 p) {
    int wrap = int(f.relief.side) - 1;
    float h = bindless_array_load(gDrawBuffer[kCompose + 8u], int4(p & int2(wrap, wrap), int(t.ring), 0)).r;
    uint water = gDrawBuffer[kCompose + 10u];
    if (water == 0u || t.slot == 0xFFFFu) return float3(h, 0.0, 0.0);
    // the hollows of the ring they were found on: the level each runs over at, the water the patches bring it and its depth
    int wring = int(gDrawBuffer[kCompose + 11u]);
    float2 at = float2(p << int(t.ring)) * (1.0 / float(1 << wring));
    int2 corner = int2(floor(at));
    float2 r = at - float2(corner), away = abs(at - float2(int2(asint(gDrawBuffer[kCompose + 12u]), asint(gDrawBuffer[kCompose + 13u]))));
    float held = saturate((float(f.relief.side) * 0.5 - 2.0 - max(away.x, away.y)) * 0.0625), best = 0.0;
    if (held <= 0.0) return float3(h, 0.0, 0.0);
    float2 hollow = float2(0.0, 0.0);
    // the nearest point that belongs to one: its level is flat to its shore
    for (int k = 0; k < 4; ++k) {
        int2 o = int2(k & 1, k >> 1);
        float w = (o.x == 0 ? 1.0 - r.x : r.x) * (o.y == 0 ? 1.0 - r.y : r.y);
        if (w <= best) continue;
        float2 v = bindless_load(water, int3((corner + o) & int2(wrap, wrap), 0)).rg;
        if (v.y > 0.0) { hollow = v; best = w; }
    }
    float depth = frac(hollow.y);
    if (depth <= 0.0) return float3(h, 0.0, 0.0);
    int shift = int(f.relief.rings), span = int(f.quads) << shift;
    int2 c = (p << int(t.ring)) - (t.at << int(t.ring)) / int2(span, span) * span;
    float over = hollow.x - (relief_base_height(terrain_array_texels(f), f, t.slot, c) - f.base), own = floor(hollow.y) * (1.0 / 255.0) * held;
    float share = max(asfloat(gDrawBuffer[kCompose + 14u]) * held, own);
    return float3(max(h, over - (1.0 - share) * depth), saturate((over - h) / depth) * held, own);
}
#endif

[shader("compute")]
[numthreads(8, 8, 1)]
void csFinish(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
#ifdef JAGE_TERRAIN_RELIEF
    if (group.x >= gDrawBuffer[kCompose + 9u]) return;
    TerrainFrame f = terrain_frame(gDrawBuffer);
    ReliefTile t = relief_tile(group.x);
    int2 p = t.at + int2(thread.xy);
    float3 here = relief_level(f, t, p);
    float x0 = relief_level(f, t, p - int2(1, 0)).x, x1 = relief_level(f, t, p + int2(1, 0)).x;
    float z0 = relief_level(f, t, p - int2(0, 1)).x, z1 = relief_level(f, t, p + int2(0, 1)).x;
    float rise = 0.5 / (f.relief.fine * float(1 << int(t.ring)));
    uint3 to = uint3(uint2(p & int2(int(f.relief.side) - 1, int(f.relief.side) - 1)), t.ring);
    gHeightOut[to] = here.x;
    gSurfaceOut[to] = float4((x1 - x0) * rise, (z1 - z0) * rise, here.y, here.z);
#endif
}
