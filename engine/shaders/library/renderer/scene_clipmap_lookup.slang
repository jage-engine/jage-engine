// The forward passes' read of the scene clipmap (manual 15, "Scene clipmap"): sky visibility per cell, interpolated between cells
// with a continuous surface-plane weight and only where the nearest free trace origin reaches, so no light crosses a wall.
module scene_clipmap_lookup;
import bindless;
import bindless_volume;
import common;
#include "bindless_ops.slang"

public static const float4 kOpenSky = float4(3.5449077, 0.0, 0.0, 0.0);  // the L1 of a visibility of 1 everywhere
static const float4 kOpenGround = float4(1.7724539, 0.0, 1.5349901, 0.0);  // the L1 of 0.5 + 0.5 n.y, what an open plane sees
static const float4 kHemisphereSky = float4(1.9851483, 0.0, 1.3507913, 0.0);  // the L1 of 0.56 + 0.44 n.y, the rule without dynamic GI

static const uint kClipmapNoGiHemisphere = 1u << 31u;  // header w: no dynamic GI (scene_clipmap.hpp)
static const uint kClipmapLoading = 1u << 30u;         // header w: the coarsest level is not in the picture in full
#if JAGE_BINDLESS_SLOTS || defined(JAGE_NO_CLIPMAP)
// the GL classes draw without the scene clipmap, whose 3D textures would take units their materials need; the define is the form of a frame without one
// source: own, manual 15 "Scene clipmap"
bool clipmap_on() { return false; }
bool clipmap_loading() { return false; }  // source: own, manual 15 "Scene clipmap"
bool clipmap_answers() { return false; }  // source: own, manual 15 "Scene clipmap"
#define clipmap_load(texture, texel) float4(0.0, 0.0, 0.0, 0.0)
#else
// source: own, manual 15 "Scene clipmap"
bool clipmap_on() { return gCamera.clipmap_header.x != 0u; }
bool clipmap_loading() { return (gCamera.clipmap_header.w & kClipmapLoading) != 0u; }  // source: own, manual 15 "Scene clipmap"
// on or loading: stays one comparison, never a branch over two flags that hold for the whole draw (manual 08)
bool clipmap_answers() { return (gCamera.clipmap_header.x | (gCamera.clipmap_header.w & kClipmapLoading)) != 0u; }  // source: own, manual 15 "Scene clipmap"
#define clipmap_load(texture, texel) bindless_3d_load(texture, int4(texel, 0))
#endif
#if defined(JAGE_NO_CLIPMAP)
// a frame whose clipmap is on its way has the same hemisphere: this form draws it until the one with the lookup is made
// source: own, manual 15 "Scene clipmap"
bool clipmap_no_gi_hemisphere() { return (gCamera.clipmap_header.w & (kClipmapNoGiHemisphere | kClipmapLoading)) != 0u; }
#else
// source: own, manual 15 "Scene clipmap"
bool clipmap_no_gi_hemisphere() { return !clipmap_on() && (gCamera.clipmap_header.w & kClipmapNoGiHemisphere) != 0u; }
#endif
// source: own, manual 15 "Scene clipmap"
uint clipmap_levels() { return gCamera.clipmap_header.w & 7u; }
// source: own, manual 15 "Scene clipmap"
int clipmap_cells() { return int((gCamera.clipmap_header.w >> 3u) & 127u); }
// a level's share of the picture: it rises to 1 over the frames after the level turned valid
float level_share(uint level) { return gCamera.clipmap_level[level * 4u + 2u].w; }  // source: own, manual 15 "Scene clipmap"

// The sky behind the levels, `shown` what they show of the point, `own` without the first part: the normal's hemisphere until the coarsest level is in,
// then `open`. While that level comes in, `open` takes over only what will lie past it, so no point is brighter on the way than at both ends.
float4 sky_past_levels(float shown, float own, float4 open) {
    // source: own, manual 15 "Scene clipmap"
    if (!clipmap_loading()) return open;
    return lerp(kHemisphereSky, open, saturate((level_share(clipmap_levels() - 1u) - own) / max(1.0 - shown, 1e-3)));
}

// source: own, manual 15 "Scene clipmap"
int3 cell_texel(uint level, int3 cell) {
    const int3 n = clipmap_cells();
    int3 r = cell + int3(gCamera.clipmap_level[level * 4u + 1u].xyz);
    r -= select(r >= n, n, int3(0));
    r += select(r < 0, n, int3(0));
    return r + int3(0, 0, int(level) * n.x);
}
// source: own, manual 15 "Scene clipmap"
uint reach_cell(int3 texel) {
#if JAGE_BINDLESS_SLOTS
    return 0u;  // GLSL ES 3.00 has no packUnorm4x8
#else
    return packUnorm4x8(clipmap_load(gCamera.clipmap_header.y, texel));
#endif
}
// source: own, manual 15 "Scene clipmap"
uint reach_bit(int3 d) {
    int bit = (d.z + 1) * 9 + (d.y + 1) * 3 + (d.x + 1);
    if (bit > 13) bit -= 1;
    return uint(bit);
}
// the point in a level's window-relative cells, pushed a quarter cell off the surface
// source: own, manual 15 "Scene clipmap"
float3 level_cells(uint level, float3 p, float3 n) {
    const float4 a = gCamera.clipmap_level[level * 4u];
    return p * a.w + a.xyz + n * 0.25;
}
// how far inside the level's valid box a point is, in cells (negative outside)
// source: own, manual 15 "Scene clipmap"
float inside_cells(uint level, float3 c) {
    const float3 lo = gCamera.clipmap_level[level * 4u + 2u].xyz, hi = gCamera.clipmap_level[level * 4u + 3u].xyz;
    const float3 d = min(c - lo, hi - c);
    return min(d.x, min(d.y, d.z));
}

static const float kFadeFrames = 24.0;       // scene_clipmap.hpp
static const float kFirstPartCells = 28.0;  // clipmap_first_part_cells
// The first part's share at a point of the coarsest window: cells around the camera that are in the picture before their level is (ClipmapFirstPart)
float first_part_share(float3 c) {
    // source: own, manual 15 "Scene clipmap"
    const uint w = gCamera.clipmap_header.w;
    const float t = float((w >> 25u) & 31u) / kFadeFrames;
    if (t <= 0.0) return 0.0;
    const float3 lo = float3(float((w >> 10u) & 31u), float((w >> 15u) & 31u), float((w >> 20u) & 31u)) * 2.0;
    const float3 d = min(c - lo, lo + min(kFirstPartCells, float(clipmap_cells() - 8)) - c);
    return saturate((min(d.x, min(d.y, d.z)) - 2.0) / 4.0) * (t * t * (3.0 - 2.0 * t));
}

// source: own, manual 15 "Scene clipmap"
public bool clipmap_bounce_lit() { return gCamera.clipmap_header.z != 0u; }  // 0 without a clipmap
// Whether a fragment reads the cells' light: only the form with JAGE_GI_BOUNCE holds the read (manual 15)
#if defined(JAGE_GI_BOUNCE)
public static const bool kBounceForm = true;
#else
public static const bool kBounceForm = false;
#endif
// source: own, manual 15 "Scene clipmap"
public bool clipmap_bounce_on() { return kBounceForm && clipmap_bounce_lit(); }

// source: own, manual 15 "Scene clipmap"
int3 lit_corner(float packed) {
    const uint v = uint(packed);
    return int3(int(v & 127u), int((v >> 7u) & 127u), int(v >> 14u));
}

// a cell's trace origin from its reach word, in the window's cells
// source: own, manual 15 "Scene clipmap"
float3 cell_origin(int3 cell, uint reach) {
    const uint q = (reach >> 26u) & 7u;
    return float3(cell) + (float3(q & 1u, (q >> 1u) & 1u, q >> 2u) + 0.5) * 0.5;
}

static const float kLeastSky = 1e-12;  // so the logarithm of no light at all has a value
static const float kWayLift = 0.5;  // voxels: a way along a surface runs in the voxels of its own, which tell nothing of a floor under them
static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);
static const float kBehindShare = 0.002;  // of a cell behind a surface that is not in the voxels: it counts as those in front fade out

// source: own, manual 15 "Scene clipmap"
float4 bounce_cell(int3 texel, float3 n) {
    const float4 dir = clipmap_load(gCamera.gather.z, texel);
    if (dir.w < 0.5) return 0.0;
    const float3 m = clipmap_load(gCamera.clipmap_header.z, texel).rgb;
    return float4(m * max(0.0, 1.0 + 2.0 * dot(dir.xyz * 2.0 - 1.0, n)), 1.0);
}

// source: own, manual 15 "Scene clipmap"
int3 corner_of(int k) { return int3(k & 1, (k >> 1) & 1, k >> 2); }
// The voxels of the eight cells as four slices of 4 x 4 bits along z, x first; `solid` holds a byte a cell, x first too.
uint2 voxel_slices(uint2 solid) {  // source: own, manual 15 "Scene clipmap"
    // rows of two bits a cell, a cell's lower four bits in xy and its upper four in zw: cells beside each other in x go next to each other, those in y eight bits on
    uint4 v = uint4(solid, solid >> 4u);
    v = (v & 0x00030003u) | ((v & 0x03000300u) >> 6u) | ((v & 0x000C000Cu) << 2u) | ((v & 0x0C000C00u) >> 4u);
    v = (v & 0xFFu) | ((v >> 8u) & 0xFF00u);
    return v.xy | (v.zw << 16u);
}
// The solid share of the eight voxels round the middle of the way from the surface point `s` to `to`, in y without the surface's own voxels:
// those its plane touches, `touch` is how far one reaches from its centre along the normal. In cells from the first one; `held` lifts the way off them.
float2 way_shut(uint2 slices, float3 s, float3 plane, float touch, float3 to, float held) {
    // source: own, manual 15 "Scene clipmap"
    const float3 g = clamp(s + to + plane * (held * max(0.0, kWayLift - dot(to - s, plane))) - 0.5, 0.0, 3.0);
    const int3 first = min(int3(g), 2);
    const float3 f = g - float3(first);
    const uint pair = (first.z == 0 ? slices.x : first.z == 1 ? (slices.x >> 16u) | (slices.y << 16u) : slices.y) >> uint(first.x + 4 * first.y);
    const float4 share = float4(1.0 - f.x, f.x, 1.0 - f.x, f.x) * float4(1.0 - f.y, 1.0 - f.y, f.y, f.y);
    const float4 near = share * (1.0 - f.z) * float4((uint4(pair) >> uint4(0u, 1u, 4u, 5u)) & 1u), far = share * f.z * float4((uint4(pair) >> uint4(16u, 17u, 20u, 21u)) & 1u);
    const float4 ahead = (dot(float3(first) + 0.5 - s * 2.0, plane) - touch) * 4.0 + 1.0 + 4.0 * float4(0.0, plane.x, plane.y, plane.x + plane.y);
    return float2(dot(near + far, 1.0), dot(near, saturate(ahead)) + dot(far, saturate(ahead + 4.0 * plane.z)));
}

// What a mean over the cells in front is scaled by to lean to the darker ones: 1 where they agree, next to nothing where one of them is dark. `darker` is their geometric mean.
float leaning(float darker, float mean) {  // source: own, manual 15 "Scene clipmap"
    const float under = darker / (mean + kLeastSky);
    return under * sqrt(under);
}

// How far the level reaches the point in x, less than 1 in its outer band, which the next level fills; in y the same without the first part.
// `answer` is how much of it its cells can say, `shade` what a body beside the point takes, `plane` picks the cells, `n` weighs the bounce; `lit` holds the lit cells' share in w.
float2 sample_level<let LIT : bool>(uint level, float3 p, float3 plane, float3 n, bool light, float in_hollow, out float4 l1, out float4 lit, out float answer, out float shade) {  // source: own, manual 15 "Scene clipmap"
    // LIT is a generic: a constant argument leaves the bounce read in the text
    l1 = 0.0;
    lit = 0.0;
    answer = 0.0;
    shade = 1.0;
    const float3 c = level_cells(level, p, plane);
    const float edge = saturate((inside_cells(level, c) - 2.0) / 4.0), in_picture = level_share(level);
    const float2 band = float2(lerp(level + 1u < clipmap_levels() ? 0.0 : first_part_share(c), edge, in_picture), edge * in_picture);
    if (band.x <= 0.0) return 0.0;
    const float3 g = c - 0.5;
    const int3 base = int3(floor(g));
    const float3 f = g - float3(base);
    // Every texel is read before the first decision, none waits for another; unrolled below: constant indices, so the arrays are plain values and no indexable storage
    int3 at[8];
    float4 v[8];
    uint reaches[8];
    uint2 solid = 0u;
    const int3 solids = int3(0, 0, int(clipmap_levels()) * clipmap_cells());
    [unroll] for (int k = 0; k < 8; ++k) {
        at[k] = cell_texel(level, base + corner_of(k));
        v[k] = clipmap_load(gCamera.clipmap_header.x, at[k]);
        reaches[k] = reach_cell(at[k]);
        const uint voxels = (reach_cell(at[k] + solids) & 255u) << (8u * uint(k & 3));
        if (k < 4) solid.x |= voxels;
        else solid.y |= voxels;
    }
    const uint2 slices = voxel_slices(solid);
    // Every cell is a reference by its weight, how near its origin is and how open the way there is; none is chosen, so nothing jumps where another comes near.
    const float3 surface = c - plane * 0.25 - float3(base);
    const float touch = 0.5 * (abs(plane.x) + abs(plane.y) + abs(plane.z));
    // how far the surface is in the voxels: what is not, as a moving object, closes nothing off, and a cell behind it counts as those in front fade out
    const float held = saturate(way_shut(slices, surface, plane, touch, surface, 0.0).x * 10.0 - 4.0), least = kBehindShare * (1.0 - held);
    // a surface that looks down has the ground ahead, so a way there is shut by a sixth of solid already
    const float down = saturate(-2.0 * plane.y), closing = 4.0 + 2.0 * down;
    float w[8], a[8], any[8];
    float4 in_view = 0.0, about = 0.0;  // the sky of the cells in front and of all with an open way
    float ahead = 0.0, free = 0.0, near = 0.0, open = 0.0, some = 0.0;
    [unroll] for (int k = 0; k < 8; ++k) {
        const int3 o = corner_of(k);
        const float3 t = select(o != 0, f, 1.0 - f), origin = cell_origin(o, reaches[k]);
        const float tw = t.x * t.y * t.z, front = tw * max(saturate(dot(float3(o) + 0.5 - surface, plane)), least), traced = v[k].x >= 0.0 ? 1.0 : 0.0, open_cell = v[k].x > -0.5 ? 1.0 : 0.0;
        // an origin behind the surface, or beside it under a tilted normal, may lie in what the surface closes off
        const float3 away = origin - surface - plane * 0.25;
        const float far = dot(away, away) + 0.3;
        const float beside = open_cell * tw * max(saturate((dot(away, plane) + 0.15) * 5.0), least) / far;
        const float2 shut = beside > 0.0 || held < 1.0 ? way_shut(slices, surface, plane, touch, origin, held) : 1.0;
        const float way = 1.0 - saturate(closing * lerp(shut.x, shut.y, held));
        a[k] = beside * way;
        w[k] = front * max(traced, open_cell * max(way, in_hollow));  // from outside, the dark hollow of a small closed thing counts only where the way into it is open
        any[k] = traced * tw * (1.0 - saturate(2.0 * shut.x));
        ahead += front;
        free += w[k];
        near += beside;
        open += a[k];
        some += any[k];
    }
    if (held < 1.0) [unroll] for (int k = 0; k < 8; ++k) about += v[k] * any[k];
    float to[8];
    float reached = 0.0;
    [unroll] for (int k = 0; k < 8; ++k) {
        float by = a[k];
        if (w[k] > 0.0) {
            [unroll] for (int r = 0; r < 8; ++r) if (r != k) by += ((reaches[r] >> reach_bit(corner_of(k) - corner_of(r))) & 1u) != 0u ? a[r] : 0.0;
        }
        to[k] = w[k] * by;
        reached += to[k];
        l1 += v[k] * to[k];
    }
    // The fewer ways are open, the more the cells in front answer, the darker ones for more than their weight and never brighter than what is open:
    // no light comes in along a room's edges. The bounce opens sooner, it has no open sky behind it.
    const float in_front = 1.0 / max(free, 1e-9), around = 1.0 / max(some, 1e-9);
    const float ways = min(open, 2.0 * reached * in_front) / max(near, 1e-9);  // an open origin counts as far as it lets in the cells in front
    const float clear = smoothstep(0.0, 1.0, ways), clear_lit = smoothstep(0.0, 0.1, ways);
    float dark = 1.0;
    if (clear * held < held) {
        float mean = 0.0, logs = 0.0;  // of the sky all round
        [unroll] for (int k = 0; k < 8; ++k) {
            const float seen = saturate(0.2820948 * v[k].x);
            in_view += v[k] * w[k];
            mean += w[k] * seen;
            logs += w[k] * log2(seen + kLeastSky);
        }
        const float shown = saturate((0.2820948 * l1.x + 0.3257350 * dot(l1.yzw, plane)) / max(reached, 1e-9)), before = saturate((0.2820948 * in_view.x + 0.3257350 * dot(in_view.yzw, plane)) * in_front);
        dark = leaning(exp2(logs * in_front), mean * in_front);
        dark *= lerp(1.0, min(1.0, (shown + 1e-4) / (before * dark + 1e-4)), saturate(lerp(50.0, 2.0, down) * reached / max(free * near, 1e-9)));  // at once in a room's edges, softly under a ball
        // with a solid a voxel ahead the cells in front of an underside lie past it, so it sees no more than the sky over the horizon
        const float underside = saturate((level < 2u ? 5.0 : 10.0) * (-0.4 - plane.y));
        if (underside > 0.0) {
            const float solid_ahead = underside * saturate(10.0 * way_shut(slices, surface, plane, touch, surface + plane * 1.25, 0.0).y);
            const float over_horizon = 0.5 + 0.5 * plane.y + (level == 0u ? 0.32 : 0.12) * (1.0 - plane.y * plane.y);
            dark *= lerp(1.0, min(1.0, over_horizon / max(before * dark, 1e-4)), solid_ahead);
            l1 *= lerp(1.0, min(1.0, over_horizon / max(shown, 1e-4)), solid_ahead * saturate(10.0 - 10.0 * clear));
        }
    }
    // where most cells in front lie wholly inside a body, as at the foot of a thing, it takes up to 0.4 of the light, and the next level answers once none is left
    const float left = free / max(ahead, 1e-9);
    answer = lerp(saturate(some * 8.0), saturate(left / 0.3), held);
    shade = 1.0 - 0.4 * (1.0 - left) * held * band.x;
    const float shut_off = 1.0 - clear;
    l1 = l1 * (clear / max(reached, 1e-9)) + in_view * (shut_off * held * in_front * dark) + about * (shut_off * (1.0 - held) * around);
    if (LIT && light) {
        const int3 lit_lo = lit_corner(gCamera.clipmap_level[level * 4u + 1u].w) - base, lit_hi = lit_corner(gCamera.clipmap_level[level * 4u + 3u].w) - base;
        const float direct = clear_lit / max(reached, 1e-9), before = (1.0 - clear_lit) * held * in_front, other = (1.0 - clear_lit) * (1.0 - held) * around;
        float4 lit_front = 0.0;
        float lit_logs = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            const int3 o = corner_of(k);
            const float share = to[k] * direct + any[k] * other, rest = w[k] * before;
            if (share + rest > 0.0 && all(o >= lit_lo) && all(o < lit_hi)) {
                const float4 bounced = bounce_cell(at[k], n);
                lit += bounced * share;
                lit_front += bounced * rest;
                if (rest > 0.0) lit_logs += bounced.w * rest * log2(dot(bounced.rgb, kLuminance) + kLeastSky);
            }
        }
        const float of_front = 1.0 / max(lit_front.w, 1e-9);
        lit += lit_front * float4(leaning(exp2(lit_logs * of_front), dot(lit_front.rgb, kLuminance) * of_front).xxx, 1.0);
        lit /= max(lit.w, 0.125);
    }
    return band;
}

// The sky visibility's L1 at a surface point (relative to the render origin) with its vertex normal, no normal map's; sky_past_levels where no level holds it.
// The bounce on the shading normal `n` comes from the finest level whose cells there are lit, 0 until one is.
public float4 clipmap_indirect<let LIT : bool>(float3 p, float3 plane, float3 n, bool light, out float3 bounce) {
    // source: own, manual 15 "Scene clipmap"
    bounce = 0.0;
#if JAGE_BINDLESS_SLOTS || defined(JAGE_NO_CLIPMAP)
    return kOpenSky;
#else
    if (!clipmap_on()) return sky_past_levels(0.0, 0.0, kOpenSky);
    const uint levels = clipmap_levels();
    float4 sky = 0.0, sum = float4(0.0, 0.0, 0.0, LIT && light ? 0.0 : 1.0), current = 0.0;
    float covered = 0.0, dimmed = 1.0, outside = 1.0;  // outside: what lies past the last level's band
    float2 band = 0.0, unsaid = 0.0;  // unsaid: what the last level reaches and cannot say, of the sky and of the bounce
    // A surface in a closed hollow is seen from inside it alone: 1 where the camera's own cell is one.
    const float eye = clipmap_load(gCamera.clipmap_header.x, cell_texel(0u, int3(floor(level_cells(0u, gCamera.position.xyz, 0.0))))).x;
    const float in_hollow = eye < 0.0 && eye > -0.5 ? 1.0 : 0.0;
    // one call of sample_level: a second one doubles the lookup's code in every lit stage (manual 07)
    for (uint level = 0u; level < levels && (LIT ? min(covered, sum.w) : covered) < 0.999; ++level) {
        float4 l1;
        float answer, shade;
        band = sample_level<LIT>(level, p, plane, n, light, in_hollow, l1, current, answer, shade);
        dimmed = max(dimmed * shade, 0.2);  // two levels whose cells lie in one body say so twice
        const float left = 1.0 - covered, share = left * band.x * answer;
        outside = left * (1.0 - band.x);
        sky += l1 * (share * dimmed);
        unsaid.x = left * band.x * (1.0 - answer);
        covered += share;
        if (LIT) {
            const float lit = band.y * answer * (1.0 - sum.w);
            unsaid.y = band.y * (1.0 - sum.w) - lit * current.w;
            sum += current * lit;
        }
    }
    // Past the coarsest level's band lies the open sky. What that level cannot say goes to what the levels did say, or to an open plane's half sky where that is next to nothing.
    const float kLittle = 1.0 / 16.0;
    if (covered >= 0.999) outside = 0.0;  // the loop's end lets no sky into a dark room
    if (LIT) bounce = sum.rgb * (1.0 + unsaid.y / max(sum.w, kLittle));
    const float4 past = sky_past_levels(band.x, band.y, kOpenSky) * outside + kOpenGround * (unsaid.x * (1.0 - saturate(covered / kLittle)));
    return sky * (1.0 + unsaid.x / max(covered, kLittle)) + past * dimmed;
#endif
}
// source: own, manual 15 "Scene clipmap"
public float4 clipmap_sky(float3 p, float3 plane) {
    float3 unused;
    return clipmap_indirect<false>(p, plane, plane, false, unused);
}
// source: own, manual 15 "Scene clipmap"
public float3 clipmap_bounce(float3 p, float3 plane, float3 n) {
    float3 value;
    clipmap_indirect<kBounceForm>(p, plane, n, clipmap_bounce_on(), value);
    return value;
}
// source: own, manual 15 "Scene clipmap"
public float4 vertex_bounce(float3 p, float3 n) {
    if (!clipmap_bounce_lit() || (gCamera.gather.w & 1u) == 0u) return 0.0;
    float3 value;
    clipmap_indirect<true>(p, n, n, true, value);
    return float4(value, 1.0);
}
// source: ramamoorthi2001, own, manual 15 "Scene clipmap"
public float clipmap_diffuse_visibility(float4 l1, float3 n) {
    if (!clipmap_answers()) return clipmap_no_gi_hemisphere() ? lerp(0.12, 1.0, saturate(0.5 + 0.5 * n.y)) : 1.0;
    return saturate(0.2820948 * l1.x + 0.3257350 * dot(l1.yzw, n));
}
// the visibility along a direction, widened to the hemisphere's with roughness (without dynamic GI an open plane's)
// source: ramamoorthi2001, own, manual 15 "Scene clipmap"
public float clipmap_reflection_visibility(float4 l1, float3 r, float3 n, float perceptual_roughness) {
    if (!clipmap_answers()) return clipmap_no_gi_hemisphere() ? lerp(saturate(0.5 + 0.75 * r.y), saturate(0.5 + 0.5 * n.y), saturate(perceptual_roughness)) : 1.0;
    const float along = saturate(0.2820948 * l1.x + 0.4886025 * dot(l1.yzw, r));
    return lerp(along, clipmap_diffuse_visibility(l1, n), saturate(perceptual_roughness));
}
// What level water mirrors of the sky along `d` over what an open plane lets the L1 hold there (0.5 + 0.75 d.y); without light cells 1 where nothing stands over it or the screen's mirror draws what does (`open`)
// source: own, manual 37 "Reflection per tier"
public float clipmap_mirror_visibility(float4 l1, float3 d, float3 n, float perceptual_roughness, bool open) {
    if (!clipmap_answers()) return open ? 1.0 : clipmap_reflection_visibility(l1, d, n, perceptual_roughness);
    const float along = saturate((0.2820948 * l1.x + 0.4886025 * dot(l1.yzw, d)) / (0.5 + 0.75 * d.y));
    return lerp(along, clipmap_diffuse_visibility(l1, n), saturate(perceptual_roughness));
}

// Debug views 15 and 16 (manual 15): the diffuse sky visibility and the level a point reads.
// source: own, manual 15 "Debug views"
public float4 clipmap_debug(uint mode, float3 p, float3 plane, float3 n) {
    if (!clipmap_on()) return float4(1.0, 0.0, 1.0, 1.0);
    if (mode == 45u) return float4(clipmap_bounce(p, plane, n), 1.0);
    if (mode == 15u) { const float v = clipmap_diffuse_visibility(clipmap_sky(p, plane), n); return float4(v, v, v, 1.0); }
    const uint levels = clipmap_levels();
    for (uint level = 0u; level < levels; ++level) {
        const float3 c = level_cells(level, p, plane);
        if (inside_cells(level, c) < 1.0 && (level + 1u < levels || first_part_share(c) <= 0.0)) continue;
        const float3 colors[4] = {float3(1.0, 0.35, 0.3), float3(0.35, 1.0, 0.35), float3(0.35, 0.45, 1.0), float3(1.0, 0.9, 0.3)};
        return float4(colors[level & 3u], 1.0);
    }
    return float4(0.15, 0.15, 0.15, 1.0);
}
