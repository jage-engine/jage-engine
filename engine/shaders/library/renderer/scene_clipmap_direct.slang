// The scene clipmap's direct light per cell (manual 15, "Scene clipmap"): the sun and local lights visible from each cell.
#define JAGE_CLIPMAP_BOXES 1
#include "scene_clipmap_common.slang"
#include "scene_clipmap_march.slang"
#include "scene_clipmap_lamps.slang"

Texture3D<float4> gReach;
StructuredBuffer<uint> gLightBricks;  // per brick: level, then its first cell (window-relative)
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gDirectOut;

groupshared float4 gsLight[16];  // per lane the irradiance it found, a the sun's lane open: one writer a word
groupshared float4 gsToward[16];

// source: cigolle2014, own, manual 15 "Scene clipmap"
uint octahedral5(float3 v) {
    const float l = abs(v.x) + abs(v.y) + abs(v.z);
    if (l <= 0.0) return 0u;
    float2 e = v.xy / l;
    if (v.z < 0.0) e = (1.0 - abs(e.yx)) * select(e.xy >= 0.0, float2(1.0, 1.0), float2(-1.0, -1.0));
    const uint2 q = uint2(round(saturate(e * 0.5 + 0.5) * 31.0));
    return q.x | (q.y << 5u);
}

// One group a cell: lane 0 marches towards the sun, lane k the k-th light of the list that reaches the cell; lane 0 sums in lane order.
// source: w3c2018, own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(16, 1, 1)]
void csDirect(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint brick = group.x / uint(kCellsPerBrick);
    if (brick >= gPush.count) return;
    const uint level = gLightBricks[brick * 4u] & 255u;
    const int3 cell = int3(int(gLightBricks[brick * 4u + 1u]), int(gLightBricks[brick * 4u + 2u]), int(gLightBricks[brick * 4u + 3u])) + int3(int(group.x % uint(kCellsPerBrick)), int(group.y), int(group.z));
    const ClipmapLevelGpu l = gFrame.level[level];
    const int3 texel = march_cell_texel(level, cell);
    const uint4 rb = unpack_bytes(gReach.Load(int4(texel, 0)));
    const uint reach = rb.x | (rb.y << 8u) | (rb.z << 16u) | (rb.w << 24u);
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    const uint clearance = sdf_at(level, o);
    // a cell works with a valid reach, an origin and a surface within four voxels of it
    if ((reach & (1u << 29u)) != 0u || (reach & (1u << 31u)) == 0u || clearance > 4u) {
        if (lane == 0u) gDirectOut.Store(uint3(texel), float4(0.0, 0.0, 0.0, 0.0));
        return;
    }
    const float3 from = l.place.xyz + (float3(o) + 0.5) * l.place.w;
    float4 mine = float4(0.0, 0.0, 0.0, 0.0);
    float3 toward = float3(0.0, 0.0, 0.0);
    if (lane == 0u) {
        if (gFrame.misc.y != 0u && march(level, o, gFrame.sun.xyz, -1.0).metres < 0.0 && !boxed(from, normalize(float3(gFrame.sun.xyz)), -1.0, l.place.w)) mine.a = 1.0;
    } else if (lane <= gFrame.light.y) {
        int pick = -1;
        uint found = 0u;
        for (uint i = 0u; i < gFrame.light.x && pick < 0; ++i) {
            const float4 pr = gLights[i * 4u];
            if (length(pr.xyz - from) >= pr.w) continue;
            ++found;
            if (found == lane) pick = int(i);
        }
        if (pick >= 0) mine.rgb = gLights[uint(pick) * 4u + 1u].rgb * lamp_light(uint(pick), level, o, from, clearance, toward);
    }
    gsLight[lane] = mine;
    gsToward[lane] = float4(toward, 0.0);
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    float3 sum = float3(0.0, 0.0, 0.0), mean = float3(0.0, 0.0, 0.0);
    for (uint k = 1u; k < 16u; ++k) {
        sum += gsLight[k].rgb;
        mean += gsToward[k].xyz * dot(gsLight[k].rgb, float3(0.2126, 0.7152, 0.0722));
    }
    const uint code = (gsLight[0].a > 0.5 ? 1u : 0u) | (octahedral5(mean) << 1u);
    gDirectOut.Store(uint3(texel), float4(sum, float(code)));
}
