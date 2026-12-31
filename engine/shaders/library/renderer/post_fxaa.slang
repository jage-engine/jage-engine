// FXAA 3.11 (Lottes, NVIDIA 2011; BSD-3-Clause, docs/licensing/third-party), quality preset 39, luma as the square root of linear luminance.
// source: nvidia-fxaa
import bindless;
import post_common;
#include "post_uber_params.slang"

struct FxaaPush { uint source; uint sampler; uint final_flags; uint grain; float4 texel; };  // final_flags: grain and dithering bits moved behind FXAA
ConstantBuffer<FxaaPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

float luma(float2 uv) { float3 c = sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb; return sqrt(saturate(luminance(c))); }

float4 fxaa(FullscreenOut i) {
    float2 t = gPush.texel.xy;
    float3 center = sample_level(gPush.source, gPush.sampler, i.uv, 0.0).rgb;
    float lm = sqrt(saturate(luminance(center)));
    float ln = luma(i.uv + float2(0, -t.y)), ls = luma(i.uv + float2(0, t.y)), lw = luma(i.uv + float2(-t.x, 0)), le = luma(i.uv + float2(t.x, 0));
    float lmin = min(lm, min(min(ln, ls), min(lw, le))), lmax = max(lm, max(max(ln, ls), max(lw, le)));
    float range = lmax - lmin;
    if (range < max(0.0312, lmax * 0.125)) return float4(center, 1.0);
    float lnw = luma(i.uv + float2(-t.x, -t.y)), lne = luma(i.uv + float2(t.x, -t.y)), lsw = luma(i.uv + float2(-t.x, t.y)), lse = luma(i.uv + float2(t.x, t.y));
    float edge_h = abs(-2.0 * lw + lnw + lsw) + abs(-2.0 * lm + ln + ls) * 2.0 + abs(-2.0 * le + lne + lse);
    float edge_v = abs(-2.0 * ln + lnw + lne) + abs(-2.0 * lm + lw + le) * 2.0 + abs(-2.0 * ls + lsw + lse);
    bool horizontal = edge_h >= edge_v;
    float l1 = horizontal ? ls : le, l2 = horizontal ? ln : lw;
    float g1 = l1 - lm, g2 = l2 - lm;
    bool steep1 = abs(g1) >= abs(g2);
    float gradient = 0.25 * max(abs(g1), abs(g2));
    float step_len = horizontal ? t.y : t.x;
    float lavg = 0.5 * (steep1 ? l1 + lm : l2 + lm);
    if (!steep1) step_len = -step_len;
    float2 cur = i.uv;
    if (horizontal) cur.y += step_len * 0.5; else cur.x += step_len * 0.5;
    float2 off = horizontal ? float2(t.x, 0) : float2(0, t.y);
    const float quality[12] = {1, 1, 1, 1, 1, 1.5, 2, 2, 2, 2, 4, 8};
    float2 uv1 = cur - off * quality[0], uv2 = cur + off * quality[0];
    float e1 = luma(uv1) - lavg, e2 = luma(uv2) - lavg;
    bool r1 = abs(e1) >= gradient, r2 = abs(e2) >= gradient;
    for (int k = 1; k < 12 && !(r1 && r2); ++k) {
        if (!r1) { uv1 -= off * quality[k]; e1 = luma(uv1) - lavg; r1 = abs(e1) >= gradient; }
        if (!r2) { uv2 += off * quality[k]; e2 = luma(uv2) - lavg; r2 = abs(e2) >= gradient; }
    }
    float d1 = horizontal ? i.uv.x - uv1.x : i.uv.y - uv1.y, d2 = horizontal ? uv2.x - i.uv.x : uv2.y - i.uv.y;
    float dist = min(d1, d2), total = d1 + d2;
    bool dir1 = d1 < d2;
    bool good = ((dir1 ? e1 : e2) < 0.0) != (lm < lavg);
    float pixel_off = good ? -dist / total + 0.5 : 0.0;
    float sub = saturate(abs((2.0 * (ln + ls + lw + le) + lnw + lne + lsw + lse) / 12.0 - lm) / range);
    sub = (-2.0 * sub + 3.0) * sub * sub;
    sub = sub * sub * 0.75;
    float final_off = max(pixel_off, sub);
    float2 fuv = i.uv;
    if (horizontal) fuv.y += step_len * final_off; else fuv.x += step_len * final_off;
    return float4(sample_level(gPush.source, gPush.sampler, fuv, 0.0).rgb, 1.0);
}

[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    float4 c = fxaa(i);
    return float4(apply_grain_dither(c.rgb, i.position.xy, gParams.grain.w, gPush.final_flags, gParams.grain, gPush.grain, gPush.sampler), 1.0);
}
