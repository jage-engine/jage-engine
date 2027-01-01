// Screen space lens flare. Geometry and filters. source: own, manual 15 "Post-processing volume stack"
import bindless;
import post_common;

// Artist controls only. source: unity2026-flare
struct FlareParams {
    float4 strength;  // overall, regular, reversed, warped
    float4 field;     // uv to short-axis radii xy, vignette, sample count
    float4 lens;      // inverse warp xy, bloom fringe zw
    float4 streak;    // strength, threshold, first step zw
    float4 grid;      // streak dimensions xy, half a texel across the streak zw
    float4 tint;      // linear tint rgb, fringe in texels
    float4 ghosts[3]; // inverse magnification, halo radius, inverse half-width, share
};
ConstantBuffer<FlareParams> gParams;
struct FlarePush { uint bloom_mip; uint streak; uint result; uint sampler; uint mip_level; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<FlarePush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

float3 read_flare(uint source, float2 uv, float2 fringe) {
    float3 c = sample_level(source, gPush.sampler, uv, 0.0).rgb;
    if (gParams.tint.w != 0.0) {
        c.r = sample_level(source, gPush.sampler, uv - fringe, 0.0).r;
        c.b = sample_level(source, gPush.sampler, uv + fringe, 0.0).b;
    }
    return c;
}

[shader("fragment")]
float4 fsPrefilter(FullscreenOut i) : SV_Target0 {
    float2 d = 0.25 / gParams.grid.xy;
    float3 a = sample_level(gPush.bloom_mip, gPush.sampler, i.uv - d, 0.0).rgb;
    float3 b = sample_level(gPush.bloom_mip, gPush.sampler, i.uv + d, 0.0).rgb;
    d.y = -d.y;
    float3 c = sample_level(gPush.bloom_mip, gPush.sampler, i.uv - d, 0.0).rgb;
    float3 e = sample_level(gPush.bloom_mip, gPush.sampler, i.uv + d, 0.0).rgb;
    float3 colour = (a + b + c + e) * 0.25;
    float peak = max3(colour);
    float gain = peak > gParams.streak.y ? (peak - gParams.streak.y) / peak : 0.0;
    return float4(colour * gain, 1.0);
}

// A bilinear footprint that crosses the frame loses the part outside.
float3 streak_tap(float2 uv) {
    float2 coverage = saturate(min(uv, 1.0 - uv) * gParams.grid.xy + 0.5);
    return sample_level(gPush.streak, gPush.sampler, uv, 0.0).rgb * (coverage.x * coverage.y);
}

[shader("fragment")]
float4 fsDownsample(FullscreenOut i) : SV_Target0 {
    float2 d = gParams.streak.zw * float(1u << gPush.mip_level);
    float3 centre = sample_level(gPush.streak, gPush.sampler, i.uv, 0.0).rgb;
    float3 inner = streak_tap(i.uv - d) + streak_tap(i.uv + d);
    float3 outer = streak_tap(i.uv - 2.0 * d) + streak_tap(i.uv + 2.0 * d);
    return float4((centre * 6.0 + inner * 4.0 + outer) / 16.0, 1.0);
}

[shader("fragment")]
float4 fsUpsample(FullscreenOut i) : SV_Target0 {
    float2 across = gParams.grid.zw;
    float3 a = sample_level(gPush.streak, gPush.sampler, i.uv - across, 0.0).rgb;
    float3 b = sample_level(gPush.streak, gPush.sampler, i.uv + across, 0.0).rgb;
    return float4((a + b) * 0.5, 1.0);
}

[shader("fragment")]
float4 fsComposition(FullscreenOut i) : SV_Target0 {
    float2 p = i.uv - 0.5;
    float2 axis = p * gParams.field.xy;
    float2 fringe = 2.0 * p * gParams.lens.zw;
    float2 warped = p * gParams.lens.xy;
    float radius = length(warped * gParams.field.xy);
    float3 ghosts = 0.0;
    for (int k = 0; k < int(gParams.field.w); ++k) {
        float4 shape = gParams.ghosts[k];
        float2 offset = p * shape.x;
        float3 group = 0.0;
        if (gParams.strength.y > 0.0) group += gParams.strength.y * read_flare(gPush.bloom_mip, 0.5 + offset, fringe);
        if (gParams.strength.z > 0.0) group += gParams.strength.z * read_flare(gPush.bloom_mip, 0.5 - offset, -fringe);
        if (gParams.strength.w > 0.0) {
            float t = (radius - shape.y) * shape.z;
            float band = saturate(1.0 - t * t);
            float2 source = 0.5 + warped * (1.0 - shape.y / max(radius, 0.5 * shape.y));
            group += gParams.strength.w * (band * band) * read_flare(gPush.bloom_mip, source, fringe);
        }
        ghosts += group * shape.w;
    }
    float mask = lerp(1.0, smoothstep(0.0, 1.0, dot(axis, axis)), gParams.field.z);
    float3 light = ghosts * mask;
    if (gParams.streak.x > 0.0)
        light += gParams.streak.x * read_flare(gPush.streak, i.uv, 2.0 * p * gParams.tint.w / gParams.grid.xy);
    return float4(min(light_within(light * gParams.tint.rgb * gParams.strength.x, kMostLight), kMostLight), 1.0);
}

[shader("fragment")]
float4 fsWrite(FullscreenOut i) : SV_Target0 {
    float3 bloom = sample_level(gPush.streak, gPush.sampler, i.uv, 0.0).rgb;
    float3 flare = sample_level(gPush.result, gPush.sampler, i.uv, 0.0).rgb;
    return float4(min(light_within(bloom + flare, kMostLight), kMostLight), 1.0);
}
