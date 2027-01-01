// The rain (manual 38): near the camera each drop as the path it falls while the shutter is open, behind it sheets of finer and finer streaks.
#define JAGE_SLOTS_2D 6
import bindless;
import common;
import lighting;
import camera_rain;
import sky_clouds;
import weather_zone;
#include "bindless_ops.slang"
#include "camera_depth.slang"
#include "records_ops.slang"

struct RainParams {
    float4x4 view_projection;
    float4 camera;        // xyz the camera's position, w whether a lamp reaches the near drops
    float4 wind;          // xz what the wind carries the drops in m/s, w the seconds the shutter is open
    float4 density;       // x the quality's share of the drops and the sheets, y the light a drop shows over its own, z the rain (0 to 1) outside the zones, w the nearest octaves that keep every sheet
    float4 target;        // width, height, 1 / width, 1 / height
    float4 lens;          // x the pixels one metre spans at a distance of one metre, z the camera's far plane, yw the depth's pixels per pixel of the picture
    float4 zones;         // x the weather zones' count, y a lamp reaches the camera's fog, zw the sheet depth bound
    WeatherZoneRecord zone[kWeatherZones];
    float4 origin;        // xyz the render origin the camera and the view are relative to
    float4 overhead[3];   // the map from above: the rows giving u, v and the biased depth of a position relative to the render origin
    float4 deck;          // x the clouds' underside in metres, y 1 / the metres above it in which the rain begins, z the metres around the camera the splashes reach
    float4 camera_motion; // xyz the camera's velocity in m/s
    float4 kind[8];       // the kinds of drops: x their cells' side in metres, y and z the smallest and largest of the kind in mm, w how fast it falls in m/s
    float4 sheet;         // x the first octave's side in metres, y its distance, zw where it begins and ends as shares of that
    float4 reach[2];      // how far off each kind still shows, in metres
};
ConstantBuffer<RainParams> gRain;

// Impacts whose splash is in the air (manual 38), one block of them a draw.
static const uint kSplashBlock = 256u;
struct SplashRecord {
    float4 place;         // xyz where the drop hit, relative to the render origin, w the seconds since
    float4 facing;        // xyz the surface's normal, w the impact's number from 1, below 0 on water
};
struct SplashParams { SplashRecord impact[kSplashBlock]; };
ConstantBuffer<SplashParams> gSplash;

// A cell of a lattice that falls and drifts with the drops in it: xyz its corner relative to the render origin as floats, w 20 bits of its own, 3 the kind
// (of a sheet the octave), 9 the block of drops.
static const uint kRainCells = 512u, kDropBlock = 32u;
struct RainCellBlock { uint4 cell[kRainCells]; };
ConstantBuffer<RainCellBlock> gCells;

static const uint kSheets = 30u;
struct RainSheetBlock { uint4 cell[kSheets]; float4 lattice[kSheets * 32u]; };
ConstantBuffer<RainSheetBlock> gSheets;

struct RainZones : IWeatherZones {
    // source: own, manual 38 "The zones on the GPU"
    uint zone_count() { return uint(gRain.zones.x); }
    // source: own, manual 38 "The zones on the GPU"
    WeatherZoneRecord zone(uint i) { return gRain.zone[i]; }
};

struct RainPush {
    uint depth;           // the scene's linear depth
    uint overhead;        // the map from above (0xFFFFFFFF none)
    uint overhead_size;   // its texels a side
    uint cloud_map;       // the weather map (0 none)
    uint cloud_sampler;   // linear, clamp
    uint land_map;        // the land's map under the clouds (0 none)
    uint pad0, pad1;
};
ConstantBuffer<RainPush> gPush;

// The linear depth of the scene at a pixel of the picture, which an upscaler may have made larger.
float scene_depth(float2 pixel) { return bindless_load(gPush.depth, int3(int2(pixel * gRain.lens.yw), 0)).r; }  // source: own, manual 38 "Rain"

// The pixel of the lights' grid at a point of the clip space.
// source: own, manual 38 "Rain"
float2 grid_pixel(float2 clip, float depth) {
    float2 size = gRain.target.xy * gRain.lens.yw;
    return clamp((float2(clip.x, -clip.y) / depth * 0.5 + 0.5) * size, float2(0.0, 0.0), size - 1.0);
}

struct RainOut {
    float4 position : SV_Position;
    float2 shape : TEXCOORD0;   // x across the drop's path (-1 to 1), y along it (0 tail, 1 head)
    float alpha : TEXCOORD1;
    float view_depth : TEXCOORD2;
    nointerpolation float3 light : TEXCOORD3;   // the drop's radiance towards the eye, exposed
};

// Per millimetre, how fast the drops become fewer with their size (Marshall and Palmer 1948); drop_slope in rain.cpp is the same line.
float drop_slope(float rain) { return 4.1 * pow(50.0 * max(rain, 1e-4), -0.21); }  // source: garg2007, own, manual 38 "Rain"

struct DropSky : IRainSky {
    float4 texel(float2 uv) { return bindless_sample_level(gPush.cloud_map, gPush.cloud_sampler, uv, 0.0); }  // source: own, manual 38 "The showers of a broken sky"
    // source: own, manual 38 "The showers of a broken sky"
    float2 over(float2 xz) {
        RainZones zones;
        float4 ground = gPush.land_map != 0u ? bindless_sample_level(gPush.land_map, gPush.cloud_sampler, camera_rain_land_uv(xz), 0.0) : float4(0.0, 0.0, 0.0, 0.0);
        return camera_rain_over(zones, gCamera.showers[0].w, xz + gRain.origin.xz, xz, ground);
    }
    float kept(float3 p) { return 1.0; }  // source: own, manual 38 "The showers of a broken sky"
};
// source: own, manual 38 "The showers of a broken sky"
float rain_at(float3 at) {
    float rain = gRain.density.z;
    RainField f = camera_rain_field();
    if (rain_showers(f)) {
        DropSky sky;
        rain -= f.fall.w * (1.0 - (gPush.cloud_map != 0u ? rain_share_of(sky, f, at) : f.fold.w));
    }
    if (gRain.zones.x <= 0.5) return saturate(rain);
    RainZones zones;
    return saturate(zone_rain(zones, rain, at + gRain.origin.xyz));
}

// a place on the map from above: its texel as a share of the map in xy, its biased depth in z
float3 on_map(float3 at) {
    float4 foot = float4(at, 1.0);  // source: own, manual 38 "Rain"
    return float3(dot(gRain.overhead[0], foot), dot(gRain.overhead[1], foot), dot(gRain.overhead[2], foot));
}

// source: own, manual 38 "Rain"
bool covered(float3 held) { return held.z < 1.0 && held.z > bindless_load(gPush.overhead, int3(int2(held.xy * float(gPush.overhead_size)), 0)).r; }

// source: own, manual 38 "Rain"
bool camera_under_roof() {
    if (gPush.overhead == 0xFFFFFFFFu) return false;
    float3 mine = on_map(gRain.camera.xyz);
    if (any(mine.xy < 0.0) || any(mine.xy >= 1.0)) return false;
    return covered(mine);
}

// Beyond the map a roof over the camera goes on when it reaches the edge on the way there.
// source: own, manual 38 "Rain"
bool open_edge(float3 held, float height) {
    float3 from = on_map(float3(gRain.camera.x, height, gRain.camera.z)), way = held - from;
    float2 ends = (float2(way.x > 0.0 ? 1.0 : 0.0, way.y > 0.0 ? 1.0 : 0.0) - from.xy) / max(abs(way.xy), 1e-6) * sign(way.xy);
    float3 edge = from + way * (0.99 * saturate(min(way.x == 0.0 ? 1.0 : ends.x, way.y == 0.0 ? 1.0 : ends.y)));
    if (any(edge.xy < 0.0) || any(edge.xy >= 1.0)) return true;
    return !covered(edge);
}

// The middle half of a drop's disc bends the light by less than 25 degrees (Snell, n 1.33): it shows what stands behind it, so it hides that much less.
static const float kDropThrough = 0.5, kDropHides = 1.0 - 0.94 * kDropThrough;
// What a drop sends the eye beside that, and it takes no light: the wide surroundings and a glint of every lamp in its cluster (a light's colour holds 1 / pi).
// source: own, manual 38 "Rain"
float3 drop_light(float3 at, float3 view, float2 pixel, float view_depth, bool lamps) {
    float3 sum = kDropHides * sample_sh(view);
    if (!lamps) return sum;
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    for (uint i = 0u; i < count; ++i) {
        LightData lamp = light_record(cluster_light_at(base + 1u + i));
        float attenuation = 0.0;
        float3 towards = view;
        if (lamp.direction_type.w >= 0.5) towards = light_direction(lamp, at, attenuation);
        sum += lamp.color_intensity.rgb * (lamp.color_intensity.w * attenuation * 3.14159265 * drop_phase(dot(towards, view)));
    }
    return sum;
}

// The glint of the sun or the moon in a drop.
// source: own, manual 38 "Rain"
float3 sun_glint(float3 at, float3 view) {
    if (gCamera.main_light == 0u) return float3(0.0, 0.0, 0.0);
    LightData sun = light_record(gCamera.main_light - 1u);
    return sun.color_intensity.rgb * (sun.color_intensity.w * main_light_through(at) * 3.14159265 * drop_phase(dot(-normalize(sun.direction_type.xyz), view)));
}

// A drop's light behind the fog in front of it, exposed. A drop hides what stands behind it: that fog, which the picture holds, it gives back, as the glow of the lamps in it (fog_glow). `sun` is the sun's part, which goes by the drop's own share of the pixel.
// source: own, manual 38 "Rain"
float3 drop_shown(float3 at, float2 clip, float depth, out float3 sun, bool lamps) {
    float3 keep, haze, view = normalize(at - gRain.camera.xyz);
    fog_terms(depth, at, keep, haze);
    if (fog_mixes_in_display()) haze = fog_display_decode(haze);
    sun = keep * sun_glint(at, view) * gCamera.position.w;
    return keep * drop_light(at, view, grid_pixel(clip, depth), depth, lamps) * gCamera.position.w + kDropHides * haze;
}
float3 fog_glow(float3 at) { return gRain.zones.y > 0.0 ? kDropHides * camera_fog_lights(at) : float3(0.0, 0.0, 0.0); }  // source: own, manual 38 "Rain"

// source: own, manual 38 "Rain"
RainOut no_drop() {
    RainOut o;
    o.position = float4(0.0, 0.0, 0.0, 1.0);
    o.shape = float2(0.0, 0.0);
    o.alpha = 0.0;
    o.view_depth = 0.0;
    o.light = float3(0.0, 0.0, 0.0);
    return o;
}

struct DropPath { float4 a, b; };
// source: own, manual 38 "Rain"
DropPath drop_path(float3 at, float3 velocity) {
    float3 seen = velocity - gRain.camera_motion.xyz;
    float3 reach = seen * (0.5 * gRain.wind.w);
    if (length(seen) < 1e-4) reach = float3(0.0, -1e-4, 0.0);
    DropPath p;
    p.a = mul(gRain.view_projection, float4(at - reach, 1.0));
    p.b = mul(gRain.view_projection, float4(at + reach, 1.0));
    return p;
}

// source: own, manual 38 "Rain"
bool path_in_view(DropPath p) {
    if (p.a.w < 0.1 || p.b.w < 0.1) return false;
    float2 tail = p.a.xy / p.a.w, tip = p.b.xy / p.b.w;
    return all(max(tail, tip) >= -1.05) && all(min(tail, tip) <= 1.05);
}

// source: own, manual 38 "Rain"
uint quad_corner(uint vertex) {
    uint corner_of[6] = {0u, 1u, 2u, 2u, 1u, 3u};
    return corner_of[vertex];
}

// A visible path as the moving camera sees it, at least least_px wide and soft_px out of focus.
struct Streak { float4 middle; float width_px, drawn_px, depth; };
// source: own, manual 38 "Rain"
Streak streak(DropPath p, float3 at, float diameter, float least_px, float soft_px, uint corner, inout RainOut o) {
    Streak s;
    float head = float(corner >> 1);
    float side = float(corner & 1u) * 2.0 - 1.0;
    float2 tail = p.a.xy / p.a.w, tip = p.b.xy / p.b.w;
    float2 half_res = gRain.target.xy * 0.5;
    float2 along = (tip - tail) * half_res;
    float along_px = length(along);
    float2 axis = along_px > 1e-3 ? along / along_px : float2(0.0, 1.0);
    float2 normal = float2(-axis.y, axis.x);
    float4 c = head > 0.5 ? p.b : p.a;
    s.width_px = max(least_px, diameter * gRain.lens.x / c.w + soft_px);
    // a drop that comes at the eye is a dot as long as it is wide
    s.drawn_px = max(along_px, s.width_px);
    float2 ndc = (head > 0.5 ? tip : tail) + (normal * side * (0.5 * s.width_px) + axis * (head * 2.0 - 1.0) * (0.5 * (s.drawn_px - along_px))) / half_res;
    o.position = float4(ndc * c.w, c.z, c.w);
    o.shape = float2(side, head);
    o.view_depth = c.w;
    s.middle = mul(gRain.view_projection, float4(at, 1.0));
    s.depth = max(s.middle.w, 0.1);
    return s;
}

struct Drop {
    float4 place;  // xyz the middle of the streak, w its diameter in metres, zero when out of view
    float4 light;  // w the drop's share at this density
    float4 sun;    // w the fade with distance
};

struct Candidate {
    uint kind, drop, own;
    float3 at;
    float reach, away;
};

// source: own, manual 38 "Rain"
Candidate candidate(uint4 cell, uint index) {
    Candidate c;
    c.kind = (cell.w >> 9u) & 7u;
    c.drop = (cell.w & 511u) * kDropBlock + index;
    c.own = hash_u32((cell.w >> 9u) * 0x9E3779B1u + c.drop);
    c.at = asfloat(cell.xyz) + gRain.kind[c.kind].x * float3(hash_unit(c.own), hash_unit(c.own + 1u), hash_unit(c.own + 2u));
    c.reach = gRain.reach[c.kind >> 2u][c.kind & 3u];
    c.away = distance(c.at, gRain.camera.xyz);
    return c;
}

// source: own, manual 38 "Rain"
bool in_view(Candidate c) {
    if (c.away >= c.reach || c.away <= 0.25) return false;
    float3 velocity = float3(gRain.wind.x, -gRain.kind[c.kind].w, gRain.wind.z);
    if (!path_in_view(drop_path(c.at, velocity))) return false;
    if (hash_unit(c.own + 3u) < (c.at.y + gRain.origin.y - gRain.deck.x) * gRain.deck.y) return false;
    float3 end = c.at + velocity * (0.5 * gRain.wind.w);
    if (gPush.overhead == 0xFFFFFFFFu) return true;
    float3 held = on_map(end);
    if (all(held.xy >= 0.0) && all(held.xy < 1.0)) return !covered(held);
    return !camera_under_roof() || open_edge(held, end.y);
}

// source: garg2007, own, manual 38 "Rain"
Drop lit_drop(Candidate c) {
    Drop o = (Drop)0;
    float3 at = c.at;
    float4 row = gRain.kind[c.kind];
    float rain = rain_at(at), slope = drop_slope(rain), most = exp(-slope * row.y), least = exp(-slope * row.z);
    // the cell's drops of this size where so much rain falls; the last of them by its part
    float part = rain > 0.0 ? saturate(8000.0 / slope * (most - least) * row.x * row.x * row.x * gRain.density.x - float(c.drop)) : 0.0;
    if (part <= 0.0) return o;
    float diameter = -0.001 * log(lerp(most, least, hash_unit(c.own + 4u))) / slope;
    float4 middle = mul(gRain.view_projection, float4(at, 1.0));
    float3 sun;
    o.place = float4(at, diameter);
    o.light = float4(drop_shown(at, middle.xy, max(middle.w, 0.1), sun, gRain.camera.w > 0.0) + fog_glow(at), part);
    o.sun = float4(sun, (1.0 - smoothstep(0.65 * c.reach, c.reach, c.away)) * smoothstep(0.25, 0.6, c.away));
    return o;
}

// The two ends have different widths and therefore different shares of the sun.
// source: garg2007, own, manual 38 "Rain"
RainOut drop_corner(Drop d, uint kind, uint corner) {
    RainOut o = no_drop();
    if (d.place.w <= 0.0) return o;
    float3 at = d.place.xyz, velocity = float3(gRain.wind.x, -gRain.kind[kind].w, gRain.wind.z);
    float diameter = d.place.w, away = distance(at, gRain.camera.xyz);
    // a drop close to the eye is out of focus
    Streak s = streak(drop_path(at, velocity), at, diameter, 2.0, 5.0 * max(1.0 / away - 0.7, 0.0), corner, o);
    // the drop's own area over the area it is drawn on, whose profile holds 0.61 of it
    float size_px = diameter * gRain.lens.x / s.depth;
    float covers = 0.7853982 * size_px * size_px / (0.61 * s.width_px * s.drawn_px);
    float whole = covers * d.light.w / gRain.density.x, shown = min(whole * gRain.density.y, 1.0);
    o.alpha = shown * d.sun.w;
    o.light = d.light.xyz + d.sun.xyz * (min(whole, 1.0) / max(shown, 1e-6));
    return o;
}

// source: own, manual 38 "Rain"
[shader("vertex")]
RainOut vsMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    Candidate c = candidate(gCells.cell[instance], vertex / 6u);
    if (!in_view(c)) return no_drop();
    return drop_corner(lit_drop(c), c.kind, quad_corner(vertex % 6u));
}

#if !JAGE_BINDLESS_SLOTS
StructuredBuffer<uint4> gDropCells;
RWStructuredBuffer<float4> gDropOut;
StructuredBuffer<float4> gDrops;
RWStructuredBuffer<uint> gMasksOut;
groupshared uint gsLive[32];  // per lane its bit of the mask: one writer a word, no atomic

// source: own, manual 38 "Rain"
[shader("compute")]
[numthreads(32, 1, 1)]
void csFind(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    gsLive[lane] = in_view(candidate(gDropCells[group.x], lane)) ? 1u << lane : 0u;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    uint mask = 0u;
    for (uint i = 0u; i < 32u; ++i) mask |= gsLive[i];
    gMasksOut[group.x] = mask;
}

StructuredBuffer<uint> gOrder;
// source: own, manual 38 "Rain"
[shader("compute")]
[numthreads(32, 1, 1)]
void csDrops(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gOrder[0]) return;
    uint drop = gOrder[1u + id.x];
    Drop d = lit_drop(candidate(gDropCells[drop / kDropBlock], drop % kDropBlock));
    uint index = (id.x / kDropBlock) * (3u * kDropBlock) + id.x % kDropBlock;
    gDropOut[index] = d.place;
    gDropOut[index + kDropBlock] = d.light;
    gDropOut[index + 2u * kDropBlock] = d.sun;
}

// source: own, manual 38 "Rain"
[shader("vertex")]
RainOut vsDrops(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint cell = gOrder[1u + instance] / kDropBlock, index = (instance / kDropBlock) * (3u * kDropBlock) + instance % kDropBlock;
    Drop d;
    d.place = gDrops[index];
    d.light = gDrops[index + kDropBlock];
    d.sun = gDrops[index + 2u * kDropBlock];
    return drop_corner(d, (gDropCells[cell].w >> 9u) & 7u, vertex);
}
#endif

// The droplets a drop throws up where it ends, five an impact: a crown off the ground, a narrow jet off water, each on its ballistic way
// until it is back on the surface. One impact stands for hundreds of real ones, so a droplet shows whole.
[shader("vertex")]
RainOut vsSplash(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    // source: own, manual 38 "Rain"
    RainOut o = no_drop();
    SplashRecord hit = gSplash.impact[instance];
    uint droplet = vertex / 6u, seed = uint(abs(hit.facing.w)) * 5u + droplet;
    bool water = hit.facing.w < 0.0;
    float3 up = hit.facing.xyz;
    float3 aside = normalize(abs(up.y) < 0.99 ? cross(float3(0.0, 1.0, 0.0), up) : cross(float3(1.0, 0.0, 0.0), up)), across = cross(up, aside);
    float round_up = 6.2831853 * (float(droplet) + hash_unit(seed * 3u + 101u)) / 5.0;
    float lift = water ? lerp(1.22, 1.52, hash_unit(seed * 3u + 102u)) : lerp(0.7, 1.22, hash_unit(seed * 3u + 102u));
    float thrown = lerp(1.0, 1.9, hash_unit(seed * 3u + 103u)), rise = thrown * sin(lift);
    float3 velocity = up * rise + (aside * cos(round_up) + across * sin(round_up)) * (thrown * cos(lift));
    float age = hit.place.w, pull = 9.81 * up.y;
    float life = pull > 0.5 ? min(2.0 * rise / pull, 0.4) : 0.25;
    if (age < 0.0 || age >= life) return o;
    float3 at = hit.place.xyz + up * 0.002 + velocity * age - float3(0.0, 4.905 * age * age, 0.0);
    velocity.y -= 9.81 * age;
    DropPath path = drop_path(at, velocity);
    if (!path_in_view(path)) return o;
    Streak s = streak(path, at, lerp(0.0007, 0.0013, hash_unit(seed * 3u + 104u)), 1.15, 0.0, quad_corner(vertex % 6u), o);
    o.alpha = 1.0 - smoothstep(0.7 * gRain.deck.z, gRain.deck.z, length(hit.place.xz - gRain.camera.xz));
    float3 sun;
    o.light = drop_shown(at, s.middle.xy, s.depth, sun, true) + fog_glow(at);
    o.light += sun;
    return o;
}

// What a drop puts before the picture: its light by the share it covers, that share in a.
// source: own, manual 38 "Rain"
[shader("fragment")]
float4 fsMain(RainOut i) : SV_Target0 {
    float across = saturate(1.0 - i.shape.x * i.shape.x);
    float along = smoothstep(0.0, 0.08, min(i.shape.y, 1.0 - i.shape.y));
    float share = i.view_depth > scene_depth(i.position.xy) ? 0.0 : i.alpha * across * along;
    return float4(light_within(i.light * share, kMostLight), share * kDropHides);
}

// source: own, manual 38 "Rain"
[shader("vertex")]
float4 vsRainDepth(uint vertex : SV_VertexID) : SV_Position {
    float2 corner = float2((vertex << 1) & 2, vertex & 2);
    return float4(corner * 2.0 - 1.0, 0.0, 1.0);
}

struct RainDepthOut { float4 color : SV_Target0; float depth : SV_Depth; };
// The colour attachment is masked. Only the sheets use this conservative depth.
// source: own, manual 38 "Rain"
[shader("fragment")]
RainDepthOut fsRainDepth(float4 position : SV_Position) {
    float scene = scene_depth(position.xy);
    RainDepthOut o;
    o.color = float4(0.0, 0.0, 0.0, 0.0);
    o.depth = saturate(gRain.zones.z + gRain.zones.w / max(scene, 0.001) + camera_bias(1e-5, kCameraReversed));
    return o;
}

// The rain behind the single drops: a card a cell, across the way its drops fall, with their streaks on it. Twice as far a streak is half as long and
// the many of them vary as much (Garg and Nayar 2007), until only the density of the rain itself shows.
struct SheetOut {
    float4 position : SV_Position;
    float2 at : TEXCOORD0;      // from the middle across and along the fall in units of half a side
    float shown : TEXCOORD1;    // the share of the rain here
    float3 place : TEXCOORD2;   // relative to the render origin
    nointerpolation float4 grain : TEXCOORD3;   // xy columns and rows per half side, zw strength of the streaks and the density
    nointerpolation uint3 cell : TEXCOORD4;   // key, first patch, roof test
    float3 light : TEXCOORD5;
    float3 sun : TEXCOORD6;     // the sun's part of it
};

static const uint kOpen = 0u, kInside = 1u, kEdge = 2u, kExtend = 3u;

// Bound both map coordinates over the whole card, with room for rounding in the projection.
// source: own, manual 38 "Rain"
uint sheet_roof(float3 middle, float3 across, float3 along, float radius) {
    if (gPush.overhead == 0xFFFFFFFFu) return kOpen;
    float3 u = gRain.overhead[0].xyz, v = gRain.overhead[1].xyz;
    float2 centre = abs(on_map(middle).xy - 0.5);
    float2 extent = radius * (abs(float2(dot(across, u), dot(across, v))) + abs(float2(dot(along, u), dot(along, v))));
    float3 span = abs(middle) + 2.0 * radius;
    extent += (1.0 + float2(dot(span, abs(u)), dot(span, abs(v)))) * 4e-6;
    if (all(centre + extent < 0.5)) return kInside;
    if (camera_under_roof()) return kExtend;
    return any(centre - extent > 0.5) ? kOpen : kEdge;
}

// source: garg2007, own, manual 38 "Rain"
[shader("vertex")]
SheetOut vsSheet(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    uint4 cell = gSheets.cell[instance];
    uint octave = (cell.w >> 9u) & 7u, own = hash_u32((cell.w >> 9u) * 0x9E3779B1u);
    float scale = float(1u << octave), side = gRain.sheet.x * scale, from = gRain.sheet.y * scale;
    SheetOut o;
    o.position = float4(0.0, 0.0, 0.0, 1.0);
    o.at = float2(0.0, 0.0);
    o.shown = 0.0;
    o.place = o.light = o.sun = float3(0.0, 0.0, 0.0);
    o.grain = float4(1.0, 1.0, 0.0, 0.0);
    o.cell = uint3(own, instance * 32u, kOpen);
    float3 middle = asfloat(cell.xyz) + side * (0.5 + 0.5 * (float3(hash_unit(own), hash_unit(own + 1u), hash_unit(own + 2u)) - 0.5));
    float3 out_to = middle - gRain.camera.xyz;
    float away = length(out_to);
    float shown = smoothstep(gRain.sheet.z * from, 1.2 * from, away) * (1.0 - smoothstep(0.7 * gRain.sheet.w * from, gRain.sheet.w * from, away));
    if (shown <= 0.0) return o;
    float3 view = out_to / away, seen = float3(gRain.wind.x, -gRain.kind[7].w, gRain.wind.z) - gRain.camera_motion.xyz;
    float3 along = seen - view * dot(seen, view);
    float speed = length(along);
    along = speed > 0.1 ? along / speed : normalize(cross(view, float3(1.0, 0.0, 0.01)));
    float3 across = cross(view, along);
    uint corner = quad_corner(vertex);
    float radius = 0.7 * side;
    o.at = float2(float(corner & 1u), float(corner >> 1u)) * 2.0 - 1.0;
    o.place = middle + across * (o.at.x * radius) + along * (o.at.y * radius);
    o.position = mul(gRain.view_projection, float4(o.place, 1.0));
    float rain = rain_at(o.place), above = saturate(1.0 - (o.place.y + gRain.origin.y - gRain.deck.x) * gRain.deck.y);
    o.shown = rain > 0.0 ? shown * above : 0.0;
    // the light a doubling of the distance varies by: 0.65 hundredths of a drop's own at 50 mm an hour
    float strength = pow(max(rain, 1e-4), 0.52) * (0.6 + 0.8 * hash_unit(own + 3u)) / (float(octave) < gRain.density.w ? 1.0 : gRain.density.x);
    float width = 2.0 * from / gRain.lens.x;
    o.grain = float4(radius / width, radius / (2.0 * max(speed * gRain.wind.w, width)), 0.012 * strength * gRain.density.y, 0.012 * strength * scale);
    if (octave > 2u) o.grain.z = 0.0;
    if (octave < 1u) o.grain.w = 0.0;
    o.cell.z = sheet_roof(middle, across, along, radius);
    o.light = drop_shown(o.place, o.position.xy, max(o.position.w, 0.1), o.sun, true);
    return o;
}

// Streaks side by side in columns two pixels wide, each at its own place in its column's row and as bright as its drop is large.
// source: garg2007, own, manual 38 "Rain"
float streaks(float2 at, float2 size, uint own) {
    float column = at.x * size.x;
    float c = floor(column);
    uint of_column = hash_u32(uint(int(c)) * 0x9E3779B1u ^ own);
    float x = (column - c) * 2.0 - 1.0, row = at.y * size.y + hash_unit(of_column) * 64.0;
    float k = floor(row);
    uint h = hash_u32(uint(int(k)) * 0x85EBCA6Bu ^ of_column);
    float y = (row - k) * 2.0 - hash_unit(h + 1u);
    float ends = smoothstep(0.0, 0.15, min(y, 1.0 - y));
    // The first 24-bit fraction above 0.7, and the argument where the brightness reaches three.
    static const uint first_empty = (uint(0.7 * 16777216.0) + 1u) << 8u;
    return hash_u32(h) >= first_empty ? 0.0 : -log(max(hash_unit(h + 2u), exp(-3.0))) * (1.0 - x * x) * ends;
}

// The same lattice and quintic weights as value_noise2, with each patch's four corners in one read.
// source: own, manual 38 "Rain"
float sheet_noise(float2 p, uint first) {
    uint2 cell = min(uint2(max(p, 0.0)), uint2(7u, 3u));
    float4 corners = gSheets.lattice[first + cell.y * 8u + cell.x];
    float2 f = p - float2(cell);
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return lerp(lerp(corners.x, corners.y, u.x), lerp(corners.z, corners.w, u.x), u.y);
}

// source: garg2007, own, manual 38 "Rain"
float4 sheet_color<let Local : bool, let Lines : bool, let Patches : bool>(SheetOut i) {
    float scene = scene_depth(i.position.xy);
    if (i.cell.z != kOpen) {
        float3 held = on_map(i.place);
        if (i.cell.z == kInside || (all(held.xy >= 0.0) && all(held.xy < 1.0))) {
            if (covered(held)) scene = 0.0;
        } else if (i.cell.z == kExtend && !open_edge(held, i.place.y)) scene = 0.0;
    }
    // a card reaches past the edge of a dry zone, its rain does not
    if (Local && gRain.zones.x > 0.5) {
        RainZones zones;
        if (zone_rain(zones, gRain.density.z, i.place + gRain.origin.xyz) <= 0.0) scene = 0.0;
    }
    float drawn = 0.0, thick = 0.0;
    if (Lines && (!Local || i.grain.z > 0.0)) drawn = i.grain.z * streaks(i.at, i.grain.xy, i.cell.x);
    if (Patches && (!Local || i.grain.w > 0.0)) thick = i.grain.w * sheet_noise(i.at * float2(4.0, 1.4) + float2(4.0, 2.0), i.cell.y);
    float side = max(abs(i.at.x), abs(i.at.y));
    float before = saturate(5.0 * (scene * i.position.w - 1.0));
    float share = min((drawn + thick) * i.shown, 1.0) * before * (1.0 - smoothstep(0.6, 1.0, side));
    float sun = Lines && Patches ? (drawn / gRain.density.y + thick) / max(drawn + thick, 1e-6)
                                : Lines ? saturate(drawn * 1e6) / gRain.density.y : saturate(thick * 1e6);
    float3 light = i.light + i.sun * sun;
    if (Local) light += fog_glow(i.place);
    return float4(light_within(light * share, kMostLight), share * kDropHides);
}

[shader("fragment")]
float4 fsSheet(SheetOut i) : SV_Target0 { return sheet_color<true, true, true>(i); }  // source: own, manual 38 "Rain"

[shader("fragment")]
float4 fsSheetPlain(SheetOut i) : SV_Target0 { return sheet_color<false, true, true>(i); }  // source: own, manual 38 "Rain"

[shader("fragment")]
float4 fsSheetLines(SheetOut i) : SV_Target0 { return sheet_color<false, true, false>(i); }  // source: own, manual 38 "Rain"

[shader("fragment")]
float4 fsSheetPatches(SheetOut i) : SV_Target0 { return sheet_color<false, false, true>(i); }  // source: own, manual 38 "Rain"
