// The scene clipmap's sky visibility filter (manual 15, "Scene clipmap"): each cell's L1 averaged over the cells within two steps that it
// reaches through free cells, so the filter never crosses a wall. With a count of 1 the cells take the mark of one that holds no sky.
#include "scene_clipmap_common.slang"

Texture3D<float4> gReach;
Texture3D<float4> gSkyRaw;
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gSkyOut;

static const float kTap[3] = {1.0, 0.7, 0.25};

// source: own, manual 15 "Scene clipmap"
uint3 cell_texel(ClipmapLevelGpu l, int3 cell, int c) {
    return uint3(uint(wrap_mod(cell.x + l.wrap.x / 2, c)), uint(wrap_mod(cell.y + l.wrap.y / 2, c)), uint(l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c)));
}
// whether a cell's reach bits hold the neighbour one step `d` away
// source: own, manual 15 "Scene clipmap"
bool reaches(uint bits, int3 d) {
    const int k = (d.z + 1) * 9 + (d.y + 1) * 3 + d.x + 1;
    return ((bits >> uint(k > 13 ? k - 1 : k)) & 1u) != 0u;
}

// source: own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(4, 4, 4)]
void csFilter(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.sx || id.y >= gPush.sy || id.z >= gPush.sz) return;
    const ClipmapLevelGpu l = gFrame.level[gPush.level];
    const int c = n_cells();
    const int3 cell = int3(int(gPush.ox + id.x), int(gPush.oy + id.y), int(gPush.oz + id.z));
    if (any(cell >= c)) return;
    const uint3 texel = cell_texel(l, cell, c);
    if (gPush.count != 0u) { gSkyOut.Store(texel, float4(-1.0, 0.0, 0.0, 0.0)); return; }
    const float4 own = gSkyRaw.Load(int4(int3(texel), 0));
    if (own.x < 0.0) { gSkyOut.Store(texel, own); return; }
    // the reach of the cell and of its 26 neighbours: a cell two steps away counts when the path through the first step is free
    uint reach[27];
    for (int k = 0; k < 27; ++k) {
        const int3 nc = cell + int3(k % 3, (k / 3) % 3, k / 9) - 1;
        reach[k] = 0u;
        if (any(nc < 0) || any(nc >= c)) continue;
        const uint4 b = unpack_bytes(gReach.Load(int4(int3(cell_texel(l, nc, c)), 0)));
        reach[k] = b.x | (b.y << 8u) | (b.z << 16u) | (b.w << 24u);
    }
    float4 acc = own;
    float sum = 1.0;
    for (int k = 0; k < 125; ++k) {
        const int3 d = int3(k % 5, (k / 5) % 5, k / 25) - 2;
        if (all(d == 0)) continue;
        const int3 nc = cell + d;
        if (any(nc < 0) || any(nc >= c)) continue;
        const int3 first = clamp(d, -1, 1), second = d - first;
        if (!reaches(reach[13], first)) continue;
        if (any(second != 0) && !reaches(reach[(first.z + 1) * 9 + (first.y + 1) * 3 + first.x + 1], second)) continue;
        const float4 v = gSkyRaw.Load(int4(int3(cell_texel(l, nc, c)), 0));
        if (v.x < 0.0) continue;
        const float w = kTap[abs(d.x)] * kTap[abs(d.y)] * kTap[abs(d.z)];
        acc += v * w;
        sum += w;
    }
    gSkyOut.Store(texel, acc / sum);
}
