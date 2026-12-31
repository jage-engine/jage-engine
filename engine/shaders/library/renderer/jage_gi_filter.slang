// source: own, manual 15 "Reading a frame"
import bindless;
import post_common;
#include "bindless_ops.slang"
#include "jage_gi_common.slang"
struct FilterPush { uint image, detail, depth, normals, mode, ao, pad0, pad1; };
ConstantBuffer<FilterPush> gPush;
float depth_at(int2 p) { return bindless_load(gPush.depth, int3(p, 0)).r; }
float3 normal_at(int2 p) { return bindless_load(gPush.normals, int3(p, 0)).xyz; }

[shader("fragment")]
float4 fsSpatial(FullscreenOut input) : SV_Target {
    int2 at = int2(input.position.xy);
    int2 center = source_pixel(at);
    float z = depth_at(center);
    float3 p = receiver(center, z);
    float3 normal = normal_at(center);
    float4 moments = bindless_load(gPush.detail, int3(at, 0));
    float luma = luminance_gi(bindless_load(gPush.image, int3(at, 0)).rgb);
    float sigma = sqrt(max(0.0, moments.y - luma * luma));
    float span = max(kReach / max(1e-4, moments.z), floor_reach(center, z, p));
    float reach = 1.0 / (2.0 * span * span);
    float4 sum = 0;
    float weight = 0;
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        int2 tap = trace_pixel(at + int2(i, j) * int(gPush.mode & 255u) * (moments.x < 8 ? 2 : 1));
        int2 px = source_pixel(tap);
        float4 sample = bindless_load(gPush.image, int3(tap, 0));
        float4 detail = bindless_load(gPush.detail, int3(tap, 0));
        if (gPush.mode >= 256u) sample.a = gPush.ao == 0xffffffffu ? 1.0 : bindless_load(gPush.ao, int3(px, 0)).z;
        float3 neighbor = detail.x > 0 ? unpack_normal(detail.w) : float3(0);
        float3 away = receiver(px, depth_at(px)) - p;
        float plane = abs(dot(normal, away));
        float w = exp(-plane / max(0.002, 0.01 * z) - dot(away, away) * reach) * pow(saturate(dot(normal, neighbor)), 16.0);
        if (moments.x >= 8) w *= exp(-abs(luminance_gi(sample.rgb) - luma) / max(0.01, 3.0 * sigma));
        w *= float((i == 0 ? 2 : 1) * (j == 0 ? 2 : 1));
        weight += w;
        sum += sample * w;
    }
    return sum / max(1e-5, weight);
}

[shader("fragment")]
float4 fsUpsample(FullscreenOut input) : SV_Target {
    int2 px = int2(input.position.xy);
    float z = depth_at(px);
    if (z >= gParams.eye.w * 0.9999 || z <= 0.0) return 0;
    float3 normal = normal_at(px);
    float2 q = float2(px) / float(gParams.grid.x);
    float4 sum = 0;
    float weight = 0;
    for (int i = 0; i < 4; ++i) {
        int2 at = int2(floor(q)) + int2(i & 1, i >> 1);
        float2 bilinear = saturate(1.0 - abs(q - float2(at)));
        int2 p = source_pixel(at);
        float w = bilinear.x * bilinear.y * exp(-abs(depth_at(p) - z) / max(0.002, 0.02 * z));
        w *= pow(saturate(dot(normal_at(p), normal)), 16.0);
        sum += w * bindless_load(gPush.image, int3(trace_pixel(at), 0));
        weight += w;
    }
    // none of the four shows this surface: depth 0, and the receiver takes the cells' light
    if (weight <= 1e-5) return 0;
    float4 result = sum / weight;
    float ao = gPush.mode == 0u ? 1.0 : clamp(bindless_load(gPush.detail, int3(px, 0)).z / max(result.a, 0.0625), 0.25, 1.0);
    return float4(result.rgb * ao, z / gParams.eye.w);
}

[shader("fragment")]
float4 fsOverlay(FullscreenOut input) : SV_Target {
    int2 px = int2(input.position.xy);
    int3 tap = int3(px / int(gParams.grid.x), 0);
    if (gPush.mode == 42u && (gParams.grid.w & 2u) != 0u) return float4(bindless_load(gPush.detail, tap).rgb * gParams.exposure.x, 1);
    if (gPush.mode == 42u) return float4(bindless_load(gPush.image, int3(px, 0)).rgb * gParams.exposure.x, 1);
    if (gPush.mode == 44u) return float4((bindless_load(gPush.depth, tap).x / gParams.trace.w).xxx, 1);
    uint code = uint(bindless_load(gPush.detail, tap).a);
    if (code == 0u) return float4(0, 1, 0, 1);
    if (code == 1u) return float4(0, 0, 1, 1);
    if (code == 2u) return float4(1, 1, 1, 1);
    if (code == 3u) return float4(1, 1, 0, 1);
    return float4(1, 0, 0, 1);
}
