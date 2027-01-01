// Bloom: a thresholded prefilter and a Gaussian, dual or Kawase blur.
import bindless;
import post_common;

// params: threshold, reciprocal knee width, clamp, scatter. params2: Kawase radius, unused, dual radius, half radius.
struct BloomPush { uint source; uint sampler; uint low; uint hq; float4 texel; float4 params; float4 params2; };
ConstantBuffer<BloomPush> gPush;

// Full-screen vertex. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// Read level zero. source: own, manual 07 "Shader arithmetic"
float3 tap(float2 uv) { return sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb; }
// Offset a sample in texels. source: own, manual 07 "Shader arithmetic"
float3 sample_hdr(float2 uv, float2 offset) { return tap(uv + offset * gPush.texel.xy); }

// Five overlapping boxes on a five by five grid of source texels.
// source: learnopengl2022
float3 thirteen_tap(float2 uv) {
    float3 inner = sample_hdr(uv, float2(-1, -1)) + sample_hdr(uv, float2(1, -1))
                 + sample_hdr(uv, float2(-1,  1)) + sample_hdr(uv, float2(1,  1));
    float3 sides = sample_hdr(uv, float2(-2, 0)) + sample_hdr(uv, float2(2, 0))
                 + sample_hdr(uv, float2(0, -2)) + sample_hdr(uv, float2(0, 2));
    float3 corners = sample_hdr(uv, float2(-2, -2)) + sample_hdr(uv, float2(2, -2))
                   + sample_hdr(uv, float2(-2,  2)) + sample_hdr(uv, float2(2,  2));
    return ((tap(uv) + inner) * 4.0 + sides * 2.0 + corners) / 32.0;
}

// source: unity2026-bloom, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsPrefilter(FullscreenOut i) : SV_Target0 {
    float3 c = gPush.hq != 0u ? thirteen_tap(i.uv) : tap(i.uv);
    c = max(min(gPush.params.z, light_within(c, gPush.params.z)), 0.0);
    float t = gPush.params.x;
    if (t > 0.0) {
        float b = max3(c);
        float x = saturate(b * gPush.params.y - 1.0);
        float gain = b < 1.5 * t ? x * x * ((2.0 - x) / 3.0) : 1.0 - t / max(b, t);
        c *= gain;
    }
    return float4(c, 1.0);
}

// The nine middle entries of binomial row 12, normalised by their sum.
static const float BINOMIAL12[9] = { 66.0, 220.0, 495.0, 792.0, 924.0, 792.0, 495.0, 220.0, 66.0 };
static const float BINOMIAL12_SUM = 4070.0;
// source: rakos2010
float kernel_weight(int k) { return BINOMIAL12[4 + k] / BINOMIAL12_SUM; }

// The horizontal pass halves both axes, so one output step spans two source texels.
// source: rakos2010, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsBlurH(FullscreenOut i) : SV_Target0 {
    float3 sum = tap(i.uv) * kernel_weight(0);
    for (int k = 1; k < 5; ++k) {
        float2 reach = float2(2.0 * float(k), 0.0);
        sum += (sample_hdr(i.uv, -reach) + sample_hdr(i.uv, reach)) * kernel_weight(k);
    }
    return float4(sum, 1.0);
}

// At the new size each vertical pair fits one linear tap.
// source: rakos2010
[shader("fragment")]
float4 fsBlurV(FullscreenOut i) : SV_Target0 {
    float3 sum = tap(i.uv) * kernel_weight(0);
    [unroll] for (int k = 1; k < 5; k += 2) {
        float weight = kernel_weight(k) + kernel_weight(k + 1);
        float2 reach = float2(0.0, float(k) + kernel_weight(k + 1) / weight);
        sum += (sample_hdr(i.uv, -reach) + sample_hdr(i.uv, reach)) * weight;
    }
    return float4(sum, 1.0);
}

// The texel size here belongs to the coarser level.
// source: unity2026-bloom, sigg2005, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsUpsample(FullscreenOut i) : SV_Target0 {
    float3 high = tap(i.uv);
    float3 low = gPush.hq != 0u ? sample_bicubic(gPush.low, gPush.sampler, i.uv, 1.0 / gPush.texel.xy) : sample_level(gPush.low, gPush.sampler, i.uv, 0.0).rgb;
    return float4(lerp(high, low, gPush.params.w), 1.0);
}

// Scatter changes the radius of all four taps continuously.
// source: intel2014, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsKawase(FullscreenOut i) : SV_Target0 {
    float d = gPush.params2.x;
    float3 ring = sample_hdr(i.uv, float2(-d, -d)) + sample_hdr(i.uv, float2(d, -d)) + sample_hdr(i.uv, float2(-d, d)) + sample_hdr(i.uv, float2(d, d));
    return float4(ring * 0.25, 1.0);
}

// The centre carries half the weight, the four half-texel diagonals share the rest.
// source: bjorge2015, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsDualDownsample(FullscreenOut i) : SV_Target0 {
    float3 diagonals = sample_hdr(i.uv, float2(-0.5, -0.5)) + sample_hdr(i.uv, float2(0.5, -0.5)) + sample_hdr(i.uv, float2(-0.5, 0.5)) + sample_hdr(i.uv, float2(0.5, 0.5));
    return float4((tap(i.uv) * 4.0 + diagonals) / 8.0, 1.0);
}
// the tent: diagonals at half the spread twice, the axis taps at the spread once, over twelve
// source: bjorge2015, own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsDualUpsample(FullscreenOut i) : SV_Target0 {
    float spread = gPush.params2.z, half_spread = gPush.params2.w;
    float3 diagonals = sample_hdr(i.uv, float2(-half_spread, -half_spread)) + sample_hdr(i.uv, float2(half_spread, -half_spread)) + sample_hdr(i.uv, float2(-half_spread, half_spread)) + sample_hdr(i.uv, float2(half_spread, half_spread));
    float3 axes = sample_hdr(i.uv, float2(-spread, 0.0)) + sample_hdr(i.uv, float2(spread, 0.0)) + sample_hdr(i.uv, float2(0.0, -spread)) + sample_hdr(i.uv, float2(0.0, spread));
    return float4((diagonals * 2.0 + axes) / 12.0, 1.0);
}
