// The rain's wetness (manual 38): a film on whatever the rain reaches and puddles on level ground, read by every JAGE_WET form.
module wet;
import common;
import bindless;
import camera_rain;
import lighting;
import overhead;
import rain_rings;
import relief;
import weather_zone;
#if JAGE_BINDLESS_SLOTS
#define JAGE_BANK_DRY 1
#include "water_dry.slang"
#else
import water_dry;
#endif

static const float kWaterF0 = 0.02;            // water's reflectance at normal incidence
static const float kPoresHold = 0.55;          // the share of the light a soaked, porous surface turns back into itself
static const float kPuddleSmoothness = 0.97;
static const float kDampSmoothness = 0.5;       // soil that drew water up without a film on it
static const float kMud = 0.55;                 // the share of its soil's colour muddy water turns back
static const float kPuddleWave = 2.734375;     // metres of the coarse wave of the puddles' relief: 256 of them in the 700 m of gCamera.rain, 1024 of the fine

// what the rain left on a point: its film and the standing water over it, 0 to 1, and the slopes of rings too fine for the pixel
public struct WetSurface { public float film; public float puddle; public float variance; };

// The wet edge fades up a face and the old level fades in time (manual 37, "Wet banks").
float bank_film(float rise, float height, float4 marks, float2 place) {  // source: own, manual 37 "Wet banks"
    float2 phase = (place + gCamera.rain.yz) * (6.283185307 / 700.0);
    float uneven = sin(dot(phase, float2(513.0, 257.0))) * sin(dot(phase, float2(191.0, -367.0)));
    float top = height * (0.95 + 0.05 * uneven);
    float3 wet = 1.0 - smoothstep(0.03, top, rise - float3(0.0, marks.x, marks.z));
    return max(wet.x, max(wet.y * marks.y, wet.z * marks.w)) * smoothstep(-0.45, -0.05, rise);
}

float bank_face(float3 p, float4 a, float4 b, float4 c, float4 scale, float height, float4 marks, float2 place) {  // source: own, manual 37 "Wet banks"
    if (scale.w == 0.0) return 0.0;
    float2 d = p.xz - a.xz, u = b.xz - a.xz, v = c.xz - a.xz;
    float2 pair = float2(d.x * v.y - d.y * v.x, u.x * d.y - u.y * d.x) * scale.w;
    float3 weights = float3(1.0 - pair.x - pair.y, pair);
    float3 edge = weights * scale.xyz;
    float inside = smoothstep(-0.3, 0.0, min(edge.x, min(edge.y, edge.z)));
    if (inside <= 0.0) return 0.0;
    weights = max(weights, 0.0);
    weights /= weights.x + weights.y + weights.z;
    float2 level = a.yw * weights.x + b.yw * weights.y + c.yw * weights.z;
    return inside * bank_film(p.y - level.x, min(0.6, height + level.y), marks, place);
}

// The records following the probes share their stride and binding. A miss skips a whole reach.
float bank_at(float3 position) {  // source: own, manual 37 "Wet banks"
    float film = 0.0;
    for (uint i = 0u; i < gCamera.banks.y && film < 1.0;) {
        uint at = gCamera.banks.x + i;
#if JAGE_RECORD_TEXTURES
        ProbeData b = probe_record(at);
#else
        ProbeData b = gProbes[probe_inside(at)];
#endif
        float4 lo = b.box_min, hi = b.box_max, marks = b.position;
        bool sea = hi.w < 0.0;
        bool near = position.y >= lo.y - 0.45 && position.y <= hi.y + 0.6 + max(marks.x, marks.z);
        bool in_box = sea || (all(position.xz >= lo.xz - 0.3) && all(position.xz <= hi.xz + 0.3));
        i += near && in_box ? 1u : uint(max(hi.w, 1.0));
        if (!near || !in_box || hi.w > 0.0) continue;
        float3 p = position - lo.xyz;
        if (sea) {
            DryWords dry;
            dry.at = gCamera.bank_dry;
            dry.place = gCamera.bank_dry_place;
            if (!water_dry_at(dry, position, lo.y, false)) film = max(film, bank_film(p.y, lo.w, marks, position.xz));
        } else {
            film = max(film, bank_face(p, b.rotation, b.mip_scale_offset[0], b.mip_scale_offset[1], b.mip_scale_offset[2], lo.w, marks, position.xz));
            film = max(film, bank_face(p, b.mip_scale_offset[3], b.mip_scale_offset[4], b.mip_scale_offset[5], b.mip_scale_offset[6], lo.w, marks, position.xz));
        }
    }
    return film;
}

// the film and the share of level ground under water at a point: the world's, moved towards each zone's of its own by its weight
// source: own, manual 38 "Wetness"
float2 wet_level(float3 position) {
    float2 level = camera_wet(position);
    uint count = min(uint(gCamera.wet.w), kWeatherZones);
    float3 p = float3(position.x, position.y + gCamera.world_origin.y, position.z);
    for (uint i = 0u; i < count; ++i) {
        uint own = gCamera.zone_wet[i >> 2u][i & 3u];
        level = lerp(level, float2(float(own & 0xFFFFu), float(own >> 16u)) / 65535.0, zone_weight(gCamera.fog_zones[i], p));
    }
    return level;
}

// the red of a material's _PuddleMap, how low the ground lies there: 1 fills first, 0 never; -1 without one
// source: own, manual 38 "Wetness"
public float wet_authored(uint map, uint map_sampler, float2 uv) {
#if JAGE_BINDLESS_SLOTS
    return -1.0;
#else
    return sample_or(map, map_sampler, uv, -1.0).r;
#endif
}

// how much of a pixel stands under water where `share` of the level ground does; cracks (`occlusion` below 1) fill first
// source: own, manual 38 "Wetness"
float puddle_cover(float2 at, float footprint, float share, float occlusion, float authored) {
    if (authored >= 0.0) return smoothstep(0.0, 0.08, authored + share - 1.0);
    float2 p = at + gCamera.rain.yz;
    float near = saturate(2.0 - 4.0 * footprint / kPuddleWave);
    float relief = 0.0, resolved = 0.0;
    if (near > 0.0) {
        bool fine = gCamera.wet.z > 0.0;
        float coarse = (fine ? 4.9 : 5.66) * near;
        relief = coarse * relief_wave(p / kPuddleWave, uint2(255u, 255u), 11u).x;
        resolved = coarse * coarse;
        float close = fine ? 2.8 * saturate(2.0 - 16.0 * footprint / kPuddleWave) : 0.0;
        if (close > 0.0) {
            relief += close * relief_wave(p * (4.0 / kPuddleWave), uint2(1023u, 1023u), 12u).x;
            resolved += close * close;
        }
    }
    return relief_cover(share, relief + 2.0 * (1.0 - occlusion), resolved * kReliefNoise * kReliefNoise).x;
}

// whether an instance and its material take the rain: wet_surface's `takes`
// source: own, manual 38 "Wetness"
public float wet_takes(uint features) { return (features & kFeatureNoWet) != 0u ? 0.0 : 1.0; }
// whether puddles can stand on it: the ground they lie on keeps its place in the world
// source: own, manual 38 "Wetness"
public bool wet_ground(uint instance_flags, uint features) { return (instance_flags & kInstanceNoSnow) == 0u && (features & kFeatureNoPuddles) == 0u; }

// The rain on a surface before its lighting is set up. Water in the pores sends part of what they scatter back into them (Lekner and Dorf
// 1988), so it darkens and its colour deepens; `dx` and `dy` are the pixel's footprint in xz, `ground` false keeps puddles off.
public WetSurface wet_surface(inout float3 albedo, inout float smoothness, inout float3 normal, float metallic, float occlusion, float3 position, float3 vertex_normal, float2 dx, float2 dy, float authored, float takes, bool ground) {
    // source: own, manual 38 "Wetness"
    WetSurface w;
    w.film = 0.0; w.puddle = 0.0; w.variance = 0.0;
    float2 level = takes * wet_level(position);
    float bank = takes * bank_at(position);
    if (level.x + level.y + bank <= 0.0) return w;
    if (level.x + level.y > 0.0) level *= overhead_open_near(position, vertex_normal);
    // a wall takes half of what level ground does, a face turned from the fall none
    w.film = level.x * lerp(0.5, 1.0, saturate(vertex_normal.y)) * saturate(1.0 + 4.0 * dot(vertex_normal, overhead_up()));
    float share = ground ? level.y * smoothstep(0.97, 0.995, vertex_normal.y) : 0.0;
    if (share > 0.0) w.puddle = puddle_cover(position.xz, sqrt(length(dx) * length(dy)), share, occlusion, authored);
    w.film += (1.0 - w.film) * bank;
    wet_take(w, albedo, smoothness, normal, metallic, position, dx, dy);
    return w;
}
#ifdef JAGE_TERRAIN_RELIEF
// The same on the terrain's relief (manual 42): `low` how far a place lies under the level its hollow runs over at, `own` the water a patch
// brings, `held` how much of the relief stands there: past it the puddles are every other ground's; `soil` the mean colour. source: bablet2018, own, manual 38 "Wetness"
public WetSurface wet_relief_surface(inout float3 albedo, inout float smoothness, inout float3 normal, float metallic, float occlusion, float3 position, float3 vertex_normal, float2 dx, float2 dy, float low, float own, float held, float3 soil, float authored, float takes, bool ground) {
    own *= takes;
    WetSurface w;
    w.film = 0.0; w.puddle = 0.0; w.variance = 0.0;
    float bank = takes * bank_at(position);
    if (own + bank + gCamera.wet.x + gCamera.wet.y + gCamera.wet.w <= 0.0) return w;
    float2 level = takes * wet_level(position);
    if (level.x + level.y > 0.0) level *= overhead_open_near(position, vertex_normal);
    if (level.x + level.y + own + bank <= 0.0) return w;
    w.film = level.x * lerp(0.5, 1.0, saturate(vertex_normal.y)) * saturate(1.0 + 4.0 * dot(vertex_normal, overhead_up()));
    float share = ground ? level.y : 0.0, flat_share = share * smoothstep(0.97, 0.995, vertex_normal.y);
    if (flat_share > 0.0 && held < 1.0) w.puddle = puddle_cover(position.xz, sqrt(length(dx) * length(dy)), flat_share, occlusion, authored);
    // the ground's own word on where the rain gathers holds in a hollow too: what it keeps dry the rain does not fill
    float over = max(low + own, (authored < 0.0 ? low : min(low, authored)) + share) - 1.0;
    w.puddle = lerp(w.puddle, low > 0.0 && max(share, own) > 0.0 ? smoothstep(0.0, 0.08, over) : 0.0, held);
    // the ground draws the water up past its edge: shining close to it, only dark and damp further up
    if (own > 0.0) {
        float damp = held * own * smoothstep(-0.7, 0.0, over), soaked = kPoresHold * (1.0 - metallic) * damp * (1.0 - w.puddle);
        albedo *= (1.0 - soaked) / (1.0 - soaked * saturate(albedo));
        smoothness = max(smoothness, lerp(smoothness, kDampSmoothness, damp));
        // a film stays on what lies nearly level, it runs off a wall
        w.film = max(w.film, held * own * smoothstep(-0.07, 0.0, over) * smoothstep(0.6, 0.9, vertex_normal.y));
    }
    float3 dry = normal;
    w.film += (1.0 - w.film) * bank;
    wet_take(w, albedo, smoothness, normal, metallic, position, dx, dy);
    // muddy water hides the ground within a few centimetres and shows its soil's own colour
    float murk = held * w.puddle * (1.0 - exp2(-14.0 * max(over, 0.0)));
    albedo = lerp(albedo, soil * kMud, murk);
    // a pixel on the shore holds the ground's lobe and the water's: the spread between them widens the one it is lit with
    float3 apart = dry - float3(0.0, 1.0, 0.0);
    w.variance += w.puddle * (1.0 - w.puddle) * dot(apart, apart);
    return w;
}
#endif
// What a film and a puddle do to a surface: `w` holds how much of each
// source: bablet2018, own, manual 38 "Wetness"
void wet_take(inout WetSurface w, inout float3 albedo, inout float smoothness, inout float3 normal, float metallic, float3 position, float2 dx, float2 dy) {
    w.film = max(w.film, w.puddle);
    float held = kPoresHold * (1.0 - metallic) * lerp(w.film * (1.0 - 0.7 * smoothness), 1.0, w.puddle);
    albedo *= (1.0 - held) / (1.0 - held * saturate(albedo));
    smoothness = lerp(smoothness, max(smoothness, min(0.25 + 1.6 * smoothness, 0.9)), w.film);
    if (w.puddle > 0.0) {
        RainRings rings = rain_rings(float3(0.0, 1.0, 0.0), position, position.xz, dx, dy, gCamera.wet.z <= 0.0);
        normal = normalize(lerp(normal, rings.normal, w.puddle));
        smoothness = lerp(smoothness, kPuddleSmoothness, w.puddle);
        w.variance = rings.variance * w.puddle;
    }
}
// The same on the surface that is set up, its occlusion read: a puddle's mirror lies over the ground's cracks and reflects as water does.
// source: tokuyoshi2021, own, manual 38 "Wetness"
public void wet_over(inout Surface s, WetSurface w) {
    s.specular = lerp(s.specular, min(s.specular, float3(kWaterF0, kWaterF0, kWaterF0)), w.puddle * (1.0 - s.metallic));
    s.occlusion = lerp(s.occlusion, 1.0, w.puddle);
    if (s.screen_ao != 0u) s.specular_ao = lerp(s.specular_ao, 1.0, w.puddle);
    if (w.variance > 0.0) {
        s.roughness2 += 2.0 * w.variance;
        s.roughness = sqrt(s.roughness2);
        s.perceptual_roughness = sqrt(s.roughness);
    }
}
