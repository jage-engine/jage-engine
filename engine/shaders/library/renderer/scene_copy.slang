// Blits and alpha premultiplication. source: own, manual 15 "Render textures"
import bindless;
import post_common;
#include "bindless_ops.slang"

struct CopyPush { uint source; uint sampler; float2 texel; float4 pad; };  // texel: 1 / source size
ConstantBuffer<CopyPush> gPush;

[shader("fragment")]
float4 fsCopy(FullscreenOut i) : SV_Target0 { return sample_level(gPush.source, gPush.sampler, i.uv, 0.0); }

float4 premultiplied_texel(int2 p, int2 last) { float4 c = bindless_load(gPush.source, int3(clamp(p, int2(0, 0), last), 0)); return float4(c.rgb * c.a, c.a); }

// a straight-alpha texture into a render texture, which holds premultiplied alpha: the four taps premultiplied before the bilinear weights
[shader("fragment")]
float4 fsCopyPremultiply(FullscreenOut i) : SV_Target0 {
    int2 size = int2(round(1.0 / gPush.texel));
    float2 at = i.uv * float2(size) - 0.5;
    float2 low = floor(at);
    float2 f = at - low;
    int2 p = int2(low), last = size - 1;
    float4 top = lerp(premultiplied_texel(p, last), premultiplied_texel(p + int2(1, 0), last), f.x);
    float4 bottom = lerp(premultiplied_texel(p + int2(0, 1), last), premultiplied_texel(p + int2(1, 1), last), f.x);
    return lerp(top, bottom, f.y);
}

// Each tap averages one 2 x 2 quadrant of the 4 x 4 block. source: own, manual 15 "Particles"
[shader("fragment")]
float4 fsBoxDownsample(FullscreenOut i) : SV_Target0 {
    float2 diagonal = gPush.texel;
    float2 other = float2(diagonal.x, -diagonal.y);
    float4 top = sample_level(gPush.source, gPush.sampler, i.uv - diagonal, 0.0)
               + sample_level(gPush.source, gPush.sampler, i.uv + other, 0.0);
    float4 bottom = sample_level(gPush.source, gPush.sampler, i.uv - other, 0.0)
                  + sample_level(gPush.source, gPush.sampler, i.uv + diagonal, 0.0);
    return (top + bottom) * 0.25;
}
