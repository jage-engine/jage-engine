// The scene clipmap's fade (manual 15, "Scene clipmap"): where light changed at once, a cell's bounce is scaled to what is left of its parts, and its direct light loses the lamps that went out.
#define JAGE_CLIPMAP_BOXES 1
#include "scene_clipmap_common.slang"
#include "scene_clipmap_march.slang"
#include "scene_clipmap_lamps.slang"

// per brick: level and a flag, its first cell (window-relative), the factor of the sun's and of the sky's light, the first lamp that went out, the factor of cells no light meets
StructuredBuffer<uint> gFadeBricks;
Texture3D<float4> gReach;
Texture3D<float4> gDirect;       // the cells' direct light, which still holds that of the lamps that went out
Texture3D<float4> gBounceRaw;    // the raw mean and the published one
Texture3D<float4> gBounce;
Texture3D<uint> gParts;          // the shares of the raw mean (parts_of)
RWStructuredBuffer<uint> gFaded;  // seven words a cell: both means, the shares and the direct light, which csFadeKeep stores
static const uint kFadeLamps = 1u << 24u, kFadeWords = 8u;  // scene_clipmap.cpp

// source: own, manual 15 "Scene clipmap"
uint reach_of(int3 texel) {
    const uint4 b = unpack_bytes(gReach.Load(int4(texel, 0)));
    return b.x | (b.y << 8u) | (b.z << 16u) | (b.w << 24u);
}

// The share of a cell's lamp light that the lamps from `first` on leave, by its direct light or by that of the brightest neighbour it reaches; `unlit` without either. `direct`, its own, loses them.
// source: own, manual 15 "Scene clipmap"
float lamps_left(uint level, int3 cell, uint first, float unlit, inout float4 direct) {
    int3 at = march_cell_texel(level, cell);
    uint reach = reach_of(at);
    float held = luma(direct.rgb);
    const bool lit = held > 0.0;
    if (!lit) {
        const uint own = reach;
        const int3 middle = cell;
        for (int k = 0; k < 27; ++k) {
            const int3 d = int3(k % 3, (k / 3) % 3, k / 9) - 1;
            if (all(d == 0) || !reaches(own, d) || any(middle + d < 0) || any(middle + d >= n_cells())) continue;
            const int3 t = march_cell_texel(level, middle + d);
            const float there = luma(gDirect.Load(int4(t, 0)).rgb);
            if (there <= held) continue;
            held = there;
            at = t;
            cell = middle + d;
        }
        if (held <= 0.0) return unlit;
        reach = reach_of(at);
    }
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    const float3 from = gFrame.level[level].place.xyz + (float3(o) + 0.5) * gFrame.level[level].place.w;
    const uint clearance = sdf_at(level, o);
    float3 lost = float3(0.0, 0.0, 0.0);
    for (uint i = first; i < gPush.level; ++i) {
        if (length(gLights[i * 4u].xyz - from) >= gLights[i * 4u].w) continue;
        float3 toward;
        lost += gLights[i * 4u + 1u].rgb * lamp_light(i, level, o, from, clearance, toward);
    }
    // more than the cell holds: its direct light was made without them
    if (luma(lost) > held * 1.05) return 1.0;
    const float left = saturate(1.0 - luma(lost) / held);
    const bool none = left < 0.02;
    // without light its code says alone whether the sun is open
    if (lit) direct = none ? float4(0.0, 0.0, 0.0, float(uint(direct.a) & 1u)) : float4(max(direct.rgb - lost, 0.0), direct.a);
    return none ? 0.0 : left;
}

// Eight groups a brick, a thread a cell. gPush.level: the lamps that went out.
// source: own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(4, 4, 4)]
void csFade(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint brick = group.x / 2u;
    if (brick >= gPush.count) return;
    const uint w = brick * kFadeWords, word = gFadeBricks[w], level = word & 255u;
    const uint3 local = uint3(group.x % 2u, group.y, group.z) * 4u + thread;
    const int3 cell = int3(int(gFadeBricks[w + 1u]), int(gFadeBricks[w + 2u]), int(gFadeBricks[w + 3u])) + int3(local);
    const int3 texel = march_cell_texel(level, cell);
    const float4 raw = gBounceRaw.Load(int4(texel, 0)), shown = gBounce.Load(int4(texel, 0));
    const float2 share = parts_of(gParts.Load(int4(texel, 0)));
    float lamps = max(1.0 - share.x - share.y, 0.0);
    float4 direct = gDirect.Load(int4(texel, 0));
    if ((word & kFadeLamps) != 0u && (luma(direct.rgb) > 0.0 || (lamps > 0.0 && luma(raw.rgb) > 0.0)))
        lamps *= lamps_left(level, cell, gFadeBricks[w + 6u], asfloat(gFadeBricks[w + 7u]), direct);
    const float2 now = share * float2(asfloat(gFadeBricks[w + 4u]), asfloat(gFadeBricks[w + 5u]));
    const float left = now.x + now.y + lamps;
    const float3 mean = min(raw.rgb * left, 65504.0), seen = min(shown.rgb * left, 65504.0);
    const uint at = faded_at(brick, local);
    gFaded[at] = f32tof16(mean.x) | (f32tof16(mean.y) << 16u);
    gFaded[at + 1u] = f32tof16(mean.z) | (f32tof16(raw.w) << 16u);
    gFaded[at + 2u] = f32tof16(seen.x) | (f32tof16(seen.y) << 16u);
    gFaded[at + 3u] = f32tof16(seen.z) | (f32tof16(shown.w) << 16u);
    gFaded[at + 4u] = pack_parts(left > 0.0 ? now / left : float2(0.0, 0.0));
    gFaded[at + 5u] = f32tof16(direct.x) | (f32tof16(direct.y) << 16u);
    gFaded[at + 6u] = f32tof16(direct.z) | (f32tof16(direct.w) << 16u);
}
