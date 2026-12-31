import bindless;
#include "bindless_ops.slang"
#include "jage_gi_common.slang"
#include "half_store.slang"

struct TemporalPush { uint raw, history, moments, depth, normals, pad0, pad1, pad2; };
ConstantBuffer<TemporalPush> gPush;
JAGE_RGBA WTexture2D<float4> gOut;
JAGE_RGBA WTexture2D<float4> gMoments;

// source: cigolle2014, own, manual 15 "Reading a frame"
float pack_normal(float3 n) {
    float2 code = round(octahedral_encode(n) * 31);
    return code.x + code.y * 32;
}
// source: own, manual 15 "Reading a frame"
bool changed(int2 px, int2 old) {
    float a = 0, b = 0, second = 0, prior = 0;
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        int2 delta = int2(i, j);
        float x = luminance_gi(bindless_load(gPush.raw, int3(trace_pixel(px + delta), 0)).rgb);
        float y = luminance_gi(bindless_load(gPush.history, int3(trace_pixel(old + delta), 0)).rgb);
        a += x;
        b += y;
        second += x * x;
        prior += bindless_load(gPush.moments, int3(trace_pixel(old + delta), 0)).y;
    }
    a /= 9.0;
    b /= 9.0;
    return abs(a - b) > sqrt(max(0.0, second / 9.0 - a * a) + max(0.0, prior / 9.0 - b * b)) + 0.05 * max(a, b) + 0.001;
}

// how much of the B-spline each axis takes: over `frames` it spreads light by a third of a texel squared a frame, which stays within the reach
// source: krivanek2005, own, manual 15 "Reading a frame"
float2 spread(int2 pixel, float z, float3 pos, float3 n, float nearness, float frames) {
    float2 metres;
    for (int k = 0; k < 2; ++k) {
        int2 beside = pixel + int2(k == 0 ? int(gParams.grid.x) : 0, k == 0 ? 0 : int(gParams.grid.x));
        float3 step = receiver(beside, z) - pos;
        float3 ray = gParams.trace.z > 0.5 ? mul(gParams.world, float4(0, 0, -1, 0)).xyz : normalize(pos + step - gParams.eye.xyz);
        // along the neighbour's ray onto the surface's plane, a surface seen edge on as one 20 texels deep
        float slant = dot(n, ray);
        step -= ray * (dot(n, step) / (slant < 0.0 ? min(slant, -0.05) : max(slant, 0.05)));
        metres[k] = length(step);
    }
    float2 reach = max(kReach / max(1e-4, nearness), floor_reach(pixel, z, pos)) / max(1e-6, metres);
    return saturate(reach * reach * 3.0 / frames);
}

// source: sigg2005, own, manual 15 "Reading a frame"
[shader("compute")]
[numthreads(8, 8, 1)]
void csTemporal(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= gParams.size.zw)) return;
    int2 at = int2(id.xy);
    int2 pixel = source_pixel(at);
    float z = bindless_load(gPush.depth, int3(pixel, 0)).r;
    if (z >= gParams.eye.w * 0.9999 || z <= 0.0) { gOut.Store(id.xy, 0); gMoments.Store(id.xy, 0); return; }
    float3 pos = receiver(pixel, z);
    float3 n = normalize(bindless_load(gPush.normals, int3(pixel, 0)).xyz);
    float4 raw = bindless_load(gPush.raw, int3(at, 0));
    float3 color = raw.rgb;
    float nearness = unpack_nearness(raw.a);
    float3 mean = 0;
    float3 moments = 0;
    float weight = 0;
    float cap = gParams.trace.w;
    for (int i = 0; i < 4; ++i) {
        float4 sphere = gParams.events[i];
        if (sphere.w > 0 && distance(pos, sphere.xyz) <= sphere.w) cap = gParams.exposure.w;
    }
    if ((gParams.grid.w & 1u) != 0u) {
        float4 prev = mul(gParams.previous, float4(pos, 1));
        float2 uv = to_uv(prev);
        if (prev.w > 0.0 && all(uv >= 0.0) && all(uv < 1.0)) {
            float2 q = (uv * float2(gParams.size.xy) - 0.5) / float(gParams.grid.x);
            float prevZ = gParams.trace.z > 0.5 ? z : prev.w;
            // high, a cubic B-spline: old samples spread a little every frame, so a resting pixel averages its surroundings' rays too, as far
            // as the light allows; medium's texels lie four pixels apart, where that spread would carry light past a wall's end: bilinear
            float2 t = frac(q), o = 1.0 - t;
            float2 spline[4] = {o * o * o / 6.0, 2.0 / 3.0 - t * t * (1.0 - 0.5 * t), 2.0 / 3.0 - o * o * (1.0 - 0.5 * o), t * t * t / 6.0};
            float2 soft = gParams.grid.x == 2u ? spread(pixel, z, pos, n, bindless_load(gPush.moments, int3(trace_pixel(int2(round(q))), 0)).z, cap) : 0.0;
            spline[0] *= soft; spline[3] *= soft; spline[1] = lerp(o, spline[1], soft); spline[2] = lerp(t, spline[2], soft);
            for (int i = 0; i < 16; ++i) {
                int2 tap = int2(floor(q)) + int2(i & 3, i >> 2) - 1;
                if (any(tap != trace_pixel(tap))) continue;
                float4 h = bindless_load(gPush.history, int3(tap, 0));
                float4 m = bindless_load(gPush.moments, int3(tap, 0));
                if (abs(h.a * gParams.exposure.z - prevZ) > 0.03 * prevZ || dot(unpack_normal(m.w), n) < 0.9063078) continue;
                float w = spline[i & 3].x * spline[i >> 2].y;
                mean += w * h.rgb;
                moments += w * m.xyz;
                weight += w;
            }
            if (weight > 0.0 && changed(at, int2(round(q)))) weight = 0;
        }
    }
    if (weight > 0) {
        mean /= weight;
        moments /= weight;
        float bound = 128.0 * luminance_gi(mean) + 0.05 / max(gParams.exposure.x, 1e-6);
        color *= min(1.0, bound / max(1e-6, luminance_gi(color)));
    } else {
        mean = 0;
        moments = 0;
    }
    float len = min(cap, moments.x + 1.0);
    float y = luminance_gi(color);
    float3 light = rounded_by_noise(lerp(mean, color, 1.0 / len), at, gParams.grid.y);
    float3 kept = rounded_by_noise(lerp(moments, float3(0, min(y * y, 65504.0), nearness), 1.0 / len), at, gParams.grid.y);
    gOut.Store(id.xy, float4(light, z / gParams.eye.w));
    gMoments.Store(id.xy, float4(len, kept.yz, pack_normal(n)));
}
