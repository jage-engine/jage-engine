// source: own, manual 15 "Depth pyramid"
#define JAGE_PRECISE_FLOAT 1
// The depth pyramid's build (manual 15): a group of 8x8 threads writes four levels, the first dispatch also copies level 0.
import bindless;
import bindless_ms;
import depth_pyramid;
#include "bindless_ops.slang"

#include "camera_depth.slang"
RWStructuredBuffer<float> gPyramid;
ConstantBuffer<DepthPyramidInfo> gInfo;
struct BuildPush { uint source; uint level; uint pad0; uint pad1; };
ConstantBuffer<BuildPush> gPush;
#if JAGE_BINDLESS_SLOTS
// the slots profile has no multisampled unit: the device binds the multisampled depth here by name (manual 07, "Texture slots")
Texture2DMS<float> gDepthSamples;
#endif

static const float kNone = 3.402823466e38;  // FLT_MAX, as the CPU build starts from
groupshared float sMin[64];
groupshared float sMax[64];

bool in_tiles(uint2 p, uint2 size) { return all(p < ((size + 7u) & ~7u)); }

// a texel past the level's edge but in its tiles takes the start values from one thread: the axis's owner or its last group
void store(uint level, uint2 p, float lo, float hi, bool active, bool2 owner) {
    if (level >= pyramid_levels(gInfo)) return;
    uint2 size = pyramid_size(gInfo, level);
    if (!in_tiles(p, size)) return;
    if (all(p < size) ? !active : !all(owner)) return;
    gPyramid[pyramid_min_index(gInfo, level, p)] = lo;
    gPyramid[pyramid_max_index(gInfo, level, p)] = hi;
}

// the group's 8x8 texels of `level` reduce to 4x4, 2x2 and 1x1 of the three levels above it
void reduce(uint index, uint2 group, uint level, float lo, float hi) {
    uint2 local = uint2(index & 7u, index >> 3u);
    bool2 last = group + 1u == ((pyramid_size(gInfo, level) + 7u) >> 3u);
    store(level, group * 8u + local, lo, hi, true, bool2(true, true));
    sMin[index] = lo;
    sMax[index] = hi;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step <= 3u; ++step) {
        uint side = 8u >> step;
        bool active = local.x < side && local.y < side;
        float a = kNone, b = -kNone;
        if (active) {
            uint stride = 1u << (step - 1u);
            uint2 base = local * 2u * stride;
            for (uint j = 0u; j < 2u; ++j) for (uint i = 0u; i < 2u; ++i) {
                uint at = (base.y + j * stride) * 8u + base.x + i * stride;
                a = min(a, sMin[at]);
                b = max(b, sMax[at]);
            }
        }
        GroupMemoryBarrierWithGroupSync();
        if (active) {
            uint stride = 1u << step;
            uint at = local.y * stride * 8u + local.x * stride;
            sMin[at] = a;
            sMax[at] = b;
        }
        store(level + step, group * side + local, a, b, active, bool2(local.x < side || last.x, local.y < side || last.y));
        GroupMemoryBarrierWithGroupSync();
    }
}

// level 0 from the linear depth texture and levels 1 to 4
[shader("compute")]
[numthreads(8, 8, 1)]
void csFromDepth(uint3 gid : SV_GroupID, uint index : SV_GroupIndex) {
    uint2 local = uint2(index & 7u, index >> 3u);
    uint2 p = gid.xy * 8u + local;
    uint2 size0 = pyramid_size(gInfo, 0u);
    BindlessTexture2D depth = bindless_texture_ref(gPush.source);
    float lo = kNone, hi = -kNone;
    for (uint j = 0u; j < 2u; ++j) for (uint i = 0u; i < 2u; ++i) {
        uint2 q = p * 2u + uint2(i, j);
        if (q.x < size0.x && q.y < size0.y) {
            float z = depth.Load(int3(int2(q), 0)).r;
            gPyramid[pyramid_min_index(gInfo, 0u, q)] = z;
            lo = min(lo, z);
            hi = max(hi, z);
        } else if (in_tiles(q, size0)) {
            gPyramid[pyramid_min_index(gInfo, 0u, q)] = kNone;
        }
    }
    reduce(index, gid.xy, 1u, lo, hi);
}

// levels L + 1 to L + 4 from level L
[shader("compute")]
[numthreads(8, 8, 1)]
void csFromLevel(uint3 gid : SV_GroupID, uint index : SV_GroupIndex) {
    uint2 local = uint2(index & 7u, index >> 3u);
    uint2 p = gid.xy * 8u + local;
    uint level = gPush.level;
    uint2 size = pyramid_size(gInfo, level);
    float lo = kNone, hi = -kNone;
    for (uint j = 0u; j < 2u; ++j) for (uint i = 0u; i < 2u; ++i) {
        uint2 q = p * 2u + uint2(i, j);
        if (q.x < size.x && q.y < size.y) {
            lo = min(lo, gPyramid[pyramid_min_index(gInfo, level, q)]);
            hi = max(hi, gPyramid[pyramid_max_index(gInfo, level, q)]);
        }
    }
    reduce(index, gid.xy, level + 1u, lo, hi);
}

// level 0 from a multisampled depth target, its farthest sample per texel (the min planes from level 1 take the nearest), and levels 1 to 4
[shader("compute")]
[numthreads(8, 8, 1)]
void csFromSamples(uint3 gid : SV_GroupID, uint index : SV_GroupIndex) {
    uint2 local = uint2(index & 7u, index >> 3u);
    uint2 p = gid.xy * 8u + local;
    uint2 size0 = pyramid_size(gInfo, 0u);
#if JAGE_BINDLESS_SLOTS
    Texture2DMS<float> depth = gDepthSamples;
#else
    Texture2DMS<float> depth = bindless_texture_ms(gPush.source);
#endif
    uint samples = gPush.pad0;
    float lo = kNone, hi = -kNone;
    for (uint j = 0u; j < 2u; ++j) for (uint i = 0u; i < 2u; ++i) {
        uint2 q = p * 2u + uint2(i, j);
        if (q.x < size0.x && q.y < size0.y) {
            float nz = kNone, fz = -kNone;
            for (uint s = 0u; s < samples; ++s) {
                float z = load_ms(depth, q, s);
                nz = min(nz, z);
                fz = max(fz, z);
            }
            gPyramid[pyramid_min_index(gInfo, 0u, q)] = camera_farthest_sample(nz, fz, kCameraReversed);
            lo = min(lo, nz);
            hi = max(hi, fz);
        } else if (in_tiles(q, size0)) {
            gPyramid[pyramid_min_index(gInfo, 0u, q)] = kNone;
        }
    }
    reduce(index, gid.xy, 1u, lo, hi);
}
