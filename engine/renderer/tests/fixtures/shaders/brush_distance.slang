#include "texture_draw.slang"

RWStructuredBuffer<float4> gSamples;

[shader("compute")]
[numthreads(64, 1, 1)]
void csBrushDistance(uint3 id : SV_DispatchThreadID) {
    uint i = 2u * id.x;
    float4 ends = gSamples[i], point = gSamples[i + 1u];
    float sd, radius, t;
    float2 delta;
    uneven_capsule(point.xy, ends.xy, ends.zw, point.z, point.w, sd, radius, t, delta);
    gSamples[i] = float4(sd, radius, t, 0.0);
    gSamples[i + 1u] = float4(delta, 0.0, 0.0);
}
