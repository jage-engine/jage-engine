// source: own, manual 15 "Scene clipmap"
// The scene clipmap's distance field (manual 15, "Scene clipmap").
#include "scene_clipmap_common.slang"

// the Chebyshev distance to the nearest solid voxel, 0 solid, 5 none within 4; 8 voxels of 4 bits a texel ----
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
Texture3D<uint> gOcc;
JAGE_IMAGE_FORMAT("r32ui") WTexture3D<uint> gSdfOut;

// 16 voxels of the row at window-relative block bx (x = 16 bx .. 16 bx + 15) and row (y, z); 0 outside the window
uint occ_block(uint level, int bx, int y, int z) {
    const int n = n_voxels();
    if (bx < 0 || bx * kBrick >= n || y < 0 || y >= n || z < 0 || z >= n) return 0u;
    const ClipmapLevelGpu l = gFrame.level[level];
    const int tx = wrap_mod(bx + l.wrap.x / kBrick, n / kBrick), ty = wrap_mod(y + l.wrap.y, n), tz = wrap_mod(z + l.wrap.z, n);
    return gOcc.Load(int4(tx, ty, l.origin.w + tz, 0)) & 0xFFFFu;
}

groupshared uint gsPart[4][4][2][4];  // per word of the group its four parts' packed distances

// Four threads a word of 8 voxels, each scanning every fourth of the 81 rows within 4 in y and z; the first takes the least.
// A row grows its solid bits by 0 to 4 in x, so all eight voxels test at once (4 * 4 * 8 = 128 invocations, ES 3.1 minimum).
[shader("compute")]
[numthreads(4, 4, 8)]
void csDistance(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    const uint part = tid.z & 3u, zl = tid.z >> 2u;
    const uint3 id = uint3(gid.x * 4u + tid.x, gid.y * 4u + tid.y, gid.z * 2u + zl);
    const uint level = gPush.level;
    const int x0 = int(gPush.ox + id.x * 8u), y = int(gPush.oy + id.y), z = int(gPush.oz + id.z);
    const int n = n_voxels();
    const bool active = id.x * 8u < gPush.sx && id.y < gPush.sy && id.z < gPush.sz && x0 < n && y < n && z < n;
    uint packed = 0x55555555u;
    if (active) {
        const int a = (x0 - 4 + 64 * kBrick) / kBrick - 64;  // floor((x0 - 4) / 16)
        const uint base = uint(x0 - kBrick * a);
        // within[d]: the word's voxels with a solid voxel at most d away, one bit each
        uint within[5] = {0u, 0u, 0u, 0u, 0u};
        for (uint q = part; q < 81u; q += 4u) {
            const int dy = int(q % 9u) - 4, dz = int(q / 9u) - 4;
            const uint ring = uint(max(abs(dy), abs(dz)));
            const uint w = occ_block(level, a, y + dy, z + dz) | (occ_block(level, a + 1, y + dy, z + dz) << 16u);
            if (w == 0u) continue;
            uint grown = w;
            for (uint d = 0u; d < 5u; ++d) {
                if (d > 0u) grown |= (w << d) | (w >> d);
                if (d >= ring) within[d] |= (grown >> base) & 0xFFu;
            }
        }
        packed = 0u;
        for (int i = 0; i < 8; ++i) {
            uint d = 5u;
            for (int k = 4; k >= 0; --k) if (((within[k] >> uint(i)) & 1u) != 0u) d = uint(k);
            packed |= d << uint(4 * i);
        }
    }
    gsPart[tid.x][tid.y][zl][part] = packed;
    GroupMemoryBarrierWithGroupSync();
    if (!active || part != 0u) return;
    uint out = 0u;
    for (int i = 0; i < 8; ++i) {
        uint d = 5u;
        for (uint k = 0u; k < 4u; ++k) d = min(d, (gsPart[tid.x][tid.y][zl][k] >> uint(4 * i)) & 15u);
        out |= d << uint(4 * i);
    }
    const ClipmapLevelGpu l = gFrame.level[level];
    gSdfOut.Store(uint3(uint(wrap_mod(x0 + l.wrap.x, n) / 8), uint(wrap_mod(y + l.wrap.y, n)), uint(l.origin.w + wrap_mod(z + l.wrap.z, n))), out);
}
