// The rings drops leave on water (manual 37): two grids of cells, each with one drop a cycle.
module rain_rings;
import common;
import bindless;
import camera_rain;
#include "bindless_ops.slang"

static const float kRingWave = 209.4;     // the ring's waves in radians a metre: 3 cm crest to crest
static const float kRingWidth = 0.0004;   // the square of the metres over which they fall off to 1 / e
static const float kRingSpread = 0.35;    // metres a second
static const float kRingRepeat = 700.0;   // metres after which both grids repeat (gCamera.rain)

// source: wellons2018
uint ring_hash(uint x) {
    x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u; x *= 0x846ca68bu; x ^= x >> 16u;
    return x;
}
// Scale the upper 24 bits to a unit fraction. source: own, manual 07 "Shader arithmetic"
float ring_unit(uint h) { return float(h >> 8u) / 16777216.0; }

// whether the rain falls on a point: false under a roof of the map from above
// source: own, manual 38 "Rain and snow under a roof"
bool rain_falls(float3 position) {
#if JAGE_BINDLESS_SLOTS
    return true;
#else
    if (gCamera.overhead_map.x == kNoOverheadMap) return true;
    float4 at = float4(position, 1.0);
    float3 m = float3(dot(gCamera.overhead[0], at), dot(gCamera.overhead[1], at), dot(gCamera.overhead[2], at));
    if (any(m.xy <= 0.0) || any(m.xy >= 1.0) || m.z >= 1.0) return true;
    return m.z <= bindless_sample_level(gCamera.overhead_map.x, gCamera.overhead_map.y, m.xy, 0.0).r;
#endif
}

// a grid's slope at `p`: every cell's drop falls anew each cycle somewhere in it, its ring spreads and flattens for a second
// source: xxhash-spec, own, manual 37 "Rain rings"
float2 ring_slope(float2 p, float3 position, float2 dx, float2 dy, float cell, float seconds, uint cycles, float rain, uint grid) {
    int across = int(kRingRepeat / cell + 0.5);
    int2 c = int2(floor(p / cell));
    float2 slope = float2(0.0, 0.0);
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i) {
            int2 k = c + int2(i, j), wrapped = ((k % across) + across) % across;
            uint h = ring_hash(uint(wrapped.x) * 0x9e3779b1u ^ ring_hash(uint(wrapped.y) + grid * 0x85ebca77u));
            float turn = seconds + ring_unit(h), t = frac(turn);
            uint drop = ring_hash(h + (uint(turn) % cycles) * 0x9e3779b1u + 1u);
            if (ring_unit(drop) >= rain) continue;
            float2 centre = (float2(k) + 0.15 + 0.7 * float2(ring_unit(ring_hash(drop + 1u)), ring_unit(ring_hash(drop + 2u)))) * cell;
            float2 d = p - centre;
            float r = length(d), u = r - kRingSpread * t;
            if (u * u > 5.0 * kRingWidth) continue;
            if (!rain_falls(position - float3(d.x, 0.0, d.y))) continue;
            d /= max(r, 1e-4);
            // a ring's side a pixel cannot resolve along its spread flattens
            float seen = kRingWave * (abs(dot(d, dx)) + abs(dot(d, dy)));
            float height = 0.004 * (1.0 - t) * (1.0 - t) * exp(-u * u / kRingWidth - seen * seen / 24.0);
            slope += d * (height * (kRingWave * cos(kRingWave * u) - 2.0 * u / kRingWidth * sin(kRingWave * u)));
        }
    return slope;
}

public struct RainRings { public float3 normal; public float variance; };
// The water's normal under the rain, and the variance of the slopes that are too fine for the pixel, which roughen it. `rest` the surface's
// undisplaced xz, `dx` and `dy` the pixel's footprint on it, all relative to the render origin; `low` draws one of the two grids.

// source: own, manual 37 "Rain rings"
public RainRings rain_rings(float3 normal, float3 position, float2 rest, float2 dx, float2 dy, bool low) {
    RainRings o;
    o.normal = normal;
    o.variance = 0.0;
    if (gCamera.rain.w < 0.0) return o;
    float rain = camera_rain(position);
    if (rain <= 0.01) return o;
    float seen = kRingWave * sqrt(max(length(dx) * length(dy), 1e-12)), kept = exp(-seen * seen / 12.0);
    if (rain_falls(position)) o.variance = 0.018 * rain * (1.0 - kept);
    if (kept < 0.02) return o;
    float2 p = rest + gCamera.rain.yz;
    float2 slope = ring_slope(p, position, dx, dy, 0.3125, gCamera.rain.w, 4096u, rain, 0u);
    if (!low) slope += ring_slope(p, position, dx, dy, 0.4375, gCamera.rain.w * 0.828125 + 0.5, 3392u, rain, 1u);
    o.normal = normalize(normal - float3(slope.x, 0.0, slope.y));
    return o;
}
