// The temporal method's sharpening (manual 15): five point taps on the stack's last colour, pass aa-sharpen.
import bindless;
import post_common;
#include "bindless_ops.slang"
#include "post_uber_params.slang"

struct SharpenPush { uint source; uint sampler; uint final_flags; uint grain; float4 params; uint4 more; };  // params: x the sharpness, yz the last pixel; final_flags: grain and dithering bits moved behind the pass; more.x: the motion target, its alpha the reactive value
ConstantBuffer<SharpenPush> gPush;

// source: own, manual 15 "Sharpening"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Sharpening"
float3 tap(int2 p) { return bindless_load(gPush.source, int3(clamp(p, int2(0, 0), int2(gPush.params.yz)), 0)).rgb; }
// the perceptual value FXAA's edge test uses
// Square root of clamped luminance (source: own, manual 15 "Sharpening")
float perceived(float3 c) { return sqrt(saturate(luminance(c))); }

// source: own, manual 15 "Sharpening"
[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    int2 p = int2(i.position.xy);
    float4 c = bindless_load(gPush.source, int3(clamp(p, int2(0, 0), int2(gPush.params.yz)), 0));
    float3 n = tap(p + int2(0, -1)), s = tap(p + int2(0, 1)), w = tap(p + int2(-1, 0)), e = tap(p + int2(1, 0));
    float lc = perceived(c.rgb), ln = perceived(n), ls = perceived(s), lw = perceived(w), le = perceived(e);
    // a strong edge is left alone: the weight falls with the taps' contrast
    float contrast = max(lc, max(max(ln, ls), max(lw, le))) - min(lc, min(min(ln, ls), min(lw, le)));
    // what the resolve took from the current frame by its reactive value it did not blur
    float reactive = saturate(bindless_load(gPush.more.x, int3(p, 0)).a);
    float lambda = 2.0 * gPush.params.x * (1.0 - contrast) * (1.0 - reactive);
    float3 low = min(c.rgb, min(min(n, s), min(w, e))), high = max(c.rgb, max(max(n, s), max(w, e)));
    float3 sharp = clamp(c.rgb + lambda * (c.rgb - (n + s + w + e) * 0.25), low, high);
    return float4(apply_grain_dither(sharp, i.position.xy, gParams.grain.w, gPush.final_flags, gParams.grain, gPush.grain, gPush.sampler), c.a);
}
