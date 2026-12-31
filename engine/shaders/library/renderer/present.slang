// The player's present pass (manual chapter 26): the renderer's linear frame encoded to sRGB in the swapchain's UNORM format
import bindless;
import post_common;

struct PresentPush { uint source; uint sampler; uint turns; uint pad; };
ConstantBuffer<PresentPush> gPush;

// source: own, manual 15 "Render scale"
float3 scene_signal(float3 rgb) {
    if ((gPush.turns & 0x80000000u) != 0) return linear_to_srgb(clamp(rgb, 0.0, 65504.0));
    return linear_to_srgb(saturate(rgb));
}

// source: own, manual 15 "Render scale"
[shader("fragment")]
float4 fsPresent(FullscreenOut i) : SV_Target0 {
    float4 c = sample_level(gPush.source, gPush.sampler, i.uv, 0.0);
    return float4(scene_signal(c.rgb), 1.0);
}

// A scaled frame's upscale (manual 15): turns and pad carry the source's size in texels as floats.
// Unpack two dimensions. source: own, manual 07 "Shader arithmetic"
float2 source_size() { return float2(abs(asfloat(gPush.turns)), asfloat(gPush.pad)); }

// An outer read weighs negative: its colour counts at most as white or as the middle read, so a highlight turns nothing beside it black.
// source: own, manual 15 "Render scale"
float4 outer_read(float2 uv, float3 most) {
    float4 c = sample_level(gPush.source, gPush.sampler, uv, 0.0);
    return float4(min(c.rgb, most), c.a);
}

// Catmull-Rom over the 4x4 texels around uv from five bilinear taps: the four corner texels' weights are left out and the rest renormalised.
// source: djonov2012, own, manual 15 "Render scale"
float4 sample_catmull_rom(float2 uv) {
    float2 size = source_size();
    float2 pos = uv * size;
    float2 center = floor(pos - 0.5) + 0.5;
    float2 f = pos - center;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float2 w0 = -0.5 * f3 + f2 - 0.5 * f;
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    float2 w3 = 0.5 * f3 - 0.5 * f2;
    float2 w12 = w1 + w2;
    float2 t0 = (center - 1.0) / size;
    float2 t3 = (center + 2.0) / size;
    float2 t12 = (center + w2 / w12) / size;
    float4 middle = sample_level(gPush.source, gPush.sampler, t12, 0.0);
    float3 most = max(middle.rgb, float3(1.0));
    float4 c = outer_read(float2(t12.x, t0.y), most) * (w12.x * w0.y);
    c += outer_read(float2(t0.x, t12.y), most) * (w0.x * w12.y);
    c += middle * (w12.x * w12.y);
    c += outer_read(float2(t3.x, t12.y), most) * (w3.x * w12.y);
    c += outer_read(float2(t12.x, t3.y), most) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return clamp(c / weight, 0.0, 65504.0);
}

// The premultiplied scene over a camera image the pass drew first: the colour encoded unpremultiplied, then premultiplied again.
// source: own, manual 15 "Camera background"
float4 encode_over(float4 c) {
    float a = saturate(c.a);
    float3 rgb = a > 0.0 ? scene_signal(c.rgb / a) * a : float3(0.0);
    return float4(rgb, a);
}

// source: own, manual 15 "Render scale"
[shader("fragment")]
float4 fsPresentBicubic(FullscreenOut i) : SV_Target0 { return float4(scene_signal(sample_catmull_rom(i.uv).rgb), 1.0); }

// source: own, manual 15 "Camera background"
[shader("fragment")]
float4 fsPresentOver(FullscreenOut i) : SV_Target0 { return encode_over(sample_level(gPush.source, gPush.sampler, i.uv, 0.0)); }

// source: own, manual 15 "Camera background"
[shader("fragment")]
float4 fsPresentBicubicOver(FullscreenOut i) : SV_Target0 { return encode_over(sample_catmull_rom(i.uv)); }

// The linear frame upscaled into a linear target (Renderer::render into a caller's target)
// source: own, manual 15 "Render scale"
[shader("fragment")]
float4 fsUpscale(FullscreenOut i) : SV_Target0 { return sample_level(gPush.source, gPush.sampler, i.uv, 0.0); }

// source: own, manual 15 "Render scale"
[shader("fragment")]
float4 fsUpscaleBicubic(FullscreenOut i) : SV_Target0 { return sample_catmull_rom(i.uv); }

// source: khronos-data-format
float3 st2084(float3 nits) {
    float3 p = pow(saturate(nits / 10000.0), 2610.0 / 16384.0);
    return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) / (1.0 + (2392.0 / 128.0) * p), 2523.0 / 32.0);
}

// source: itu2015, own, manual 15 "HDR display output"
[shader("fragment")]
float4 fsDisplay(FullscreenOut i) : SV_Target0 {
    uint turns = gPush.turns & 3;
    float2 uv = i.uv;
    if (turns == 1) uv = float2(i.uv.y, 1.0 - i.uv.x);
    else if (turns == 2) uv = 1.0 - i.uv;
    else if (turns == 3) uv = float2(1.0 - i.uv.y, i.uv.x);
    float3 rgb = srgb_to_linear(sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb);
    float headroom = float(gPush.turns >> 3) / 1024.0;
    float3 nits = min(rgb, max(1.0, headroom)) * asfloat(gPush.pad);
    if ((gPush.turns & 4) == 0) return float4(nits / 80.0, 1.0);
    float3 wide = mul(float3x3(0.627404, 0.329283, 0.043313,
                              0.069097, 0.919540, 0.011363,
                              0.016391, 0.088013, 0.895596), nits);
    return float4(st2084(wide), 1.0);
}

// The upright frame turned clockwise by `turns` quarter turns into a pre-rotated swapchain image (manual 26)
// Quarter turns of texture coordinates. source: own, manual 07 "Shader arithmetic"
[shader("fragment")]
float4 fsTurn(FullscreenOut i) : SV_Target0 {
    float2 uv = i.uv;
    if (gPush.turns == 1) uv = float2(i.uv.y, 1.0 - i.uv.x);
    else if (gPush.turns == 2) uv = float2(1.0 - i.uv.x, 1.0 - i.uv.y);
    else if (gPush.turns == 3) uv = float2(1.0 - i.uv.y, i.uv.x);
    return sample_level(gPush.source, gPush.sampler, uv, 0.0);
}

// The frame into a video encoder's image (manual 26, "Photos and recordings"): fitted at the scale in turns and pad, black bars around
// source: own, manual 15 "Render scale"
[shader("fragment")]
float4 fsFit(FullscreenOut i) : SV_Target0 {
    float2 scale = float2(asfloat(gPush.turns), asfloat(gPush.pad));
    float2 uv = (i.uv - (1.0 - scale) * 0.5) / scale;
    if (any(uv < 0.0) || any(uv > 1.0)) return float4(0.0, 0.0, 0.0, 1.0);
    return float4(sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb, 1.0);
}
