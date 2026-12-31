// source: own, manual 15 "Scene clipmap"
// The scene clipmap's probe (manual 15, "Scene clipmap"): rays from any point, each with the radiance, the distance and the outcome it met.
import bindless;
import bindless_volume;
#include "bindless_ops.slang"
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_BOXES 1
#define JAGE_CLIPMAP_HIT 1
#include "scene_clipmap_march.slang"

StructuredBuffer<float4> gRays;    // per ray: the origin from the frame anchor in metres, then the unit direction
RWStructuredBuffer<float4> gHits;  // per ray: radiance and distance in metres, then outcome and level

static const float kSky = 0.0, kHit = 1.0, kBox = 2.0, kOutside = 3.0, kSolid = 4.0;

// One thread a ray; gPush.count rays.
[shader("compute")]
[numthreads(64, 1, 1)]
void csProbe(uint3 id : SV_DispatchThreadID) {
    const uint ray = id.x;
    if (ray >= gPush.count) return;
    const float3 from = gRays[ray * 2u].xyz;
    const float3 dir = normalize(gRays[ray * 2u + 1u].xyz);
    // the finest level whose valid cells hold the origin
    const uint levels = gFrame.dims.z;
    uint level = levels;
    int3 start = int3(0, 0, 0);
    for (uint k = 0u; k < levels && level == levels; ++k) {
        const ClipmapLevelGpu l = gFrame.level[k];
        const int3 p = int3(floor((from - l.place.xyz) / l.place.w));
        if (any(p < gFrame.valid_lo[k].xyz * 2) || any(p >= gFrame.valid_hi[k].xyz * 2)) continue;
        level = k;
        start = p;
    }
    if (level == levels) {
        gHits[ray * 2u] = float4(0.0, 0.0, 0.0, -1.0);
        gHits[ray * 2u + 1u] = float4(kOutside, 0.0, 0.0, 0.0);
        return;
    }
    if (sdf_at(level, start) == 0u) {
        gHits[ray * 2u] = float4(0.0, 0.0, 0.0, 0.0);
        gHits[ray * 2u + 1u] = float4(kSolid, float(level), 0.0, 0.0);
        return;
    }
    const ClipmapHit h = march_ray(level, start, int3(round(dir * 1024.0)), -1.0, true);
    uint nearest;
    float3 normal;
    const float box = box_before(from, dir, h.metres, 0.0, nearest, normal);
    if (box >= 0.0) {
        gHits[ray * 2u] = float4(box_radiance(nearest, from + dir * box, normal), box);
        gHits[ray * 2u + 1u] = float4(kBox, float(level), 0.0, 0.0);
    } else if (h.metres >= 0.0) {
        gHits[ray * 2u] = float4(clipmap_hit_radiance(h, dir), h.metres);
        gHits[ray * 2u + 1u] = float4(kHit, float(h.level), 0.0, 0.0);
    } else {
        gHits[ray * 2u] = float4(sky_radiance(dir), -1.0);
        gHits[ray * 2u + 1u] = float4(kSky, float(level), 0.0, 0.0);
    }
}
