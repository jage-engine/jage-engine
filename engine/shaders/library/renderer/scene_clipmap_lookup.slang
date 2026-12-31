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
static const uint kPartLit = 1u << 21u;                // above a lit box's packed high corner: the level's first part gives bounce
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
int clipmap_cells() { return int((gCamera.clipmap_header.w >> 3u) & 124u); }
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
// A cell's sky as four halves, which is what its texel holds: eight cells of four floats do not fit the registers beside the rest.
uint2 sky_words(int3 texel) {  // source: own, manual 15 "Scene clipmap"
    const float4 sky = clipmap_load(gCamera.clipmap_header.x, texel);
    return uint2(packHalf2x16(sky.xy), packHalf2x16(sky.zw));
}
// source: own, manual 15 "Scene clipmap"
float4 sky_of(uint2 words) { return float4(unpackHalf2x16ToFloat(words.x), unpackHalf2x16ToFloat(words.y)); }
// A cell's word: at bit 0 to 12 whether its origin reaches that of a neighbour with a later index, at 13 to 15 which of its voxels the origin is (csReach).
// Two bytes a conversion stay in registers, packUnorm4x8 goes through the thread's stack memory on Apple's cards.
uint reach_word(float2 bytes) { return uint(bytes.x * 255.0 + bytes.y * 65280.0 + 0.5); }  // source: own, manual 15 "Scene clipmap"
// source: own, manual 15 "Scene clipmap"
uint reach_bit(int3 d) { return uint((d.z + 1) * 9 + (d.y + 1) * 3 + d.x - 13); }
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
    const uint stretch = (w >> 3u) & 3u;
    const float3 extra = stretch == 1u ? float3(8, -8, 0) : stretch == 2u ? float3(0, -8, 8) : float3(0, 0, 0);
    const float3 d = min(c - lo, lo + min(kFirstPartCells, float(clipmap_cells() - 8)) + extra - c);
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

// How far a level reaches the point in x, less than 1 in its outer band, which the next level fills; in y the same without the first part.
float2 level_band(uint level, float3 c) {  // source: own, manual 15 "Scene clipmap"
    const float edge = saturate((inside_cells(level, c) - 2.0) / 4.0), in_picture = level_share(level);
    return float2(lerp(level + 1u < clipmap_levels() ? 0.0 : first_part_share(c), edge, in_picture), edge * in_picture);
}

// source: own, manual 15 "Scene clipmap"
int3 lit_corner(float packed) {
    const uint v = uint(packed);
    return int3(int(v & 127u), int((v >> 7u) & 127u), int((v >> 14u) & 127u));
}

static const uint3 kOriginBits = uint3(1u << 13u, 1u << 14u, 1u << 15u);  // of a cell's word: its trace origin's place along x, y and z

static const float kLeastSky = 1e-12;  // so the logarithm of no light at all has a value
static const float kWayLift = 0.5;  // voxels: a way along a surface runs in the voxels of its own, which tell nothing of a floor under them
static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);
static const float kBehindShare = 0.002;  // of a cell behind a surface that is not in the voxels: it counts as those in front fade out

// A cell's light on a normal, as `turned` holds it, times `share`, and that share in w: 0 where the cell holds none.
float4 bounce_cell(int3 texel, float4 turned, float share) {  // source: own, manual 15 "Scene clipmap"
    // both texels before the test, so one wait serves both
    const float4 dir = clipmap_load(gCamera.gather.z, texel);
    const float3 m = clipmap_load(gCamera.clipmap_header.z, texel).rgb;
    const float by = dir.w < 0.5 ? 0.0 : share;
    return float4(m * (by * max(0.0, dot(dir.xyz, turned.xyz) + turned.w)), by);
}

// source: own, manual 15 "Scene clipmap"
int3 corner_of(int k) { return int3(k & 1, (k >> 1) & 1, k >> 2); }
// Puts a cell's voxels to those of the others in its layers: the reach pass keeps the lower and the upper four in a byte each, at the bits 0, 1, 4 and 5.
float layer_weight(int k) {  // source: own, manual 15 "Scene clipmap"
    return 255.0 * float(1u << (2u * uint(k & 1) + 8u * uint((k >> 1) & 1)));
}

// source: own, manual 15 "Scene clipmap"
float blend_eight(float4 near, float4 far, float3 f) {
    const float4 layer = near + (far - near) * f.z;
    const float2 row = layer.xz + (layer.yw - layer.xz) * f.x;
    return row.x + (row.y - row.x) * f.y;
}
static const uint4 kNearFour = uint4(0x1u, 0x2u, 0x10u, 0x20u), kFarFour = uint4(0x10000u, 0x20000u, 0x100000u, 0x200000u);  // a block's eight voxels
// The solid share of a block of eight voxels, `f` from the middle of its first one. A mask and a choice a voxel: shifts and conversions take four times as long on Apple's cards.
float solid_share(uint block, float3 f) {  // source: own, manual 15 "Scene clipmap"
    return blend_eight(select((block & kNearFour) != 0u, float4(1.0), float4(0.0)), select((block & kFarFour) != 0u, float4(1.0), float4(0.0)), f);
}
// the place of a point's block: from the first, the second or the third voxel on
// source: own, manual 15 "Scene clipmap"
float3 first_voxel(float3 at) { return select(at >= 2.0, float3(2.0), select(at >= 1.0, float3(1.0), float3(0.0))); }
// source: own, manual 15 "Scene clipmap"
uint block_at(uint3 slices, float3 first) { return (first.z == 0.0 ? slices.x : first.z == 1.0 ? slices.y : slices.z) >> uint(first.x + 4.0 * first.y); }

// The solid share round `at`, in voxels from the middle of the first of the eight cells': without the surface's own as far as it is `held` in them, and in y all of it, only below 1.
// `ahead` weighs a voxel by how far it lies past the surface's own.
float2 way_shut(uint3 slices, float3 at, float4 ahead, float held) {
    // source: own, manual 15 "Scene clipmap"
    const float3 first = first_voxel(at), f = saturate(at - first);
    const uint block = block_at(slices, first);
    if ((block & 0x00330033u) == 0u) return 0.0;
    const float4 near = dot(first, ahead.xyz) + ahead.w + float4(0.0, ahead.x, ahead.y, ahead.x + ahead.y), far = near + ahead.z;
    const float past = blend_eight(select((block & kNearFour) != 0u, saturate(near), float4(0.0)), select((block & kFarFour) != 0u, saturate(far), float4(0.0)), f);
    if (held >= 1.0) return past;
    const float solid = solid_share(block, f);
    return float2(lerp(solid, past, held), solid);
}

// Whether a solid voxel may lie past the surface's own: the farthest corner of the box round all solid ones. A flat wall or floor with nothing on it holds none.
bool solid_ahead(uint4 layers, float4 ahead) {
    // source: own, manual 15 "Scene clipmap"
    const uint all_layers = layers.x | layers.y | layers.z | layers.w;
    const float4 x = select((all_layers & uint4(0x1111u, 0x2222u, 0x4444u, 0x8888u)) != 0u, float4(0.0, 1.0, 2.0, 3.0) * ahead.x, -1e9), y = select((all_layers & uint4(0xfu, 0xf0u, 0xf00u, 0xf000u)) != 0u, float4(0.0, 1.0, 2.0, 3.0) * ahead.y, -1e9);
    const float4 z = select(layers != 0u, float4(0.0, 1.0, 2.0, 3.0) * ahead.z, -1e9);
    return max(max(x.x, x.y), max(x.z, x.w)) + max(max(y.x, y.y), max(y.z, y.w)) + max(max(z.x, z.y), max(z.z, z.w)) + ahead.w > 0.0;
}

// What a mean over the cells in front is scaled by to lean to the darker ones: 1 where they agree, next to nothing where one of them is dark. `darker` is their geometric mean.
float leaning(float darker, float mean) {  // source: own, manual 15 "Scene clipmap"
    const float under = darker / (mean + kLeastSky);
    return under * sqrt(under);
}

// A surface in a closed hollow is seen from inside it alone: 1 where the camera's own cell is one.
float eye_in_hollow() {  // source: own, manual 15 "Scene clipmap"
    const float eye = clipmap_load(gCamera.clipmap_header.x, cell_texel(0u, int3(floor(level_cells(0u, gCamera.position.xyz, 0.0))))).x;
    return eye < 0.0 && eye > -0.5 ? 1.0 : 0.0;
}

// `answer` is how much of what the level reaches (`band`) its cells can say at `c`, `shade` what a body beside the point takes, `plane` picks the cells, `n` weighs the bounce;
// `lit` holds the lit cells' share in w.
void sample_level<let LIT : bool>(uint level, float3 c, float band, float3 plane, float3 n, bool light, out float4 l1, out float4 lit, out float answer, out float shade) {  // source: own, manual 15 "Scene clipmap"
    // LIT is a generic: a constant argument leaves the bounce read in the text
    l1 = 0.0;
    lit = 0.0;
    answer = 0.0;
    shade = 1.0;
    if (band <= 0.0) return;
    const float3 g = c - 0.5, corner = floor(g), f = g - corner;
    const int3 base = int3(corner);
    // Every texel is read before the first decision, none waits for another; unrolled below: constant indices, so the arrays are plain values and no indexable storage
    int3 at[8];
    uint2 v[8];
    uint reaches[8];
    float4 sums = 0.5;
    const int3 words = int3(0, 0, int(clipmap_levels()) * clipmap_cells());
    [unroll] for (int k = 0; k < 8; ++k) {
        at[k] = cell_texel(level, base + corner_of(k));
        v[k] = sky_words(at[k]);
        const float4 word = clipmap_load(gCamera.clipmap_header.y, at[k] + words);
        reaches[k] = reach_word(word.zw);
        if (k < 4) sums.xy += word.xy * layer_weight(k);
        else sums.zw += word.xy * layer_weight(k);
    }
    const uint4 layers = uint4(sums);  // the voxels of the eight cells as four layers of 4 x 4 bits along z, x first
    const float3 surface = c - plane * 0.25 - corner;
    const float in_plane = dot(0.5 - surface, plane);
    float share[8], w[8], any[8];  // what each cell gives of the light, and by the other two where the ways are shut: as one of those in front, and as one with an open way
    float direct = 0.0, before = 0.0, other = 0.0;  // the factors of the three
    if ((layers.x | layers.y | layers.z | layers.w) == 0u) {
        // No voxel near the point, as among leaves: every way is open and every cell reaches every other, so the answer is the mean of the cells in front.
        float free = 0.0, some = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            const int3 o = corner_of(k);
            const float3 t = select(o != 0, f, 1.0 - f);
            const float tw = t.x * t.y * t.z;
            const float4 sky = sky_of(v[k]);
            share[k] = sky.x > -0.5 ? tw * max(saturate(dot(float3(o), plane) + in_plane), kBehindShare) : 0.0;
            w[k] = any[k] = 0.0;
            free += share[k];
            some += sky.x >= 0.0 ? tw : 0.0;
            l1 += sky * share[k];
        }
        direct = 1.0 / max(free, 1e-9);
        l1 *= direct;
        answer = saturate(some * 8.0);
    } else {
        // Every cell is a reference by its weight, how near its origin is and how open the way there is; none is chosen, so nothing jumps where another comes near.
        // The surface's own voxels are those its plane touches; past them a voxel counts more by four a voxel, in full from where it no longer touches.
        const float3 here = surface * 2.0 - 0.5, here_first = first_voxel(here);
        const uint3 slices = layers.xyz | (layers.yzw << 16u);  // two layers a word, from the first, the second and the third on
        const float4 ahead = float4(plane, 0.25 - dot(here, plane) - 0.5 * (abs(plane.x) + abs(plane.y) + abs(plane.z))) * 4.0;
        // how far the surface is in the voxels: what is not, as a moving object, closes nothing off, and a cell behind it counts as those in front fade out
        const float held = saturate(solid_share(block_at(slices, here_first), here - here_first) * 10.0 - 4.0), least = kBehindShare * (1.0 - held);
        const float3 middle = here + plane * 0.25;
        const float lift = kWayLift - 0.25 * dot(plane, plane);
        // On a wall or a floor with nothing on it no way meets a solid but the surface's own voxels.
        const bool ways_met = held < 1.0 || solid_ahead(layers, ahead);
        // a surface that looks down has the ground ahead, so a way there is shut by a sixth of solid already
        const float down = saturate(-2.0 * plane.y), closing = 4.0 + 2.0 * down;
        float hollow = -1.0;
        [unroll] for (int k = 0; k < 8; ++k) { const float seen = sky_of(v[k]).x; hollow = max(hollow, seen < 0.0 ? seen : -1.0); }
        const float in_hollow = hollow > -0.5 ? eye_in_hollow() : 0.0;
        float a[8], by[8];
        float4 in_view = 0.0, about = 0.0;  // the sky of the cells in front and of all with an open way
        float before_all = 0.0, free = 0.0, near = 0.0, open = 0.0, some = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            const int3 o = corner_of(k);
            const bool3 upper = (reaches[k] & kOriginBits) != 0u;
            const float3 t = select(o != 0, f, 1.0 - f), side = select(upper, float3(0.25), float3(-0.25));  // an origin stands a quarter cell to one side or the other of its cell's middle
            const float3 to = select(o != 0, 1.0 - f, -f) + side;  // from a quarter cell off the surface to the origin
            const float tw = t.x * t.y * t.z, front = tw * max(saturate(dot(float3(o), plane) + in_plane), least), along = dot(to, plane);
            const float sky = sky_of(v[k]).x;
            const bool traced = sky >= 0.0, open_cell = sky > -0.5;
            // an origin behind the surface, or beside it under a tilted normal, may lie in what the surface closes off
            const float beside = open_cell ? tw * max(saturate(along * 5.0 + 0.75), least) / (dot(to, to) + 0.3) : 0.0;
            const bool asked = beside > 0.0 || held < 1.0;
            float2 shut = 0.0;
            if (held <= 0.0) {
                // the middles of the eight ways stand on a grid as well: one shift takes a way's voxels, and none lies outside
                const float3 at_way = surface + side;
                const bool3 next = at_way >= 1.0;
                const uint slice = o.z == 0 ? (next.z ? slices.y : slices.x) : (next.z ? slices.z : slices.y);
                shut = solid_share(slice >> uint((next.x ? o.x + 1 : o.x) + (next.y ? 4 * o.y + 4 : 4 * o.y)), at_way - select(next, float3(1.0), float3(0.0)));
            } else if (asked && ways_met) {
                shut = way_shut(slices, middle + to + plane * (held * max(0.0, lift - along)), ahead, held);
            }
            const float way = asked ? 1.0 - saturate(closing * shut.x) : 0.0;
            a[k] = beside * way;
            by[k] = a[k];
            w[k] = traced ? front : open_cell ? front * max(way, in_hollow) : 0.0;  // from outside, the dark hollow of a small closed thing counts only where the way into it is open
            any[k] = traced ? tw * (1.0 - saturate(2.0 * shut.y)) : 0.0;
            before_all += front;
            free += w[k];
            near += beside;
            open += a[k];
            some += any[k];
        }
        if (held < 1.0) [unroll] for (int k = 0; k < 8; ++k) about += sky_of(v[k]) * any[k];
        // two origins reach each other or neither does, so the earlier cell's word answers for both
        [unroll] for (int r = 0; r < 7; ++r) [unroll] for (int k = 1; k < 8; ++k) if (r < k) {
            const bool reach = (reaches[r] & (1u << reach_bit(corner_of(k) - corner_of(r)))) != 0u;
            by[k] += reach ? a[r] : 0.0;
            by[r] += reach ? a[k] : 0.0;
        }
        float reached = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            share[k] = w[k] * by[k];
            reached += share[k];
            l1 += sky_of(v[k]) * share[k];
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
                const float4 sky = sky_of(v[k]);
                const float seen = saturate(0.2820948 * sky.x);
                in_view += sky * w[k];
                mean += w[k] * seen;
                logs += w[k] * log2(seen + kLeastSky);
            }
            const float shown = saturate((0.2820948 * l1.x + 0.3257350 * dot(l1.yzw, plane)) / max(reached, 1e-9)), before = saturate((0.2820948 * in_view.x + 0.3257350 * dot(in_view.yzw, plane)) * in_front);
            dark = leaning(exp2(logs * in_front), mean * in_front);
            dark *= lerp(1.0, min(1.0, (shown + 1e-4) / (before * dark + 1e-4)), saturate(lerp(50.0, 2.0, down) * reached / max(free * near, 1e-9)));  // at once in a room's edges, softly under a ball
            // with a solid a voxel ahead the cells in front of an underside lie past it, so it sees no more than the sky over the horizon
            const float underside = saturate((level < 2u ? 5.0 : 10.0) * (-0.4 - plane.y));
            if (underside > 0.0) {
                const float ground = underside * saturate(10.0 * way_shut(slices, here + plane * 1.25, ahead, 1.0).x);
                const float over_horizon = 0.5 + 0.5 * plane.y + (level == 0u ? 0.32 : 0.12) * (1.0 - plane.y * plane.y);
                dark *= lerp(1.0, min(1.0, over_horizon / max(before * dark, 1e-4)), ground);
                l1 *= lerp(1.0, min(1.0, over_horizon / max(shown, 1e-4)), ground * saturate(10.0 - 10.0 * clear));
            }
        }
        // where most cells in front lie wholly inside a body, as at the foot of a thing, it takes up to 0.4 of the light, and the next level answers once none is left
        const float left = free / max(before_all, 1e-9);
        answer = lerp(saturate(some * 8.0), saturate(left / 0.3), held);
        shade = 1.0 - 0.4 * (1.0 - left) * held * band;
        const float shut_off = 1.0 - clear;
        l1 = l1 * (clear / max(reached, 1e-9)) + in_view * (shut_off * held * in_front * dark) + about * (shut_off * (1.0 - held) * around);
        direct = clear_lit / max(reached, 1e-9);
        before = (1.0 - clear_lit) * held * in_front;
        other = (1.0 - clear_lit) * (1.0 - held) * around;
    }
    if (LIT && light) {
        const int3 lit_lo = lit_corner(gCamera.clipmap_level[level * 4u + 1u].w) - base, lit_hi = lit_corner(gCamera.clipmap_level[level * 4u + 3u].w) - base;
        // the light is there within the lit box alone: a factor for each side of the eight, and only a cell that counts is read
        const float3 lower = select(lit_lo <= 0 && lit_hi > 0, float3(1.0), float3(0.0)), upper = select(lit_lo <= 1 && lit_hi > 1, float3(1.0), float3(0.0));
        const float4 turned = float4(4.0 * n, 1.0 - 2.0 * (n.x + n.y + n.z));  // 1 + 2 dot(2 dir - 1, n)
        [unroll] for (int k = 0; k < 8; ++k) {
            const float3 inside = select(corner_of(k) != 0, upper, lower);
            share[k] *= inside.x * inside.y * inside.z;
            if (share[k] > 0.0) lit += bounce_cell(at[k], turned, share[k]);
        }
        lit *= direct;
        if (before + other > 0.0) {
            float4 lit_front = 0.0;
            float lit_logs = 0.0;
            [unroll] for (int k = 0; k < 8; ++k) {
                const float3 inside = select(corner_of(k) != 0, upper, lower);
                const float in_box = inside.x * inside.y * inside.z;
                if (in_box * (any[k] * other + w[k] * before) <= 0.0) continue;
                const float4 bounced = bounce_cell(at[k], turned, in_box);
                lit += bounced * (any[k] * other);
                lit_front += bounced * w[k];
                lit_logs += bounced.w * w[k] * log2(dot(bounced.rgb, kLuminance) + kLeastSky);
            }
            const float of_front = 1.0 / max(lit_front.w, 1e-9);
            lit += lit_front * (before * float4(leaning(exp2(lit_logs * of_front), dot(lit_front.rgb, kLuminance) * of_front).xxx, 1.0));
        }
        lit /= max(lit.w, 0.125);
    }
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
    // one call of sample_level: a second one doubles the lookup's code in every lit stage (manual 07)
    for (uint level = 0u; level < levels && (LIT ? min(covered, sum.w) : covered) < 0.999; ++level) {
        // past the levels that do not reach the point before anything is read: points near and far, which a card runs in one group, then read their first level together
        float3 c;
        uint next = level;
        do {
            level = next;
            c = level_cells(level, p, plane);
            band = level_band(level, c);
            next = level + 1u;
        } while (band.x <= 0.0 && next < levels);
        float4 l1;
        float answer, shade;
        sample_level<LIT>(level, c, band.x, plane, n, light, l1, current, answer, shade);
        dimmed = max(dimmed * shade, 0.2);  // two levels whose cells lie in one body say so twice
        const float left = 1.0 - covered, share = left * band.x * answer;
        outside = left * (1.0 - band.x);
        sky += l1 * (share * dimmed);
        unsaid.x = left * band.x * (1.0 - answer);
        covered += share;
        if (LIT) {
            const float reach = gCamera.clipmap_level[level * 4u + 3u].w >= float(kPartLit) ? band.x : band.y;
            const float lit = reach * answer * (1.0 - sum.w);
            unsaid.y = reach * (1.0 - sum.w) - lit * current.w;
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
