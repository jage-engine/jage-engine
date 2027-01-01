// The scene clipmap's bounce gather per cell (manual 15, "Scene clipmap"): the radiance of the cell's ray set as a mean and a direction.
import bindless;
import bindless_volume;
#include "bindless_ops.slang"
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_BOXES 1
#define JAGE_CLIPMAP_HIT 1
#define JAGE_CLIPMAP_PARTS 1
static bool sHeldBounce = true;  // false while the bounce textures hold another place's light
#define JAGE_CLIPMAP_BOUNCE sHeldBounce
#include "scene_clipmap_march.slang"

StructuredBuffer<uint> gLightBricks;  // per brick: level, ray set turn and sets in the mean (a byte each) and two flags, then its first cell (window-relative)
static const uint kLightPart = 1u << 24u, kLightDirectOnly = 1u << 25u, kLightSteady = 1u << 27u, kSteadySets = 8u;  // scene_clipmap.cpp
Texture3D<float4> gBounceRaw;        // the raw pair the cell stored last
Texture3D<float4> gBounceDirRaw;
RWStructuredBuffer<uint> gGathered;   // four words a cell of the frame's bricks: the raw pair and its parts, which csKeep stores once every gather has read the old one

// source: own, manual 15 "Scene clipmap"
void store_pair(uint at, float4 raw, float4 dir, uint parts) {
    const uint3 d = uint3(saturate(dir.xyz) * 255.0 + 0.5);
    gGathered[at] = f32tof16(raw.x) | (f32tof16(raw.y) << 16u);
    gGathered[at + 1u] = f32tof16(raw.z) | (f32tof16(raw.w) << 16u);
    gGathered[at + 2u] = d.x | (d.y << 8u) | (d.z << 16u) | (dir.w > 0.5 ? 255u << 24u : 0u);
    gGathered[at + 3u] = parts;
}

groupshared float4 gsRay[64];   // per lane the radiance its ray read: one writer a word
groupshared float2 gsParts[64];  // and what of it came from the sun and from the sky, as luminances

// whether a lamp or the sun lights a cell
// source: own, manual 15 "Scene clipmap"
bool lit_directly(uint level, int3 cell) {
    const float4 direct = march_float(gFrame.tex.z, level, cell);
    return any(direct.rgb > 0.0) || (gFrame.misc.y != 0u && (uint(direct.a + 0.5) & 1u) != 0u);
}

// One group a cell, one lane a ray of the cell's set under its symmetry; lane 0 sums the mean and the direction in ray order.
// source: own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(64, 1, 1)]
void csGather(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint brick = group.x / uint(kCellsPerBrick);
    if (brick >= gPush.count) return;
    const uint word = gLightBricks[brick * 4u], level = word & 255u;
    const int3 cell = int3(int(gLightBricks[brick * 4u + 1u]), int(gLightBricks[brick * 4u + 2u]), int(gLightBricks[brick * 4u + 3u])) + int3(int(group.x % uint(kCellsPerBrick)), int(group.y), int(group.z));
    const uint at = gathered_at(brick, uint3(group.x % uint(kCellsPerBrick), group.y, group.z));
    const ClipmapLevelGpu l = gFrame.level[level];
    const int3 texel = march_cell_texel(level, cell);
    const uint reach = march_reach(level, cell);
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    sHeldBounce = (word & kLightDirectOnly) == 0u;
    const bool part = (word & kLightPart) != 0u;
    const bool outside = part && !cell_traced(level, cell);  // its reach is another place's
    const uint own = reach_works(reach) && !outside ? sdf_at(level, o) : 5u;
    if (own > 4u) {
        if (lane == 0u) {
            store_pair(at, float4(0.0, 0.0, 0.0, 0.0), float4(0.5, 0.5, 0.5, 0.0), 0u);
        }
        return;
    }
    const float3 from = l.place.xyz + (float3(o) + 0.5) * l.place.w;
    // where lamps elsewhere went out, a cell with light of its own keeps its mean, and its next sets go on behind the last
    const bool steady = (word & kLightSteady) != 0u && lit_directly(level, cell);
    const uint turn = (word >> (steady ? 12u : 8u)) & 15u;
    const uint sym = (cell_symmetry(cell + l.origin.xyz / 2) + turn * 13u) % 48u;
    const uint rays = gFrame.dims.w;
    // a set of at most half the table takes turns with the one behind it
    const uint first = rays <= 32u ? (turn & 1u) * rays : 0u;
    // the front rule: beside a surface the rays that point towards it count nothing
    int3 front = int3(0, 0, 0);
    if (own <= 2u) {
        front = int3(int(sdf_at(level, o + int3(1, 0, 0))) - int(sdf_at(level, o - int3(1, 0, 0))), int(sdf_at(level, o + int3(0, 1, 0))) - int(sdf_at(level, o - int3(0, 1, 0))),
                     int(sdf_at(level, o + int3(0, 0, 1))) - int(sdf_at(level, o - int3(0, 0, 1))));
    }
    float3 mine = float3(0.0, 0.0, 0.0);
    if (lane < rays) {
        const int3 d = apply_symmetry(gFrame.dirs[first + lane].xyz, sym);
        if (front_dot(d, front) >= 0) {
            const float3 dir = normalize(float3(d));
            const ClipmapHit h = march(level, o, d, -1.0);
            uint nearest = 0u;
            float3 normal = -dir;
            float box = -1.0;
            if (gFrame.light.w != 0u) box = box_before(from, dir, h.metres, l.place.w * 2.0, nearest, normal, true, gFrame.light.w == kCellEmitters);
            if (box >= 0.0 && gFrame.light.w == kCellSolidBoxes) mine = box_radiance(nearest, from + dir * box, normal);
            else {
                if (h.metres >= 0.0) mine = clipmap_hit_radiance(h, dir);
                if (box >= 0.0) mine += gBoxes[nearest * kBoxStride + 5u].rgb;
            }
        }
    }
    gsRay[lane] = float4(mine, 0.0);
    gsParts[lane] = sParts;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    float3 sum = float3(0.0, 0.0, 0.0), toward = float3(0.0, 0.0, 0.0);
    float2 parts = float2(0.0, 0.0);
    for (uint r = 0u; r < rays; ++r) {
        sum += gsRay[r].rgb;
        parts += gsParts[r];
        toward += normalize(float3(apply_symmetry(gFrame.dirs[first + r].xyz, sym))) * luma(gsRay[r].rgb);
    }
    float3 m = sum / float(rays);
    toward /= float(rays);
    parts /= float(rays);
    // the raw mean's alpha names the cell's front, so the filter averages only cells that hold the light of one half space
    const int3 fc = front + 5;
    const float code = float(fc.x + 11 * fc.y + 121 * fc.z);
    // the mean of the cell's ray sets goes on while its front is the same; a later set weighs more, so light that still settled in the first ones fades
    const uint told = (word >> 16u) & 255u, sets = steady ? max(told, kSteadySets) : told;
    if (sets > 1u && (!part || cell_lit(level, cell))) {
        const float4 kept = gBounceRaw.Load(int4(texel, 0)), kept_dir = gBounceDirRaw.Load(int4(texel, 0));
        if (kept_dir.a > 0.5 && kept.a == code) {
            const float share = 2.0 / float(sets + 1u);
            toward = lerp((kept_dir.xyz * 2.0 - 1.0) * luma(kept.rgb), toward, share);
            m = lerp(kept.rgb, m, share);
            parts = lerp(parts_of(gParts.Load(int4(texel, 0))) * luma(kept.rgb), parts, share);
        }
    }
    const float lm = luma(m);
    float3 dir = lm > 0.0 ? toward / lm : float3(0.0, 0.0, 0.0);
    const float len = length(dir);
    if (len > 1.0) dir /= len;
    store_pair(at, float4(min(m, 65504.0), code), float4(dir * 0.5 + 0.5, 1.0), pack_parts(lm > 0.0 ? parts / lm : float2(0.0, 0.0)));
}
