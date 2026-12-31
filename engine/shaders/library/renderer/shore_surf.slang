// source: own, manual 37 "Shore surf"
// Shore surf (manual 37, "Shore surf"): a wave train running up the beach, its breaking band, the swash and the wet sand.
module shore_surf;
import bindless;
import common;
__exported import shore_profile;
#include "bindless_ops.slang"

// metres a repeat of the foam texture spans: the foam on the water, and the foam stranded on the sand, turned off the first
public static const float kFoamTile = 3.0;
static const float kFoamTileStranded = 4.3;
// the metres one of its two layers drifts before the other takes over
static const float kFoamStride = 0.6;

// The foam texture (manual 37, "Shore surf"): r the lace, g the bubbles, b and a the ripples' slope; `dx` and `dy` a pixel's step in xz
public struct ShoreFoam { public uint texture; public uint sampler; public float2 dx; public float2 dy; };
// the width an anisotropic read of the texture blurs over: the pixel's span across the view, or a quarter of its span along it
public float shore_foam_blur(float footprint, float2 dx, float2 dy) { return max(footprint, sqrt(max(dot(dx, dx), dot(dy, dy))) / 4.0); }
public ShoreFoam shore_foam(float2 dx, float2 dy) {
    ShoreFoam t;
    t.texture = gCamera.surf_header.w;
    t.sampler = (gCamera.surf_header.z >> 4u) & 0x1FFFu;
    t.dx = dx;
    t.dy = dy;
    return t;
}
// the same through the sampler without anisotropy, for the water: one probe a read, the mip level of the pixel's longer span
public ShoreFoam shore_foam_flat(float2 dx, float2 dy) {
    ShoreFoam t = shore_foam(dx, dy);
    t.sampler = (gCamera.surf_header.z >> 17u) & 0x1FFFu;
    return t;
}
// one read at `xz` metres from the render origin along the phase frame's axes, `tile` metres a repeat: whole repeats stay out
public float4 shore_foam_read(ShoreFoam t, float2 xz, float tile) {
    return sample_bindless_grad(t.texture, t.sampler, xz / tile + frac(gCamera.surf_place.xy / tile), t.dx / tile, t.dy / tile);
}
// the texture's offset in metres for a wave, a crest or a layer's turn: each its own stretch of it
public float2 shore_foam_place(uint n) { return float2(surf_hash(n * 2u + 5u), surf_hash(n * 2u + 6u)) * 16.0; }
// a footprint drawn out `streak` metres along `way`: the anisotropic read blurs the foam into streaks along the flow
public ShoreFoam shore_foam_streaked(ShoreFoam t, float2 way, float streak) {
    float along_x = dot(t.dx, way), along_y = dot(t.dy, way);
    if (abs(along_x) > abs(along_y)) t.dx += way * (along_x < 0.0 ? -streak : streak);
    else t.dy += way * (along_y < 0.0 ? -streak : streak);
    return t;
}
// the same on a lattice turned 37 degrees, so its repeats do not line up with the first's
public float2 shore_foam_turn(float2 v) { return float2(0.8 * v.x - 0.6 * v.y, 0.6 * v.x + 0.8 * v.y); }
public float4 shore_foam_read_turned(ShoreFoam t, float2 xz, float tile) {
    return sample_bindless_grad(t.texture, t.sampler, shore_foam_turn(xz) / tile + frac(shore_foam_turn(gCamera.surf_place.xy) / tile), shore_foam_turn(t.dx) / tile, shore_foam_turn(t.dy) / tile);
}
// the share the foam of a read covers at a density: its walls thicken into a closed cover, frothed by the bubbles up close, their
// edge as soft as the read's `blur` in metres is wide
float shore_foam_walls(float4 foam, float density, float blur) {
    float soft = 0.22 + min(4.0 * blur, 0.6);
    return saturate((foam.r + (foam.g - 0.5) * 0.3 * (1.0 - smoothstep(0.005, 0.03, blur)) + density * (1.0 + soft) - 1.0) / soft);
}
// on the ground: a read that blurs over more than a wall takes the density, and ground without foam stays bare whatever the lace holds
public float shore_foam_cover(float4 foam, float density, float blur) {
    return lerp(shore_foam_walls(foam, density, blur) * smoothstep(0.0, 0.06, density), saturate(density), smoothstep(0.03, 0.2, blur));
}
// on the water, seen flat and far: the tile, then the tile four times as wide as its walls blur, then the density
public float shore_foam_on_water(ShoreFoam t, float2 xz, float density, float blur) {
    float wide = smoothstep(0.02, 0.1, blur), far = smoothstep(0.08, 0.4, blur);
    float near = wide < 1.0 ? shore_foam_walls(shore_foam_read(t, xz, kFoamTile), density, blur) : 0.0;
    float mid = wide > 0.0 && far < 1.0 ? shore_foam_walls(shore_foam_read(t, xz, 4.0 * kFoamTile), density, 0.25 * blur) : 0.0;
    return lerp(lerp(near, mid, wide), saturate(density), far);
}

// A ground surface's swash from the camera's shore field: wet sand and sheen, the film and its depth as a share, foam and bubbles,
// the share of the sand's light the film lets through, the wet tint, the level blend, the tilt, the metres the sand shifts by refraction
public struct ShoreWet { public float wet; public float sheen; public float sheet; public float depth; public float foam; public float bubbles; public float through; public float tint; public float level; public float gloss; public float2 ripple; public float2 shift; };
public ShoreWet shore_none() {
    ShoreWet o;
    o.wet = 0.0; o.sheen = 0.0; o.sheet = 0.0; o.depth = 0.0; o.foam = 0.0; o.bubbles = 1.0; o.through = 1.0; o.tint = 0.0; o.level = 0.0; o.gloss = 0.0;
    o.ripple = float2(0.0, 0.0); o.shift = float2(0.0, 0.0);
    return o;
}
// `footprint` metres a pixel spans, `dx` and `dy` the position's step in xz from pixel to pixel
public ShoreWet shore_wet_at(float3 position, float3 normal, float footprint, float2 dx, float2 dy) {
    ShoreWet o = shore_none();
    if (gCamera.surf_header.x == 0u) return o;
    // ground over the swash's cap or deeper than the sheet reaches reads no field
    float rise = position.y - gCamera.surf_body.x;
    if (rise > max(2.0 * gCamera.surf_body.y, 1.0) + 1.6 || rise < -2.0) return o;
    float4 rect = gCamera.surf_ground;
    ShoreField f = shore_field_at(gCamera.surf_header.x, rect, position.xz);
    // only the ground the field holds: not a face over or under it, not a steep one
    float slope = sqrt(max(1.0 - normal.y * normal.y, 0.0)) / max(normal.y, 0.05);
    float on = f.inside * (1.0 - smoothstep(0.25, 0.6, abs(position.y - gCamera.surf_body.x - f.height) - rect.w * slope)) * smoothstep(0.45, 0.7, normal.y);
    SurfParams p;
    p.a = float4(gCamera.surf_body.yzw, gCamera.surf_shape.x);
    p.b = gCamera.surf_shape.yz;
    p.look = surf_look(uint(gCamera.surf_shape.w));
    p.exposure = f.exposure;
    // where next to none of the swell arrives the ground stays as it is without surf
    on *= smoothstep(0.0, 0.1, f.exposure);
    // rock keeps its foot in the wash alone, and the wet bed ends softly under the water instead of at a depth
    float head = max(0.06, p.a.x), rock = 1.0 - smoothstep(0.70, 0.92, normal.y);
    on *= (1.0 - lerp(smoothstep(1.2, 2.0, -rise), smoothstep(0.25, 1.7, -rise), p.look.y)) * (1.0 - p.look.y * rock * smoothstep(0.15 * head, 0.55 * head, rise));
    if (on <= 0.0) return o;
    // the waves, the noises and the foam lie in the wave phase frame, so they stay put when the scene's origin moves
    float2 at = surf_turned(gCamera.surf_phase, position.xz), up = surf_turned(gCamera.surf_phase, f.up), world = at + gCamera.surf_place.xy;
    ClockCycles clock = clock_cycles(gCamera.surf_clock, p.a.z / p.a.y);
    float alongshore = surf_alongshore(world, clock, p.look.x);
    // the front's lobes, some 4 m wide; they and a finer noise break up the drying sand's edge
    float2 lobes = float2(surf_noise(world * 0.45, 5u), surf_noise(world * 5.0 + 3.3, 9u));
    // A pixel on a bank can cover more of the climb than of the horizontal run.
    float2 climb = float2(dot(normal.xz, dx), dot(normal.xz, dy)) / max(normal.y, 0.45);
    float edge = max(footprint, length(climb) * p.b.x / max(2.0 * p.a.x, 1.0));
    // Resolve a reverse slope smaller than the cells of the shore field.
    float drain = f.drain * (1.0 - smoothstep(0.0, 0.04, dot(normal.xz, f.up)));
    SurfShore s = surf_shore(p, f.distance, rise, drain, 1.0 - smoothstep(1.5, 2.0, -rise), world, clock, alongshore, (gCamera.surf_header.z & 1u) != 0u, edge, lobes.x);
    // ground the still water covers takes the band's whitewater for its first metres, where the water over it thins out to nothing
    if (f.distance < 0.0 && f.distance > -2.0) s.foam = max(s.foam, surf_water_foam(p, -f.distance, clock, alongshore) * (1.0 - smoothstep(0.5, 2.0, -f.distance)));
    float beach = smoothstep(0.76, 0.95, normal.y);
    s.foam *= lerp(1.0, lerp(0.22, 1.0, beach), p.look.y);
    s.stranded *= lerp(1.0, beach, p.look.y);
    ShoreFoam tex = shore_foam(surf_turned(gCamera.surf_phase, dx), surf_turned(gCamera.surf_phase, dy));
    float blur = shore_foam_blur(footprint, dx, dy);
    // the sheet's foam in two layers half a stride apart: each drifts a stride along the flow and fades out as the other fades in
    float way = s.carry / kFoamStride, turn = floor(way), part = way - turn;
    float turn2 = floor(way + 0.5), part2 = way + 0.5 - turn2;
    ShoreFoam streaked = shore_foam_streaked(tex, up, s.streak);
    float4 first = shore_foam_read(streaked, at - up * ((part - 0.5) * kFoamStride) + shore_foam_place(uint(int(turn)) * 2u), kFoamTile);
    float4 second = shore_foam_read(streaked, at - up * ((part2 - 0.5) * kFoamStride) + shore_foam_place(uint(int(turn2)) * 2u + 1u), kFoamTile);
    float share = abs(2.0 * part - 1.0);
    float4 carried = lerp(first, second, share);
    // the foam stranded on the sand, each wave's own
    float4 stranded = shore_foam_read_turned(tex, at + shore_foam_place(s.wave + 4096u), kFoamTileStranded);
    o.sheet = s.sheet * on;
    o.depth = s.depth;
    o.foam = max(lerp(shore_foam_cover(first, s.foam, blur), shore_foam_cover(second, s.foam, blur), share), shore_foam_cover(stranded, s.stranded, blur)) * on;
    o.bubbles = 0.7 + 0.22 * lerp(carried.g, 0.5, smoothstep(0.02, 0.1, blur)) + 0.08 * carried.r;
    // the sand dries in patches: where the lobes' noise is high it is dry first
    o.wet = max(smoothstep(0.0, 0.6, s.wet - 0.5 * (0.6 * lobes.x + 0.4 * lobes.y) * (1.0 - s.wet)), s.sheet) * on;
    o.gloss = p.look.z * o.wet;
    o.sheen = s.sheen * on * (1.0 - p.look.z * (0.28 - 0.28 * lobes.x));
    // the film where no foam covers it: ripples riding with the sheet and standing ones, the sand's shift; water lies level
    float film = o.sheet * (1.0 - o.foam);
    float2 standing = stranded.ba - 0.5;
    o.ripple = ((carried.ba - 0.5) * 0.08 + float2(0.8 * standing.x + 0.6 * standing.y, 0.8 * standing.y - 0.6 * standing.x) * 0.05) * film;
#if !JAGE_PROFILE_LOW
    // fine ripples run down the draining film; from afar their even spacing would show as stripes
    float close = p.look.z * (1.0 - smoothstep(0.02, 0.08, blur));
    if (close > 0.0) {
        float flow = 6.283185307 * clock.fraction;
        float2 fine = float2(sin(dot(world, float2(4.1, 6.2)) + flow * 3.0 + lobes.x * 4.0), sin(dot(world, float2(-7.3, 3.1)) - flow * 2.0 + lobes.x * 5.0));
        o.ripple += fine * close * (0.012 * film + 0.026 * o.sheen * (1.0 - o.foam));
    }
#endif
    o.shift = o.ripple * (0.2 + 1.8 * o.depth);
    // the foam's body is lumpy
    o.ripple += (carried.ba - 0.5) * 0.35 * o.foam;
    o.ripple = surf_turned_back(gCamera.surf_phase, o.ripple);
    o.shift = surf_turned_back(gCamera.surf_phase, o.shift);
    o.level = max(film * (1.0 - p.look.z * (0.32 - 0.32 * s.depth)), o.sheen * (1.0 - o.foam));
    // at grazing angles the film mirrors the sky and lets less of the sand through
    float3 view = gCamera.projection[3][3] > 0.5 ? gCamera.view[2].xyz : normalize(gCamera.position.xyz - position);
    float graze = 1.0 - saturate(dot(normal, view));
    float graze2 = graze * graze;
    // The lit film already reflects the sky. Fade the extra darkening into a thin wet tint at contact.
    float contact = smoothstep(0.22, 0.65, graze) * smoothstep(-0.6, 0.0, f.distance);
    // under the still water the sea itself mirrors the sky: dimmed for a film too, a bed a trough bares shows as a black seam
    float ashore = lerp(1.0, smoothstep(-0.1, 0.1, f.distance), p.look.y);
    o.through = 1.0 - o.level * (0.02 + ashore * (1.0 - contact) * 0.98 * graze2 * graze2 * graze);
    o.tint = lerp(1.0, 0.16 + 0.18 * o.depth * o.sheet, contact * o.sheet);
    return o;
}

// the swash reaches the surface: the frame elsewhere keeps its bits
public bool shore_touches(ShoreWet w) { return w.wet > 0.0 || w.sheen > 0.0 || w.foam > 0.0; }
// a terrain surface graph's fragment: the swash found where its layers are read, taken again where its surface is lit
static ShoreWet gShoreKept;
public void shore_keep(ShoreWet w) { gShoreKept = w; }
public ShoreWet shore_kept() { return gShoreKept; }
// wet sand darker and warmer, under the film tinted by its depth and dimmed by what the film mirrors, the foam white
public float3 shore_albedo(float3 albedo, ShoreWet w) {
    float3 sand = albedo * lerp(float3(1.0, 1.0, 1.0), float3(0.74, 0.7, 0.64), w.wet);
    sand *= lerp(float3(1.0, 1.0, 1.0), float3(0.72, 0.93, 0.96), w.depth * w.sheet) * w.through;
    sand = lerp(albedo, sand, w.tint);
    return lerp(sand, float3(0.9, 0.92, 0.93) * w.bubbles, w.foam);
}
// The fixed sheen and the passing film reflect the sky. Foam stays rough.
public float shore_smoothness(float smoothness, ShoreWet w) { return lerp(lerp(lerp(lerp(smoothness, max(smoothness, 0.5), w.gloss), 0.88, w.sheen), 0.94, w.sheet), 0.25, w.foam); }
// the film and the fixed sheen lie level over the sand's own relief, tilted by the ripples
public float3 shore_normal(float3 n, ShoreWet w) { return normalize(lerp(n, float3(0.0, 1.0, 0.0), w.level) + float3(w.ripple.x, 0.0, w.ripple.y)); }
