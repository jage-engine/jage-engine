// The terrain's relief near the camera (manual 42): the field's rings, their reads and the ground patches laid over the layers.
// source: own, manual 42 "Relief"
module terrain_relief;
import bindless;
import bindless_array;
__exported import terrain_surface_core;
#include "bindless_ops.slang"

#ifdef JAGE_TERRAIN_RELIEF

// A grid point of the finest ring in chunk units: `c` >> rings is its quad, the rest its place in it
public float relief_base_height<T : ITerrainTexels>(T texels, TerrainFrame f, uint slot, int2 c) {
    int shift = int(f.relief.rings);
    int2 q = c >> shift, r = c - (q << shift);
    float a = terrain_height_of(texels, f, slot, q);
    if (r.x == 0 && r.y == 0) return a;
    float2 t = float2(r) * (1.0 / float(1 << shift));
    float e = terrain_height_of(texels, f, slot, q + int2(1, 1));
    // the quad's two triangles, cut from (0, 0) to (1, 1) as the patch and the physics cut it
    if (t.x >= t.y) {
        float b = terrain_height_of(texels, f, slot, q + int2(1, 0));
        return a + (b - a) * t.x + (e - b) * t.y;
    }
    float d = terrain_height_of(texels, f, slot, q + int2(0, 1));
    return a + (d - a) * t.y + (e - d) * t.x;
}

public float relief_fade(ReliefFrame r, float distance) {
    float t = saturate((distance - r.fade_start) * r.fade_inverse);
    return 1.0 - t * t * (3.0 - 2.0 * t);
}
// source: strugar2010, own, manual 42 "Relief"
public float relief_morph(ReliefFrame r, uint ring, float distance) { return saturate((distance - r.morph[ring].x) * r.morph[ring].y); }
// The height at a point of `ring`, by its index in that ring's own grid over the world
// source: asirvatham2005
public float relief_load(ReliefFrame r, uint ring, int2 at) {
    int wrap = int(r.side) - 1;
    return bindless_array_load(r.heights, int4(at & int2(wrap, wrap), int(ring), 0)).r;
}

// What the field holds at a place between its points
public struct ReliefPoint {
    public float share;    // how much of it stands there, 0 past its distance
    public float texel;    // metres between its points
    public float2 slope;   // along x and z
    public float low;      // how low the ground lies under the level its hollow runs over at, 0 to 1
    public float water;    // the standing water the patches bring
    public float puddles;  // how much of the puddles the low places decide, the rest is every other ground's
    public float3 soil;    // the ground's mean colour, what muddy water carries
    public float sun;      // how much of the sun the stones around it leave to a pixel
};
float4 relief_ring_surface(ReliefFrame r, uint ring, int2 chunk, float2 local) {
    // whole chunks leave the coordinate as integers, so a large world keeps the point's place
    int size = int(r.side) << int(ring), scale = 1 << int(r.rings);
    float2 at = float2((chunk * scale) & int2(size - 1, size - 1)) + local * float(scale);
    float2 uv = (at * (1.0 / float(1 << int(ring))) + 0.5) * (1.0 / float(r.side));
    return bindless_array_sample_level(r.surface, r.field_sampler, float3(uv, float(ring)), 0.0);
}
// The drawn height over the terrain's own surface where the ring of `texel` metres and the next one mix
float relief_drawn(ReliefFrame r, int2 chunk, float2 local, float texel) {
    float level = max(log2(texel / r.fine), 0.0);
    uint ring = min(uint(level), r.rings - 1u);
    float h[2] = { 0.0, 0.0 };
    for (uint k = 0u; k < 2u && ring + k < r.rings; ++k) {
        int size = int(r.side) << int(ring + k), scale = 1 << int(r.rings);
        float2 at = float2((chunk * scale) & int2(size - 1, size - 1)) + local * float(scale);
        float2 uv = (at * (1.0 / float(1 << int(ring + k))) + 0.5) * (1.0 / float(r.side));
        h[k] = bindless_array_sample_level(r.heights, r.field_sampler, float3(uv, float(ring + k)), 0.0).r;
    }
    return lerp(h[0], h[1], saturate(texel / (r.fine * float(1 << int(ring))) - 1.0));
}
public ReliefPoint relief_point(TerrainFrame f, float2 local, float2 grid, float distance) {
    ReliefFrame r = f.relief;
    ReliefPoint p;
    p.share = relief_fade(r, distance); p.texel = r.fine; p.slope = float2(0.0, 0.0); p.low = 0.0; p.water = 0.0; p.puddles = 0.0; p.soil = float3(0.0, 0.0, 0.0); p.sun = 1.0;
    if (r.rings == 0u || p.share <= 0.0) { p.share = 0.0; return p; }
    uint ring = 0u;
    float k = relief_morph(r, 0u, distance);
    while (k >= 1.0 && ring + 1u < r.rings) { ++ring; k = relief_morph(r, ring, distance); }
    int2 chunk = int2(round(grid - local));
    float4 s = relief_ring_surface(r, ring, chunk, local);
    if (k > 0.0) s = lerp(s, ring + 1u < r.rings ? relief_ring_surface(r, ring + 1u, chunk, local) : float4(0.0, 0.0, 0.0, 0.0), k);
    p.texel = r.fine * float(1 << int(ring)) * (1.0 + k);
    p.slope = s.xy * p.share; p.low = s.z; p.water = s.w * p.share;
    p.puddles = p.share * r.water * (1.0 - smoothstep(0.65, 0.82, distance / max(r.fade_start, 1e-3)));
    return p;
}
// the pixel's own, kept from the read of its layers for a surface graph's lighting
static ReliefPoint relief_keeps = { 0.0, 1.0, float2(0.0, 0.0), 0.0, 0.0, 0.0, float3(0.0, 0.0, 0.0), 1.0 };
public void relief_keep(ReliefPoint p) { relief_keeps = p; }
public ReliefPoint relief_kept() { return relief_keeps; }

// The fine field at a pixel: its place in the level its footprint asks for and in the next one
struct DetailPlace { float2 uv; float2 next; float scale; uint level; float mix; };
float detail_height(DetailFrame d, uint field_sampler, DetailPlace p, float2 shift) {
    float h = bindless_array_sample_level(d.heights, field_sampler, float3(p.uv + shift * p.scale, float(p.level)), 0.0).r;
    if (p.mix > 0.0) h = lerp(h, bindless_array_sample_level(d.heights, field_sampler, float3(p.next + shift * (p.scale * 0.5), float(p.level + 1u)), 0.0).r, p.mix);
    return h;
}
DetailPlace detail_place(DetailFrame d, int2 chunk, float2 local, float level) {
    DetailPlace p;
    float at_level = clamp(level, float(d.first), float(d.levels - 1u));
    p.level = uint(at_level);
    p.mix = saturate((at_level - float(p.level)) * 4.0 - 3.0);
    int scale = 1 << int(d.below), side = int(kDetailSide) << int(p.level);
    float2 at = float2((chunk * scale) & int2(side - 1, side - 1)) + local * float(scale);
    float points = 1.0 / float(1 << int(p.level));
    p.uv = (at * points + 0.5) * (1.0 / float(kDetailSide));
    p.next = (at * points * 0.5 + 0.5) * (1.0 / float(kDetailSide));
    p.scale = points / (d.fine * float(kDetailSide));
    return p;
}

// The fine ground over the drawn one, which is `drawn` high here and leaves by `slope`
float detail_over(DetailFrame d, uint field_sampler, DetailPlace p, float2 shift, float drawn, float2 slope, float share) {
    return (detail_height(d, field_sampler, p, shift) - drawn - dot(slope, shift)) * share;
}

// What a pixel sees of the ground's finer heights
public struct ReliefHit {
    public float2 shift;  // metres from the drawn place to the one that is seen
    public float2 slope;  // the fine slope there over the drawn ground's
    public float sun;     // what the heights towards the sun leave of it
};
// The way of the eye through the fine heights around the drawn ground, `to_sun` zero without a sun, `tilt` how the whole ground rises there. `over` 1 on standing water, which lies flat.
// source: policarpo2005, own, manual 42 "Relief"
public ReliefHit relief_hit(TerrainFrame f, ReliefPoint at, float2 local, float2 grid, float2 dpdx, float2 dpdy, float distance, float2 tilt, float3 to_eye, float3 to_sun, float over) {
    DetailFrame d = f.detail;
    ReliefHit o;
    o.shift = float2(0.0, 0.0); o.slope = float2(0.0, 0.0); o.sun = 1.0;
    if (d.steps == 0u) return o;
    float wide = max(length(dpdx), length(dpdy)), narrow = min(length(dpdx), length(dpdy));
    float t = saturate((distance - d.fade_start) * d.fade_inverse);
    // gone where a pixel holds more than a stone
    float share = d.weight * (1.0 - t * t * (3.0 - 2.0 * t)) * saturate(2.0 - wide * (1.0 / 0.03)) * (1.0 - over);
    if (share <= 0.0) return o;
    int2 chunk = int2(round(grid - local));
    // a level is left before its window ends: past it the read would wrap to another place
    float level = max(log2(max(max(narrow, wide * 0.4), 1e-5) / d.fine), log2(max(distance, 1e-3) / (d.fine * (float(kDetailSide / 4u) - 16.0))));
    DetailPlace p = detail_place(d, chunk, local, level);
    uint s = f.relief.field_sampler;
    // the drawn ground there: the field's own points, or the terrain's flat surface
    float drawn = at.share > 0.0 ? relief_drawn(f.relief, chunk, local, at.texel) * at.share : 0.0;
    float2 slope = at.slope;
    float2 way = to_eye.xz * (1.0 / max(to_eye.y - dot(tilt, to_eye.xz), 0.2));  // metres along the ground for one up the eye's way
    // over open ground a step is as long as the clearance allows with flanks of 45 degrees, and never shorter than an even share
    float high = d.above * share, step = (d.above + d.reach) * share / float(d.steps), ease = 1.0 / (1.0 + length(way));
    float hit = high, before = high, gap = 0.5 * step, down = 0.5 * step;
    bool under = false;
    for (uint k = 0u; k < d.steps; ++k) {
        hit -= down;
        float left = hit - detail_over(d, s, p, way * hit, drawn, slope, share);
        if (left <= 0.0) {
            // between the last place over the ground and this one under it, read twice more: a steep wall needs both
            for (uint again = 0u; again < 2u; ++again) {
                float mid = lerp(before, hit, saturate(gap / max(gap - left, 1e-6)));
                float off = mid - detail_over(d, s, p, way * mid, drawn, slope, share);
                if (off > 0.0) { before = mid; gap = off; } else { hit = mid; left = off; }
            }
            hit = lerp(before, hit, saturate(gap / max(gap - left, 1e-6)));
            under = true;
            break;
        }
        before = hit; gap = left; down = max(left * ease, step);
    }
    if (!under) hit -= gap;
    o.shift = way * hit;
    if ((d.flags & 1u) != 0u) {
        float e = d.fine * float(1u << p.level);
        float h = detail_height(d, s, p, o.shift);
        o.slope = (float2(detail_height(d, s, p, o.shift + float2(e, 0.0)), detail_height(d, s, p, o.shift + float2(0.0, e))) - h) * (share / e) - slope * share;
    }
    float rise = to_sun.y - dot(tilt, to_sun.xz);
    if (d.sun_steps != 0u && rise > 0.02) {
        float2 towards = to_sun.xz * (1.0 / max(rise, 0.12));
        float shade = 0.0, part = 1.0 / float(d.sun_steps);
        // under a low sun the reads lie far apart: a coarser level, or a bump throws one dot per read
        DetailPlace far = detail_place(d, chunk, local, max(level, log2(max((high - hit) * length(towards) * part * 0.25, 1e-5) / d.fine)));
        for (uint k = 1u; k <= d.sun_steps; ++k) {
            float up = (high - hit) * pow((float(k) - 0.4) * part, 1.3);
            float2 shift = o.shift + towards * up;
            shade = max(shade, (detail_over(d, s, far, shift, drawn, slope, share) - hit - up) / (0.12 * up + 0.0012));
        }
        o.sun = 1.0 - saturate(shade);
    }
    return o;
}

// The plane of the drawn triangle from the pixel's neighbours; `n` where it degenerates
public float3 relief_plane(float3 dx, float3 dy, float3 n) {
    float3 face = cross(dy, dx);
    float face2 = dot(face, face);
    return face2 > 1e-20 ? face * (rsqrt(face2) * (face.y < 0.0 ? -1.0 : 1.0)) : n;
}
// The terrain's own normal tilted by the field's slope
public float3 relief_normal(float3 n, ReliefPoint p) {
    if (p.share <= 0.0) return n;
    float up = max(n.y, 1e-3);
    return normalize(float3(n.x / up - p.slope.x, 1.0, n.z / up - p.slope.y));
}

// The ground patches (GroundPatch of jage/terrain/ground_patch.hpp) as jage::terrain writes them: head, cells, lists, pieces, records
public static const uint kPatchMask = 0u, kPatchCells = 1u, kPatchList = 2u, kPatchPieces = 3u, kPatchRecords = 4u, kPatchAnchor = 5u, kPatchCellInverse = 7u;
public static const uint kPieceWords = 12u, kPatchWords = 24u;

struct PatchHit { bool on; float across; float along; float half_width; float2 right; float2 ahead; };
// source: xxhash-spec, own, manual 42 "Ground patches"
uint patch_hash(int2 c) { uint h = uint(c.x) * 0x9E3779B1u ^ uint(c.y) * 0x85EBCA77u; return h ^ (h >> 15u); }
float patch_word(ByteAddressBuffer b, uint word) { return asfloat(b.Load(word * 4u)); }

// A place in a strip between two cuts: how far along and across, from the cut through it
PatchHit patch_hit(ByteAddressBuffer b, uint piece, float2 p) {
    float4 ends = asfloat(b.Load4(piece * 4u)), sides = asfloat(b.Load4(piece * 4u + 16u));
    PatchHit h;
    h.on = false; h.across = 0.0; h.along = 0.0; h.half_width = 1.0; h.right = float2(1.0, 0.0); h.ahead = float2(0.0, 1.0);
    float2 e = p - ends.xy, d = ends.zw - ends.xy, g = sides.zw - sides.xy, n = sides.xy;
    // cross(e - t d, n + t g) = 0
    float c = e.x * n.y - e.y * n.x, m = e.x * g.y - e.y * g.x - (d.x * n.y - d.y * n.x), a = -(d.x * g.y - d.y * g.x);
    float t;
    if (abs(a) < 1e-6 * abs(m)) t = abs(m) > 1e-12 ? -c / m : -1.0;
    else {
        float root = m * m - 4.0 * a * c;
        if (root < 0.0) return h;
        root = sqrt(root);
        float q = -0.5 * (m + (m < 0.0 ? -root : root));
        float t0 = q / a, t1 = abs(q) > 1e-12 ? c / q : t0;
        t = t1 >= 0.0 && t1 <= 1.0 ? t1 : t0;
    }
    if (!(t >= 0.0 && t <= 1.0)) return h;
    float2 side = n + t * g;
    float width2 = dot(side, side);
    float s = dot(e - t * d, side) / max(width2, 1e-8);
    if (!(abs(s) < 1.0)) return h;
    float2 metres = asfloat(b.Load2(piece * 4u + 32u));
    h.on = true;
    h.across = s;
    h.along = lerp(metres.x, metres.y, t);
    h.half_width = sqrt(width2);
    h.right = side / max(h.half_width, 1e-4);
    float len = length(d);
    h.ahead = len > 1e-6 ? d / len : float2(-h.right.y, h.right.x);
    return h;
}

// A patch's record (ReliefPatches::build): its maps, its measures, its material's factors
struct PatchRecord { uint4 maps; uint height_map; uint layer_sampler; float depth; float level; float edge; float repeat_inverse; float total; float water; uint flags; };
PatchRecord patch_record(ByteAddressBuffer b, uint rec) {
    PatchRecord r;
    uint4 a = b.Load4((rec + 4u) * 4u), c = b.Load4((rec + 8u) * 4u);
    r.maps = b.Load4(rec * 4u);
    r.height_map = a.x; r.layer_sampler = a.y; r.depth = asfloat(a.z); r.level = asfloat(a.w);
    r.edge = max(asfloat(c.x), 1e-3); r.repeat_inverse = asfloat(c.y); r.total = asfloat(c.z); r.water = asfloat(c.w);
    r.flags = b.Load((rec + 20u) * 4u);
    return r;
}

struct PatchRead { float2 uv; float2 dx; float2 dy; float cover; };
PatchRead patch_read(PatchRecord rec, PatchHit h, float2 dpdx, float2 dpdy) {
    PatchRead r;
    float2 scale = float2(0.5 / h.half_width, rec.repeat_inverse);
    r.uv = float2(h.across * 0.5 + 0.5, h.along * rec.repeat_inverse);
    r.dx = float2(dot(dpdx, h.right), dot(dpdx, h.ahead)) * scale;
    r.dy = float2(dot(dpdy, h.right), dot(dpdy, h.ahead)) * scale;
    float inside = (1.0 - abs(h.across)) * h.half_width;
    if (rec.total > 0.0) inside = min(inside, min(h.along, rec.total - h.along));
    r.cover = saturate(inside / rec.edge);
    return r;
}
// How far the patch replaces what lies under it: whole inside, by height where it ends, the higher of the two first
float patch_share(float cover, float own, float under, float depth) {
    float x = cover + clamp((own - under) / max(0.35 * depth, 0.015), -1.0, 1.0) * 2.0 * cover * (1.0 - cover);
    return smoothstep(0.2, 0.8, x);
}
// Neighbouring pixels may lie on different patches: the maps' indices differ within a draw
float4 patch_sample(uint map, uint s, float2 uv, float2 dx, float2 dy) {
#if JAGE_BINDLESS_NATIVE_HANDLES || JAGE_BINDLESS_SLOTS || JAGE_BINDLESS_PLATFORM_FETCH
    return bindless_sample_grad(map, s, uv, dx, dy);
#else
    return nonuniform(gTextures[map & (kBindlessTableTextures - 1u)].texture).SampleGrad(nonuniform(gSamplers[s & (kBindlessTableSamplers - 1u)].sampler), uv, dx, dy);
#endif
}
float patch_height(PatchRecord rec, PatchRead r) {
    if (rec.height_map == 0u) return 0.0;
    float4 t = patch_sample(rec.height_map, rec.layer_sampler, r.uv, r.dx, r.dy);
    return (((rec.flags & 1u) != 0u ? t.r : (rec.flags & 4u) != 0u ? t.b : t.g) - rec.level) * rec.depth;
}

// The list of the pieces over a place, `count` of them from `first`
bool patch_cell(ByteAddressBuffer b, float2 p, out uint first, out uint count) {
    first = 0u; count = 0u;
    uint mask = b.Load(kPatchMask * 4u), cells = b.Load(kPatchCells * 4u);
    int2 c = int2(floor(p * patch_word(b, kPatchCellInverse)));
    uint at = patch_hash(c) & mask;
    for (uint k = 0u; k < 16u; ++k) {
        uint4 e = b.Load4((cells + at * 4u) * 4u);
        if (e.w == 0u) return false;
        if (int(e.x) == c.x && int(e.y) == c.y) { first = e.z; count = min(e.w, 65536u); return true; }
        at = (at + 1u) & mask;
    }
    return false;
}
public float2 patch_place(TerrainFrame f, float2 local, float2 grid) {
    ByteAddressBuffer b = bindless_buffer(f.relief.patches - 1u);
    int2 anchor = int2(b.Load2(kPatchAnchor * 4u));
    return (float2(int2(round(grid - local)) - anchor) + local) * f.spacing;
}

// The field's own height at a place: `height` holds the layers' and takes the patches', `water` the standing water they bring
public void relief_patch_heights(TerrainFrame f, float2 p, float texel, inout float height, inout float water) {
    if (f.relief.patches == 0u) return;
    ByteAddressBuffer b = bindless_buffer(f.relief.patches - 1u);
    uint first, count;
    if (!patch_cell(b, p, first, count)) return;
    uint list = b.Load(kPatchList * 4u), pieces = b.Load(kPatchPieces * 4u), records = b.Load(kPatchRecords * 4u);
    for (uint k = 0u; k < count; ++k) {
        uint piece = pieces + b.Load((list + first + k) * 4u) * kPieceWords;
        PatchHit h = patch_hit(b, piece, p);
        if (!h.on) continue;
        PatchRecord rec = patch_record(b, records + b.Load((piece + 10u) * 4u) * kPatchWords);
        PatchRead r = patch_read(rec, h, float2(texel, 0.0), float2(0.0, texel));
        float cover = r.cover;
        if (rec.maps.x != 0u && (rec.flags & 2u) != 0u) cover *= patch_sample(rec.maps.x, rec.layer_sampler, r.uv, r.dx, r.dy).a;
        float own = patch_height(rec, r);
        float share = patch_share(cover, own, height, rec.depth);
        height = lerp(height, own, share);
        water = lerp(water, rec.water, share);
    }
}

// What a patch's maps hold at one read
struct PatchLook { float3 colour; float metallic; float smoothness; float occlusion; float2 xy; };
// `texel` metres between the field's points, `held` how much of the slopes they carry already, `pixel` the narrow way of its footprint
PatchLook patch_look(uint4 maps, uint s, PatchRead r, float4 look, float4 more, float2 texel, float held, bool finer) {
    PatchLook o;
    o.colour = look.rgb; o.metallic = look.w; o.smoothness = more.x; o.occlusion = 1.0; o.xy = float2(0.0, 0.0);
    if (maps.x != 0u) o.colour *= patch_sample(maps.x, s, r.uv, r.dx, r.dy).rgb;
    if (maps.z != 0u) { float4 mg = patch_sample(maps.z, s, r.uv, r.dx, r.dy); o.metallic = mg.r; o.smoothness *= mg.a; }
    if (maps.w != 0u) o.occlusion = lerp(1.0, patch_sample(maps.w, s, r.uv, r.dx, r.dy).g, more.z);
    if (maps.y != 0u) {
        o.xy = (patch_sample(maps.y, s, r.uv, r.dx, r.dy).rg * 2.0 - 1.0) * more.y;
        if (held > 0.0) {
            if (!finer) o.xy *= 1.0 - held;
            else o.xy -= held * (patch_sample(maps.y, s, r.uv, float2(texel.x, 0.0), float2(0.0, texel.y)).rg * 2.0 - 1.0) * more.y;
        }
    }
    return o;
}
// The read of a steep wall unfolded: the way up it is a way along the map, so nothing is drawn out over the wall
PatchRead patch_unfold(PatchRead r, float2 axis, float height, float2 rise) {
    r.uv += axis * height; r.dx += axis * rise.x; r.dy += axis * rise.y;
    return r;
}
static const float kWallFrom = 1.0, kWallFull = 1.5;  // the slopes between which a wall takes its maps unfolded, 45 and 56 degrees

#ifdef JAGE_RELIEF_FLAT
static const bool kRaised = false;
#else
static const bool kRaised = true;  // the ground under a patch is moved: its field holds slopes, walls and low places
#endif
// The patches over a place: `count` pieces from `first` of the list, `from` the one to begin with; it carries no record over the layers' reads
public struct PatchSpot { uint first; uint count; uint from; public bool whole; };
public PatchSpot relief_patch_spot(TerrainFrame f, float2 local, float2 grid, float2 shift) {
    PatchSpot s;  // named one by one: {} sets the public member alone
    s.first = 0u; s.count = 0u; s.from = 0u; s.whole = false;
    if (f.relief.patches == 0u) return s;
    float2 p = patch_place(f, local, grid) + shift;
    ByteAddressBuffer b = bindless_buffer(f.relief.patches - 1u);
    if (!patch_cell(b, p, s.first, s.count) || kRaised) return s;
    // on the flat form a patch that lies whole there, its edge and its cutout aside, leaves nothing of what is under it to see
    uint list = b.Load(kPatchList * 4u), pieces = b.Load(kPatchPieces * 4u), records = b.Load(kPatchRecords * 4u);
    for (uint k = 0u; k < s.count; ++k) {
        uint piece = pieces + b.Load((list + s.first + k) * 4u) * kPieceWords;
        PatchHit h = patch_hit(b, piece, p);
        if (!h.on) continue;
        uint record = records + b.Load((piece + 10u) * 4u) * kPatchWords;
        PatchRecord rec = patch_record(b, record);
        if ((rec.flags & 2u) == 0u && patch_read(rec, h, float2(0.0, 0.0), float2(0.0, 0.0)).cover >= 1.0) { s.whole = true; s.from = k; }
    }
    return s;
}
// The patches' colour, normal and mask over the layers' at a pixel; `n` the tilted normal the detail turns
public void relief_patch_surface(TerrainFrame f, PatchSpot spot, float2 local, float2 grid, float2 shift, float2 dpdx, float2 dpdy, ReliefPoint at, float3 n, inout TerrainSurfaceOut o) {
    if (spot.count == 0u) return;
    float2 p = patch_place(f, local, grid) + shift;
    ByteAddressBuffer b = bindless_buffer(f.relief.patches - 1u);
    uint list = b.Load(kPatchList * 4u), pieces = b.Load(kPatchPieces * 4u), records = b.Load(kPatchRecords * 4u);
    float height = o.relief, pixel = min(length(dpdx), length(dpdy)), steep = kRaised ? length(at.slope) : 0.0;
    // only the rings close to the camera hold a wall this steep
    float wall = kRaised && at.share > 0.0 ? smoothstep(kWallFrom, kWallFull, steep) * saturate(2.0 - at.texel * 32.0) : 0.0;
    float drawn = kRaised && wall > 0.0 ? relief_drawn(f.relief, int2(round(grid - local)), local, at.texel) : 0.0;
    float2 rise = float2(dot(at.slope, dpdx), dot(at.slope, dpdy));
    for (uint k = spot.from; k < spot.count; ++k) {
        uint piece = pieces + b.Load((list + spot.first + k) * 4u) * kPieceWords;
        PatchHit h = patch_hit(b, piece, p);
        if (!h.on) continue;
        uint record = records + b.Load((piece + 10u) * 4u) * kPatchWords;
        PatchRecord rec = patch_record(b, record);
        PatchRead r = patch_read(rec, h, dpdx, dpdy);
        uint4 maps = rec.maps;
        if (kRaised && (f.detail.flags & 1u) != 0u && f.detail.steps != 0u && rec.depth != 0.0) maps.y = 0u;  // the field tilts the pixel
        uint s = rec.layer_sampler;
        float cover = r.cover;
        if ((rec.flags & 2u) != 0u && maps.x != 0u) cover *= patch_sample(maps.x, s, r.uv, r.dx, r.dy).a;
        // a whole patch with none after it needs no height of its own on the flat form
        float own = kRaised || cover < 1.0 || k + 1u < spot.count ? patch_height(rec, r) : 0.0;
        float share = patch_share(cover, own, height, rec.depth);
        height = lerp(height, own, share);
        if (share <= 0.0) continue;
        float4 look = asfloat(b.Load4((record + 12u) * 4u));  // the tint and the metallic
        float4 more = asfloat(b.Load4((record + 16u) * 4u));  // smoothness, normal scale, occlusion strength, a word of no use
        float held = kRaised && rec.depth != 0.0 ? at.share : 0.0;  // a patch without a depth is not in the field
        float2 per_metre = float2(0.5 / h.half_width, rec.repeat_inverse), texel = per_metre * at.texel;
        bool finer = at.texel > pixel;
        PatchLook look_at = patch_look(maps, s, r, look, more, texel, held, finer);
        if (kRaised && wall > 0.0) {
            // a wall across the patch and one along it, each on its own axis, the way up it running on in the map
            float2 up = float2(dot(at.slope, h.right), dot(at.slope, h.ahead)) / steep;
            float along = smoothstep(0.35, 0.65, up.y * up.y);
            float4 broad = maps.x != 0u ? patch_sample(maps.x, s, r.uv, float2(per_metre.x * 0.12, 0.0), float2(0.0, per_metre.y * 0.12)) : float4(1.0, 1.0, 1.0, 1.0);
            for (uint axis = 0u; axis < 2u; ++axis) {
                float w = wall * (axis == 0u ? 1.0 - along : along);
                if (w <= 0.0) continue;
                float2 way = axis == 0u ? float2(up.x < 0.0 ? -per_metre.x : per_metre.x, 0.0) : float2(0.0, up.y < 0.0 ? -per_metre.y : per_metre.y);
                PatchRead side = patch_unfold(r, way, drawn, rise);
                // its wetness and metal stay those of the place itself
                PatchLook there = patch_look(uint4(maps.x, maps.y, 0u, maps.w), s, side, look, more, texel, held, finer);
                // the grain of that place on the colour of this one
                if (maps.x != 0u) there.colour *= clamp(broad.rgb / max(patch_sample(maps.x, s, side.uv, float2(per_metre.x * 0.12, 0.0), float2(0.0, per_metre.y * 0.12)).rgb, 0.01), 0.5, 2.0);
                float mix = axis == 0u && along < 1.0 && along > 0.0 ? wall * (1.0 - along) / (1.0 - wall * along) : w;
                look_at.colour = lerp(look_at.colour, there.colour, mix);
                look_at.occlusion = lerp(look_at.occlusion, there.occlusion, mix);
                look_at.xy = lerp(look_at.xy, there.xy, mix);
            }
        }
        float3 normal = n;
        if (maps.y != 0u) {
            float2 xy = look_at.xy;
            float3 tx = float3(h.right.x, 0.0, h.right.y), tz = float3(h.ahead.x, 0.0, h.ahead.y);
            tx = normalize(tx - n * dot(tx, n)); tz = normalize(tz - n * dot(tz, n));
            normal = normalize(tx * xy.x - tz * xy.y + n * sqrt(saturate(1.0 - dot(xy, xy)) + 1e-4));
        }
        if (kRaised && maps.x != 0u && at.low > 0.0) o.soil = lerp(o.soil, look.rgb * patch_sample(maps.x, s, r.uv, float2(0.25, 0.0), float2(0.0, 0.25)).rgb, share);
        o.albedo = lerp(o.albedo, look_at.colour, share);
        o.normal = normalize(lerp(o.normal, normal, share));
        o.smoothness = lerp(o.smoothness, look_at.smoothness, share);
        o.metallic = lerp(o.metallic, look_at.metallic, share);
        o.specular = lerp(o.specular, 0.0, share);
        o.specular_off = lerp(o.specular_off, 0.0, share);
#ifndef JAGE_TERRAIN_NO_MASKS
        o.occlusion = lerp(o.occlusion, look_at.occlusion, share);
#endif
    }
    o.relief = height;
}
#endif
