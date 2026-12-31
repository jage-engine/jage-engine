// The relief that decides where a share of the ground is covered (manual 38): the lying snow's patches and the rain's puddles.
module relief;

public static const float kReliefNoise = 0.1766;   // the standard deviation of relief_wave

// source: eitz2007, own, manual 38 "The law of the lying snow"
float2 relief_gradient(uint2 c, uint seed) {
    uint n = (c.x * 73856093u) ^ (c.y * 19349663u) ^ (seed * 83492791u);
    n = (n ^ (n >> 16u)) * 0x45d9f3bu;
    n = (n ^ (n >> 15u)) * 0x27d4eb2du;
    n = n ^ (n >> 16u);
    return float2(float(n & 0xFFFFu), float(n >> 16u)) / 32767.5 - 1.0;
}
// gradient noise in -1 to 1 and its slope along each axis, on a lattice that wraps after `wrap` + 1 cells, a power of two
// source: perlin2002, own, manual 38 "The law of the lying snow"
public float3 relief_wave(float2 q, uint2 wrap, uint seed) {
    float2 i = floor(q), f = q - i;
    uint2 a = uint2(int2(i)) & wrap, b = (a + 1u) & wrap;
    float2 ga = relief_gradient(a, seed), gb = relief_gradient(uint2(b.x, a.y), seed), gc = relief_gradient(uint2(a.x, b.y), seed), gd = relief_gradient(b, seed);
    float va = dot(ga, f), vb = dot(gb, f - float2(1.0, 0.0)), vc = dot(gc, f - float2(0.0, 1.0)), vd = dot(gd, f - float2(1.0, 1.0));
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0), du = 30.0 * f * f * (f * (f - 2.0) + 1.0);
    float cross_term = va - vb - vc + vd;
    float2 slope = ga + u.x * (gb - ga) + u.y * (gc - ga) + u.x * u.y * (ga - gb - gc + gd) + du * (u.yx * cross_term + float2(vb, vc) - va);
    return float3(va + u.x * (vb - va) + u.y * (vc - va) + u.x * u.y * cross_term, slope);
}

// x the cover of a point whose relief stands `relief` standard deviations over its mean, y its slope over the relief; `resolved` is the
// share of the relief's variance the pixel shows: the cover's mean over the ground is `share` whatever it is

// source: own, manual 38 "The law of the lying snow"
public float2 relief_cover(float share, float relief, float resolved) {
    float s = saturate(share);
    float quantile = 5.131 * (pow(s, 0.135) - pow(1.0 - s, 0.135));
    float edge = sqrt(5.0 * (1.027 - min(resolved, 1.0)));
    float x = saturate(0.5 + 0.5 * (relief + quantile) / edge);
    return float2(x * x * (3.0 - 2.0 * x), 3.0 * x * (1.0 - x) / edge);
}
