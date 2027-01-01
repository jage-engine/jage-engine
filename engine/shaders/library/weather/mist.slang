// The mist (manual 38): maps from above, the volume a haze is read from, a body of fog's march and history, the composite.
// source: own, manual 38 "Mist"
#include "camera_depth.slang"
#if !JAGE_BINDLESS_SLOTS  // a texture slots device draws no mist
import bindless;
import sky_clouds;
import aerial;
import jage_shafts;
import weather_zone;
import bindless_volume;
import common;
import terrain_sample;
#include "bindless_ops.slang"

static const uint kMistWaters = 16u;
static const uint kMistSources = 16u;

struct MistWater {
    float4 place;         // xy the box's centre in x and z, zw its half edges
    float4 level;         // xy the box's x axis in x and z, z the surface's height, w 1 where it spans the whole world
};

// A place that gives off mist: a fall's spray, a geyser, a breath (renderer::AirSource).
struct MistSource {
    float4 place;         // xyz where it leaves, w the radius there
    float4 flow;          // xyz the way it goes, w how far
    float4 body;          // x its extinction at the mouth over a full bank's, y the metres it has gone, z what the radius gains per metre
};

struct MistParams {
    float4 camera;        // xyz the camera's position in the world, w the near plane
    float4 right;         // xyz the camera's right times tan(fov / 2) times the aspect, w the far plane
    float4 up;            // xyz the camera's up times tan(fov / 2), w the samples a pixel
    float4 forward;       // xyz the camera's forward
    float4 sun_dir;       // xyz towards the light
    float4 sun_irradiance;  // rgb its irradiance above the fog in display units
    float4 ambient_top;   // rgb the sky above in display units
    float4 ambient_low;   // rgb the sky near the horizon and the ground's bounce
    float4 sky_sun;       // xyz the sky-view table's sun, w its horizon below 0 in radians
    float4 air;           // rgb Rayleigh's extinction at sea level, a the aerosol's, per metre
    float4 air_heights;   // xy their scale heights, z the debug view
    float4 fog_layer;     // x the fog layer's extinction at sea level, y its scale height
    float4 target;        // xy the volume's froxels across and down
    float4 map;           // xy the map's corner in x and z, z 1 / its edge in metres
    float4 map_size;      // x texels along an edge, y a texel's metres, z a step over its distance, w a step's share of the mist's height
    float4 origin;        // xyz the render origin, w the height of a Flat world's origin over its zero
    float4 shape;         // x extinction per metre in a full bank, y height, z start above the ground, w gather
    float4 patches;       // x patches, y patch size, z how softly the top ends, w strength
    float4 drift;         // xy the banks' drift, zw the detail's, in metres, from a place the seed picks
    float4 march;         // x steps, y the march's far end, z the detail's rise in metres, w the waters' count
    uint4 noise;          // x the banks' tile, y the detail's, z their sampler (linear, repeat), w the bodies' map plus 1, 0 none
    float4x4 prev_view_projection;
    float4x4 projection;
    float4 levels;        // x the sun's first shadow level, y 1 where the frame has them, z an exposed value in the units of the light here
    float4 history;       // xyz where a point of this frame stood in the last one's world, w 1 with a history
    float4 frame;         // x the jitter's offset, y march texels per pixel, z the samples a pixel averages at most less 1, w 1 with a history
    float4 sample;        // xy the pixel of each texel's block the march samples this frame, zw 1 / the frame's width and height
    float4 shafts, shafts_grid;
    uint4 shafts_volume;
    float4 sun_share;
    float4 zones;         // x the weather zones' count, y the medium outside them
    WeatherZoneRecord zone[kWeatherZones];
    MistWater water[kMistWaters];
    float4 zone_mist[kWeatherZones];  // x a zone's strength, y its patches, z their size
    float4 sources;       // x the sources' count
    MistSource source[kMistSources];
};
ConstantBuffer<MistParams> gMist;

struct MistPush {
    uint depth;           // the scene's linear depth, full resolution
    uint mist;            // the march's mist; the composite reads the accumulated one
    uint mist_depth;      // the march's scene depth and mean distance per texel
    uint sampler;         // point, clamp
    uint sky_view;        // the sky-view table
    uint linear_sampler;  // linear, clamp
    uint history;
    uint history_aux;
    float exposure;
    uint water;           // the water's nearest surface, linear view depth
    uint water_side;      // 0 no water pass; 1 before the water; 2 the composite after it
    uint map;             // the map a pass reads; the terrain sample block of the ground's pass
    uint volume;          // the volume the composite reads the haze from plus 1, 0: all of it is in `mist`
    uint media;           // what a pass draws: 1 the mist, 2 the sources' mist
    uint2 unused;         // whole rows of 16 bytes
};
ConstantBuffer<MistPush> gPush;

struct FullOut { float4 position : SV_Position; };
[shader("vertex")]
FullOut vsMain(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

// The map from above

float2 map_world(float2 texel) { return gMist.map.xy + texel * gMist.map_size.y; }

// the still water over a point: its surface, or `none` where there is no water
float water_level(float2 xz, float none) {
    float level = none;
    uint count = min(uint(gMist.march.w), kMistWaters);
    for (uint i = 0u; i < count; ++i) {
        MistWater w = gMist.water[i];
        float2 v = xz - w.place.xy;
        float2 at = float2(dot(v, w.level.xy), dot(v, float2(-w.level.y, w.level.x)));
        if (w.level.w > 0.5 || all(abs(at) <= w.place.zw)) level = max(level, w.level.z);
    }
    return level;
}

static const float kUnknownLand = 700.0;  // m beyond the terrain's edge over which the mist ends: no height is known out there

// x the ground or the water over it, y the share of the mist the place may have, 2 on water
[shader("fragment")]
float2 fsGround(FullOut i) : SV_Target0 {
    float2 xz = map_world(i.position.xy);
    float ground = -gMist.origin.w, known = 1.0;
    // beyond the terrain the land goes on as at its edge for a while, and a hole takes the ground beside it
    float2 wanted = xz - gMist.origin.xz, at = terrain_sample_inside(gPush.map, wanted);
    known = 1.0 - smoothstep(0.0, kUnknownLand, length(wanted - at));
    TerrainSampleSite site = terrain_sample_locate(gPush.map, float3(at.x, 0.0, at.y));
    for (uint k = 0u; k < 4u && site.source == 0u && gPush.map != 0u; ++k) {
        float2 beside = float2((k & 1u) != 0u ? 1.0 : -1.0, (k & 2u) != 0u ? 1.0 : -1.0) * gMist.map_size.y;
        site = terrain_sample_locate(gPush.map, float3(at.x + beside.x, 0.0, at.y + beside.y));
    }
    if (site.source != 0u) ground = site.height + gMist.origin.y;
    float level = water_level(xz, -1e9);
    return float2(max(ground, level), level > ground ? 2.0 : known);
}

// What the maps' heights, half floats and exact near 0 alone, are relative to: the lowest ground around the camera, at places that stay
// in the world. It stands in the maps' corner, which no ray reaches.
static const float kReferenceStep = 32.0;  // m
static const int kReferenceTexels = 16;    // between two places
float reference_height(BindlessTexture2D ground) {
    int last = int(gMist.map_size.x) - 1, half_way = int(gMist.map_size.x) / 2;
    int2 origin = int2(round(gMist.map.xy / gMist.map_size.y)) + half_way;  // texels in the world
    int2 first = (origin & ~(kReferenceTexels - 1)) - origin + half_way;
    float low = 1e9;
    for (int k = 0; k < 49; ++k) low = min(low, ground.Load(int3(clamp(first + kReferenceTexels * (int2(k % 7, k / 7) - 3), int2(0, 0), int2(last, last)), 0)).r);
    return floor(low / kReferenceStep) * kReferenceStep;
}
static float gReference = 0.0;  // set before a column is read
void read_reference() { gReference = bindless_load(gPush.map, int3(0, 0, 0)).a; }

// The fog's level: the least height of the ground around a place, each neighbour's raised by a penalty that grows with its distance.
// The penalty is a sum over the two axes, so two passes find it; it keeps the level smooth where low ground comes into reach.
static const int kLevelReach = 60;        // texels to each side
static const float kLevelWide = 1000.0;   // m at which a neighbour counts kLevelPull higher than it is
static const float kLevelPull = 40.0;
static const float kLevelFall = 6.0;      // m over which the least height is softened
float level_penalty(int k) {
    float d = float(k) * gMist.map_size.y / kLevelWide;
    return kLevelPull * d * d * d * d;
}
float least_around(BindlessTexture2D heights, int2 at, int2 axis) {
    int2 last = int2(int(gMist.map_size.x) - 1, int(gMist.map_size.x) - 1);
    float low = 1e9, sum = 0.0, whole = 0.0;
    for (int k = -kLevelReach; k <= kLevelReach; ++k) low = min(low, heights.Load(int3(clamp(at + axis * k, int2(0, 0), last), 0)).r + level_penalty(k));
    for (int k = -kLevelReach; k <= kLevelReach; ++k) {
        float more = level_penalty(k);
        sum += exp((low - more - heights.Load(int3(clamp(at + axis * k, int2(0, 0), last), 0)).r) / kLevelFall);
        whole += exp(-more / kLevelFall);
    }
    return low - kLevelFall * log(sum / whole);
}
// How near the water is: 1 over it, 0 on land, with a soft way between them; two passes find it like the level.
static const int kShoreReach = 7;         // texels to each side
static const float kOverLand = 0.6;       // the fog's density on land over that on the water
float water_around(BindlessTexture2D map, int2 at, int2 axis, bool ground) {
    int2 last = int2(int(gMist.map_size.x) - 1, int(gMist.map_size.x) - 1);
    float sum = 0.0, whole = 0.0;
    for (int k = -kShoreReach; k <= kShoreReach; ++k) {
        float u = float(k) / float(kShoreReach + 1), w = (1.0 - u * u) * (1.0 - u * u);
        float4 there = map.Load(int3(clamp(at + axis * k, int2(0, 0), last), 0));
        sum += w * (ground ? saturate(there.g - 1.0) : there.a);
        whole += w;
    }
    return sum / whole;
}
// x the level along x, y the mist's share, z the ground, w the water along x; the corner's w the reference
[shader("fragment")]
float4 fsPool(FullOut i) : SV_Target0 {
    int2 at = int2(i.position.xy);
    BindlessTexture2D ground = bindless_texture_ref(gPush.map);
    float2 own = ground.Load(int3(at, 0)).rg;
    float low = reference_height(ground);
    return float4(least_around(ground, at, int2(1, 0)) - low, min(own.g, 1.0), own.r - low, all(at == int2(0, 0)) ? low : water_around(ground, at, int2(1, 0), true));
}

// x the ground, y the fog's level, z the height below which the terrain shadows the light, w the mist's share there; the corner's w the reference
[shader("fragment")]
float4 fsMap(FullOut i) : SV_Target0 {
    int2 at = int2(i.position.xy);
    BindlessTexture2D pools = bindless_texture_ref(gPush.map);
    float4 own = pools.Load(int3(at, 0));
    float ground = own.b;
    // the light's path over the terrain: the highest rise it has to clear before it comes down to this texel
    float shade = -1e4;
    float2 along = gMist.sun_dir.xz;
    float level = length(along), rise = gMist.sun_dir.y / max(level, 1e-4);
    if (level > 1e-3) {
        along /= level;
        float d = 1.5;
        for (int k = 0; k < 40; ++k) {
            float2 q = (i.position.xy + along * d) / gMist.map_size.x;
            if (any(q < 0.0) || any(q > 1.0)) break;
            float h = sample_bindless_level(gPush.map, gPush.linear_sampler, q, 0.0).b;
            shade = max(shade, h - d * gMist.map_size.y * rise);
            d *= 1.13;
        }
    }
    return float4(ground, least_around(pools, at, int2(0, 1)), shade, all(at == int2(0, 0)) ? own.a : own.g * lerp(kOverLand, 1.0, water_around(pools, at, int2(0, 1), false)));
}

// The density: one function for the march, the volume and the light through a bank

// 0 a haze that thins out over its height, 1 a fog with a level
float mist_level() { return 1.0 - gMist.patches.z; }
struct MistColumn {
    float base;           // the fog's level: the low ground's height around the place
    float ground;
    float shade;
    float share;          // of the mist, 0 to 1
};
MistColumn mist_column(float2 xz) {
    float2 uv = (xz - gMist.map.xy) * gMist.map.z;
    float4 m = sample_bindless_level(gPush.map, gPush.linear_sampler, uv, 0.0);
    m.xyz += gReference;
    MistColumn c;
    c.ground = m.x;
    c.base = lerp(m.x, m.y, gMist.shape.w) + gMist.shape.z;
    c.shade = m.z;
    c.share = m.w;
    return c;
}
// the most the mist rises over its level
float mist_rise() { return gMist.shape.y * lerp(2.6, 1.5, mist_level()); }

static const float kBankCells = 16.0, kDetailCells = 8.0;  // the cells of the first octave along each tile; mirror mist.cpp

// the detail at a point in cells of its first octave, `lod` its octaves, 1 to 4
float detail_at(float3 cells, float lod) {
    float4 n = sample_bindless_3d_level(gMist.noise.y, gMist.noise.z, cells / kDetailCells, 0.0);
    return lod < 2.0 ? lerp(n.x, n.y, max(lod - 1.0, 0.0)) : lod < 3.0 ? lerp(n.y, n.z, lod - 2.0) : lerp(n.z, n.w, min(lod - 3.0, 1.0));
}

// The fog over a place: one body whose density falls off over its top without an end.
struct Body {
    float top;            // where it has fallen to a half
    float soft;           // m over which it falls by e above that
    float thick;          // its density there
    float torn, water, own;  // how far a dissolving fog has drawn back to the water, how near that is, the place's own value
    float lean;           // how fast its top rises towards the light
};
float bank_at(float2 xz, float size) { return sample_bindless_level(gMist.noise.x, gMist.noise.z, (xz + gMist.drift.xy) / (size * kBankCells), 0.0).r; }
// `weather`: y the patches, z their size
Body body_at(float2 xz, MistColumn c, float3 weather) {
    float height = gMist.shape.y, size = weather.z;
    float broad = bank_at(xz, 3.6 * size), mid = bank_at(xz + float2(5200.0, -3100.0), 1.2 * size), other = bank_at(xz + float2(-9100.0, 2700.0), 3.6 * size);
    Body b;
    float level = mist_level();
    b.top = c.base + height * (lerp(0.15, 0.36, level) + 0.24 * (broad - 0.5) + lerp(0.05, 0.2, level) * (mid - 0.5));
    b.soft = lerp(0.3, 0.155, level) * height;
    // thinner where it stands higher: seen from above the fog is as deep everywhere
    float even = 0.36 * height / max(b.top - c.base, 0.1 * height), haze = (1.0 + exp(-0.5)) * (1.0 + 0.3 * (mid - 0.5));
    b.thick = (1.0 + 0.1 * (other - 0.5) + 0.05 * (mid - 0.5)) * lerp(haze, even, level);
    b.torn = weather.y;
    b.water = saturate((c.share - kOverLand) / (1.0 - kOverLand));
    b.own = weather.y > 0.0 ? bank_at(xz + float2(1700.0, 8800.0), 0.85 * size) : 0.5;
    b.lean = 0.0;
    return b;
}
float lean_at(float2 xz, float3 weather) {
    float2 to = 70.0 * gMist.sun_dir.xz / max(length(gMist.sun_dir.xz), 1e-3);
    return (body_at(xz + to, mist_column(xz + to), weather).top - body_at(xz - to, mist_column(xz - to), weather).top) / 140.0;
}
// x the top, y the density, z the place's own value, w the lean of the world's body
[shader("fragment")]
float4 fsBody(FullOut i) : SV_Target0 {
    read_reference();
    float2 xz = map_world(i.position.xy);
    float3 weather = float3(1.0, gMist.patches.xy);
    Body b = body_at(xz, mist_column(xz), weather);
    return float4(b.top - gReference, b.thick, b.own, lean_at(xz, weather));
}
// the world's body over a place; patches smaller than the map's texels resolve are worked out there
Body world_body(float2 xz, MistColumn c) {
    if (gMist.noise.w == 0u) {
        Body own = body_at(xz, c, float3(1.0, gMist.patches.xy));
        own.lean = lean_at(xz, float3(1.0, gMist.patches.xy));
        return own;
    }
    float4 m = sample_bindless_level(gMist.noise.w - 1u, gPush.linear_sampler, (xz - gMist.map.xy) * gMist.map.z, 0.0);
    Body b;
    b.top = m.x + gReference;
    b.soft = lerp(0.3, 0.155, mist_level()) * gMist.shape.y;
    b.thick = m.y;
    b.torn = gMist.patches.x;
    b.water = saturate((c.share - kOverLand) / (1.0 - kOverLand));
    b.own = m.z;
    b.lean = m.w;
    return b;
}
float body_cover(Body b, float detail) { return b.torn <= 0.0 ? 1.0 : lerp(1.0, smoothstep(0.25, 0.85, b.water + 0.55 * (b.own - 0.5) + 0.35 * detail), b.torn); }
float softplus(float u) { return max(u, 0.0) + log(1.0 + exp(-abs(u))); }
// how much of the fog stands above a height, in metres of its full density
float body_above(Body b, float y) { return b.thick * body_cover(b, 0.0) * b.soft * softplus((b.top - y) / b.soft); }
// the mean share of its density between two heights, `lift` its top's in units of its softness
float body_between(Body b, float y0, float y1, float lift) {
    float u0 = (b.top - y0) / b.soft + lift, u1 = (b.top - y1) / b.soft + lift;
    if (abs(u0 - u1) < 0.05) return 1.0 / (1.0 + exp(-0.5 * (u0 + u1)));
    return (softplus(u0) - softplus(u1)) / (u0 - u1);
}

// over the heights y.x to y.y of a step around p
float mist_banks(float3 p, float2 y, Body b, float3 weather, float lod) {
    float level = mist_level(), detail = 0.0;
    if (level > 0.0) {
        float3 moved = float3(p.x + gMist.drift.z, p.y * 1.7 - gMist.march.z, p.z + gMist.drift.w);
        detail = detail_at(moved / (0.33 * weather.z), lod) - 0.5;
    }
    return weather.x * b.thick * (1.0 - 0.5 * level * detail) * body_cover(b, detail) * body_between(b, y.x, y.y, 2.2 * level * detail);
}

// The sources a ray comes near, a bit each: set before the ray's density is read.
static uint gSources = 0u;
// xyz the middle of a source's plume, w the radius of a sphere around it
float4 source_ball(MistSource s) { return float4(s.place.xyz + s.flow.xyz * (0.5 * s.flow.w), 0.5 * s.flow.w + s.place.w + s.body.z * s.flow.w); }
uint sources_near(float3 from, float3 ray, float end) {
    uint mask = 0u, count = min(uint(gMist.sources.x), kMistSources);
    for (uint i = 0u; i < count; ++i) {
        float4 ball = source_ball(gMist.source[i]);
        float3 d = ball.xyz - from;
        float along = clamp(dot(d, ray), 0.0, end);
        float3 off = d - ray * along;
        if (dot(off, off) < ball.w * ball.w) mask |= 1u << i;
    }
    return mask;
}
// x the metres along the ray to the nearest of its sources, 0 inside one, y the finest of those it stands in
float2 source_ahead(float3 p, float3 ray) {
    float2 found = float2(1e9, 1e9);
    for (uint i = 0u; i < kMistSources; ++i) {
        if ((gSources & (1u << i)) == 0u) continue;
        float4 ball = source_ball(gMist.source[i]);
        float3 d = ball.xyz - p;
        float along = dot(d, ray), inside = ball.w * ball.w - (dot(d, d) - along * along);
        if (inside <= 0.0) continue;
        float reach = sqrt(inside);
        if (along + reach <= 0.0) continue;
        float gap = max(along - reach, 0.0);
        found.x = min(found.x, gap);
        if (gap <= 0.0) found.y = min(found.y, gMist.source[i].place.w);
    }
    return found;
}
float mist_sources(float3 p, float lod) {
    float sum = 0.0;
    for (uint i = 0u; i < kMistSources; ++i) {
        if ((gSources & (1u << i)) == 0u) continue;
        MistSource s = gMist.source[i];
        float3 v = p - s.place.xyz;
        float along = dot(v, s.flow.xyz), grown = 1.0 + max(along, 0.0) * s.body.z / s.place.w, wide = s.place.w * grown;
        float back = min(along, 0.0) / s.place.w;
        float q = max(dot(v, v) - along * along, 0.0) / (wide * wide) + back * back;
        if (q >= 1.0 || along >= s.flow.w) continue;
        float body = (1.0 - q) * (1.0 - q) / (grown * grown) * (1.0 - smoothstep(0.5, 1.0, along / s.flow.w));
        float puffs = detail_at((v - s.flow.xyz * s.body.y) / (0.7 * wide) + float3(2.3, 5.1, 1.7) * float(i), min(lod, 3.0));
        body *= 2.0 * smoothstep(0.35, 0.7, puffs);
        sum += s.body.x * body;
    }
    return sum;
}

// The share of a full bank's extinction over a step around p, 0 to 1; `lod` the detail's octaves a caller resolves, from 2 up with the shreds.
float mist_shape(float3 p, float2 y, MistColumn c, Body b, float lod) {
    float sum = gSources != 0u ? mist_sources(p, lod) : 0.0;
    if ((gPush.media & 1u) == 0u || min(y.x, y.y) >= c.base + mist_rise() || c.share <= 0.0) return sum;
    // from the zone that blends last down to the world's weather
    float rest = c.share;
    for (uint i = min(uint(gMist.zones.x), kWeatherZones); i > 0u && rest > 0.001; --i) {
        float w = zone_weight(gMist.zone[i - 1u], p);
        if (w <= 0.0) continue;
        float3 own = gMist.zone_mist[i - 1u].xyz;
        if (own.x > 0.0) sum += rest * w * mist_banks(p, y, body_at(p.xz, c, own), own, lod);
        rest *= 1.0 - w;
    }
    if (rest > 0.001 && gMist.patches.w > 0.0) sum += rest * mist_banks(p, y, b, float3(gMist.patches.w, gMist.patches.xy), lod);
    return sum;
}

static const uint kMostLevels = 4u;
// the scenery's own shadow of the sun at a point `t` metres out, from the light's levels: 1 lit
float levels_lit(float3 world, float t) {
    if (gMist.levels.y < 0.5 || t > gCamera.shadow_level_ends.w) return 1.0;
    float3 p = world - gMist.origin.xyz;
    uint first = uint(gMist.levels.x), count = min(uint(shadow_record(first).params.w), kMostLevels);
    for (uint i = 0u; i < count; ++i) {
        ShadowData sd = shadow_record(first + i);
        float3 d = p - sd.sphere.xyz;
        if (dot(d, d) >= sd.sphere.w) continue;
        float4 clip = mul(sd.view_projection, float4(d + gMist.sun_dir.xyz * max(sd.params.x, 0.3), 1.0));
        if (clip.w <= 0.0) return 1.0;
        float3 ndc = clip.xyz / clip.w;
        float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return 1.0;
        float half_texel = 0.5 / gCamera.shadow_params.x;
        float2 at = clamp(sd.rect.xy + uv * sd.rect.z, sd.rect.xy + half_texel, sd.rect.xy + sd.rect.z - half_texel);
        float stored = sample_bindless_level(gCamera.shadow_atlas, gCamera.shadow_sampler, at, 0.0).r;
        ShadowData own;
        if (shadow_moving_tile(sd, p, own)) stored = min(stored, sample_bindless_level(gCamera.shadow_atlas, gCamera.shadow_sampler, shadow_tile_uv(own, p), 0.0).r);
        float fade = saturate(t * t * gCamera.shadow_fade_scale + gCamera.shadow_fade_bias);
        return ndc.z <= stored ? 1.0 : 1.0 - sd.forward.w * (1.0 - fade);
    }
    return 1.0;
}

// the lamps' light at a point `t` metres out: what their volume (fog_lights.slang) gains over a slice, per share the air takes there
float3 lamps_at(float3 ray, float2 uv, float t) {
    const float near = 0.5, far = 128.0;
    uint grid = gCamera.fog_shafts_volume.w;
    if (grid == 0u || t >= far) return float3(0.0, 0.0, 0.0);
    float step = log(far / near) / float(grid >> 16u);
    float t0 = near * exp(step * floor(log(max(t, near) / near) / step)), t1 = t0 * exp(step);
    float y = gMist.camera.y + gMist.origin.w;
    float2 heights = gMist.air_heights.xy, layer = gMist.fog_layer.xy;
    float k0 = aerial_transmittance(y, ray.y, t0, gMist.air, heights, layer).g * exp(-camera_zone_fog(ray, t0));
    float k1 = aerial_transmittance(y, ray.y, t1, gMist.air, heights, layer).g * exp(-camera_zone_fog(ray, t1));
    float lost = min(k0, 1.0) - min(k1, 1.0);
    if (lost < 1e-6) return float3(0.0, 0.0, 0.0);
    uint volume = gCamera.fog_shafts_volume.z, sampler = gCamera.fog_shafts_volume.y;
    return max(fog_lights_at(volume, sampler, grid, uv, t1) - fog_lights_at(volume, sampler, grid, uv, t0), 0.0) * (gMist.levels.z / lost);
}

float interleaved_gradient(float2 pixel) { return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))); }

float3 pixel_ray(float2 uv) {
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return normalize(gMist.forward.xyz + gMist.right.xyz * ndc.x + gMist.up.xyz * ndc.y);
}
bool looks_down(int2 pixel) { return pixel_ray((float2(pixel) + 0.5) * gMist.sample.zw).y < 0.0; }
// the depth test tells surfaces apart to steps of d^2 / near / 2^24: far off it draws the water from just behind the ground too
bool water_at(int2 pixel) {
    float scene = min(bindless_load(gPush.depth, int3(pixel, 0)).r, gMist.right.w);
    return bindless_load(gPush.water, int3(pixel, 0)).r < scene + scene * scene / (gMist.camera.w * 4194304.0);
}
bool over_water(int2 pixel) {
    if (!looks_down(pixel)) return false;
    if (water_at(pixel)) return true;
    if (gMist.up.w < 2.0) return false;
    // with several samples a pixel the water covers a part of those at its edge
    int2 last = int2(1.0 / gMist.sample.zw + 0.5) - 1;
    return water_at(max(pixel - int2(1, 0), int2(0, 0))) || water_at(min(pixel + int2(1, 0), last)) || water_at(max(pixel - int2(0, 1), int2(0, 0))) || water_at(min(pixel + int2(0, 1), last));
}
float volume_depth(int2 pixel) {
    float scene = bindless_load(gPush.depth, int3(pixel, 0)).r;
    if (gPush.water_side == 0u || !looks_down(pixel)) return scene;
    return min(scene, bindless_load(gPush.water, int3(pixel, 0)).r);
}
int2 sampled_pixel(int2 texel, int2 last_pixel) {
    int span = int(1.0 / gMist.frame.y + 0.5);
    return min(texel * span + int2(gMist.sample.xy), last_pixel);
}

// The sun the clouds let through to a point, over the even dimming, which the light here holds: 1 without their map.
float clouds_lit(float3 p) {
    return cloud_shadow_light(p - gMist.origin.xyz);
}

// the light a point of the mist sends to the camera per unit of its extinction; `wide` the metres its step spans
// source: henyey1941, own, manual 38 "Mist"
float3 mist_light(float3 p, MistColumn c, Body b, float cos_theta, float t, float wide) {
    float3 sun = gMist.sun_dir.xyz;
    float flat = max(length(sun.xz), 1e-3), high = max(sun.y, 0.1), level = mist_level();
    // behind a ridge a step runs through the ground: it takes the light over it
    float y = max(p.y, c.ground + 1.0);
    // the way up and the way to the light through the body, both in closed form; the second one leaves a body with a level at another place
    float full = gMist.shape.x * c.share, up = full * body_above(b, y), far = up;
    if (level > 0.0) {
        float2 there = p.xz + sun.xz * clamp((b.top + b.soft - y) / high * 0.6, 0.0, 500.0);
        far = full * body_above(world_body(there, mist_column(there)), y);
    }
    float optical = 0.5 * (up + far) / high;
    float phase = lerp(hg_phase(cos_theta, -0.15), hg_phase(cos_theta, lerp(0.6, 0.72, level)), 0.62);
    // light that has scattered often leaves the top as a matte white surface does: more where the top leans towards the sun
    float matte = clamp(1.0 - 0.8 * b.lean * flat / max(sun.y, 0.2), 0.45, 1.5);
    float edge = min(0.3 * wide * sun.y / flat, 60.0), lit = smoothstep(c.shade - 10.0 - edge, c.shade + 20.0 + edge, y);
    if (lit > 0.0) lit *= clouds_lit(p);
    float near = lit;
    if (lit > 0.0) near *= levels_lit(p, t);
    float direct = 0.25 * phase * exp(-optical) * near, often = lerp(0.12, 0.45, level) * matte * exp(-0.2 * optical) * lerp(0.12, 1.0, 0.5 * (lit + near));
    float3 sky = lerp(gMist.ambient_low.rgb, gMist.ambient_top.rgb, 0.75) * (0.62 + 0.38 * exp(-0.6 * up));
    return gMist.sun_irradiance.rgb * (direct + often) + sky;
}

// What a ray gathers front to back.
struct MistSum {
    float3 light;
    float transmittance;
    float mean, weight;   // the distances it came from, weighted by what each added
};
MistSum mist_start() {
    MistSum s;
    s.light = float3(0.0, 0.0, 0.0);
    s.transmittance = 1.0;
    s.mean = s.weight = 0.0;
    return s;
}
// the ray's metres from `way.x` to `way.y`, whose light and place are read `at` metres out; `sky` the table's radiance along it
void mist_gather(inout MistSum s, float3 ray, float2 uv, float2 way, float at, MistColumn c, float3 sky) {
    float3 cam = gMist.camera.xyz, p = cam + ray * at;
    float dt = way.y - way.x;
    Body b = world_body(p.xz, c);
    // the detail a texel of the march still shows
    float lod = clamp(log2(gMist.patches.y * 0.24 / max(at * 0.002, 0.001)) + 1.0, 1.0, 4.0);
    float d = mist_shape(p, cam.y + ray.y * way, c, b, lod) * (1.0 - smoothstep(0.75, 1.0, at / gMist.march.y));
    if (d <= 0.001) return;
    float step_t = exp(-d * gMist.shape.x * dt);
    float3 own = mist_light(p, c, b, dot(ray, gMist.sun_dir.xyz), at, dt);
    // the mist is seen through the air before it, by the opaques' own rule
    Aerial air = aerial(cam.y + gMist.origin.w, ray.y, at, gMist.air, gMist.air_heights.xy, gMist.fog_layer.xy);
    float3 kept = float3(1.0, 1.0, 1.0);
    own += lamps_at(ray, uv, at);
    if (gMist.shafts_volume.x != kNoShafts) kept = shaft_keep(gMist.shafts_volume, gMist.shafts, gMist.shafts_grid, uv, at, 1.0 - air.transmittance.g);
    float part = s.transmittance * (1.0 - step_t);
    s.light += part * (own * air.transmittance + sky * kept * air.share);
    s.mean += part * at;
    s.weight += part;
    s.transmittance *= step_t;
}
// the longest step a ray may take through the mist: the layer is thin seen from above
float step_across(float3 ray) { return max(0.6 * gMist.shape.y * gMist.map_size.w / max(abs(ray.y), 1e-3), 1.5); }
float3 sky_along(float3 ray) { return sample_bindless_level(gPush.sky_view, gPush.linear_sampler, sky_table_uv(ray, gMist.sky_sun.xyz, gMist.sky_sun.w), 0.0).rgb; }

// x the length of the step that begins `t` metres out, y the way from there to the next source
float2 march_step(float3 cam, float3 ray, float t, float end, float across) {
    float2 source = gSources != 0u ? source_ahead(cam + ray * t, ray) : float2(1e9, 1e9);
    float dt = min(min(max(1.5, t * gMist.map_size.z), across), end - t);
    if (source.x <= 0.0) dt = min(dt, max(0.5 * source.y, 0.02 * t));
    return float2(dt, source.x);
}

struct MarchOut {
    float4 mist : SV_Target0;    // rgb in-scattered light, a the transmittance
    float2 depth : SV_Target1;   // the scene depth at the sampled pixel, the mist's mean distance
};

[shader("fragment")]
MarchOut fsMarch(FullOut i) {
    read_reference();
    int2 texel = int2(i.position.xy);
    BindlessTexture2D scene = bindless_texture_ref(gPush.depth);
    uint sw, sh;
    scene.GetDimensions(sw, sh);
    int2 pixel = sampled_pixel(texel, int2(int(sw) - 1, int(sh) - 1));
    float2 uv = (float2(pixel) + 0.5) * gMist.sample.zw;
    float nearest = volume_depth(pixel);
    float3 ray = pixel_ray(uv);
    float far_end = gMist.march.y;
    float scene_distance = nearest >= gMist.right.w * 0.999 ? 1e30 : nearest / max(dot(ray, gMist.forward.xyz), 1e-3);
    float end = min(scene_distance, far_end);
    MarchOut o;
    o.mist = float4(0.0, 0.0, 0.0, 1.0);
    o.depth = float2(nearest, end);

    float3 cam = gMist.camera.xyz;
    float jitter = frac(interleaved_gradient(float2(pixel)) + gMist.frame.x);
    float3 sky = sky_along(ray);
    // the sources alone: over everything, so that a ray goes from one to the next
    float rise = (gPush.media & 1u) != 0u ? mist_rise() : -1e6;
    int steps = clamp(int(gMist.march.x), 1, 1024);
    float across = step_across(ray);
    float t = 0.0, begin = 0.0;
    MistSum sum = mist_start();
    gSources = sources_near(cam, ray, end);
    if (gSources == 0u && (gPush.media & 1u) == 0u) return o;
    float2 way = march_step(cam, ray, t, end, across);
    for (int s = 0; s < steps && t < end; ++s) {
        float dt = way.x, at = t + jitter * dt;
        float3 p = cam + ray * at;
        MistColumn c = mist_column(p.xz);
        float above = p.y - (c.base + rise);
        if (above > 0.0 && way.y > 0.0) {
            // over the banks: from the step's start as far as neither the ray nor a slope of one to two can reach them
            float3 from = cam + ray * t;
            float clear = from.y - (mist_column(from.xz).base + rise);
            t += min(max(dt, clear / (max(-ray.y, 0.0) + 0.5)), max(way.y, 0.05));
            begin = t;
            way = march_step(cam, ray, t, end, across);
            continue;
        }
        t += dt;
        way = march_step(cam, ray, t, end, across);
        // a sample stands for the way to the middles between it and its neighbours, not for its step
        float stop = t < end ? 0.5 * (at + t + jitter * way.x) : end;
        mist_gather(sum, ray, uv, float2(begin, stop), at, c, sky);
        if (sum.transmittance < 0.01) { sum.transmittance = 0.0; break; }
        begin = stop;
    }
    if (sum.weight <= 0.0) return o;
    o.depth.y = sum.mean / sum.weight;
    o.mist = float4(sum.light * gPush.exposure, sum.transmittance);
    return o;
}

// The volume the blended surfaces read (mist_to): per froxel column, the mist in front of each slice's far end
[format("rgba16f")] RWTexture2D<float4> gMistOut;
[shader("compute")]
[numthreads(8, 8, 1)]
void csVolume(uint3 id : SV_DispatchThreadID) {
    uint2 size = uint2(gMist.target.xy);
    if (id.x >= size.x || id.y >= size.y) return;
    read_reference();
    float2 uv = (float2(id.xy) + 0.5) / float2(size);
    float3 ray = pixel_ray(uv), sky = sky_along(ray);
    float t0 = 0.0, rise = mist_rise(), across = step_across(ray);
    // a haze is smooth: a slice takes one step, a long one up to three
    bool haze = mist_level() < 0.5;
    MistSum sum = mist_start();
    gSources = (gPush.media & 2u) != 0u ? sources_near(gMist.camera.xyz, ray, kMistFar) : 0u;
    for (uint k = 0u; k < kMistSlices; ++k) {
        float t1 = mist_slice_end(k);
        uint parts = clamp(uint(haze && gSources == 0u ? clamp(ceil((t1 - t0) / 100.0), 1.0, 3.0) : clamp(ceil((t1 - t0) / across), 1.0, 12.0)), 1u, 12u);
        float dt = (t1 - t0) / float(parts);
        for (uint j = 0u; j < parts && sum.transmittance > 0.002; ++j) {
            float2 way = t0 + float2(float(j), float(j) + 1.0) * dt;
            float at = way.x + 0.5 * dt;
            float3 p = gMist.camera.xyz + ray * at;
            MistColumn c = mist_column(p.xz);
            if (gMist.camera.y + min(ray.y * way.x, ray.y * way.y) < c.base + rise || gSources != 0u) mist_gather(sum, ray, uv, way, at, c, sky);
        }
        gMistOut[uint2(k % kMistTiles, k / kMistTiles) * size + id.xy] = float4(sum.light * gPush.exposure, sum.transmittance);
        t0 = t1;
    }
}

// The accumulation and the composite follow the volumetric clouds' (clouds.slang)

float4 upsampled(int2 pixel, float depth) {
    BindlessTexture2D mist = bindless_texture_ref(gPush.mist);
    BindlessTexture2D depths = bindless_texture_ref(gPush.mist_depth);
    uint cw, ch;
    mist.GetDimensions(cw, ch);
    float2 at = (float2(pixel) - gMist.sample.xy) * gMist.frame.y;
    int2 b = int2(floor(at));
    float2 f = at - float2(b);
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (int k = 0; k < 16; ++k) {
        int2 o = int2(k & 3, k >> 2) - int2(1, 1);
        int2 q = clamp(b + o, int2(0, 0), int2(int(cw) - 1, int(ch) - 1));
        float wx = max(0.0, 1.0 - abs(float(o.x) - f.x) * 0.5), wy = max(0.0, 1.0 - abs(float(o.y) - f.y) * 0.5);
        float dq = depths.Load(int3(q, 0)).r;
        float w = wx * wy / (0.02 + abs(dq - depth) / (0.05 * depth + 0.5));
        sum += mist.Load(int3(q, 0)) * w;
        total += w;
    }
    return sum / max(total, 1e-6);
}

struct HistoryOut {
    float4 mist : SV_Target0;
    float2 aux : SV_Target1;     // the scene's distance along the pixel's ray (-1 for the sky), the samples of its own it averages
};
// a pixel no history holds: its own sample, or the neighbours' at its depth
HistoryOut history_begun(int2 pixel, float depth, float scene, bool own, float4 now) {
    HistoryOut o;
    o.mist = own ? now : upsampled(pixel, depth);
    o.aux = float2(scene, own ? 1.0 : 0.0);
    return o;
}
[shader("fragment")]
HistoryOut fsHistory(FullOut i) {
    int2 pixel = int2(i.position.xy);
    BindlessTexture2D mist = bindless_texture_ref(gPush.mist);
    BindlessTexture2D depths = bindless_texture_ref(gPush.mist_depth);
    BindlessTexture2D scene_depth = bindless_texture_ref(gPush.depth);
    BindlessTexture2D history = bindless_texture_ref(gPush.history);
    BindlessTexture2D history_aux = bindless_texture_ref(gPush.history_aux);
    uint cw, ch, sw, sh, hw, hh;
    mist.GetDimensions(cw, ch);
    scene_depth.GetDimensions(sw, sh);
    history.GetDimensions(hw, hh);
    int2 last = int2(int(cw) - 1, int(ch) - 1);
    int span = int(1.0 / gMist.frame.y + 0.5);
    int2 texel = min(pixel / span, last);
    bool own = all(sampled_pixel(texel, int2(int(sw) - 1, int(sh) - 1)) == pixel);
    float depth = volume_depth(pixel);
    float3 ray = pixel_ray((float2(pixel) + 0.5) * gMist.sample.zw);
    float scene = depth >= gMist.right.w * 0.999 ? -1.0 : min(depth / max(dot(ray, gMist.forward.xyz), 1e-3), 65000.0);
    float4 now = mist.Load(int3(texel, 0));
    if (gMist.history.w < 0.5) return history_begun(pixel, depth, scene, false, now);
    float4 clip = mul(gMist.prev_view_projection, float4(gMist.camera.xyz + ray * depths.Load(int3(texel, 0)).g + gMist.history.xyz, 1.0));
    if (clip.w <= 1e-4) return history_begun(pixel, depth, scene, own, now);
    float2 then_uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    if (any(then_uv < 0.0) || any(then_uv > 1.0)) return history_begun(pixel, depth, scene, own, now);
    float2 at = then_uv * float2(float(hw), float(hh)) - 0.5;
    int2 b = int2(floor(at));
    float2 f = at - float2(b);
    float4 then = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0, samples = 0.0;
    for (int k = 0; k < 4; ++k) {
        int2 q = clamp(b + int2(k & 1, k >> 1), int2(0, 0), int2(int(hw) - 1, int(hh) - 1));
        float2 a = history_aux.Load(int3(q, 0)).rg;
        bool agrees = a.y >= 0.5 && (a.x < 0.0) == (scene < 0.0) && (scene < 0.0 || abs(a.x - scene) <= 0.1 * scene + 2.0);
        float w = agrees ? ((k & 1) != 0 ? f.x : 1.0 - f.x) * ((k >> 1) != 0 ? f.y : 1.0 - f.y) : 0.0;
        then += history.Load(int3(q, 0)) * w;
        samples += a.y * w;
        total += w;
    }
    if (total < 1e-3) return history_begun(pixel, depth, scene, own, now);
    then /= total;
    float4 lo = now, hi = now;
    for (int k = 0; k < 9; ++k) {
        float4 c = mist.Load(int3(clamp(texel + int2(k % 3, k / 3) - 1, int2(0, 0), last), 0));
        lo = min(lo, c);
        hi = max(hi, c);
    }
    float4 bounded = clamp(then, lo, hi);
    float n = min(samples / total, gMist.frame.z);
    HistoryOut o;
    o.mist = own ? lerp(bounded, now, 1.0 / (n + 1.0)) : bounded;
    o.aux = float2(scene, own ? n + 1.0 : n);
    return o;
}

// a haze comes from the volume, exposed; with it the march holds the sources' mist alone, which lies in the haze at its mean distance
float4 composited(int2 pixel) {
    float4 c = float4(0.0, 0.0, 0.0, 1.0);
    if (gPush.media != 0u) {
        c = gMist.frame.w > 0.5 ? bindless_load(gPush.mist, int3(pixel, 0)) : upsampled(pixel, volume_depth(pixel));
        c.rgb *= gPush.exposure;
    }
    if (gPush.volume != 0u) {
        float2 uv = (float2(pixel) + 0.5) * gMist.sample.zw;
        float4 all = mist_to(gPush.volume - 1u, gPush.linear_sampler, uv, volume_depth(pixel) / max(dot(pixel_ray(uv), gMist.forward.xyz), 1e-3));
        if (c.a >= 1.0) return all;
        float2 at = (float2(pixel) - gMist.sample.xy) * gMist.frame.y;
        float4 before = mist_to(gPush.volume - 1u, gPush.linear_sampler, uv, bindless_load(gPush.mist_depth, int3(int2(at), 0)).g);
        return float4(before.rgb + before.a * c.rgb + c.a * (all.rgb - before.rgb), c.a * all.a);
    }
    return c;
}
[shader("fragment")]
float4 fsComposite(FullOut i) : SV_Target0 {
    int2 pixel = int2(i.position.xy);
    if (gPush.water_side != 0u && over_water(pixel)) { discard; return float4(0.0, 0.0, 0.0, 1.0); }
    return composited(pixel);
}

struct OverWaterOut { float4 color : SV_Target0; float depth : SV_Depth; };
// the pixels over the water, drawn after it at the mist's mean distance, so the depth test keeps what lies in front
[shader("fragment")]
OverWaterOut fsCompositeOverWater(FullOut i) {
    int2 pixel = int2(i.position.xy);
    OverWaterOut o;
    o.color = float4(0.0, 0.0, 0.0, 1.0);
    o.depth = 1.0;
    if (!over_water(pixel)) { discard; return o; }
    float2 ndc = (float2(pixel) + 0.5) * gMist.sample.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float d = max(gMist.camera.w * 1.01, min(1.0, bindless_load(gPush.water, int3(pixel, 0)).r));
    float4 clip = mul(gMist.projection, float4(ndc.x * length(gMist.right.xyz) * d, ndc.y * length(gMist.up.xyz) * d, -d, 1.0));
    o.color = composited(pixel);
    o.depth = camera_clip_depth(clip);
    return o;
}
#endif
