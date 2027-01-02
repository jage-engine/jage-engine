// source: own, manual 15 "Scene clipmap"
// The scene clipmap's cell reach (manual 15, "Scene clipmap").
#include "scene_clipmap_common.slang"

// per cell its trace origin and whether the line to each of its 26 neighbours' origins is free ----
Texture3D<uint> gSdf;

// the distance value of a window-relative voxel; 5 where none stands
uint sdf_at(uint level, int3 p) {
    const int n = n_voxels();
    if (any(p < gFrame.derived_lo[level].xyz) || any(p >= gFrame.derived_hi[level].xyz)) return 5u;
    const ClipmapLevelGpu l = gFrame.level[level];
    const int tx = wrap_mod(p.x + l.wrap.x, n), ty = wrap_mod(p.y + l.wrap.y, n), tz = wrap_mod(p.z + l.wrap.z, n);
    return (gSdf.Load(int4(tx / 8, ty, l.origin.w + tz, 0)) >> uint(4 * (tx & 7))) & 15u;
}
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba8") WTexture3D<float4> gReachOut;

// the free voxel of a cell farthest from a surface (the first in x, y, z order on a tie), -1 when all eight are solid
int cell_origin(uint level, int3 cell) {
    int pick = -1;
    uint farthest = 0u;
    for (int k = 0; k < 8; ++k) {
        const uint d = sdf_at(level, cell * 2 + int3(k & 1, (k >> 1) & 1, k >> 2));
        if (d > farthest) { farthest = d; pick = k; }
    }
    return pick;
}

groupshared uint gsBit[27];  // per lane its bit of the reach word: one writer a word, no atomic
groupshared int gsOrigin[27];
groupshared uint gsSolid;  // the cell's eight voxels, a bit each

// One group a cell: lane q < 27 finds the origin of the cell or neighbour q, then lane q < 26 tests the line to neighbour q and
// lane 26 the cell's own voxels.
[shader("compute")]
[numthreads(32, 1, 1)]
void csReach(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint level = gPush.level;
    const int3 cell = int3(int(gPush.ox + group.x), int(gPush.oy + group.y), int(gPush.oz + group.z));
    const int c = n_cells();
    if (any(cell >= c)) return;
    if (lane < 27u) gsBit[lane] = 0u;
    if (lane < 27u) {
        const int3 nc = cell + int3(int(lane) % 3, (int(lane) / 3) % 3, int(lane) / 9) - 1;
        gsOrigin[lane] = all(nc >= 0) && all(nc < c) ? cell_origin(level, nc) : -1;
    }
    GroupMemoryBarrierWithGroupSync();
    const int k = gsOrigin[13];
    if (lane == 26u) {
        uint solid = 0u;
        for (int q = 0; q < 8; ++q) if (sdf_at(level, origin_voxel(cell, q)) == 0u) solid |= 1u << uint(q);
        gsSolid = solid;
        uint own = k < 0 ? 1u << 29u : uint(k) << 26u;
        if (solid != 0u) own |= 1u << 30u;
        gsBit[26] = own;
    } else if (lane < 26u && k >= 0) {
        const int n = int(lane) < 13 ? int(lane) : int(lane) + 1;
        const int nk = gsOrigin[n];
        if (nk >= 0) {
            const int3 nc = cell + int3(n % 3, (n / 3) % 3, n / 9) - 1;
            const int3 o = origin_voxel(cell, k);
            const int3 delta = origin_voxel(nc, nk) - o;
            const int steps = max(abs(delta.x), max(abs(delta.y), abs(delta.z)));
            bool open = true;
            for (int i = 1; i < steps && open; ++i) {
                const int3 p = o + floor_div3(delta * (2 * i) + int3(steps, steps, steps), 2 * steps);
                if (sdf_at(level, p) == 0u) open = false;
            }
            if (open) gsBit[lane] = 1u << lane;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    uint bits = 1u << 31u;
    for (uint q = 0u; q < 27u; ++q) bits |= gsBit[q];
    const ClipmapLevelGpu l = gFrame.level[level];
    const uint3 texel = uint3(uint(wrap_mod(cell.x + l.wrap.x / 2, c)), uint(wrap_mod(cell.y + l.wrap.y / 2, c)), uint(l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c)));
    gReachOut.Store(texel, pack_bytes(bits));
    // the texture's second half is what the forward passes read: the cell's voxels, the lower and the upper four a byte each at their bits in a layer of 4 x 4 voxels, and above
    // them 16 bits of the word, the 13 neighbours after the cell and its origin. A line between two origins is the same voxels from both ends, so the other 13 are theirs to tell.
    const uint4 rows = (uint4(gsSolid) >> uint4(0u, 2u, 4u, 6u)) & 3u;
    gReachOut.Store(texel + uint3(0u, 0u, gFrame.dims.z * uint(c)), pack_bytes(rows.x | (rows.y << 4u) | (rows.z << 8u) | (rows.w << 12u) | (bits >> 13u) << 16u));
}
