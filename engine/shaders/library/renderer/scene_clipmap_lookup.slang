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
// A whole number below 2^23 in the low bits of a float, and back: an addition, where a conversion takes four times as long on Apple's cards. The bits from 23 on are the exponent.
uint whole_bits(float x) { return asuint(x + 8388608.0); }  // source: own, manual 15 "Scene clipmap"
float whole_float(uint x) { return asfloat(x | 0x4B000000u) - 8388608.0; }  // source: own, manual 15 "Scene clipmap"
int3 texel_at(float3 x) { return int3(asuint(x + 8388608.0) & 1023u); }  // a place in the cells' textures; source: own, manual 15 "Scene clipmap"
float clipmap_cells() { return whole_float(gCamera.clipmap_header.w & (31u << 5u)) * 0.125; }  // an axis; source: own, manual 15 "Scene clipmap"
// a level's share of the picture: it rises to 1 over the frames after the level turned valid
float level_share(uint level) { return gCamera.clipmap_level[level * 4u + 2u].w; }  // source: own, manual 15 "Scene clipmap"

// The sky behind the levels, `shown` what they show of the point, `own` without the first part: the normal's hemisphere until the coarsest level is in,
// then `open`. While that level comes in, `open` takes over only what will lie past it, so no point is brighter on the way than at both ends.
float4 sky_past_levels(float shown, float own, float4 open) {
    // source: own, manual 15 "Scene clipmap"
    if (!clipmap_loading()) return open;
    return lerp(kHemisphereSky, open, saturate((level_share(clipmap_levels() - 1u) - own) / max(1.0 - shown, 1e-3)));
}

// a cell's place in the texture, which is wrapped round
// source: own, manual 15 "Scene clipmap"
float3 wrapped(uint level, float3 cell, float cells) {
    const float3 r = cell + gCamera.clipmap_level[level * 4u + 1u].xyz;
    return select(r >= cells, r - cells, r);
}
// A cell's sky as four halves, which is what its texel holds: eight cells of four floats do not fit the registers beside the rest.
uint2 sky_words(int3 texel) {  // source: own, manual 15 "Scene clipmap"
    const float4 sky = clipmap_load(gCamera.clipmap_header.x, texel);
    return uint2(packHalf2x16(sky.xy), packHalf2x16(sky.zw));
}
// source: own, manual 15 "Scene clipmap"
float4 sky_of(uint2 words) { return float4(unpackHalf2x16ToFloat(words.x), unpackHalf2x16ToFloat(words.y)); }
// A cell's word: at bit 0 to 12 whether its origin reaches that of a neighbour with a later index, at 13 to 15 which of its voxels the origin is (csReach).
uint reach_word(float2 bytes) { return whole_bits(bytes.x * 255.0 + bytes.y * 65280.0); }  // source: own, manual 15 "Scene clipmap"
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
    if ((w & (31u << 25u)) == 0u) return 0.0;
    const float t = float(w & (31u << 25u)) / (33554432.0 * kFadeFrames);
    const float3 lo = float3(w & uint3(31u << 10u, 31u << 15u, 31u << 20u)) * float3(2.0 / 1024.0, 2.0 / 32768.0, 2.0 / 1048576.0);
    const float along_x = select((w & 24u) == 8u, 8.0, 0.0), along_z = select((w & 24u) == 16u, 8.0, 0.0);  // the window's stretch
    const float3 d = min(c - lo, lo + min(kFirstPartCells, clipmap_cells() - 8.0) + float3(along_x, -along_x - along_z, along_z) - c);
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

static const uint3 kOriginBits = uint3(1u << 13u, 1u << 14u, 1u << 15u);  // of a cell's word: its trace origin's place along x, y and z

static const uint3 kLitCorner = uint3(0x4B00007Fu, 0x4B003F80u, 0x4B1FC000u);  // a lit box's corner in whole_bits, and their exponent
static const float kLeastSky = 3.5449077e-12, kLeastLight = 3.4955817e-13;  // so the logarithm of no light at all has a value: 1e-12 on the scale of each sum
static const float kWayLift = 0.5;  // voxels: a way along a surface runs in the voxels of its own, which tell nothing of a floor under them
static const float2 kByGreen = float2(0.2972595, 0.1009508);  // the luminance's shares of red and blue over that of green
static const float kBehindShare = 0.002;  // of a cell behind a surface that is not in the voxels: it counts as those in front fade out

// source: own, manual 15 "Scene clipmap"
int3 corner_of(int k) { return int3(k & 1, (k >> 1) & 1, k >> 2); }
// Puts a cell's voxels to those of the others in its layers: the reach pass keeps the lower and the upper four in a byte each, at the bits 0, 1, 4 and 5.
float layer_weight(int k) {  // source: own, manual 15 "Scene clipmap"
    return 255.0 * float(1u << (2u * uint(k & 1) + 8u * uint((k >> 1) & 1)));
}

// Eight voxels as they stand after block_at: never at bit 0, whose test the compiler would fold into a second shift.
static const uint4 kNearFour = uint4(1u << 10u, 1u << 11u, 1u << 14u, 1u << 15u), kFarFour = uint4(1u << 26u, 1u << 27u, 1u << 30u, 1u << 31u);
// the place of a point's block: from the first, the second or the third voxel on
// source: own, manual 15 "Scene clipmap"
float3 first_voxel(float3 at) { return select(at >= 2.0, float3(2.0), select(at >= 1.0, float3(1.0), float3(0.0))); }
// source: own, manual 15 "Scene clipmap"
uint block_at(uint3 slices, float3 first) { return (first.z == 0.0 ? slices.x : first.z == 1.0 ? slices.y : slices.z) << (whole_bits(10.0 - first.x - 4.0 * first.y) & 31u); }
// The solid share round `at`, in voxels from the middle of the first of the eight cells': without the surface's own as far as it is `held` in them, and in y all of it.
// `ahead` tells how far a voxel lies past the surface's own. A mask and a choice a voxel, whose share serves both sums: shifts and conversions take four times as long on Apple's cards.
float2 way_shut(uint3 slices, float3 at, float4 ahead, float held) {  // source: own, manual 15 "Scene clipmap"
    const float3 first = first_voxel(at), f = saturate(at - first);
    const uint block = block_at(slices, first);
    if ((block & 0xCC00CC00u) == 0u) return 0.0;
    const float both = f.x * f.y;
    const float4 part = float4(1.0 - f.x - (f.y - both), f.x - both, f.y - both, both);
    const float4 near = select((block & kNearFour) != 0u, part, float4(0.0)), far = select((block & kFarFour) != 0u, part, float4(0.0));
    const float solid = lerp(dot(near, 1.0), dot(far, 1.0), f.z);
    if (held <= 0.0) return solid;
    const float start = dot(first, ahead.xyz) + ahead.w;
    const float4 along = float4(0.0, ahead.x, ahead.y, ahead.x + ahead.y);
    return float2(lerp(solid, lerp(dot(near, saturate(start + along)), dot(far, saturate(start + (along + ahead.z))), f.z), held), solid);
}

// Whether a solid voxel may lie past the surface's own: the farthest corner of the box round all solid ones. A flat wall or floor with nothing on it holds none.
bool solid_ahead(uint4 layers, uint all_layers, float4 ahead) {
    // source: own, manual 15 "Scene clipmap"
    const uint4 set[3] = {all_layers & uint4(0x1111u, 0x2222u, 0x4444u, 0x8888u), all_layers & uint4(0xfu, 0xf0u, 0xf00u, 0xf000u), layers};
    float past = ahead.w;
    [unroll] for (int axis = 0; axis < 3; ++axis) {
        const float4 far = select(set[axis] != 0u, float4(0.0, 1.0, 2.0, 3.0) * ahead[axis], -1e9);
        past += max(max(far.x, far.y), max(far.z, far.w));
    }
    return past > 0.0;
}

// What a mean over the cells in front is scaled by to lean to the darker ones: 1 where they agree, next to nothing where one of them is dark. `darker` is their geometric mean.
float leaning(float darker, float mean) {  // source: own, manual 15 "Scene clipmap"
    const float under = darker / (mean + kLeastSky);
    return under * sqrt(under);
}

// Metal's compiler keeps a loop round as much as four cells' light as one, so there the two passes are written out; elsewhere the text holds them once.
[ForceInline] bool written_out() {  // source: own, manual 15 "Scene clipmap"
    __target_switch {
    case metal: return true;
    default: return false;
    }
}

// Adds the light of four cells: to `lit` by what they give of the bounce, and to the means over the cells in front, which count with `before`.
void bounce_cells(int3 at0, int3 at1, int3 at2, int3 at3, float4 all_round, float4 in_front, float before, float4 turned, inout float4 lit, inout float4 lit_front, inout float lit_logs) {  // source: own, manual 15 "Scene clipmap"
    if (dot(in_front, 1.0) <= 0.0) return;  // a cell gives nothing where it is not in front, so four of those are not read
    // all texels before the test, so one wait serves them
    const int3 at[4] = {at0, at1, at2, at3};
    float4 cells[4];  // the mean light, and in w what the surface takes of it
    [unroll] for (int k = 0; k < 4; ++k) {
        const float4 direction = clipmap_load(gCamera.gather.z, at[k]);
        const bool empty = direction.w < 0.5;
        const float by = empty ? 0.0 : all_round[k];
        cells[k] = float4(clipmap_load(gCamera.clipmap_header.z, at[k]).rgb, max(0.0, dot(direction.xyz, turned.xyz) + turned.w));
        lit += float4(cells[k].rgb * (cells[k].w * by), by);
        in_front[k] = empty ? 0.0 : in_front[k];
    }
    if (before > 0.0) [unroll] for (int k = 0; k < 4; ++k) {
        lit_front += float4(cells[k].rgb * (cells[k].w * in_front[k]), in_front[k]);
        lit_logs += in_front[k] * log2((cells[k].g + dot(cells[k].rb, kByGreen)) * cells[k].w + kLeastLight);
    }
}

// A surface in a closed hollow is seen from inside it alone: 1 where the camera's own cell is one.
float eye_in_hollow() {  // source: own, manual 15 "Scene clipmap"
    const float3 at = wrapped(0u, floor(level_cells(0u, gCamera.position.xyz, 0.0)), clipmap_cells());
    const float eye = clipmap_load(gCamera.clipmap_header.x, texel_at(at)).x;
    return eye < 0.0 && eye > -0.5 ? 1.0 : 0.0;
}

// `answer` is how much of what the level reaches (`band`) its cells can say at `c`, `shade` what a body beside the point takes, `plane` picks the cells, `n` weighs the bounce;
// `lit` holds the lit cells' share in w.
void sample_level<let LIT : bool>(uint level, float3 c, float band, float3 plane, float3 n, bool light, out float4 l1, out float4 lit, out float answer, out float shade) {  // source: own, manual 15 "Scene clipmap"
    // LIT is a generic: a constant argument leaves the bounce read in the text
    lit = 0.0;
    shade = 1.0;
    const float3 g = c - 0.5, corner = floor(g), f = g - corner, e = 1.0 - f;
    // the eight cells' two places an axis in the texture, which is wrapped round
    const float cells = clipmap_cells(), slab = whole_float(level) * cells, words = whole_float(clipmap_levels()) * cells;
    const float3 lower = wrapped(level, corner, cells), after = lower + 1.0, upper = select(after >= cells, float3(0.0), after);
    const int3 at0 = texel_at(lower + float3(0.0, 0.0, slab)), at1 = texel_at(upper + float3(0.0, 0.0, slab)), word = texel_at(float3(lower.z, upper.z, 0.0) + (slab + words));
    // Every texel is read before the first decision, none waits for another; unrolled below: constant indices, so the arrays are plain values and no indexable storage
    int3 at[8];
    uint2 v[8];
    uint reaches[8];
    float tw[8], front[8];
    float4 sums = 8388608.0;  // whole_bits
    const float square = dot(plane, plane), in_plane = 0.25 * square - dot(f, plane);
    [unroll] for (int k = 0; k < 8; ++k) {
        const int3 o = corner_of(k);
        at[k] = select(o == 0, at0, at1);
        v[k] = sky_words(at[k]);
        const float4 bytes = clipmap_load(gCamera.clipmap_header.y, int3(at[k].xy, word[o.z]));
        reaches[k] = reach_word(bytes.zw);
        if (k < 4) sums.xy += bytes.xy * layer_weight(k);
        else sums.zw += bytes.xy * layer_weight(k);
        const float3 t = select(o != 0, f, e);
        tw[k] = t.x * t.y * t.z;
        front[k] = saturate(dot(float3(o), plane) + in_plane);
    }
    const uint4 layers = asuint(sums) & 0xffffu;  // the voxels of the eight cells as four layers of 4 x 4 bits along z, x first
    const uint all_layers = layers.x | layers.y | layers.z | layers.w;
    // What a cell gives of the sky (`of_sky`) and of the bounce (`of_lit`), and its weight among those in front (`w`).
    float of_sky[8], of_lit[8], w[8];
    float before = 0.0;  // the factor of the darker mean over the cells in front, for the bounce
    float free = 0.0, some = 0.0;
    if (all_layers == 0u) {
        // No voxel near the point, as among leaves: every way is open and every cell reaches every other, so the answer is the mean of the cells in front.
        [unroll] for (int k = 0; k < 8; ++k) {
            const float sky = sky_of(v[k]).x;
            w[k] = select(sky > -0.5, tw[k] * max(front[k], kBehindShare), 0.0);
            free += w[k];
            some += select(sky >= 0.0, tw[k], 0.0);
        }
        const float each = 1.0 / max(free, 1e-9);
        [unroll] for (int k = 0; k < 8; ++k) of_sky[k] = of_lit[k] = w[k] * each;
        answer = saturate(some * 8.0);
    } else {
        // Every cell is a reference by its weight, how near its origin is and how open the way there is; none is chosen, so nothing jumps where another comes near.
        // The surface's own voxels are those its plane touches; past them a voxel counts more by four a voxel, in full from where it no longer touches.
        const float3 here = 2.0 * f + 0.5 - 0.5 * plane;
        const uint3 slices = layers.xyz | (layers.yzw << 16u);  // two layers a word, from the first, the second and the third on
        const float4 ahead = float4(plane, 0.25 - dot(here, plane) - dot(abs(plane), 0.5)) * 4.0;
        // how far the surface is in the voxels: what is not, as a moving object, closes nothing off, and a cell behind it counts as those in front fade out
        const float held = saturate(way_shut(slices, here, 0.0, 0.0).y * 10.0 - 4.0), least = kBehindShare * (1.0 - held);
        // On a wall or a floor with nothing on it no way meets a solid but the surface's own voxels.
        float asked = 0.0, met = 1e9;  // over which weight a cell's way counts, and over which it is tested
        if (held < 1.0) asked = met = -1.0;
        else if (solid_ahead(layers, all_layers, ahead)) met = 0.0;
        // a surface that looks down has the ground ahead, so a way there is shut by a sixth of solid already
        const float down = saturate(-2.0 * plane.y), closing = 4.0 + 2.0 * down;
        float hollow = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) hollow = select(abs(sky_of(v[k]).x + 0.25) < 0.25, 1.0, hollow);
        if (hollow > 0.0) hollow = eye_in_hollow();
        // from a quarter cell off the surface to an origin, which stands a quarter cell to one side or the other of its cell's middle
        const float3 low0 = -f - 0.25, high0 = max(0.25 - f, -1.0), low1 = max(e - 0.25, -1.0), high1 = e + 0.25;  // the bounds keep a choice between ready values
        const float3 middle = here + plane * 0.25, twice = plane * 2.0;  // of a way: voxels, where `to` counts cells
        const float half_held = 0.5 * held, lifted = max(half_held * (kWayLift - 0.25 * square), 0.0);
        float a[8], by[8], any[8];
        float before_all = 0.0, near = 0.0, open = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            const int3 o = corner_of(k);
            const bool3 up = (reaches[k] & kOriginBits) != 0u;
            const float3 to = select(up, select(o != 0, high1, high0), select(o != 0, low1, low0));
            const float along = dot(to, plane), sky = sky_of(v[k]).x;
            const bool traced = sky >= 0.0, open_cell = sky > -0.5;
            const float ahead_of = tw[k] * max(front[k], least);
            // an origin behind the surface, or beside it under a tilted normal, may lie in what the surface closes off
            const float beside = select(open_cell, tw[k] * max(saturate(along * 5.0 + 0.75), least) / (to.x * to.x + 0.3 + to.y * to.y + to.z * to.z), 0.0);
            float2 shut = 0.0;
            if (beside > met) shut = way_shut(slices, to + twice * saturate(lifted - along * half_held) + middle, ahead, held);
            const float way = select(beside > asked, saturate(1.0 - closing * shut.x), 0.0);
            a[k] = beside * way;
            by[k] = a[k];
            w[k] = select(traced, ahead_of, select(open_cell, ahead_of * max(way, hollow), 0.0));  // from outside, the dark hollow of a small closed thing counts only where the way into it is open
            any[k] = select(traced, tw[k] * saturate(1.0 - 2.0 * shut.y), 0.0);
            before_all += ahead_of;
            free += w[k];
            near += beside;
            open += a[k];
            some += any[k];
        }
        // two origins reach each other or neither does, so the earlier cell's word answers for both
        [unroll] for (int r = 0; r < 7; ++r) [unroll] for (int k = 1; k < 8; ++k) if (r < k) {
            const float reach = select((reaches[r] & (1u << reach_bit(corner_of(k) - corner_of(r)))) != 0u, 1.0, 0.0);
            by[k] += reach * a[r];
            by[r] += reach * a[k];
        }
        float reached = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            by[k] *= w[k];
            reached += by[k];
        }
        // The fewer ways are open, the more the cells in front answer, the darker ones for more than their weight and never brighter than what is open:
        // no light comes in along a room's edges. The bounce opens sooner, it has no open sky behind it.
        const float in_front = 1.0 / max(free, 1e-9), around = 1.0 / max(some, 1e-9), each = 1.0 / max(reached, 1e-9), one = 1.0 / max(near, 1e-9);
        const float ways = min(open, 2.0 * reached * in_front) * one;  // an open origin counts as far as it lets in the cells in front
        const float clear = smoothstep(0.0, 1.0, ways), clear_lit = smoothstep(0.0, 0.1, ways);
        float dark = 1.0, below = 1.0;
        if (clear * held < held) {
            float2 mean = 0.0;  // of the sky all round, a hollow's mark as nothing, and of what of it lies under the horizon
            float2 seen = 0.0;  // on the plane, by the cells that are reached and by those in front
            float logs = 0.0;
            const float3 on_plane = plane * 1.1547005;  // the sums keep the L1's own scale, 0.2820948 of it is the share seen
            [unroll] for (int k = 0; k < 8; ++k) {
                const float4 sky = sky_of(v[k]);
                seen += float2(by[k], w[k]) * (sky.x + dot(sky.yzw, on_plane));
                mean += w[k] * max(float2(sky.x, -sky.z), 0.0);
                logs += w[k] * log2(max(sky.x, kLeastSky));
            }
            seen = saturate(seen * (0.2820948 * float2(each, in_front)));
            dark = leaning(exp2(logs * in_front), mean.x * in_front);
            dark *= lerp(1.0, min(1.0, (seen.x + 1e-4) / (seen.y * dark + 1e-4)), saturate(lerp(50.0, 2.0, down) * reached * in_front * one));  // at once in a room's edges, softly under a ball
            // where the cells in front of an underside lie past the ground it sees no more than the sky over the horizon
            const float underside = saturate(select(level < 2u, 5.0, 10.0) * (-0.4 - plane.y));
            if (underside > 0.0) {
                // they do where they see much of the sky and part of it from under the horizon
                float ground = saturate(4.0 * mean.y / max(mean.x, 1e-6)) * saturate(2.25 * mean.x * in_front - 2.4);
                // and past a floor, a layer of voxels that is solid all through: what hangs on a ceiling or stands beside it fills none
                const uint rows = (layers.x & layers.y) | ((layers.z & layers.w) << 16u);
                uint solid = rows & (rows >> 1u);
                const float4 part = float4(e.x, f.x, e.x, f.x) * float4(e.zz, f.zz);  // of the four columns of cells
                float deep = here.y;  // the ceiling's own layer lies half a voxel deep at most
                [unroll] for (int y = 0; y < 4; ++y) {
                    const float gaps = dot(select((solid & uint4(1u, 4u, 1u << 16u, 1u << 18u)) != 0u, float4(0.0), part), 1.0);
                    ground = max(ground, saturate(1.0 - 8.0 * gaps) * saturate(min(10.0 * deep - 5.0, 10.0 - 10.0 * abs(deep + 1.25 * plane.y))));
                    solid >>= 4u;
                    deep -= 1.0;
                }
                ground *= underside;
                const float over_horizon = 0.5 + 0.5 * plane.y + select(level == 0u, 0.32, 0.12) * (1.0 - plane.y * plane.y);
                const float2 limit = lerp(1.0, min(1.0, over_horizon / max(float2(seen.x, seen.y * dark), 1e-4)), ground * float2(saturate(10.0 - 10.0 * clear), 1.0));
                below = limit.x;
                dark *= limit.y;
            }
        }
        // where most cells in front lie wholly inside a body, as at the foot of a thing, it takes up to 0.4 of the light, and the next level answers once none is left
        const float left = free / max(before_all, 1e-9);
        answer = lerp(saturate(some * 8.0), saturate(left / 0.3), held);
        shade = 1.0 - 0.4 * (1.0 - left) * held * band;
        const float shut_off = 1.0 - clear, unlit = 1.0 - clear_lit, loose = around * (1.0 - held);
        const float3 share = max(float3(below * clear * each, shut_off * held * in_front * dark, shut_off * loose), 0.0);  // the bounds keep them ready values
        const float2 share_lit = max(float2(clear_lit * each, unlit * loose), 0.0);
        before = unlit * held * in_front;
        [unroll] for (int k = 0; k < 8; ++k) {
            of_sky[k] = by[k] * share.x + w[k] * share.y + any[k] * share.z;
            of_lit[k] = by[k] * share_lit.x + any[k] * share_lit.y;
        }
    }
    l1 = 0.0;
    [unroll] for (int k = 0; k < 8; ++k) l1 += sky_of(v[k]) * of_sky[k];
    if (LIT && light) {
        // the light is there within the lit box alone, whose corners are three numbers of seven bits: a factor for each side of the eight
        const uint3 low = whole_bits(gCamera.clipmap_level[level * 4u + 1u].w) & kLitCorner, high = whole_bits(gCamera.clipmap_level[level * 4u + 3u].w) & kLitCorner;
        const uint3 first = asuint(corner * float3(1.0, 128.0, 16384.0) + 8388608.0), second = first + uint3(1u, 128u, 16384u);
        const float3 in0 = select(low <= first && high > first, float3(1.0), float3(0.0)), in1 = select(low <= second && high > second, float3(1.0), float3(0.0));
        const float4 turned = float4(n, 0.25 - 0.5 * (n.x + n.y + n.z));  // a quarter of 1 + 2 dot(2 dir - 1, n)
        float4 lit_front = 0.0;
        float lit_logs = 0.0;
        const float4 across = float4(in0.x, in1.x, in0.x, in1.x) * float4(in0.y, in0.y, in1.y, in1.y);
        const float4 inside[2] = {across * in0.z, across * in1.z};
        if (written_out()) {
            bounce_cells(at[0], at[1], at[2], at[3], inside[0] * float4(of_lit[0], of_lit[1], of_lit[2], of_lit[3]), inside[0] * float4(w[0], w[1], w[2], w[3]), before, turned, lit, lit_front, lit_logs);
            bounce_cells(at[4], at[5], at[6], at[7], inside[1] * float4(of_lit[4], of_lit[5], of_lit[6], of_lit[7]), inside[1] * float4(w[4], w[5], w[6], w[7]), before, turned, lit, lit_front, lit_logs);
        } else [unroll] for (int z = 0; z < 2; ++z) bounce_cells(at[4 * z], at[4 * z + 1], at[4 * z + 2], at[4 * z + 3], inside[z] * float4(of_lit[4 * z], of_lit[4 * z + 1], of_lit[4 * z + 2], of_lit[4 * z + 3]), inside[z] * float4(w[4 * z], w[4 * z + 1], w[4 * z + 2], w[4 * z + 3]), before, turned, lit, lit_front, lit_logs);
        if (before > 0.0) {
            const float of_front = 1.0 / max(lit_front.w, 1e-9);
            lit += lit_front * (before * float4(leaning(exp2(lit_logs * of_front), (lit_front.g + dot(lit_front.rb, kByGreen)) * of_front).xxx, 1.0));
        }
        lit *= float4(4.0, 4.0, 4.0, 1.0) / max(lit.w, 0.125);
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
        if (band.x <= 0.0) {
            outside = 1.0 - covered;
            unsaid = 0.0;
            break;
        }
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
    if (!clipmap_answers()) return select(clipmap_no_gi_hemisphere(), lerp(0.12, 1.0, saturate(0.5 + 0.5 * n.y)), 1.0);
    return saturate(0.2820948 * l1.x + 0.3257350 * dot(l1.yzw, n));
}
// Of a mirror with the normal `n`, x: the share of the sky map it shows along `r`, 1 in the open; y: the rest, which shows the light of what stands in the way (0 without dynamic GI, which knows of nothing there)
// source: ramamoorthi2001, own, manual 15 "Scene clipmap"
public float2 clipmap_reflection_visibility(float4 l1, float3 r, float3 n, float rough) {
    if (!clipmap_answers()) return float2(select(clipmap_no_gi_hemisphere(), lerp(saturate(0.5 + 0.75 * r.y), 0.5 + 0.5 * n.y, saturate(rough)), 1.0), 0.0);
    const float wide = saturate(1.0 - rough * rough * rough), narrow = wide * wide, mean = 0.2820948 * l1.x, facing = dot(n, r);
    const float over = saturate(mean + 0.3257350 * dot(l1.yzw, n)), ground = saturate((mean + 0.3257350 * l1.z) * (2.0 - n.y));
    const float under = 0.5078125 - n.y * (0.359375 + 0.125 * n.y * n.y) + narrow * (0.375 * (facing - r.y) + 0.25 * n.y - 0.25);
    const float graze = saturate((1.0 - 1.5 * facing) * narrow);
    const float share = saturate((over + narrow * (mean + 0.4886025 * dot(l1.yzw, r) - over) + ground * ground * under) * (1.0 + graze * (0.4375 + 0.5625 * graze)));
    return float2(share, 1.0 - share);
}
// What water mirrors of the sky along `d`, on its level plane whatever its waves do to `n`; without light cells 1 where nothing stands over it or the screen's mirror draws what does (`open`)
// source: own, manual 37 "Reflection per tier"
public float2 clipmap_mirror_visibility(float4 l1, float3 d, float3 n, float rough, bool open) {
    if (!clipmap_answers()) return open ? float2(1.0, 0.0) : clipmap_reflection_visibility(l1, d, n, rough);
    return clipmap_reflection_visibility(l1, d, float3(0.0, 1.0, 0.0), rough);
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
