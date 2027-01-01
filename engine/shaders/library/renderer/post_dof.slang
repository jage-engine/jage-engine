// Depth of field by a reverse-mapped z-buffer (Demers 2004, GPU Gems, 23.6): Gaussian over a far range, Bokeh from a lens; half resolution.
// source: demers2004, mcintosh2012, own, manual 15 "Depth of field"
import bindless;
import post_common;
#include "bindless_ops.slang"

struct DofPush {
    uint source; uint depth; uint sampler; uint coc;
    float4 texel;    // x 1/w, y 1/h of the target, w the largest radius (texels of the half resolution)
    float4 params;   // gaussian: start, end; bokeh: focus distance, radius of a point at infinity over the largest, aperture blades
    float4 params2;  // x mode (1 gaussian, 2 bokeh), y high quality, z blade curvature, w blade rotation (radians, clockwise)
};
ConstantBuffer<DofPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

float linear_depth(float2 uv) { return sample_level(gPush.depth, gPush.sampler, uv, 0.0).r; }

// Gaussian: how far a point is blurred, 0 to 1. Bokeh: the radius of its circle of confusion over the largest, negative in front of the focus
// source: demers2004, own, manual 15 "Depth of field"
float coc_at(float2 uv) {
    float d = linear_depth(uv);
    if (gPush.params2.x < 1.5) return saturate((d - gPush.params.x) / max(gPush.params.y - gPush.params.x, 1e-3));  // only the far field blurs
    return clamp((d - gPush.params.x) / max(d, 1e-3) * gPush.params.y, -1.0, 1.0);
}

[shader("fragment")]
float4 fsCoc(FullscreenOut i) : SV_Target0 { return float4(coc_at(i.uv), 0.0, 0.0, 1.0); }

// separable gaussian with the radius driven by the CoC (gaussian mode)
[shader("fragment")]
float4 fsBlurH(FullscreenOut i) : SV_Target0 {
    float radius = sample_level(gPush.coc, gPush.sampler, i.uv, 0.0).r * gPush.texel.w;
    float3 sum = 0; float wsum = 0;
    for (int k = -4; k <= 4; ++k) { float w = exp(-(float)(k * k) / 8.0); sum += sample_level(gPush.source, gPush.sampler, i.uv + float2(k, 0) * gPush.texel.x * radius * 0.25, 0.0).rgb * w; wsum += w; }
    return float4(sum / wsum, 1.0);
}
[shader("fragment")]
float4 fsBlurV(FullscreenOut i) : SV_Target0 {
    float radius = sample_level(gPush.coc, gPush.sampler, i.uv, 0.0).r * gPush.texel.w;
    float3 sum = 0; float wsum = 0;
    for (int k = -4; k <= 4; ++k) { float w = exp(-(float)(k * k) / 8.0); sum += sample_level(gPush.source, gPush.sampler, i.uv + float2(0, k) * gPush.texel.y * radius * 0.25, 0.0).rgb * w; wsum += w; }
    return float4(sum / wsum, 1.0);
}

// the gather's radius for a circle of confusion: half resolution alone spreads an edge as far as a disk of one texel radius does
// source: own, manual 15 "Depth of field"
float gather_radius(float coc) {
    float radius = abs(coc) * gPush.texel.w;
    return radius > 1.0 ? radius - 1.0 / radius : 0.0;
}

// the rim of the aperture, corners on the unit circle: `along` runs over one blade from 0 to 1, a curvature of 1 is the round one
// source: mcintosh2012, own, manual 15 "Depth of field"
float aperture_rim(float along, float blades) {
    float half_blade = 3.14159265 / blades;
    return lerp(cos(half_blade) / cos((2.0 * along - 1.0) * half_blade), 1.0, gPush.params2.z);
}

// the bokeh's half resolution: a pixel counts by its share of the blurred picture; a is the radius over the largest, rgb the colour times a
// source: own, manual 15 "Depth of field"
[shader("fragment")]
float4 fsHalf(FullscreenOut i) : SV_Target0 {
    float4 coc = abs(bindless_gather_red(gPush.coc, gPush.sampler, i.uv));
    float4 share = saturate(coc * coc * (gPush.texel.w * gPush.texel.w));
    float all = dot(share, float4(1.0));
    if (all <= 0.0) return float4(0.0);
    const float brightest = 65000.0;  // colour over radius, each rounded to sixteen bits, stays below their end; a texel over it keeps its hue
    float4 red = clamp(bindless_gather_red(gPush.source, gPush.sampler, i.uv), 0.0, kMostLight);
    float4 green = clamp(bindless_gather_green(gPush.source, gPush.sampler, i.uv), 0.0, kMostLight);
    float4 blue = clamp(bindless_gather_blue(gPush.source, gPush.sampler, i.uv), 0.0, kMostLight);
    float4 top = max(red, max(green, blue)), held = select(top > brightest, brightest / top, float4(1.0));
    red *= held; green *= held; blue *= held;
    float radius = dot(coc, share) / all;
    return float4(float3(dot(red, share), dot(green, share), dot(blue, share)) / all * radius, radius);
}

// the gather in the aperture's shape: a texel in the middle and three rings around it, four with high quality, every tap the same area
// source: mcintosh2012, own, manual 15 "Depth of field"
[shader("fragment")]
float4 fsBokeh(FullscreenOut i) : SV_Target0 {
    float4 middle = sample_level(gPush.source, gPush.sampler, i.uv, 0.0);  // of fsHalf
    if (middle.a <= 0.0) return float4(0.0);
    float share = saturate(middle.a * middle.a * gPush.texel.w * gPush.texel.w);
    float3 sum = middle.rgb / middle.a;
    float wsum = 1.0;
    float radius = gather_radius(middle.a);
    if (radius <= 0.0) return float4(sum * share, share);
    const int rings = gPush.params2.y > 0.5 ? 4 : 3;
    const int blades = min((int)gPush.params.z, 32);
    float spacing = radius / ((float)rings + 0.5);
    // a highlight behind the focus shows the aperture upright, one in front upside down, and a tap looks against the shape
    bool behind = sample_level(gPush.coc, gPush.sampler, i.uv, 0.0).r > 0.0;
    float2 to_uv = (behind ? -spacing : spacing) * gPush.texel.xy;
    for (int r = 1; r <= rings; ++r) {
        const int per_blade = max(1, (8 * r + blades / 2) / blades);
        float3 ring = 0; float hit = 0, all = 0;
        for (int k = 0; k < per_blade; ++k) {
            float along = (float)k / (float)per_blade;
            float rim = aperture_rim(along, (float)blades);
            float w = rim * rim;
            all += w * (float)blades;
            for (int blade = 0; blade < blades; ++blade) {
                float angle = ((float)blade + along) / (float)blades * 6.2831853 + gPush.params2.w;
                float2 uv = i.uv + float2(sin(angle), -cos(angle)) * (rim * (float)r) * to_uv;
                float4 tap = sample_level(gPush.source, gPush.sampler, uv, 0.0);
                if (gather_radius(tap.a) < spacing * (float)r) continue;  // the sample's own disk does not reach this texel
                ring += tap.rgb * (w / tap.a);
                hit += w;
            }
        }
        float area = 8.0 * (float)r / all;
        sum += ring * area;
        wsum += hit * area;
    }
    return float4(sum / wsum * share, share);
}

// composite: the sharp scene towards the blurred half resolution by the texel's own circle of confusion, which rides in "depth"
// source: demers2004, own, manual 15 "Depth of field"
[shader("fragment")]
float4 fsComposite(FullscreenOut i) : SV_Target0 {
    float3 sharp = min(sample_level(gPush.source, gPush.sampler, i.uv, 0.0).rgb, 65504.0);  // infinity would make the blend NaN
    float4 blurred = sample_level(gPush.coc, gPush.sampler, i.uv, 0.0);  // the blurred picture rides in "coc"
    float amount = sample_level(gPush.depth, gPush.sampler, i.uv, 0.0).r;
    if (gPush.params2.x > 1.5) {
        float radius = amount * gPush.texel.w;
        amount = radius * radius;  // all of it from one texel on
        blurred.rgb = blurred.a > 0.0 ? blurred.rgb / blurred.a : sharp;  // of the bokeh's texels only the share that is blurred
    }
    return float4(lerp(sharp, blurred.rgb, saturate(amount)), 1.0);
}
