// The shore field (manual 37, "Shore surf"): the ground's height over the surf body's level on a grid around the camera, read from
// the terrain directory or opaque depth, and the horizontal distance from the still-water line, up the beach positive, offshore negative
import bindless;
import post_common;
#if !JAGE_BINDLESS_SLOTS
import terrain_sample;
#endif
import water_dry;
#include "bindless_ops.slang"

struct ShorePush {
    uint a;     // the pass's first input
    uint b;     // its second input
    uint size;  // cells a side
    uint step;  // terrain directory for heights, flood stride or smoothing axis
};
ConstantBuffer<ShorePush> gPush;

struct ShoreParams {
    float4x4 view_projection;  // the raster's, of positions relative to the render origin
    float4 view_z;             // the view's third row: a point's linear view depth is -(dot(view_z.xyz, p) + view_z.w)
    float4 grid;               // xz of the grid's corner relative to the render origin, metres a cell, margin in metres (0 for the whole grid)
    float4 previous;           // xy corner offset in cells, z previous heights valid, w metres of run per metre of rise
    float4 body;               // the level relative to the render origin, metres searched below and above it, the swash's cap over it
    float4 shape;              // metres the swash may run, the steepest rise per run it climbs, the depth copy's pixels across and down
    DryWords dry;              // the volumes the ocean stays out of (water_dry.slang)
    float4 exposure_at;        // fsShoreExposure: the first cell's middle in texels from the first texel kept, texels a cell
    float4 exposure_map;       // the map's corner in texels from the first texel kept, its texels across and down
    uint4 exposure_kept;       // the texels kept: their buffer, bytes a row, across and down
};
ConstantBuffer<ShoreParams> gParams;

static const float kShoreFar = 4096.0;
static const float kOutsideView = 8192.0;  // far in both filters, distinct in field readback
static const float kNoSeed = -65536.0;
// the height of a cell the ocean stays out of: a wall over every cap, which the guess for a cell not seen leaves out
static const float kDryWall = 1024.0;

// 0: the point lies before the opaques, 1: at or behind them, 2: off the screen; `gap` the opaques' depth minus the point's
// source: own, manual 37 "Shore surf"
uint probe(float3 p, out float gap, out float depth) {
    gap = 0.0;
    depth = 0.0;
    float4 clip = mul(gParams.view_projection, float4(p, 1.0));
    if (clip.w <= 1e-5) return 2u;
    float2 ndc = clip.xy / clip.w;
    if (any(abs(ndc) > 1.0)) return 2u;
    float2 pixel = min(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * gParams.shape.zw, gParams.shape.zw - 1.0);
    float scene = bindless_load(gPush.a, int3(int2(pixel), 0)).r;
    depth = -(dot(gParams.view_z.xyz, p) + gParams.view_z.w);
    gap = scene - depth;
    return gap > 0.0 ? 0u : 1u;
}
// source: own, manual 37 "Shore surf"
bool on_surface(float gap, float depth) { return abs(gap) < 0.1 + 0.01 * depth; }

// the heights of the vertical through `xz` the screen shows: each frustum side is linear in the height, so the visible span is exact
// source: own, manual 37 "Shore surf"
float2 visible_span(float2 xz, float level, float lo, float hi) {
    float4 c0 = mul(gParams.view_projection, float4(xz.x, level, xz.y, 1.0));
    float4 dc = mul(gParams.view_projection, float4(xz.x, level + 1.0, xz.y, 1.0)) - c0;
    float4 a = float4(c0.w - c0.x, c0.w + c0.x, c0.w - c0.y, c0.w + c0.y) - 1e-3 * c0.w;
    float4 b = float4(dc.w - dc.x, dc.w + dc.x, dc.w - dc.y, dc.w + dc.y) - 1e-3 * dc.w;
    bool none = false;
    [unroll] for (int k = 0; k < 5; ++k) {
        float ak = k < 4 ? a[k] : c0.w - 1e-4, bk = k < 4 ? b[k] : dc.w;
        if (abs(bk) < 1e-9) {
            none = none || ak < 0.0;
        } else {
            float h = -ak / bk;
            if (bk > 0.0) lo = max(lo, h);
            else hi = min(hi, h);
        }
    }
    return none ? float2(1.0, 0.0) : float2(lo, hi);
}

// Test the space a crest can occupy without moving the shoreline to an opaque object's silhouette.
// source: own, manual 37 "Shore surf"
bool covered_water(float2 xz, float level) {
    float gap, depth;
    float lo = 0.05, hi = gParams.body.w;
    if (probe(float3(xz.x, level + lo, xz.y), gap, depth) != 1u) return false;
    if (probe(float3(xz.x, level + hi, xz.y), gap, depth) != 0u) return false;
    for (int k = 0; k < 5; ++k) {
        float mid = 0.5 * (lo + hi);
        if (probe(float3(xz.x, level + mid, xz.y), gap, depth) == 1u) lo = mid;
        else hi = mid;
    }
    return on_surface(gap, depth);
}

// x the ground's height over the level, y 1 where known or 2 under a low cover. Without terrain the visible vertical is
// searched for where it enters the opaques; a cell the camera does not see keeps the last frame's height
float2 shore_height(FullscreenOut i, float2 xz) {
    // source: own, manual 37 "Shore surf"
    int2 c = int2(i.position.xy);
    int n = int(gPush.size);
    float level = gParams.body.x, below = gParams.body.y, above = gParams.body.z;
#if !JAGE_BINDLESS_SLOTS
    if (gPush.step != 0u) {
        TerrainSampleSite site = terrain_sample_locate(gPush.step, float3(xz.x, level, xz.y));
        if (site.source != 0u) {
            float h = clamp(site.height - level, -below, above);
            if (h < 0.0 && covered_water(xz, level)) return float2(h, 2.0);
            return float2(h, 1.0);
        }
    }
#endif
    float2 kept = float2(0.0, 0.0);
    int2 was = c + int2(gParams.previous.xy);
    if (gParams.previous.z > 0.5 && all(was >= 0) && all(was < n)) kept = bindless_load(gPush.b, int3(was, 0)).xy;
    if (kept.x >= kDryWall) kept = float2(0.0, 0.0);  // a dry volume held it
    float2 span = visible_span(xz, level, -below, above);
    if (span.x >= span.y) return kept;
    float gap, depth;
    uint top = probe(float3(xz.x, level + span.y, xz.y), gap, depth);
    if (top == 2u) return kept;
    if (top == 1u) return on_surface(gap, depth) ? float2(span.y, 1.0) : kept;
    uint bottom = probe(float3(xz.x, level + span.x, xz.y), gap, depth);
    if (bottom == 2u) return kept;
    // the ground lies under the visible span: deep water where the span reaches the search's floor, else not seen
    if (bottom == 0u) return span.x <= -below + 1e-3 ? float2(-below, 1.0) : kept;
    float lo = span.x, hi = span.y;
    for (int k = 0; k < 12; ++k) {
        float mid = 0.5 * (lo + hi);
        uint m = probe(float3(xz.x, level + mid, xz.y), gap, depth);
        if (m == 2u) return kept;
        if (m == 0u) hi = mid;
        else lo = mid;
    }
    float h = 0.5 * (lo + hi);
    // the boundary found is the ground only where the opaques' surface lies there, not an occluder's silhouette
    if (probe(float3(xz.x, level + h, xz.y), gap, depth) == 2u || !on_surface(gap, depth)) return kept;
    return float2(h, 1.0);
}

// source: own, manual 37 "Shore surf"
float2 cell_xz(FullscreenOut i) { return gParams.grid.xy + (float2(int2(i.position.xy)) + 0.5) * gParams.grid.z; }

// source: own, manual 37 "Shore surf"
[shader("fragment")]
float2 fsShoreHeight(FullscreenOut i) : SV_Target0 { return shore_height(i, cell_xz(i)); }

// beside dry volumes (manual 37): their cells are walls, so no waterline, surf, swash or wet sand forms on the ground inside them
// source: own, manual 37 "Shore surf"
[shader("fragment")]
float2 fsShoreHeightDry(FullscreenOut i) : SV_Target0 {
    float2 xz = cell_xz(i);
    if (water_dry_at(gParams.dry, float3(xz.x, gParams.body.x, xz.y), gParams.body.x, false)) return float2(kDryWall, 1.0);
    return shore_height(i, xz);
}

// a cell the camera has not seen takes the mean height of the seen cells within two cells, marked as a guess (y 0.5): the ground at
// the screen's edge and near the camera has a field, and the seen heights alone are kept for the next frame
[shader("fragment")]  // source: own, manual 37 "Shore surf"
float2 fsShoreFill(FullscreenOut i) : SV_Target0 {
    int2 c = int2(i.position.xy);
    int n = int(gPush.size);
    float2 here = bindless_load(gPush.a, int3(c, 0)).xy;
    if (here.y > 0.5) return here;
    float sum = 0.0, seen = 0.0;
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x) {
            int2 q = c + int2(x, y);
            if (any(q < 0) || any(q >= n)) continue;
            float2 h = bindless_load(gPush.a, int3(q, 0)).xy;
            if (h.y > 0.5 && h.x < kDryWall) { sum += h.x; seen += 1.0; }
        }
    return seen > 0.0 ? float2(sum / seen, 0.5) : float2(0.0, 0.0);
}

// the still-water line where a known cell under the cap meets a known water cell beside it with no steeper step: its point in cells
// source: own, manual 37 "Shore surf"
[shader("fragment")]
float2 fsShoreSeed(FullscreenOut i) : SV_Target0 {
    int2 c = int2(i.position.xy);
    int n = int(gPush.size);
    float2 here = bindless_load(gPush.a, int3(c, 0)).xy;
    float2 seed = float2(kNoSeed, kNoSeed);
    if (here.y < 0.5 || here.x < 0.0 || here.x > gParams.body.w) return seed;
    float best = 2.0;
    for (int k = 0; k < 4; ++k) {
        int2 d = k == 0 ? int2(1, 0) : k == 1 ? int2(-1, 0) : k == 2 ? int2(0, 1) : int2(0, -1);
        int2 q = c + d;
        if (any(q < 0) || any(q >= n)) continue;
        float2 there = bindless_load(gPush.a, int3(q, 0)).xy;
        if (there.y < 0.5 || there.x >= 0.0 || here.x - there.x > gParams.shape.y * gParams.grid.z) continue;
        float t = here.x / (here.x - there.x);
        if (t < best) { best = t; seed = float2(c) + 0.5 + float2(d) * t; }
    }
    return seed;
}

// one jump-flood step: the nearest seed of the cell and of the eight cells `step` away
// source: rong2006, own, manual 37 "Shore surf"
[shader("fragment")]
float2 fsShoreFlood(FullscreenOut i) : SV_Target0 {
    int2 c = int2(i.position.xy);
    int n = int(gPush.size), s = int(gPush.step);
    float2 here = float2(c) + 0.5;
    float2 best = float2(kNoSeed, kNoSeed);
    float nearest = 1e30;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            float2 seed = bindless_load(gPush.a, int3(clamp(c + int2(x, y) * s, int2(0, 0), int2(n - 1, n - 1)), 0)).xy;
            if (seed.x < kNoSeed * 0.5) continue;
            float d = dot(seed - here, seed - here);
            if (d < nearest) { nearest = d; best = seed; }
        }
    return best;
}

// source: own, manual 37 "Shore surf"
bool shore_in_view(float2 xz) {
    float4 p = float4(xz.x, gParams.body.x, xz.y, 1.0);
    [unroll] for (int k = 0; k < 4; ++k) {
        float4 side = gParams.view_projection[3] + ((k & 1) == 0 ? 1.0 : -1.0) * gParams.view_projection[k >> 1];
        if (dot(side, p) < -gParams.grid.w * length(side.xyz)) return false;
    }
    return true;
}

// a cell whose ground the camera never saw: the sea where its way to the still-water line first meets a known cell under the level
// source: own, manual 37 "Shore surf"
float4 unseen_field(int2 c, int n, float2 seed) {
    float4 far = float4(0.0, kShoreFar, 0.0, 0.0);
    if (seed.x < kNoSeed * 0.5) return far;
    float2 at = float2(c) + 0.5, way = seed - at;
    float span = length(way);
    int steps = min(int(ceil(span)), 128);
    for (int k = 1; k <= steps; ++k) {
        int2 q = clamp(int2(floor(at + way * min(float(k) / span, 1.0))), int2(0, 0), int2(n - 1, n - 1));
        float2 h = bindless_load(gPush.a, int3(q, 0)).xy;
        if (h.y >= 0.5) return h.x < 0.0 ? float4(h.x, -span * gParams.grid.z, way / span) : far;
    }
    return far;
}

// x the height, y metres from the still-water line, zw the way up the beach (towards the line offshore, away from it on the beach): offshore to the nearest line, up the beach only along a way down to it that
// stays under the cap and climbs no step steeper than the steepest (a hollow behind a dune, a wall, a deck or a pile is not reached)
[shader("fragment")]  // source: own, manual 37 "Shore surf"
float4 fsShoreField(FullscreenOut i) : SV_Target0 {
    int2 c = int2(i.position.xy);
    int n = int(gPush.size);
    float cell = gParams.grid.z;
    float2 here = bindless_load(gPush.a, int3(c, 0)).xy;
    float2 seed = bindless_load(gPush.b, int3(c, 0)).xy;
    if (here.y < 0.5) {
        if (gParams.grid.w > 0.0 && !shore_in_view(cell_xz(i))) return float4(0.0, kOutsideView, 0.0, 0.0);
        return unseen_field(c, n, seed);
    }
    if (seed.x < kNoSeed * 0.5) return float4(here.x, here.x < 0.0 ? -kShoreFar : kShoreFar, 0.0, 0.0);
    float2 at = float2(c) + 0.5;
    float span = length(seed - at);
    float run = span * cell;
    float2 dir = span > 1e-3 ? (seed - at) / span : float2(0.0, 0.0);
    // Keep the true seed and distance. Zero direction marks covered water through both smoothing passes.
    if (here.x < 0.0) return float4(here.x, -run, here.y > 1.5 ? float2(0.0) : dir);
    if (here.x > gParams.body.w || run > gParams.shape.x) return float4(here.x, kShoreFar, 0.0, 0.0);
    float last = here.x, highest = here.x, floor_height = here.x, barrier = 0.0;
    int2 previous = c;
    int steps = min(int(ceil(span)), 128);
    for (int k = 1; k <= steps; ++k) {
        int2 q = clamp(int2(floor(at + dir * min(float(k), span))), int2(0, 0), int2(n - 1, n - 1));
        float2 h = bindless_load(gPush.a, int3(q, 0)).xy;
        if (h.y < 0.5) continue;
        float2 delta = float2(q - previous);
        float climb = gParams.shape.y * cell;
        if (h.x > gParams.body.w || (h.x - last) * (h.x - last) > climb * climb * dot(delta, delta)) return float4(here.x, kShoreFar, 0.0, 0.0);
        if (h.x < 0.0) break;
        last = h.x;
        highest = max(highest, h.x);
        floor_height = min(floor_height, h.x);
        barrier = max(barrier, h.x - floor_height);
        previous = q;
    }
    // A wave must clear the highest sand on the path before it reaches the far side.
    // Direction length carries drainage through the same field as the climb.
    float drain = 1.0 - smoothstep(0.005, 0.04, barrier);
    return float4(here.x, max(run, highest * gParams.previous.w), -dir * lerp(0.25, 1.0, drain));
}

// one axis of the field's smoothing: the distance and the way up the beach averaged over the near cells within four cells, so the
// swash's front is a rounded line where the nearest shore point changes sides and the way turns evenly; the height stays
[shader("fragment")]  // source: own, manual 37 "Shore surf"
float4 fsShoreSmooth(FullscreenOut i) : SV_Target0 {
    int2 c = int2(i.position.xy);
    int n = int(gPush.size);
    int2 axis = gPush.step == 0u ? int2(1, 0) : int2(0, 1);
    float4 here = bindless_load(gPush.a, int3(c, 0));
    if (abs(here.y) > 0.5 * kShoreFar) return here;
    float3 sum = float3(0.0, 0.0, 0.0);
    float weight = 0.0;
    for (int k = -4; k <= 4; ++k) {
        int2 q = c + axis * k;
        if (any(q < 0) || any(q >= n)) continue;
        float4 v = bindless_load(gPush.a, int3(q, 0));
        if (abs(v.y) > 0.5 * kShoreFar) continue;
        float w = exp(-0.125 * float(k * k));
        // Keep the filter from carrying a short path across a ridge.
        float excess = abs(v.y - here.y) - abs(float(k)) * gParams.grid.z;
        w *= 1.0 - smoothstep(0.0, 2.0 * gParams.grid.z, excess);
        sum += w * float3(v.y, v.zw * rsqrt(max(dot(v.zw, v.zw), 1e-8)));
        weight += w;
    }
    // Preserve each cell's drainage across both direction filters.
    float2 up = dot(sum.yz, sum.yz) > 1e-8 ? normalize(sum.yz) * length(here.zw) : here.zw;
    return float4(here.x, sum.x / weight, up);
}

// the exposure map's texel, 0 to 1, from the rows of bytes the window keeps of it
// source: own, manual 37 "Surf exposure"
float exposure_texel(int2 at) {
#if JAGE_BINDLESS_SLOTS
    return 1.0;
#else
    int2 c = clamp(at, int2(0, 0), int2(gParams.exposure_kept.zw) - 1);
    uint place = uint(c.y) * gParams.exposure_kept.y + uint(c.x);
    return float((bindless_buffer(gParams.exposure_kept.x).Load(place & ~3u) >> ((place & 3u) * 8u)) & 0xFFu) / 255.0;
#endif
}

// the share of the swell that reaches a cell, as surf_exposure_at of exposure.cpp gives it: 1 outside the map, whose last four texels run there
// source: own, manual 37 "Surf exposure"
[shader("fragment")]
float fsShoreExposure(FullscreenOut i) : SV_Target0 {
    float2 at = gParams.exposure_at.xy + floor(i.position.xy) * gParams.exposure_at.zw;
    float2 lo = gParams.exposure_map.xy, hi = lo + gParams.exposure_map.zw;
    float2 border = min(at - lo, hi - at);
    float inside = min(border.x, border.y);
    if (inside <= 0.0) return 1.0;
    float2 q = clamp(at - 0.5, lo, hi - 1.0), cell = floor(q), t = q - cell;
    int2 c = int2(cell), far = min(c + 1, int2(hi) - 1);
    float held = lerp(lerp(exposure_texel(c), exposure_texel(int2(far.x, c.y)), t.x), lerp(exposure_texel(int2(c.x, far.y)), exposure_texel(far), t.x), t.y);
    return inside >= 4.0 ? held : lerp(1.0, held, inside / 4.0);
}
