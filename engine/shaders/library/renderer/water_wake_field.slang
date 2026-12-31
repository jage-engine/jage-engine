// The wake field as the water's shaders read it (manual 37, "Wakes"): two camera-centred levels of world-space texels.
module water_wake_field;
import bindless;
__exported import lake_patch;

// textures: fine (slope x, slope z, foam, turbulence), coarse (the same), the sampler, the fine height (0: no level carries one); rect per level:
// its centre x and z relative to the render origin, 1 / its extent, its texel in metres
public struct WakeField { public uint4 textures; public float4 rect[2]; };
// height: the fine level's height at the point where a level carries one (textures.w), else 0
public struct WakeSample { public float2 slope; public float foam; public float turbulence; public float height; };

// a world point's uv in a level (v grows towards -z) and how far inside the level's border it lies, 1 inside to 0 at the edge
// Translation and scale to texture coordinates (source: own, manual 37 "The wake field")
float2 level_uv(float4 rect, float2 xz) { float2 d = (xz - rect.xy) * rect.z; return float2(0.5 + d.x, 0.5 - d.y); }
// source: own, manual 37 "The wake field"
float level_inside(float2 uv) { float2 e = abs(uv - 0.5) * 2.0; return 1.0 - smoothstep(0.65, 0.96, max(e.x, e.y)); }

// a level's mip 0 with a cubic B-spline from four bilinear reads (the near water, where a texel spans several pixels)
// source: sigg2005, own, manual 37 "The wake field"
float4 sample_cubic(uint texture, uint sampler, float2 uv, float size) {
    float2 p = uv * size - 0.5;
    float2 f = p - floor(p), i = floor(p);
    float2 w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0, w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0;
    float2 w2 = (1.0 + 3.0 * f + 3.0 * f * f - 3.0 * f * f * f) / 6.0, w3 = f * f * f / 6.0;
    float2 g0 = w0 + w1, g1 = w2 + w3;
    float2 p0 = (i - 0.5 + w1 / g0) / size, p1 = (i + 1.5 + w3 / g1) / size;
#if JAGE_SLOT_SEPARATE
    // WGSL reads the four corners in a loop: one slot ladder site for them (manual 07, "Pass textures")
    float4 r[4];
    for (uint k = 0u; k < 4u; ++k) r[k] = sample_bindless_level(texture, sampler, float2((k & 1u) != 0u ? p1.x : p0.x, k >= 2u ? p1.y : p0.y), 0.0);
    return g0.y * (g0.x * r[0] + g1.x * r[1]) + g1.y * (g0.x * r[2] + g1.x * r[3]);
#else
    return g0.y * (g0.x * sample_bindless_level(texture, sampler, float2(p0.x, p0.y), 0.0) + g1.x * sample_bindless_level(texture, sampler, float2(p1.x, p0.y), 0.0))
         + g1.y * (g0.x * sample_bindless_level(texture, sampler, float2(p0.x, p1.y), 0.0) + g1.x * sample_bindless_level(texture, sampler, float2(p1.x, p1.y), 0.0));
#endif
}

// the most metres the wake's height moves a lake's vertex (render.cpp's kWakeHeightBound widens the draw by it)
public static const float kWakeHeightBound = 1.0;
// The fine level's height (metres) at a point relative to the render origin (`height` its texture, 0 none), faded at the level's border as
// the field is; a lake's patch vertices take it times their weight (manual 37, "Wakes")
public float wake_field_height(uint height, uint sampler, float4 rect, float2 xz) {  // source: own, manual 37 "Displacement"
    if (height == 0u) return 0.0;
    float2 uv = level_uv(rect, xz);
    return level_inside(uv) * clamp(sample_bindless_level(height, sampler, uv, 0.0).x, -kWakeHeightBound, kWakeHeightBound);
}
// The field at a point (`rich` false: the Low tier, one level read once, no mips), filtered by the pixel's footprint (dx, dy on the water's plane, metres): the fine level within its
// range, the coarse beyond with a soft border between; zero without a field. One read where only one level covers the point.
public WakeSample wake_field_sample(WakeField f, float2 xz, float2 dx, float2 dy, bool rich) {
    // source: own, manual 37 "The wake field"
    WakeSample w;
    w.slope = float2(0.0, 0.0);
    w.foam = 0.0;
    w.turbulence = 0.0;
    w.height = 0.0;
    if (f.textures.x == 0u) return w;
    float2 uf = level_uv(f.rect[0], xz), uc = level_uv(f.rect[1], xz);
    // a level holds mips 0 to 4: past 8 texels of a footprint the fine level gives way to the coarse, past 8 coarse texels the field fades
    float foot = max(length(dx), length(dy));
    // at Low one level without mips: past one texel of footprint it fades out, by two it is gone (no aliasing in motion)
    float wf = rich ? level_inside(uf) * (1.0 - smoothstep(8.0 * f.rect[0].w, 16.0 * f.rect[0].w, foot)) : level_inside(uf) * (1.0 - smoothstep(f.rect[0].w, 2.0 * f.rect[0].w, foot));
    float wc = f.textures.y != 0u ? level_inside(uc) * (1.0 - wf) * (1.0 - smoothstep(8.0 * f.rect[1].w, 16.0 * f.rect[1].w, foot)) : 0.0;
    float4 v = float4(0.0, 0.0, 0.0, 0.0);
    // the fine level: cubic where a texel spans more than two pixels' footprint, else filtered by the footprint
    if (wf > 0.0 && rich && foot < 0.5 * f.rect[0].w) v += wf * sample_cubic(f.textures.x, f.textures.z, uf, 1.0 / (f.rect[0].z * f.rect[0].w));
    else if (wf > 0.0) v += wf * sample_bindless_grad(f.textures.x, f.textures.z, uf, float2(dx.x, -dx.y) * f.rect[0].z, float2(dy.x, -dy.y) * f.rect[0].z);
    if (wc > 0.0) v += wc * sample_bindless_grad(f.textures.y, f.textures.z, uc, float2(dx.x, -dx.y) * f.rect[1].z, float2(dy.x, -dy.y) * f.rect[1].z);
    w.slope = v.xy;
    w.foam = saturate(v.z);
    w.turbulence = saturate(v.w);
    return w;
}
