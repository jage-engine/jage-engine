// The scene clipmap's sky visibility per cell (manual 15, "Scene clipmap").
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_BOXES 1
#include "scene_clipmap_march.slang"

// sky visibility per cell: a ray mask and its L1 projection ----
Texture3D<float4> gReach;
Texture3D<uint4> gAttr;
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("r32ui") WTexture3D<uint> gMaskOut;
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gSkyOut;

groupshared uint gsOpen[64];  // per lane 1 when its ray left the clipmap, 2 when it met the back of a face, 3 a moving thing or a front farther than kHollow: one writer a word, no atomic
groupshared uint gsMore;
static const float kHollow = 2.2;  // metres: the inside of a closed thing no wider than this is no room

// whether a ray met the back of a face: on the axes it crossed into the solid voxel, faces look along it and none against it
// source: own, manual 15 "Scene clipmap"
bool met_back(ClipmapHit h) {
    const uint faces = gAttr.Load(int4(march_cell_texel(h.level, floor_div2(h.solid)), 0)).w >> 26u;
    const int3 d = h.solid - h.free;
    const uint along = (d.x > 0 ? 1u : d.x < 0 ? 2u : 0u) | (d.y > 0 ? 4u : d.y < 0 ? 8u : 0u) | (d.z > 0 ? 16u : d.z < 0 ? 32u : 0u);
    const uint against = ((along & 21u) << 1u) | ((along >> 1u) & 21u);
    return (faces & along) != 0u && (faces & against) == 0u;
}

// One group a cell, one thread a ray: the marches run side by side, the first thread sums the L1 in ray order. A cell that sees
// little sky traces the ray set again under further symmetries (2, 4, then up to the tier's rounds) and averages the rounds.
[shader("compute")]  // source: ramamoorthi2001, own, manual 15 "Scene clipmap"
[numthreads(64, 1, 1)]
void csTrace(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint level = gPush.level;
    const int3 cell = int3(int(gPush.ox + group.x), int(gPush.oy + group.y), int(gPush.oz + group.z));
    const int c = n_cells();
    if (any(cell >= c)) return;
    const ClipmapLevelGpu l = gFrame.level[level];
    const uint3 texel = uint3(uint(wrap_mod(cell.x + l.wrap.x / 2, c)), uint(wrap_mod(cell.y + l.wrap.y / 2, c)), uint(l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c)));
    const uint words = gFrame.misc.z;
    const uint4 rb = unpack_bytes(gReach.Load(int4(int3(texel), 0)));
    const uint reach = rb.x | (rb.y << 8u) | (rb.z << 16u) | (rb.w << 24u);
    if ((reach & (1u << 29u)) != 0u || (reach & (1u << 31u)) == 0u) {
        if (lane == 0u) {
            for (uint w = 0u; w < words; ++w) gMaskOut.Store(uint3(texel.x * words + w, texel.y, texel.z), 0u);
            gSkyOut.Store(texel, float4(-1.0, 0.0, 0.0, 0.0));
        }
        return;
    }
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    const float3 from = l.place.xyz + (float3(o) + 0.5) * l.place.w;
    const uint sym = cell_symmetry(cell + l.origin.xyz / 2);
    const uint rays = gFrame.dims.w;
    const uint max_rounds = max(gPush.count != 0u ? gPush.count : gFrame.misc.w, 1u);
    float4 l1 = float4(0.0, 0.0, 0.0, 0.0);
    uint first[2] = {0u, 0u};
    uint hits = 0u, backs = 0u, distant = 0u;
    uint rounds = 0u;
    // all eight rounds run their barriers, so they stay in uniform control flow (WGSL); a round after the last does no work
    bool more = true;
    for (uint round = 0u; round < 8u; ++round) {
        GroupMemoryBarrierWithGroupSync();
        const uint rs = (sym + round * 13u) % 48u;
        uint open = 0u;
        if (more && lane < rays) {
            const int3 d = apply_symmetry(gFrame.dirs[lane].xyz, rs);
            const ClipmapHit h = march(level, o, d, -1.0);
            float hit = h.metres;
            bool back = hit >= 0.0 && h.has_free && met_back(h), moves = false;
            // the boxes near enough to shade this cell: within three radii and a cell of their centre
            const float3 dir = normalize(float3(d));
            for (uint b = 0u; b < uint(gFrame.sun.w); ++b) {
                const float4 cr = gBoxes[b * kBoxStride];
                if (length(cr.xyz - from) >= cr.w * 3.0 + l.place.w * 2.0) continue;
                const float t = box_entry(from, dir, b);
                if (t < 0.0 || (t == 0.0 && leaves_box(from, dir, b))) continue;
                if (hit < 0.0 || t < hit) { hit = t; back = false; moves = true; }
            }
            open = hit < 0.0 ? 1u : back ? 2u : moves || hit > kHollow ? 3u : 0u;
        }
        gsOpen[lane] = open;
        GroupMemoryBarrierWithGroupSync();
        if (more && lane == 0u) {
            for (uint r = 0u; r < rays; ++r) {
                if (gsOpen[r] == 2u) ++backs;
                if (gsOpen[r] == 3u) ++distant;
                if (gsOpen[r] != 1u) continue;
                if (round == 0u) first[r >> 5u] |= 1u << (r & 31u);
                l1 += float4(gFrame.weights[r].x, apply_symmetry_f(gFrame.weights[r].yzw, rs));
                ++hits;
            }
            rounds = round + 1u;
            // rounds end on a power of two, so the average is an exact scale
            const bool pow2 = (rounds & (rounds - 1u)) == 0u;
            gsMore = rounds < max_rounds && (!pow2 || hits * 4u < rays * rounds) ? 1u : 0u;
        }
        GroupMemoryBarrierWithGroupSync();
        more = more && gsMore != 0u;
    }
    if (lane != 0u) return;
    l1 *= rounds >= 8u ? 0.125 : rounds >= 4u ? 0.25 : rounds >= 2u ? 0.5 : 1.0;
    for (uint w = 0u; w < words; ++w) gMaskOut.Store(uint3(texel.x * words + w, texel.y, texel.z), first[w]);
    // closed in by backs of faces: inside a shell, negative as a solid cell, so no surface reads it
    const bool inside = hits * 32u <= rays * rounds && backs * 4u >= rays * rounds;
    // closed in by near fronts but for a pinhole of its voxels: the hollow of a two-sided thing, dark for what is in it and nothing to the surfaces round it
    const bool hollow = (hits + distant) * 32u <= rays * rounds;
    gSkyOut.Store(texel, inside ? float4(-1.0, 0.0, 0.0, 0.0) : hollow ? float4(-0.001, 0.0, 0.0, 0.0) : l1);
}
