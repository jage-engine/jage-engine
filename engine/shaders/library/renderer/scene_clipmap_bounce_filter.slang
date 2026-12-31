// source: own, manual 15 "Scene clipmap"
// The scene clipmap's bounce filter (manual 15, "Scene clipmap"): a cell's gathered pair averaged with the neighbours it reaches that hold its front's light.
#include "scene_clipmap_common.slang"

Texture3D<float4> gReach;
Texture3D<float4> gBounceRaw;
Texture3D<float4> gBounceDirRaw;
StructuredBuffer<uint> gLightBricks;  // per brick: level, then its first cell (window-relative)
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gBounceOut;
JAGE_IMAGE_FORMAT("rgba8") WTexture3D<float4> gBounceDirOut;

int3 cell_texel(ClipmapLevelGpu l, int3 cell, int c) {
    return int3(wrap_mod(cell.x + l.wrap.x / 2, c), wrap_mod(cell.y + l.wrap.y / 2, c), l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c));
}
// whether a cell's reach bits hold the neighbour one step `d` away
bool reaches(uint bits, int3 d) {
    const int k = (d.z + 1) * 9 + (d.y + 1) * 3 + d.x + 1;
    return ((bits >> uint(k > 13 ? k - 1 : k)) & 1u) != 0u;
}

// the front a raw mean's alpha names: the distance field's central difference at the cell's origin, zero where every ray counted
int3 front_of(float code) {
    const int c = int(code + 0.5);
    return int3(c % 11, (c / 11) % 11, c / 121) - 5;
}
// a neighbour joins when it left no ray out, or left out the rays of the cell's own front within about 18 degrees
bool same_front(int3 own, int3 other) {
    if (all(other == 0)) return true;
    const int along = front_dot(own, other);
    return along > 0 && along * along * 10 >= 9 * front_dot(own, own) * front_dot(other, other);
}

// Eight groups a brick, a thread a cell: taps 1 and 0.5 an axis over the 26 neighbours whose light a reader may take.
[shader("compute")]
[numthreads(4, 4, 4)]
void csBounceFilter(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint brick = group.x / 2u;
    if (brick >= gPush.count) return;
    const uint word = gLightBricks[brick * 4u], level = word & 255u;
    const bool part = (word & (1u << 24u)) != 0u;  // kLightPart (scene_clipmap_gather.slang): every traced cell of it was gathered
    const int3 cell = int3(int(gLightBricks[brick * 4u + 1u]), int(gLightBricks[brick * 4u + 2u]), int(gLightBricks[brick * 4u + 3u])) + int3(int(group.x % 2u), int(group.y), int(group.z)) * 4 + int3(thread);
    const ClipmapLevelGpu l = gFrame.level[level];
    const int c = n_cells();
    const int3 texel = cell_texel(l, cell, c);
    const float4 own_dir = gBounceDirRaw.Load(int4(texel, 0));
    if (own_dir.a < 0.5) {
        gBounceOut.Store(uint3(texel), float4(0.0, 0.0, 0.0, 0.0));
        gBounceDirOut.Store(uint3(texel), float4(0.5, 0.5, 0.5, 0.0));
        return;
    }
    const uint4 rb = unpack_bytes(gReach.Load(int4(texel, 0)));
    const uint reach = rb.x | (rb.y << 8u) | (rb.z << 16u) | (rb.w << 24u);
    const float4 own = gBounceRaw.Load(int4(texel, 0));
    const int3 front = front_of(own.a);
    float3 m = own.rgb;
    float3 toward = (own_dir.xyz * 2.0 - 1.0) * luma(m);
    float sum = 1.0;
    for (int k = 0; k < 27; ++k) {
        const int3 d = int3(k % 3, (k / 3) % 3, k / 9) - 1;
        if (all(d == 0) || !reaches(reach, d)) continue;
        const int3 nc = cell + d;
        if (any(nc < 0) || any(nc >= c) || !(part ? cell_traced(level, nc) : cell_lit(level, nc))) continue;
        const int3 nt = cell_texel(l, nc, c);
        const float4 nd = gBounceDirRaw.Load(int4(nt, 0));
        if (nd.a < 0.5) continue;
        const float w = (d.x != 0 ? 0.5 : 1.0) * (d.y != 0 ? 0.5 : 1.0) * (d.z != 0 ? 0.5 : 1.0);
        const float4 raw = gBounceRaw.Load(int4(nt, 0));
        if (!same_front(front, front_of(raw.a))) continue;
        const float3 nm = raw.rgb;
        m += nm * w;
        toward += (nd.xyz * 2.0 - 1.0) * luma(nm) * w;
        sum += w;
    }
    m /= sum;
    const float lm = luma(m);
    float3 dir = lm > 0.0 ? toward / (sum * lm) : float3(0.0, 0.0, 0.0);
    const float len = length(dir);
    if (len > 1.0) dir /= len;
    gBounceOut.Store(uint3(texel), float4(m, 1.0));
    gBounceDirOut.Store(uint3(texel), float4(dir * 0.5 + 0.5, 1.0));
}
