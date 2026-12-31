// source: own, manual 15 "Reading a frame"
import common;
#include "jage_gi_common.slang"
struct CapturePush { uint width, height, level, pad; uint4 reserved; };
ConstantBuffer<CapturePush> gPush;
Texture2D<float4> gSource;
Texture2D<float> gDepth;
Texture2D<float4> gNormals;
JAGE_RGBA WTexture2D<float4> gOut;

[shader("compute")]
[numthreads(8, 8, 1)]
void csCapture(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    float nearest = gParams.eye.w;
    int2 at = int2(id.xy * 2u);
    int2 end = int2(gParams.size.xy) - 1;
    for (int i = 0; i < 4; ++i) {
        int2 px = min(end, at + int2(i & 1, i >> 1));
        nearest = min(nearest, gDepth.Load(int3(px, 0)));
    }
    float3 sum = 0;
    float count = 0;
    if (nearest < gParams.eye.w * 0.9999) {
        for (int i = 0; i < 4; ++i) {
            int2 px = min(end, at + int2(i & 1, i >> 1));
            float z = gDepth.Load(int3(px, 0));
            uint fog = mark_fog(gNormals.Load(int3(px, 0)).a);
            if (z > nearest * 1.02 || fog == kMarkOwnFog) continue;
            float3 c = gSource.Load(int3(px, 0)).rgb;
            if (fog == kMarkFogged && !without_fog(c, z, receiver(px, z))) continue;
            sum += clamp(c, 0.0, 65504.0);
            count += 1.0;
        }
    }
    gOut.Store(id.xy, float4(sum / max(1.0, count), count > 0 ? nearest / gParams.eye.w : 0.0));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csReduce(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    int2 last = (int2(gParams.size.xy) - 1) >> int(gPush.level);
    float4 sum = 0;
    float count = 0.0;
    for (int i = 0; i < 4; ++i) {
        int2 p = min(last, int2(id.xy * 2u) + int2(i & 1, i >> 1));
        float4 t = gSource.Load(int3(p, 0));
        if (t.a > 0) { count += 1; sum += t; }
    }
    gOut.Store(id.xy, sum / max(1.0, count));
}
