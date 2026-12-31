// Stochastic texture sampling against visible tiling: Voronoi cells with a random offset and rotation (manual 15, "Stochastic sampling").
module stochastic;
import cell_hash;

// The rotation modes: any angle, quarter turns only (4-fold symmetric tiles, paving), or none (bricks, baked light)
public static const uint kStochasticFree = 0u, kStochasticQuarter = 1u, kStochasticNone = 2u;

public struct StochasticParams {
    public float jitter;  // the feature point's spread inside its cell, 0 a regular grid, at most 0.85
    public float band;    // the blend band's width in cell units
    public float scale;   // texture repeats a cell spans
    public uint mode;
};

// The parameter word (an integer below 2^24 held in a float): jitter and band 7 bits each over 127, the mode, the scale in sixteenths.
// source: own, manual 15 "Stochastic sampling"
public StochasticParams stochastic_params(float word) {
    uint w = uint(word);
    StochasticParams p;
    p.jitter = min(float(w & 127u) * (1.0 / 127.0), 0.85);
    p.band = float((w >> 7u) & 127u) * (1.0 / 127.0);
    p.mode = (w >> 14u) & 3u;
    p.scale = max(float((w >> 16u) & 255u), 1.0) * (1.0 / 16.0);
    return p;
}

// A mean colour word: rgb 8 bits each holding the square root (dark means stay exact); alpha unknown, so mixed (-1)
// source: own, manual 15 "Stochastic sampling"
public float4 stochastic_mean_rgb(float word) {
    uint w = uint(word);
    float3 q = float3(float(w & 255u), float((w >> 8u) & 255u), float((w >> 16u) & 255u)) * (1.0 / 255.0);
    return float4(q * q, -1.0);
}
// A mean data word: rgba 6 bits each, linear
// source: own, manual 15 "Stochastic sampling"
public float4 stochastic_mean_rgba(float word) {
    uint w = uint(word);
    return float4(float(w & 63u), float((w >> 6u) & 63u), float((w >> 12u) & 63u), float((w >> 18u) & 63u)) * (1.0 / 63.0);
}

// A terrain layer's switch and lean in one word (0: plain tiling): the xy of its normal map's mean direction, 12 bits each round 2047
// source: own, manual 15 "Stochastic sampling"
public float2 stochastic_lean(float word) {
    uint w = uint(word) - 1u;
    return (float2(float(w & 4095u), float(w >> 12u)) - 2047.0) * (1.0 / 2047.0);
}
// The word's lean under another normal scale, kept as short as stochastic_layer_word keeps one: the frame needs some height left
// source: own, manual 15 "Stochastic sampling"
public float2 stochastic_scaled_lean(float word, float scale) {
    float2 lean = stochastic_lean(word) * scale;
    return lean * (0.95 / max(length(lean), 0.95));
}
// The lean of a map's mean normal as unpacked: none under one step of 8 bits, so a level map keeps its texels
// source: own, manual 15 "Stochastic sampling"
public float2 stochastic_mean_lean(float3 mean) {
    float size = length(mean);
    if (max(abs(mean.x), abs(mean.y)) < 0.006 || size < 1e-3) return float2(0.0, 0.0);
    float2 lean = mean.xy / size;
    return lean * (0.95 / max(length(lean), 0.95));
}
// A normal turned with the frame that takes the map's mean direction upright, so no cell leans its own way after its turn
// source: own, manual 15 "Stochastic sampling"
public float3 stochastic_upright(float3 n, float2 lean) {
    float z = sqrt(saturate(1.0 - dot(lean, lean)));
    float along = dot(n.xy, lean) + n.z * z;
    return float3(n.xy - lean * ((along + n.z) / (1.0 + z)), along);
}

// One of the cells a pixel reads: the pixel relative to its feature point, the point, the cell's offset and rotation, its weight
public struct StochasticCell {
    public float2 local;
    public float2 origin;
    public float2 offset;
    public float2 turn;   // the rotation as (cos, sin)
    public float weight;
    public uint id;
};
public struct StochasticCells {
    public StochasticCell a;  // the nearest feature point's cell
    public StochasticCell b;  // the second nearest, read where count is 2 or more
    public StochasticCell c;  // the third nearest, read where count is 3
    public uint count;
    public float norm;        // 1 / sqrt(sum of the weights' squares) of the variance-preserving blend
    public float2 dx;         // the plain coordinate's screen gradients
    public float2 dy;
};

// source: own, manual 15 "Stochastic sampling"
uint stochastic_hash(int2 c) { return pcg_hash(uint(c.x) + pcg_hash(uint(c.y) ^ 0x9E3779B9u)); }
// source: own, manual 15 "Stochastic sampling"
float2 stochastic_point(int2 local, int2 c, float jitter) {
    uint h = stochastic_hash(c);
    return float2(local) + 0.5 + jitter * (float2(float(h & 65535u), float(h >> 16u)) * (1.0 / 65536.0) - 0.5);
}
// source: own, manual 15 "Stochastic sampling"
float2 stochastic_turn(uint h, uint mode) {
    if (mode == kStochasticNone) return float2(1.0, 0.0);
    if (mode == kStochasticQuarter) {
        uint k = h >> 30u;
        return k == 0u ? float2(1.0, 0.0) : k == 1u ? float2(0.0, 1.0) : k == 2u ? float2(-1.0, 0.0) : float2(0.0, -1.0);
    }
    float a = float(h >> 8u) * (6.283185307179586 / 16777216.0);
    return float2(cos(a), sin(a));
}
// Plane rotation (source: own, manual 15 "Stochastic sampling")
public float2 stochastic_rotate(float2 v, float2 turn) { return float2(turn.x * v.x - turn.y * v.y, turn.y * v.x + turn.x * v.y); }

// source: own, manual 15 "Stochastic sampling"
StochasticCell stochastic_cell(int2 c, float2 feature, float2 uv, StochasticParams p, float weight) {
    uint h = pcg_hash(stochastic_hash(c) + 0x68E31DA4u);
    StochasticCell s;
    s.origin = feature * p.scale;
    s.offset = float2(float(pcg_hash(h) & 65535u), float(pcg_hash(h + 1u) & 65535u)) * (1.0 / 65536.0);
    s.turn = stochastic_turn(h, p.mode);
    s.local = uv - s.origin;
    s.weight = weight;
    s.id = h;
    return s;
}
// Where a texture whose coordinate is k times (component by component) the cells' coordinate reads in a cell: R k (uv - p) + frac(k p + o),
// turned in the texture's own repeats, so a stretch of k stays along the coordinate's axes
public float2 stochastic_uv(StochasticCell c, float2 k) { return stochastic_rotate(c.local * k, c.turn) + frac(c.origin * k + c.offset); }  // source: own, manual 15 "Stochastic sampling"
// source: own, manual 15 "Stochastic sampling"
public float2 stochastic_grad(StochasticCell c, float2 d, float2 k) { return stochastic_rotate(d * k, c.turn); }

// The nearest three feature points of the 3 x 3 cells and the fourth's distance: weights (1 - S(d_i - d1)) S(d4 - d_i), S = smoothstep(0, band),
// 0 before a cell leaves the three; cells hash as floor(uv / scale) + origin, the cells of the origin uv is relative to
public StochasticCells stochastic_cells_at(float2 uv, float2 dx, float2 dy, StochasticParams p, int2 origin) {
    // source: worley1996, heitz2018, own, manual 15 "Stochastic sampling"
    float2 q = uv / p.scale;
    int2 base = int2(floor(q));
    float4 d = float4(1e9, 1e9, 1e9, 1e9);
    int2 c1 = base, c2 = base, c3 = base;
    float2 f1 = q, f2 = q, f3 = q;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 c = base + int2(x, y);
            float2 f = stochastic_point(c, c + origin, p.jitter);
            float2 diff = q - f;
            float e = dot(diff, diff);
            if (e < d.x) { d = float4(e, d.xyz); c3 = c2; f3 = f2; c2 = c1; f2 = f1; c1 = c; f1 = f; }
            else if (e < d.y) { d = float4(d.x, e, d.yz); c3 = c2; f3 = f2; c2 = c; f2 = f; }
            else if (e < d.z) { d = float4(d.xy, e, d.z); c3 = c; f3 = f; }
            else if (e < d.w) d.w = e;
        }
    }
    d = sqrt(d);
    float band = max(p.band, 1e-4);
    float3 w = (1.0 - smoothstep(0.0, band, d.xyz - d.x)) * smoothstep(0.0, band, d.w - d.xyz);
    w /= max(w.x + w.y + w.z, 1e-6);
    StochasticCells r;
    r.a = stochastic_cell(c1 + origin, f1, uv, p, w.x);
    r.count = w.z > 0.0 ? 3u : w.y > 0.0 ? 2u : 1u;
    r.b = r.a;
    r.c = r.a;
    if (r.count > 1u) r.b = stochastic_cell(c2 + origin, f2, uv, p, w.y);
    if (r.count > 2u) r.c = stochastic_cell(c3 + origin, f3, uv, p, w.z);
    r.b.weight = w.y;
    r.c.weight = w.z;
    r.norm = rsqrt(max(dot(w, w), 1e-6));
    r.dx = dx;
    r.dy = dy;
    return r;
}
// source: own, manual 15 "Stochastic sampling"
public StochasticCells stochastic_cells(float2 uv, float2 dx, float2 dy, StochasticParams p) { return stochastic_cells_at(uv, dx, dy, p, int2(0, 0)); }

// The plain weighted mix, for maps without a mean in the record (occlusion, emission)
// Weighted sum (source: own, manual 15 "Stochastic sampling")
public float4 stochastic_mix(float4 a, float4 b, float4 c, StochasticCells s) { return a * s.a.weight + b * s.b.weight + c * s.c.weight; }
// Heitz and Neyret's variance-preserving blend of the reads around the texture's mean; a mean alpha below 0 mixes alpha
// source: heitz2018, own, manual 15 "Stochastic sampling"
public float4 stochastic_blend(float4 a, float4 b, float4 c, StochasticCells s, float4 mean) {
    float4 r = ((a - mean) * s.a.weight + (b - mean) * s.b.weight + (c - mean) * s.c.weight) * s.norm + mean;
    if (mean.w < 0.0) r.w = a.w * s.a.weight + b.w * s.b.weight + c.w * s.c.weight;
    return r;
}
// Tangent-space normals of reads at stochastic_uv: each read's xy turned back by its cell's rotation into the plain read's frame
// (y up the image, so the turn's own sense), mixed and renormalised; any k, mirroring ones too, cancels out
public float3 stochastic_normals(float3 a, float3 b, float3 c, StochasticCells s) {
    // source: own, manual 15 "Stochastic sampling"
    float3 n = float3(stochastic_rotate(a.xy, s.a.turn), a.z) * s.a.weight + float3(stochastic_rotate(b.xy, s.b.turn), b.z) * s.b.weight + float3(stochastic_rotate(c.xy, s.c.turn), c.z) * s.c.weight;
    return normalize(n + float3(0.0, 0.0, 1e-5));
}
// Debug view 27: each pixel in the colour of its nearest feature point's cell
// source: own, manual 15 "Stochastic sampling"
public float3 stochastic_cell_colour(StochasticCells c) {
    uint h = c.a.id;
    return float3(float(h & 255u), float((h >> 8u) & 255u), float((h >> 16u) & 255u)) * (0.75 / 255.0) + 0.25;
}
