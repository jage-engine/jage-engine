// Gust fronts (manual 38): the field of gusts.cpp for the scenery, and how a thing with a period of its own answers it.
// source: own, manual 38 "Gust fronts"
module gusts;
import cell_hash;

public struct GustRows {
    public float4 wind;      // xy where the wind blows to in xz, z its mean speed, w its gustiness (0: no field)
    public float4 shape;     // x 1 / the fronts' spacing, y the profile's fall in 1/m, z its rise in m, w the factor that makes its height 1
    public float4 layer[2];  // xy the render origin's place in the lattice, the fraction of its cell; zw the lattice's turn, cosine and sine
    public int4 cells;       // that cell: xy of layer 0, zw of layer 1
    public uint4 seeds;      // xy the layers' seeds, zw where their lives stand, as floats
    public float4 back;      // since the last frame: xy how far the wind carried each layer in m, zw how much of its life each lived
    public float4 ground;    // the exposure's lattice: xy its first node from the render origin, z 1 / metres a node (0: none)
};
// the share between the fronts
public static const float kGustLull = 0.458;

float gust_part(uint h, uint shift, uint bits) {
    uint mask = (1u << bits) - 1u;
    return float((h >> shift) & mask) / float(mask);
}
// the profile `behind` a front's edge as an oscillator answers it: a its length in m, damping, swing in 1/m and gain
float gust_profile(float4 shape, float4 a, float behind) {
    float tail = 0.66 / shape.x;
    if (behind <= 0.0 || behind >= tail) return 0.0;
    float angle = a.z * behind;
    float sine = a.z > 1e-5 ? sin(angle) / a.z : behind;
    float raw = exp(-shape.y * behind) - exp(-a.y * behind / a.x) * (cos(angle) + (a.y / a.x - shape.y) * sine);
    float end = 1.0 - (behind / tail) * (behind / tail);
    float dip = sin(3.14159265 * max(2.0 * behind / tail - 1.0, 0.0));
    return a.w * raw * end * end - 0.16 * dip * dip;
}
// The fronts at a place relative to the render origin as a thing of `period` seconds and `damping` shows them, now and in the last frame.
public float2 gust_fronts(GustRows g, float2 xz, float period, float damping) {
    float own = g.wind.z * period * 0.15915494;
    float length2 = own * own + g.shape.z * g.shape.z, length1 = sqrt(length2);
    float damped = 1.0 - (1.0 - damping) * (own * own / length2);
    float k = g.shape.y * length1;
    float4 answer = float4(length1, damped, sqrt(max(1.0 - damped * damped, 0.0)) / length1, g.shape.w / max(1.0 - 2.0 * damped * k + k * k, 1e-3));
    float spacing = 1.0 / g.shape.x;
    float2 sum = float2(0.0, 0.0);
    for (uint l = 0u; l < 2u; ++l) {
        float4 row = g.layer[l];
        int2 origin_cell = l == 0u ? g.cells.xy : g.cells.zw;
        uint seed = l == 0u ? g.seeds.x : g.seeds.y;
        float life = asfloat(l == 0u ? g.seeds.z : g.seeds.w), carried = l == 0u ? g.back.x : g.back.y, lived = l == 0u ? g.back.z : g.back.w;
        float2 p = row.xy + float2(xz.x * row.z + xz.y * row.w, xz.y * row.z - xz.x * row.w) * g.shape.x;
        float2 cell = floor(p), f = p - cell;
        float2 along = float2(g.wind.x * row.z + g.wind.y * row.w, g.wind.y * row.z - g.wind.x * row.w);
        for (uint i = 0u; i < 4u; ++i) {
            int2 corner = int2(int(i & 1u), int(i >> 1u));
            uint2 at = asuint(origin_cell + int2(cell) + corner);
            uint h = pcg_hash(at.x + pcg_hash(at.y + seed));
            float2 e = (f - float2(corner) - (float2(gust_part(h, 0u, 6u), gust_part(h, 6u, 6u)) - 0.5) * 0.4) * spacing;
            float half_width = (0.42 + 0.38 * gust_part(h, 12u, 6u)) * spacing;
            float across = e.x * along.y - e.y * along.x, side = (across / half_width) * (across / half_width);
            if (side >= 1.0) continue;
            float place = 0.3 * spacing - dot(e, along) - 0.16 * half_width * side;
            if (max(place, place - carried) <= 0.0 || min(place, place - carried) >= 0.7212 * spacing) continue;
            float mine = gust_part(h, 24u, 8u), phase = mine * 40.0, s = across * g.shape.x, wave = sin(11.0 * s + phase);
            float edge = 1.7 + sin(9.0 * s + phase + 1.3 * sin(5.0 * s + 2.0 * phase)) + 0.7 * sin(29.0 * s + 3.0 * phase + 1.7 * wave);
            float behind = place - 0.018 * spacing * edge, before = behind - carried;
            float born = -1.0 + 0.6 * mine, dead = 1.0 - 0.6 * frac(mine * 7.13);
            float2 ages = float2(life, life - lived);
            float2 lives = smoothstep(born, born + 0.2, ages) * (1.0 - smoothstep(dead - 0.2, dead, ages));
            float2 streak = 0.93 + 0.07 * sin(83.0 * s + phase + 2.2 * sin(9.0 * g.shape.x * float2(behind, before) + 17.0 * s));
            float uneven = 0.78 + 0.22 * sin(6.0 * s + 3.0 * phase + 1.2 * wave);
            float2 height = float2(gust_profile(g.shape, answer, behind), gust_profile(g.shape, answer, before));
            sum += (1.0 - side) * (1.0 - side * side) * (0.55 + 0.45 * gust_part(h, 18u, 6u)) * uneven * height * lives * streak;
        }
    }
    return sum;
}
// The share of a place, 0 to 1 with a mean of 0.5, from the fronts there and the ground's exposure.
public float2 gust_shares(float2 fronts, float exposure) { return exposure * (kGustLull + (1.0 - kGustLull) * clamp(fronts, -0.6, 1.5)); }
