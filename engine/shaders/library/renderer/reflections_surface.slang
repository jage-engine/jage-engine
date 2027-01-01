// source: own, manual 15 "Traced reflections"
// The reflections of the nearest transparent surface and of the water's lost rays (manual 15, "Traced reflections").
#define REFLECTIONS_SURFACE 1
#include "reflections.slang"

// gPush.level the surface's eye depth, .ox its normal and roughness, .oy what the water's screen pass found (a the share), all bindless

// One mirror ray, the lit history read over the lobe's footprint; no filter, no history.
[shader("compute")]
[numthreads(8, 8, 1)]
void csTraceGlass(uint3 id : SV_DispatchThreadID) {
    const uint march = march_steps();
    const float exposure = gCamera.position.w;
    if (any(id.xy >= gReflect.surface.yz)) return;
    int2 px = min(int2(id.xy * gReflect.surface.x), int2(gScreen.size.xy) - 1);
    float z = bindless_load(gPush.level, int3(px, 0)).r;
    float4 normal = bindless_load(gPush.ox, int3(px, 0));
    bool water = gReflect.surface.w != 0u;
    float4 held = water ? bindless_load(gPush.oy, int3(id.xy, 0)) : float4(0.0, 0.0, 0.0, 0.0);
    // A provisional sky has negative weight. A traced wall still stands in front of it.
    bool sky = held.a < 0.0 && held.a >= -1.0;
    float4 result = float4(0.0, 0.0, 0.0, 0.0);
    bool seen = held.a >= -1.0 && z < 1e29 && !screen_sky(z) && z <= gDepth.Load(int3(px, 0)) * 1.001 && held.a < 0.999;
    if (seen) {
        Reflector s = reflector(px, z, normal, false);
        if (dot(s.normal, s.view) < 0.0) { s.normal = normalize(s.normal - s.view * dot(s.normal, s.view) * 1.01); s.traced = s.roughness < gReflect.lobe.x; }
        if (s.traced) {
            float alpha = ggx_alpha(s.roughness);
            // the water's light joins after the fog, so its air counts from the camera
            Traced t = trace(s, reflect(-s.view, s.normal), alpha, float2(px) + 0.5, !water, water ? distance(s.position, gScreen.eye.xyz) : 0.0, march);
            result = t.light * (lobe_share(s.roughness) * gReflect.lobe.y);
            if (water) result.rgb *= exposure;
        }
    }
    if (water) {
        if (sky) result += float4(held.rgb, -held.a) * (1.0 - result.a);
        else result = held + result * (1.0 - saturate(held.a));
    }
    gOut.Store(id.xy, float4(clamp(light_within(result.rgb, kMostLight), 0.0, kMostLight), result.a));
    gShape.Store(id.xy, float2(seen ? z / gScreen.eye.w : 1.0, 0.0));
}
