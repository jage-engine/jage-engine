// The camera background (manual 15): the camera image's RGBA target drawn over the view through the texture
// coordinates of the view's four corners, which carry the display's rotation and the crop; the sRGB target reads back linear.
import bindless;
import post_common;

struct BackgroundPush { uint source; uint sampler; uint pad0; uint pad1; float4 top; float4 bottom; };
ConstantBuffer<BackgroundPush> gPush;

// source: own, manual 15 "Camera background"
[shader("fragment")]
float4 fsBackground(FullscreenOut i) : SV_Target0 {
    float2 top = lerp(gPush.top.xy, gPush.top.zw, i.uv.x);
    float2 bottom = lerp(gPush.bottom.xy, gPush.bottom.zw, i.uv.x);
    float2 uv = lerp(top, bottom, i.uv.y);
    return float4(sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb, 1.0);
}

// Into an 8-bit UNORM target that holds sRGB-encoded bytes (manual 15): the image's bytes again
// source: own, manual 15 "Camera background"
[shader("fragment")]
float4 fsBackgroundEncoded(FullscreenOut i) : SV_Target0 {
    float2 top = lerp(gPush.top.xy, gPush.top.zw, i.uv.x);
    float2 bottom = lerp(gPush.bottom.xy, gPush.bottom.zw, i.uv.x);
    float2 uv = lerp(top, bottom, i.uv.y);
    return float4(linear_to_srgb(saturate(sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb)), 1.0);
}
