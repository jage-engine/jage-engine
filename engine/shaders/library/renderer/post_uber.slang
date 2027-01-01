// The uber pass: lens, bloom, vignette, exposure, grading, grain and dithering.
import bindless;
import post_common;
#include "post_uber_params.slang"

struct UberPush { uint source; uint sampler; uint bloom; uint lut; uint user_lut; uint dirt; uint grain; uint pad0; };
ConstantBuffer<UberPush> gPush;

// Full-screen vertex. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// Field of view model, inverse for barrel distortion and forward for pincushion.
// source: devernay2001, own, manual 15 "Post-processing volume stack"
float2 distort_uv(float2 uv, bool on) {
    if (!on) return uv;
    float4 lens = gParams.distortion2;
    uv = (uv - 0.5) * lens.z + 0.5;
    float2 r = (uv - gParams.distortion1.xy) * gParams.distortion1.zw;
    float2 radius = length(r) * lens.xy;
    float projected = lens.w > 0.0 ? tan(radius.x) : atan(radius.y);
    float divisor = lens.w > 0.0 ? radius.y : radius.x;
    return divisor > 0.0 ? uv + r * (projected / divisor - 1.0) : uv;
}

// source: own, manual 15 "Post-processing volume stack"
float3 tonemap_ldr(float3 c) {
    float mode = gParams.flags.z;
    if (mode > 3.5) c = agx_tonemap(c);
    else if (mode > 2.5) c = filmic_tonemap(c, gParams.filmic_abcd, gParams.filmic_ef_w_bias);
    else if (mode > 1.5) c = aces_tonemap(srgb_to_aces(c));
    else if (mode > 0.5) c = neutral_tonemap(c);
    return saturate(c);
}

// source: own, manual 15 "Post-processing volume stack"
float3 user_lut(float3 c) {
    if (gParams.user_lut.w <= 0.0) return c;
    float3 s = linear_to_srgb(saturate(c));
    float3 o = apply_lut_2d(gPush.user_lut, gPush.sampler, s, gParams.user_lut.xyz, true);
    return srgb_to_linear(lerp(s, o, gParams.user_lut.w));
}

// source: own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    uint flags = uint(gParams.flags.x);
    bool lens = (flags & 8u) != 0u;
    float2 uv = distort_uv(i.uv, lens);
    float3 c;
    float fringe = gParams.flags.y;
    if (fringe > 0.0) {
        // Keep green and the bloom sample on the same ray.
        float2 q = i.uv - 0.5;
        float2 offset = q * (dot(q, q) * fringe);
        c.r = sample_level(gPush.source, gPush.sampler, uv + offset, 0.0).r;
        c.g = sample_level(gPush.source, gPush.sampler, uv, 0.0).g;
        c.b = sample_level(gPush.source, gPush.sampler, uv - offset, 0.0).b;
    } else {
        c = sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb;
    }
    if ((flags & 1u) != 0u) {
        float3 glow = (flags & 2u) != 0u ? sample_bicubic(gPush.bloom, gPush.sampler, uv, gParams.bloom_size.xy) : sample_level(gPush.bloom, gPush.sampler, uv, 0.0).rgb;
        c += glow * (gParams.bloom.x * gParams.bloom.yzw);
        // Lens dirt takes untinted bloom.
        if (gParams.bloom_size.z > 0.0) c += glow * gParams.bloom.x * gParams.bloom_size.z * sample_level(gPush.dirt, gPush.sampler, uv * gParams.dirt.xy + gParams.dirt.zw, 0.0).rgb;
    }
    if (gParams.vignette2.z > 0.0) {
        float2 d = i.uv - gParams.vignette2.xy;
        d.x *= gParams.vignette1.w;
        float square = saturate(2.0 * dot(d, d));
        float rim = square * square * (3.0 - 2.0 * square), wide = square * (3.0 - 2.0 * sqrt(square));
        float shade = gParams.vignette2.z * lerp(rim * rim, wide, gParams.vignette2.w);
        c *= lerp(1.0, gParams.vignette1.rgb, shade);
    }
    c *= gParams.lut.w;
    float3 scene = c;
    if (gParams.flags.w > 0.5) {
        bool neutral = abs(gParams.flags.z - 1.0) < 0.5;
        // the strip ends at 58.86 times white: light above it goes in as a whole at that end and gets its brightness back for Neutral, which takes it on to white
        float over = neutral ? clamp(max3(c) / 58.8566, 1.0, 65504.0) : 1.0;
        c = apply_lut_2d(gPush.lut, gPush.sampler, saturate(linear_to_logc(c / over)), gParams.lut.xyz);
        if (neutral) c = neutral_tonemap(logc_to_linear(c) * over);
        c = user_lut(c);
    } else {
        c = user_lut(tonemap_ldr(c));
        c = apply_lut_2d(gPush.lut, gPush.sampler, c, gParams.lut.xyz);
    }
    c = apply_grain_dither(c, i.position.xy, gParams.grain.w, flags, gParams.grain, gPush.grain, gPush.sampler);
    float room = asfloat(gPush.pad0) - 1.0;
    if (room > 0.0) {
        float excess = clamp(max(scene.r, max(scene.g, scene.b)) - 1.0, 0.0, 65504.0);
        c = saturate(c) * (1.0 + room * (excess / (room + excess)));
    }
    return float4(c, 1.0);
}
