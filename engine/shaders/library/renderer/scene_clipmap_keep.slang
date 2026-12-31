// The scene clipmap's gathered pairs into its raw textures (manual 15, "Scene clipmap"): the gather reads the pair it replaces.
#include "scene_clipmap_common.slang"

StructuredBuffer<uint> gLightBricks;  // per brick: level, then its first cell (window-relative)
StructuredBuffer<uint> gGathered;     // three words a cell of the frame's bricks
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gBounceOut;
JAGE_IMAGE_FORMAT("rgba8") WTexture3D<float4> gBounceDirOut;

// a half that is neither negative nor infinite; GLSL ES 3.10 has no 16-bit conversion here. Below 2^-14 it counts steps of 2^-24, whose
// bits as a float a GPU reads as zero (source: khronos-data-format)
float from_half(uint h) { return h < 1024u ? float(h) / 16777216.0 : asfloat((h << 13u) + (112u << 23u)); }

// Eight groups a brick, a thread a cell.
// source: own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(4, 4, 4)]
void csKeep(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    const uint brick = group.x / 2u;
    if (brick >= gPush.count) return;
    const uint level = gLightBricks[brick * 4u] & 255u;
    const uint3 local = uint3(group.x % 2u, group.y, group.z) * 4u + thread;
    const int3 cell = int3(int(gLightBricks[brick * 4u + 1u]), int(gLightBricks[brick * 4u + 2u]), int(gLightBricks[brick * 4u + 3u])) + int3(local);
    const ClipmapLevelGpu l = gFrame.level[level];
    const int c = n_cells();
    const uint3 texel = uint3(int3(wrap_mod(cell.x + l.wrap.x / 2, c), wrap_mod(cell.y + l.wrap.y / 2, c), l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c)));
    const uint at = gathered_at(brick, local);
    const uint a = gGathered[at], b = gGathered[at + 1u], d = gGathered[at + 2u];
    gBounceOut.Store(texel, float4(from_half(a & 0xffffu), from_half(a >> 16u), from_half(b & 0xffffu), from_half(b >> 16u)));
    gBounceDirOut.Store(texel, float4(float(d & 255u), float((d >> 8u) & 255u), float((d >> 16u) & 255u), float(d >> 24u)) / 255.0);
}
