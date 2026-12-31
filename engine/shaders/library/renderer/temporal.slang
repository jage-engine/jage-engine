// source: own, manual 15 "Debug views"
// The temporal method's passes (manual 15): debug views 23 and 24 of the motion target.
import bindless;
import post_common;
#include "bindless_ops.slang"

struct MotionViewPush { uint velocity; uint sampler; uint pad0; uint pad1; float4 size; };  // size: render width, height, 1 where the target has four channels
ConstantBuffer<MotionViewPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// Debug view 23: the motion in pixels as 0.5 + motion / 16 in red (right) and green (down), blue 0.5; a still pixel is mid grey.
[shader("fragment")]
float4 fsMotionView(FullscreenOut i) : SV_Target0 {
    int2 pixel = int2(min(i.uv * gPush.size.xy, gPush.size.xy - 1.0));
    float2 motion = bindless_load(gPush.velocity, int3(pixel, 0)).rg * gPush.size.xy;
    return float4(0.5 + motion / 16.0, 0.5, 1.0);
}

// Debug view 24: the reactive channel as grey; a two-channel target has none and shows black.
[shader("fragment")]
float4 fsReactiveView(FullscreenOut i) : SV_Target0 {
    int2 pixel = int2(min(i.uv * gPush.size.xy, gPush.size.xy - 1.0));
    float reactive = bindless_load(gPush.velocity, int3(pixel, 0)).a * gPush.size.z;
    return float4(reactive, reactive, reactive, 1.0);
}
