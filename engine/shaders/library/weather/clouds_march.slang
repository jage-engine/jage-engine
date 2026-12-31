// The clouds' march by groups of rays (manual 38): `fsMarch` for the devices that write textures from compute.
#include "clouds.slang"

WTexture2D<float4> gMarchCloud;
WTexture2D<float2> gMarchDepth;
WTexture2D<float> gMarchSeen;
static const uint kMarchLanes = kMarchGroup * kMarchGroup;
groupshared uint gsCloud[kMarchLanes];  // per lane 1 where its texel holds a cloud: one writer a word, no atomic

// the march in groups, which any core takes; and which of them hold a cloud
// source: own, manual 38 "The march"
[shader("compute")]
[numthreads(kMarchGroup, kMarchGroup, 1)]
void csMarch(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint cloud = 0u;
    if (all(float2(id.xy) < gCloud.target.xy)) {
        MarchOut o = marched(int2(id.xy));
        gMarchCloud.Store(id.xy, o.cloud);
        gMarchDepth.Store(id.xy, o.depth);
        if (o.cloud.a < 1.0 || any(o.cloud.rgb != 0.0)) cloud = 1u;
    }
    gsCloud[lane] = cloud;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    for (uint k = 1u; k < kMarchLanes; ++k) cloud |= gsCloud[k];
    gMarchSeen.Store(group.xy, float(cloud));
}
