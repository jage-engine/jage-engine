// The scene clipmap's faded bounce and direct light into their textures (manual 15, "Scene clipmap"): the fade reads what it replaces.
#include "scene_clipmap_common.slang"

StructuredBuffer<uint> gFadeBricks;  // per brick eight words: level, then its first cell (window-relative)
StructuredBuffer<uint> gFaded;       // seven words a cell
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gBounceRawOut;
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gBounceOut;
JAGE_IMAGE_FORMAT("r32ui") WTexture3D<uint> gPartsOut;
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gDirectOut;
static const uint kFadeLamps = 1u << 24u;  // scene_clipmap.cpp

// Eight groups a brick, a thread a cell.
// source: own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(4, 4, 4)]
void csFadeKeep(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint brick = group.x / 2u;
    if (brick >= gPush.count) return;
    const uint w = brick * 8u, word = gFadeBricks[w], level = word & 255u;
    const uint3 local = uint3(group.x % 2u, group.y, group.z) * 4u + thread;
    const int3 cell = int3(int(gFadeBricks[w + 1u]), int(gFadeBricks[w + 2u]), int(gFadeBricks[w + 3u])) + int3(local);
    const ClipmapLevelGpu l = gFrame.level[level];
    const int c = n_cells();
    const uint3 texel = uint3(int3(wrap_mod(cell.x + l.wrap.x / 2, c), wrap_mod(cell.y + l.wrap.y / 2, c), l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c)));
    const uint at = faded_at(brick, local);
    gBounceRawOut.Store(texel, from_halves(gFaded[at], gFaded[at + 1u]));
    gBounceOut.Store(texel, from_halves(gFaded[at + 2u], gFaded[at + 3u]));
    gPartsOut.Store(texel, gFaded[at + 4u]);
    if ((word & kFadeLamps) != 0u) gDirectOut.Store(texel, from_halves(gFaded[at + 5u], gFaded[at + 6u]));
}
