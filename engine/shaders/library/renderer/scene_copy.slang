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

// The area of a destination texel in the preceding, premultiplied level. source: own, manual 15 "Render textures"
[shader("fragment")]
float4 fsPanelMip(FullscreenOut i) : SV_Target0 {
    int2 size = int2(gPush.texel);
    if (((size.x | size.y) & 1) == 0) return sample_level(gPush.source, gPush.sampler, i.uv, 0.0);
    int2 dest = max(size / 2, int2(1));
    int2 at = min(int2(i.uv * float2(dest)), dest - 1);
    int2 first = at * 2;
    float2 step = float2(size) / float2(dest);
    float2 lo = float2(at) * (float2(size - 2 * dest) / float2(dest));
    float2 hi = lo + step;
    float4 sum = float4(0.0);
    for (int y = 0; y < 3; ++y) for (int x = 0; x < 3; ++x) {
        float2 p = float2(x, y);
        float2 span = max(float2(0.0), min(hi, p + 1.0) - max(lo, p));
        float weight = span.x * span.y;
        if (weight > 0.0) sum += bindless_load(gPush.source, int3(min(first + int2(x, y), size - 1), 0)) * weight;
    }
    return sum / (step.x * step.y);
}
