// source: own, manual 15 "Traced reflections"
// The lit history (manual 15, "Traced reflections"): this frame's opaque colour with its fog taken out, alpha the eye depth over the far plane, 0 for no surface.
import common;
import depth_pyramid;
#include "screen_frame.slang"
struct LitPush { uint width, height, level, divider; uint4 pad; };
ConstantBuffer<LitPush> gPush;
Texture2D<float4> gSource;
Texture2D<float> gDepth;
Texture2D<float4> gNormals;
JAGE_RGBA16F WTexture2D<float4> gOut;

[shader("compute")]
[numthreads(8, 8, 1)]
void csCapture(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    int2 at = int2(id.xy * gPush.divider);
    int2 end = int2(gScreen.size.xy) - 1;
    int taps = int(gPush.divider * gPush.divider);
    float nearest = gScreen.eye.w;
    for (int i = 0; i < taps; ++i) nearest = min(nearest, gDepth.Load(int3(min(end, at + int2(i & 1, i >> 1)), 0)));
    if (screen_sky(nearest)) {
        gOut.Store(id.xy, float4(clamp(gSource.Load(int3(min(end, at), 0)).rgb, 0.0, 65504.0), 0.0));
        return;
    }
    float3 sum = float3(0.0, 0.0, 0.0);
    float count = 0.0;
    for (int i = 0; i < taps; ++i) {
        int2 px = min(end, at + int2(i & 1, i >> 1));
        float z = gDepth.Load(int3(px, 0));
        uint fog = mark_fog(gNormals.Load(int3(px, 0)).a);
        if (z > nearest * 1.02 || fog == kMarkOwnFog) continue;
        float3 c = gSource.Load(int3(px, 0)).rgb;
        if (fog == kMarkFogged && !without_fog(c, z, screen_point(px, z))) continue;
        sum += clamp(light_within(c, kMostLight), 0.0, kMostLight);
        count += 1.0;
    }
    gOut.Store(id.xy, float4(sum / max(1.0, count), count > 0.0 ? nearest / gScreen.eye.w : 0.0));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csReduce(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    int2 last = int2((gScreen.size.xy + gPush.divider / 2u - 1u) / (gPush.divider / 2u)) - 1;
    float4 surface = float4(0.0, 0.0, 0.0, 0.0), sky = surface;
    float count = 0.0;
    for (int i = 0; i < 4; ++i) {
        float4 t = gSource.Load(int3(min(last, int2(id.xy * 2u) + int2(i & 1, i >> 1)), 0));
        if (t.a > 0.0) { count += 1.0; surface += t; } else sky += t;
    }
    gOut.Store(id.xy, count > 0.0 ? surface / count : float4(sky.rgb * 0.25, 0.0));
}
