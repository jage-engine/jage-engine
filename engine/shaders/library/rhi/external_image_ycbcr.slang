// External bi-planar Y'CbCr frame images (manual 08): two sampled planes (luma R8 and chroma RG8) converted by ITU-T T.871 full-range BT.601-4.

[[vk::binding(0, 0)]] Texture2D<float> gLuma;
[[vk::binding(1, 0)]] Texture2D<float2> gChroma;
[[vk::binding(2, 0)]] SamplerState gLinear;

// Texture coordinates of the view's top-left, top-right (top) and bottom-left, bottom-right (bottom) corners.
struct Corners { float4 top; float4 bottom; };
// WGSL has no push constants: the block is a bound uniform there (manual 08, "WebGPU device")
#if JAGE_TARGET_WGSL
ConstantBuffer<Corners> gPush;
#else
[[vk::push_constant]] ConstantBuffer<Corners> gPush;
#endif

struct ConvertOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle covering the target, uv (0, 0) at top-left.
// source: own, manual 08 "External frame images"
[shader("vertex")]
ConvertOut vsConvertYCbCr(uint id : SV_VertexID) {
    ConvertOut o;
    o.uv = float2(float((id << 1) & 2u), float(id & 2u));
    o.position = float4(o.uv.x * 2.0 - 1.0, 1.0 - o.uv.y * 2.0, 0.0, 1.0);
    return o;
}

// source: khronos-data-format
float3 srgb_to_linear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow((c + 0.055) / 1.055, float3(2.4));
    return float3(c.r <= 0.04045 ? lo.r : hi.r, c.g <= 0.04045 ? lo.g : hi.g, c.b <= 0.04045 ? lo.b : hi.b);
}

// source: own, manual 08 "External frame images"
float2 background_uv(float2 uv) {
    return lerp(lerp(gPush.top.xy, gPush.top.zw, uv.x), lerp(gPush.bottom.xy, gPush.bottom.zw, uv.x), uv.y);
}

// ITU-T T.871 full-range BT.601-4 Y'CbCr to gamma-encoded sRGB.
// source: khronos-data-format
float3 ycbcr_to_srgb(float y, float2 cbcr) {
    float4 ycbcr = float4(y, cbcr.x, cbcr.y, 1.0);
    float3 rgb = float3(
        dot(ycbcr, float4(1.0000,  0.0000,  1.4020, -0.7010)),
        dot(ycbcr, float4(1.0000, -0.3441, -0.7141,  0.5291)),
        dot(ycbcr, float4(1.0000,  1.7720,  0.0000, -0.8860)));
    return saturate(rgb);
}

// Background into a linear or sRGB-encoded render target: converts Y'CbCr to linear RGB.
// source: own, manual 08 "External frame images"
[shader("fragment")]
float4 fsBackgroundYCbCr(ConvertOut i) : SV_Target0 {
    float2 uv = background_uv(i.uv);
    float y = gLuma.SampleLevel(gLinear, uv, 0.0);
    float2 cbcr = gChroma.SampleLevel(gLinear, uv, 0.0);
    return float4(srgb_to_linear(ycbcr_to_srgb(y, cbcr)), 1.0);
}

// Background into an 8-bit UNORM target that holds sRGB-encoded bytes directly.
// source: own, manual 08 "External frame images"
[shader("fragment")]
float4 fsBackgroundYCbCrEncoded(ConvertOut i) : SV_Target0 {
    float2 uv = background_uv(i.uv);
    float y = gLuma.SampleLevel(gLinear, uv, 0.0);
    float2 cbcr = gChroma.SampleLevel(gLinear, uv, 0.0);
    return float4(ycbcr_to_srgb(y, cbcr), 1.0);
}
