// External frame images (manual 08): the camera's Y'CbCr through the image view's sampler conversion, drawn behind a pass's scene or
// converted into an RGBA8 sRGB target. Set 0 binding 0 is the conversion's own immutable sampler; no bindless table.

[[vk::binding(0, 0)]] Sampler2D gImage;

// The texture coordinates of the view's top-left, top-right (top) and bottom-left, bottom-right (bottom) corners.
struct Corners { float4 top; float4 bottom; };
// WGSL has no push constants: the block is a bound uniform there (manual 08, "WebGPU device")
#if JAGE_TARGET_WGSL
ConstantBuffer<Corners> gCorners;
#else
[[vk::push_constant]] ConstantBuffer<Corners> gCorners;
#endif

struct ConvertOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle over the target, uv (0, 0) at its top-left under the device's flipped viewport.
// source: own, manual 08 "External frame images"
[shader("vertex")]
ConvertOut vsConvert(uint id : SV_VertexID) {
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

// The conversion gives the camera's gamma-encoded R'G'B'; the sRGB target encodes the linear value back to those bytes.
// source: own, manual 08 "External frame images"
[shader("fragment")]
float4 fsConvert(ConvertOut i) : SV_Target0 {
    float3 c = saturate(gImage.SampleLevel(i.uv, 0.0).rgb);
    return float4(srgb_to_linear(c), 1.0);
}

// source: own, manual 08 "External frame images"
float2 background_uv(float2 uv) { return lerp(lerp(gCorners.top.xy, gCorners.top.zw, uv.x), lerp(gCorners.bottom.xy, gCorners.bottom.zw, uv.x), uv.y); }

// The background: the view's pixel blended between its four corners in the texture, the camera's R'G'B' as the scene's linear colour.
// source: own, manual 08 "External frame images"
[shader("fragment")]
float4 fsBackground(ConvertOut i) : SV_Target0 { return float4(srgb_to_linear(saturate(gImage.SampleLevel(background_uv(i.uv), 0.0).rgb)), 1.0); }

// The background into an 8-bit UNORM target that holds sRGB-encoded bytes (a swapchain image): the camera's R'G'B' as they are.
// source: own, manual 08 "External frame images"
[shader("fragment")]
float4 fsBackgroundEncoded(ConvertOut i) : SV_Target0 { return float4(saturate(gImage.SampleLevel(background_uv(i.uv), 0.0).rgb), 1.0); }
