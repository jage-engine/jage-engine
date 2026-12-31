// source: own, manual 15 "Scene clipmap"
// The scene clipmap's brick upload (manual 15, "Scene clipmap"): occupancy rows and surface cells of the bricks voxelised on the CPU.
#include "scene_clipmap_common.slang"

#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
StructuredBuffer<uint> gBricks;
JAGE_IMAGE_FORMAT("r32ui") WTexture3D<uint> gOccOut;
JAGE_IMAGE_FORMAT("rgba32ui") WTexture3D<uint4> gAttrOut;

[shader("compute")]
[numthreads(64, 1, 1)]
void csScatter(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    if (group.x >= gPush.count) return;
    const uint base = group.x * kBrickWords;
    const uint header = gBricks[base];
    const uint level = header & 255u;
    const bool empty = (header & 256u) != 0u;
    const int3 b = int3(int(gBricks[base + 1u]), int(gBricks[base + 2u]), int(gBricks[base + 3u]));
    const int n = n_voxels(), c = n_cells();
    for (uint r = thread.x; r < 256u; r += 64u) {
        const uint row = empty ? 0u : gBricks[base + 4u + r];
        gOccOut.Store(uint3(uint(b.x), uint(b.y * kBrick + int(r & 15u)), uint(int(level) * n + b.z * kBrick + int(r >> 4u))), row);
    }
    for (uint k = thread.x; k < 512u; k += 64u) {
        const uint at = base + 260u + k * 4u;
        const uint4 a = empty ? uint4(0u, 0u, 0u, 0u) : uint4(gBricks[at], gBricks[at + 1u], gBricks[at + 2u], gBricks[at + 3u]);
        const int3 cc = int3(int(k & 7u), int((k >> 3u) & 7u), int(k >> 6u));
        gAttrOut.Store(uint3(uint(b.x * kCellsPerBrick + cc.x), uint(b.y * kCellsPerBrick + cc.y), uint(int(level) * c + b.z * kCellsPerBrick + cc.z)), a);
    }
}

