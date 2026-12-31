// The water surface terms JAGE/Water and the water depth pre-pass share (manual 37): the ocean grid, the cascades, the flow.
module water_surface;
import bindless;
__exported import weather_zone;
__exported import shader_clock;
import cell_hash;
#include "bindless_ops.slang"

// WaterFrame of water_material.hpp as the shaders read it
public struct WaterWaves {
    public uint4 displacement;  // cascades 0 to 2 (RGBA16F x, y, z displacement and foam), w the sampler
    public uint4 derivatives;   // cascades 0 to 2 (RGBA16F height slopes x and z, displacement derivatives xx and zz), w the cascade count
    public float4 tiles;        // tile sizes, w the grid snap
    public float4 ocean;        // sea level, render distance, choppiness, foam bias
    public float4 texel;        // half a texel (texel centres sit at the lattice points): x of the two large cascades, y of the smallest
    public float4 pixel_x;      // the view ray's step a pixel to the right at unit view depth; w 1: an orthographic camera, the rays' origins step
    public float4 pixel_y;      // its step a pixel down
    public float4 wrap01;       // the render origin modulo cascade 0's tile (xy) and cascade 1's (zw): a rest position plus it reads the world's waves
    public float4 wrap2;        // xy the same for cascade 2
    public float4 phase[3];     // current scene directions into the retained wave frame; w of x and z: the shift per metre of height, of y: the render origin's height
    public float4 slope_variance;  // the cascades' mean squared slopes over time (render.cpp's slope_variances), w the fine ripples' tile (ripple_tile.hpp), 0 none
};

// source: own, manual 37 "The wave phase frame"
public float3 current_to_phase(WaterWaves w, float3 direction) {
    return float3(dot(w.phase[0].xyz, direction), dot(w.phase[1].xyz, direction), dot(w.phase[2].xyz, direction));
}
// source: own, manual 37 "The wave phase frame"
float3 phase_to_current(WaterWaves w, float3 direction) {
    return float3(dot(float3(w.phase[0].x, w.phase[1].x, w.phase[2].x), direction),
                  dot(float3(w.phase[0].y, w.phase[1].y, w.phase[2].y), direction),
                  dot(float3(w.phase[0].z, w.phase[1].z, w.phase[2].z), direction));
}

// The steps of a point on the water's plane a pixel to the right and a pixel down: the cascades' mip level (manual 37)
public struct WaveFootprint { public float3 dx; public float3 dy; };
// source: own, manual 37 "The cascades' mip level"
public WaveFootprint view_footprint(float4 pixel_x, float4 pixel_y, float3 ray, float view_depth, float3 plane) {
    bool parallel = pixel_x.w > 0.5;
    if (parallel) ray = cross(pixel_x.xyz, pixel_y.xyz);
    float scale = parallel ? 1.0 : view_depth;
    // a ray along the plane: its footprint ends at a thousand ray lengths
    float limit = max(1e-3 * length(ray), 1e-12);
    float facing = dot(ray, plane);
    facing = abs(facing) < limit ? (facing < 0.0 ? -limit : limit) : facing;
    WaveFootprint f;
    f.dx = (pixel_x.xyz - ray * (dot(pixel_x.xyz, plane) / facing)) * scale;
    f.dy = (pixel_y.xyz - ray * (dot(pixel_y.xyz, plane) / facing)) * scale;
    return f;
}
// source: own, manual 37 "The cascades' mip level"
public WaveFootprint wave_footprint(WaterWaves w, float3 ray, float view_depth, float3 plane) { return view_footprint(w.pixel_x, w.pixel_y, ray, view_depth, plane); }

// The weather zones whose seas a frame draws (manual 37, "The sea in weather zones") and the zone sea sets they read: set k (1 to
// sea_sets) its cascades 0 to 2; set 0 is the world's sea (WaterWaves).
public interface IZoneSeas : IWeatherZones {
    public uint sea_sets();
    public uint4 sea_displacement(uint k);
    public uint4 sea_derivatives(uint k);
}
// the waves of zone sea set k
// source: own, manual 37 "The sea in weather zones"
public WaterWaves sea_waves<Z : IZoneSeas>(WaterWaves w, Z zones, uint k) {
    WaterWaves z = w;
    z.displacement = uint4(zones.sea_displacement(k).xyz, w.displacement.w);
    z.derivatives = uint4(zones.sea_derivatives(k).xyz, w.derivatives.w);
    return z;
}

// the distance over which a cascade's displacement fades out: a few hundred of its waves, the largest to the horizon
// source: own, manual 37 "The cascades"
public float cascade_reach(WaterWaves w, uint c) { return c == 0u ? w.ocean.y * 0.5 : (c == 1u ? w.tiles.y : w.tiles.z) * 24.0; }
// source: own, manual 37 "The cascades"
public float cascade_fade(WaterWaves w, uint c, float distance) {
    float reach = cascade_reach(w, c);
    return 1.0 - smoothstep(reach * 0.5, reach, distance);
}

// the ocean's displacement at a rest position: every cascade at mip 0, faded by the distance to the camera (constant indices: the
// tables stay uniform per draw)
float3 cascade_displacement(WaterWaves w, uint table, float tile, float texel, float fade, float2 rest) {
    // source: own, manual 37 "The cascades"
    return table != 0u ? sample_bindless_level(table, w.displacement.w, rest / tile + texel, 0.0).xyz * fade : float3(0.0, 0.0, 0.0);
}
// source: own, manual 37 "The cascades"
public float3 ocean_displacement(WaterWaves w, float2 rest, float distance) {
    if (w.derivatives.w == 0u) return float3(0.0, 0.0, 0.0);
    float2 phase_rest = current_to_phase(w, float3(rest.x, 0.0, rest.y)).xz;
    float3 phase_displacement = cascade_displacement(w, w.displacement.x, w.tiles.x, w.texel.x, cascade_fade(w, 0u, distance), phase_rest + w.wrap01.xy)
                              + cascade_displacement(w, w.displacement.y, w.tiles.y, w.texel.x, cascade_fade(w, 1u, distance), phase_rest + w.wrap01.zw)
                              + cascade_displacement(w, w.displacement.z, w.tiles.z, w.texel.y, cascade_fade(w, 2u, distance), phase_rest + w.wrap2.xy);
    return phase_to_current(w, phase_displacement);
}

// the seas' displacement at a rest position, each set's by its share there (a share of 0 or 1 reads one sea alone)
// source: own, manual 37 "The sea in weather zones"
public float3 ocean_displacement_zoned<Z : IZoneSeas>(WaterWaves w, Z zones, float2 rest, float distance) {
    if (zones.zone_count() == 0u) return ocean_displacement(w, rest, distance);
    SeaShares s = sea_shares(zones, float3(rest.x, w.ocean.x, rest.y));
    float world = sea_share(s, 0u);
    float3 d = world > 0.0 ? ocean_displacement(w, rest, distance) * world : float3(0.0, 0.0, 0.0);
    for (uint k = 1u; k <= min(zones.sea_sets(), kZoneSeaSets); ++k) {
        float c = sea_share(s, k);
        if (c > 0.0) d += ocean_displacement(sea_waves(w, zones, k), rest, distance) * c;
    }
    return d;
}

// a vertex of the ocean grid (rings around the origin): the camera-centred rest position snapped to the grid, displaced by the seas
// the weather zones share there; camera, rest and result relative to the render origin `origin` (the sea level is the world's)
public float3 ocean_grid_position<Z : IZoneSeas>(WaterWaves w, Z zones, float3 grid, float3 camera, float3 origin, out float2 rest) {
    // source: own, manual 37 "The ocean grid and lakes"
    float snap = max(w.tiles.w, 1e-3);
    float2 phase = w.wrap2.zw;
    float2 centre = floor((camera.xz + phase) / snap + 0.5) * snap - phase;
    rest = grid.xz + centre;
    // the outer ring reaches below the horizon line: the grid ends past the far plane's reach
    float3 p = float3(rest.x, w.ocean.x - origin.y, rest.y);
    return p + ocean_displacement_zoned(w, zones, rest, length(rest - camera.xz));
}

// The surface slopes and foam of the cascades at a rest position; mip chains filter what the pixel's footprint (dx, dy) cannot resolve.
public struct WaveSlopes { public float2 slope; public float2 stretch; public float foam; };
// source: own, manual 37 "The cascades"
void add_cascade(inout WaveSlopes s, WaterWaves w, uint displacement, uint derivatives, float tile, float texel, float fade, float2 rest, float2 dx, float2 dy, float weight) {
    if (derivatives == 0u) return;  // a frame without this cascade has no table to read
    float2 uv = rest / tile + texel;
    float4 d = sample_bindless_grad(derivatives, w.displacement.w, uv, dx / tile, dy / tile);
    float foam = displacement != 0u ? sample_bindless_grad(displacement, w.displacement.w, uv, dx / tile, dy / tile).w : 0.0;
    s.slope += d.xy * weight;
    s.stretch += d.zw * fade * weight;
    s.foam += foam * weight;
}
// `first` 1 leaves the largest cascade out (the ripples of lakes and rivers)
// `world` 0: coordinates of their own (a river's), not rest positions; `scale` a whole number dividing the waves' lengths
WaveSlopes ocean_slopes_phase(WaterWaves w, float2 rest, float2 dx, float2 dy, float distance, uint first, float world, float scale) {
    // source: own, manual 37 "The cascades"
    WaveSlopes s;
    s.slope = float2(0.0, 0.0);
    s.stretch = float2(0.0, 0.0);
    s.foam = 0.0;
    float on = w.derivatives.w != 0u ? 1.0 : 0.0;
#if JAGE_SLOT_SEPARATE
    // WGSL reads the cascades in a loop: one slot ladder for the three instead of one each (manual 07, "Pass textures")
    for (uint c = 0u; c < 3u; ++c) {
        const float2 wrap = c == 0u ? w.wrap01.xy : (c == 1u ? w.wrap01.zw : w.wrap2.xy);
        add_cascade(s, w, w.displacement[c], w.derivatives[c], w.tiles[c], c == 2u ? w.texel.y : w.texel.x, cascade_fade(w, c, distance * 0.25), (rest + wrap * world) * scale, dx * scale, dy * scale, c == 0u && first != 0u ? 0.0 : on);
    }
#else
    add_cascade(s, w, w.displacement.x, w.derivatives.x, w.tiles.x, w.texel.x, cascade_fade(w, 0u, distance * 0.25), (rest + w.wrap01.xy * world) * scale, dx * scale, dy * scale, first == 0u ? on : 0.0);
    add_cascade(s, w, w.displacement.y, w.derivatives.y, w.tiles.y, w.texel.x, cascade_fade(w, 1u, distance * 0.25), (rest + w.wrap01.zw * world) * scale, dx * scale, dy * scale, on);
    add_cascade(s, w, w.displacement.z, w.derivatives.z, w.tiles.z, w.texel.y, cascade_fade(w, 2u, distance * 0.25), (rest + w.wrap2.xy * world) * scale, dx * scale, dy * scale, on);
#endif
    return s;
}
// source: own, manual 37 "The cascades"
public WaveSlopes ocean_slopes(WaterWaves w, float2 rest, float2 dx, float2 dy, float distance, uint first, float world, float scale) {
    if (world > 0.5) {
        rest = current_to_phase(w, float3(rest.x, 0.0, rest.y)).xz;
        dx = current_to_phase(w, float3(dx.x, 0.0, dx.y)).xz;
        dy = current_to_phase(w, float3(dy.x, 0.0, dy.y)).xz;
    }
    return ocean_slopes_phase(w, rest, dx, dy, distance, first, world, scale);
}
// the ocean's slopes and foam of the seas by their shares at the rest position: every set the frame evolves is read and weighs by its share
// source: own, manual 37 "The sea in weather zones"
public WaveSlopes ocean_slopes_zoned<Z : IZoneSeas>(WaterWaves w, Z zones, float2 rest, float2 dx, float2 dy, float distance) {
    WaveSlopes s = ocean_slopes(w, rest, dx, dy, distance, 0u, 1.0, 1.0);
    if (zones.zone_count() == 0u) return s;
    SeaShares sh = sea_shares(zones, float3(rest.x, w.ocean.x, rest.y));
    float world = sea_share(sh, 0u);
    s.slope *= world;
    s.stretch *= world;
    s.foam *= world;
    for (uint k = 1u; k <= min(zones.sea_sets(), kZoneSeaSets); ++k) {
        WaveSlopes z = ocean_slopes(sea_waves(w, zones, k), rest, dx, dy, distance, 0u, 1.0, 1.0);
        float c = sea_share(sh, k);
        s.slope += z.slope * c;
        s.stretch += z.stretch * c;
        s.foam += z.foam * c;
    }
    return s;
}

// a perceptual roughness with a slope variance the pixel's normal does not carry: GGX's alpha squared gains twice the variance
// source: tokuyoshi2021, own, manual 37 "Fine ripples"
public float rough_with(float roughness, float variance) {
    if (variance <= 0.0) return roughness;
    float alpha = roughness * roughness;
    return sqrt(sqrt(alpha * alpha + 2.0 * variance));
}

// a cascade's height slopes at a point at a mip level (its footprint in metres over the table's texel): what the light through the
// surface bends by; `scale` as in ocean_slopes
public float2 cascade_slope(WaterWaves w, uint cascade, float2 at, float foot, float scale) {
    // source: own, manual 37 "Underwater"
    uint table = w.derivatives[cascade];
    if (table == 0u || w.derivatives.w == 0u) return float2(0.0, 0.0);
    float tile = w.tiles[cascade], half_texel = cascade < 2u ? w.texel.x : w.texel.y;
    float2 wrap = cascade == 0u ? w.wrap01.xy : cascade == 1u ? w.wrap01.zw : w.wrap2.xy;
    float level = log2(max(foot * scale / (tile * 2.0 * half_texel), 1.0));
    return sample_bindless_level(table, w.displacement.w, (at + wrap) * scale / tile + half_texel, level).xy;
}
// how far the light spreads or gathers `reach` metres below the surface (the bend a slope gives times the depth): the area a bundle of
// rays keeps, one over its brightness
public float focus_area(WaterWaves w, uint cascade, float2 rest, float reach, float foot, float scale) {
    // source: own, manual 37 "Underwater"
    float2 at = current_to_phase(w, float3(rest.x, 0.0, rest.y)).xz;
#if JAGE_SLOT_SEPARATE
    float2 slopes[3];
    for (uint k = 0u; k < 3u; ++k) {
        float2 offset = float2(k == 1u ? foot : 0.0, k == 2u ? foot : 0.0);
        slopes[k] = cascade_slope(w, cascade, at + offset, foot, scale);
    }
    float2 sx = (slopes[1] - slopes[0]) / foot;
    float2 sz = (slopes[2] - slopes[0]) / foot;
#else
    float2 s = cascade_slope(w, cascade, at, foot, scale);
    float2 sx = (cascade_slope(w, cascade, at + float2(foot, 0.0), foot, scale) - s) / foot;
    float2 sz = (cascade_slope(w, cascade, at + float2(0.0, foot), foot, scale) - s) / foot;
#endif
    return (1.0 + reach * sx.x) * (1.0 + reach * sz.y) - reach * reach * sx.y * sz.x;
}

// the surface normal of slopes: the displaced surface's tangents (1 + Dxx, Sx, 0) and (0, Sz, 1 + Dzz)
// source: own, manual 37 "The cascades"
public float3 slope_normal(WaveSlopes s) {
    float2 stretch = max(float2(1.0, 1.0) + s.stretch, float2(0.2, 0.2));
    return normalize(float3(-s.slope.x / stretch.x, 1.0, -s.slope.y / stretch.y));
}

// Two flow phases half a cycle apart, cross-faded so neither shows its reset (UV-space flow of rivers and drifting lakes).
static const float2 kSecondPhase = float2(0.37, 0.61);  // the second phase reads the pattern elsewhere
public struct FlowPhases { public float2 offset0; public float2 offset1; public float blend; public float2 age; };  // age: seconds since each phase began
// source: vlachos2010, own, manual 37 "Flow fields"
public FlowPhases flow_phases(float2 velocity, float4 clock, float cycle) {
    FlowPhases f;
    cycle = max(cycle, 0.1);
    float p0 = clock_phase(clock, 1.0 / cycle), p1 = frac(p0 + 0.5);
    f.age = float2(p0, p1) * cycle;
    f.offset0 = -velocity * p0 * cycle;
    f.offset1 = -velocity * p1 * cycle + kSecondPhase;
    f.blend = abs(1.0 - 2.0 * p0);
    return f;
}

// A lake's or river's flow field and the wake at a point (manual 37): what the shading normal and the foam take
public struct FlowInput {
    public float4 rect;            // grid minimum minus the frame shift, one over its size
    public float4 rotation;        // world into the grid's tangent frame
    public float4 field;           // x its bindless index (0 none), yz half a texel in u and v, w the flow foam's strength
    public float streaks;          // the streaks' strength
    public float2 origin;          // the render origin's x and z: a rest position plus it is local coordinates for flow_rect
    public float2 world_origin;    // the fixed Flat world origin's x and z for world-locked procedural patterns
    public float2 wake_slope;      // the wake field's slope (water_wake.slang)
    public float wake_turbulence;  // the wake's churned water: it damps the ripples and the streaks
    public uint2 bubbles;          // the colour pass: the foam texture (shore_foam.hpp) and its sampler, 0 none
    public bool colour;            // the colour pass: the foam's noise too (the pre-pass needs the normal and the streaks alone)
    public float detail;           // the fine ripple band's strength (Water.detail), 0 none
    public float step;             // the colour pass under the temporal method: seconds since the frame before, 0 else
    public float ripple_scale;     // a lake's or river's ripples' lengths divided by it, a whole number (Water.ripple_scale)
    public float ripple_edge;      // a lake's band in metres inside its edge over which its own ripples blend in from the world's; 0 none
    public float2 ripple_half;     // the lake's half size in x and z (its uv runs from minus to plus it)
    public float4 ripple_sides;    // a lake: per side (-x, +x, -z, +z) the stretch another body meets (ripple_stretch), 0 none; a river (render.cpp's meet_lake): x its own read takes no flow field, y the lake's takes none, z its banks meet a lake, w that lake draws the river's own ripples up to them
    public float2 ripple_part;    // a lake with a map: the part of its box the map covers in x and in z (ripple_stretch)
    public float ripple_map;      // a lake's distance to the rivers inside its box, its bindless index, 0 none
    public float4 drift;           // a body without a field: its drift since each flow phase began (xy the first, zw the second)
    public float3 drift_state;     // x 1 while the flow has changed since, so drift holds, y the phases' blend, z a river's: 1 plus the blend of the lake its banks meet while lake_drift holds
    public float4 lake_drift;      // that lake's drift, in the world
    public bool low;               // the Low tier: the field's velocity, the two phases and turbulent foam alone
    public bool impact;
    public bool falling;
    public float4 vertex_flow;     // Low: the field's velocity (xz), turbulence and phase offset the vertex read, interpolated
};
// source: own, manual 37 "Reading a field"
public FlowInput no_flow(float2 origin) {
    FlowInput f;
    f.rotation = float4(0.0, 0.0, 0.0, 1.0);
    f.rect = float4(0.0, 0.0, 0.0, 0.0);
    f.field = float4(0.0, 0.0, 0.0, 0.0);
    f.streaks = 0.0;
    f.step = 0.0;
    f.origin = origin;
    f.world_origin = origin;
    f.wake_slope = float2(0.0, 0.0);
    f.wake_turbulence = 0.0;
    f.bubbles = uint2(0u, 0u);
    f.colour = false;
    f.detail = 0.0;
    f.ripple_scale = 1.0;
    f.ripple_edge = 0.0;
    f.ripple_half = float2(0.0, 0.0);
    f.ripple_sides = float4(0.0, 0.0, 0.0, 0.0);
    f.ripple_part = float2(0.0, 0.0);
    f.ripple_map = 0.0;
    f.drift = float4(0.0, 0.0, 0.0, 0.0);
    f.drift_state = float3(0.0, 0.0, 0.0);
    f.lake_drift = float4(0.0, 0.0, 0.0, 0.0);
    f.low = false;
    f.impact = false;
    f.falling = false;
    f.vertex_flow = float4(0.0, 0.0, 0.0, 0.0);
    return f;
}
// what the flow field brings to the colour: its foam, its streaks and the roughness they add
// calm: 1 where a river baked from its banks does not break; drift: the current; look: the foam's slopes and the share of light it gives back, 0 flat white
public struct FlowShade { public float foam; public float streak; public float roughness; public float variance; public float calm; public float4 unbent; public float2 drift; public float3 look; };

// below this speed (m/s) the two flow phases read the same ripples: still water keeps one standing pattern
static const float kFlowStill = 0.1;
// the second phase's noise offset (m) where the water moves: unrelated foam and streak breaks
static const float2 kFlowDecorrelate = float2(11.1, 6.9);
// below this foam amount (turbulence and speed) the water has no flow foam and skips its noise
static const float kFoamAmount = 0.05;

// the field's stream function is kept modulo this many m2/s (render.cpp's kStreamPeriod)
static const float kStreamPeriod = 32.0;
// source: own, manual 37 "Reading a field"
float unwrap_stream(float base, float s) { float d = s - base; return base + d - kStreamPeriod * floor(d / kStreamPeriod + 0.5); }

// source: eisele2021
float3 field_rotate(float4 q, float3 p) { return p + 2.0 * cross(q.xyz, cross(q.xyz, p) + q.w * p); }
// source: own, manual 37 "Reading a field"
public float2 flow_position(FlowInput fi, float3 world) { return field_rotate(fi.rotation, world).xz - fi.rect.xy; }

// the field's velocity (m/s, world x and z), turbulence and stream function at a world point; outside its rectangle the body's own flow; shear, vorticity and white are water_normal's to read
public struct FlowSample { public float2 velocity; public float turbulence; public float stream; public float inside; public float shear; public float vorticity; public float white; public float breaks; public float churn; };
// source: own, manual 37 "Reading a field"
public FlowSample flow_sample(FlowInput fi, uint sampler, float2 world_xz, float2 own) {
    uint field = uint(fi.field.x + 0.5);
    float2 uv = world_xz * fi.rect.zw;
    // the outermost half cell fades to the body's flow, so the rectangle's edge leaves no seam
    float2 edge = saturate(min(uv, 1.0 - uv) / max(fi.field.yz, float2(1e-6, 1e-6)));
    float inside = edge.x * edge.y;
    float2 at = clamp(uv, fi.field.yz, 1.0 - fi.field.yz);
    // the texture holds the cells in its left half and their shear (1/s) and vorticity in its right half
    float4 c = sample_bindless_level(field, sampler, float2(at.x * 0.5, at.y), 0.0);
    FlowSample o;
    float3 current = field_rotate(float4(-fi.rotation.xyz, fi.rotation.w), float3(c.x, 0.0, c.y));
    o.velocity = lerp(own, current.xz, inside);
    o.turbulence = saturate(c.z) * inside;
    o.shear = 0.0;
    o.vorticity = 0.0;
    o.white = 0.0;
    o.breaks = 1.0;
    o.churn = 0.0;
    o.stream = 0.0;
    o.inside = inside;
    // the stream function's four texels in one gather (Low draws no streaks), unwrapped against the first before they blend
    if (!fi.low) {
        float2 cells = 0.5 / max(fi.field.yz, float2(1e-6, 1e-6));
        float2 t = at * cells - 0.5, f = t - floor(t);
        float4 g = bindless_gather_alpha(field, sampler, float2(at.x * 0.5, at.y));
        float s00 = g.w, s10 = unwrap_stream(s00, g.z), s01 = unwrap_stream(s00, g.x), s11 = unwrap_stream(s00, g.y);
        o.stream = lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);
    }
    return o;
}

// each point's own start of the flow phases (in cycles): 1.5 times value noise of the world position at 70 m
// source: own, manual 37 "Flow fields"
public float flow_phase_offset(float2 world_xz) { return 1.5 * foam_noise(world_xz / 70.0 + 13.1); }

// value noise for the foam's and the flow's breakup
// source: hoskins2014
float hash12(float2 p) { float3 q = frac(float3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return frac((q.x + q.y) * q.z); }
// source: gonzalez2015, own, manual 37 "Flow foam"
public float foam_noise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash12(i), b = hash12(i + float2(1.0, 0.0)), c = hash12(i + float2(0.0, 1.0)), d = hash12(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// The fine ripple band: the smallest cascade read again at a quarter and a seventh of its tile, turned a quarter turn and mirrored
// (symmetries of its lattice, so the render origin's wrap stays exact); its mips fade it where a pixel spans its ripples
public float2 fine_ripples(WaterWaves w, float2 coords, float2 dx, float2 dy, float world, float turn, float scale) {
    // source: own, manual 37 "Fine ripples"
    if (w.derivatives.w == 0u || w.derivatives.z == 0u) return float2(0.0, 0.0);
    float2 c = (coords + w.wrap2.xy * world) * (turn * scale);
    dx *= scale;
    dy *= scale;
    float t4 = w.tiles.z / 4.0, t7 = w.tiles.z / 7.0;
    float2 q = float2(c.y, -c.x), qx = float2(dx.y, -dx.x) * turn, qy = float2(dy.y, -dy.x) * turn;
#if !JAGE_SLOT_SEPARATE
    float2 a = sample_bindless_grad(w.derivatives.z, w.displacement.w, q / t4 + w.texel.y, qx / t4, qy / t4).xy;
#endif
    float2 m = float2(-c.x, c.y), mx = float2(-dx.x, dx.y) * turn, my = float2(-dy.x, dy.y) * turn;
#if JAGE_SLOT_SEPARATE
    float2 sum = float2(0.0, 0.0);
    for (uint k = 0u; k < 2u; ++k) {
        const float t = k == 0u ? t4 : t7;
        const float2 r = sample_bindless_grad(w.derivatives.z, w.displacement.w, (k == 0u ? q : m) / t + w.texel.y, (k == 0u ? qx : mx) / t, (k == 0u ? qy : my) / t).xy;
        sum += k == 0u ? float2(-r.y, r.x) * 0.55 : float2(-r.x, r.y) * 0.45;
    }
    return sum * turn;
#else
    float2 b = sample_bindless_grad(w.derivatives.z, w.displacement.w, m / t7 + w.texel.y, mx / t7, my / t7).xy;
    // each slope back into the unturned frame
    return (float2(-a.y, a.x) * 0.55 + float2(-b.x, b.y) * 0.45) * turn;
#endif
}

// Fine ripples near the camera `ago` seconds before: two unlike layers that drift their own ways, `weight` their shares, the slopes' mean square 1
// source: own, manual 37 "Fine ripples"
float2 near_ripples(WaterWaves w, float2 a, float2 b, float2 weight, float2 dx, float2 dy, float scale, float4 clock, float ago) {
    uint tile = uint(w.slope_variance.w);
    float ta = w.tiles.z / (kNearTiles.x * scale), tb = w.tiles.z / (kNearTiles.y * scale);
    float2 pa = a + w.wrap2.xy, pb = b + w.wrap2.xy, sum = float2(0.0, 0.0);
    float2 va = pa / ta + float2(clock_phase(clock, 0.1125), clock_phase(clock, 0.046875)) - ago * float2(0.1125, 0.046875);
    float2 vb = float2(pb.y, -pb.x) / tb + float2(-clock_phase(clock, 0.0609375), clock_phase(clock, 0.0825)) + ago * float2(0.0609375, -0.0825);
    if (weight.x > 0.0) sum += (sample_bindless_grad(tile, w.displacement.w, va, dx / ta, dy / ta).xy * 255.0 - 128.0) * (weight.x * kNearStep);
    if (weight.y > 0.0) {
        float2 s = (sample_bindless_grad(tile, w.displacement.w, vb, float2(dx.y, -dx.x) / tb, float2(dy.y, -dy.x) / tb).zw * 255.0 - 128.0) * (weight.y * kNearStep);
        sum += float2(-s.y, s.x);
    }
    return sum * rsqrt(max(dot(weight, weight), 1e-4));
}
// A footprint that also spans the way `run` of the water: ripples shorter than it would jump and not run
// source: own, manual 37 "Fine ripples"
void blur_along(inout float2 dx, inout float2 dy, float2 run) {
    float a = dx.x * dx.x + dy.x * dy.x + run.x * run.x, b = dx.x * dx.y + dy.x * dy.y + run.x * run.y, c = dx.y * dx.y + dy.y * dy.y + run.y * run.y;
    float mid = 0.5 * (a + c), apart = sqrt(0.25 * (a - c) * (a - c) + b * b);
    float slack = 0.001 * mid + 1e-12;  // a round footprint keeps its axes
    float2 axis = a >= c ? float2(mid + apart - c + slack, b) : float2(b, mid + apart - a + slack);
    axis *= rsqrt(dot(axis, axis));
    dx = axis * sqrt(mid + apart);
    dy = float2(-axis.y, axis.x) * sqrt(max(mid - apart, 0.0));
}
static const float kNearBend = 0.2;  // the share of the fine ripples' slope that bends the view of the bed: all of it would chop it up
static const float kNearExposure = 0.04;  // seconds of the current's way the ripples blur over, as an exposure
static const float2 kNearTiles = float2(9.0, 4.0);  // the layers' repeats in the smallest cascade's tile, whole: waves of 3 to 30 and 7 to 70 cm
static const float kNearStep = 1.0 / 31.75;  // ripple_tile.cpp's kStep: a byte's step in root mean square slopes
static const float kNearWind = 0.32, kNearCurrent = 0.0064;  // their mean square slope: the smallest cascade's times this, and a current's from 1.5 m/s

// the share of the fine ripples' slope variance a footprint averages away: each layer's octaves, from a 170th of its tile, hold it alike
// source: own, manual 37 "Fine ripples"
float near_lost(WaterWaves w, float foot, float scale) { return dot(saturate(log2(max(foot * scale / w.tiles.z, 1e-9) * 170.0 * kNearTiles) / 3.1), float2(0.5, 0.5)); }

// the share of a table's slope variance a footprint averages away: its mip level over its octaves, which hold the variance alike
// source: own, manual 37 "Fine ripples"
float lost_share(float foot, float n, float tile) { return saturate(log2(foot * n / tile) / max(log2(n), 1.0)); }

// The slope variance of the small cascades and the fine band a pixel's footprint averages away (Toksvig's measure): what the pixel's
// one normal cannot show, as roughness
float lost_variance(WaterWaves w, float2 dx, float2 dy, float detail, float scale) {
    // source: own, manual 37 "Fine ripples"
    float foot = max(max(length(dx), length(dy)), 1e-6) * scale, n1 = 0.5 / max(w.texel.x, 1e-6), n2 = 0.5 / max(w.texel.y, 1e-6);
    float fine = 0.3025 * lost_share(foot, n2, w.tiles.z / 4.0) + 0.2025 * lost_share(foot, n2, w.tiles.z / 7.0);
    return w.slope_variance.y * lost_share(foot, n1, w.tiles.y) + w.slope_variance.z * (lost_share(foot, n2, w.tiles.z) + detail * detail * fine);
}

// The two small cascades' slopes at `coords` with the fine band times `detail`; `turn` -1 reads them turned half a turn about the
// point, where each mode meets its own conjugate: unrelated to the unturned pattern at any lag
float2 ripple_slopes(WaterWaves w, float2 coords, float2 dx, float2 dy, float world, float turn, float detail, float scale) {
    // source: own, manual 37 "Fine ripples"
    float2 slope = float2(0.0, 0.0);
    if (w.derivatives.w == 0u) return slope;
    float2 fine = detail > 0.0 ? fine_ripples(w, coords, dx, dy, world, turn, scale) * detail : float2(0.0, 0.0);
    float2 c1 = (coords + w.wrap01.zw * world) * (turn * scale), c2 = (coords + w.wrap2.xy * world) * (turn * scale);
    float2 fx = dx * scale, fy = dy * scale;
#if JAGE_SLOT_SEPARATE
    for (uint k = 0u; k < 2u; ++k) {
        const uint table = k == 0u ? w.derivatives.y : w.derivatives.z;
        const float tile = k == 0u ? w.tiles.y : w.tiles.z;
        if (table != 0u) slope += sample_bindless_grad(table, w.displacement.w, (k == 0u ? c1 : c2) / tile + (k == 0u ? w.texel.x : w.texel.y), fx * (turn / tile), fy * (turn / tile)).xy;
    }
#else
    if (w.derivatives.y != 0u) slope += sample_bindless_grad(w.derivatives.y, w.displacement.w, c1 / w.tiles.y + w.texel.x, fx * (turn / w.tiles.y), fy * (turn / w.tiles.y)).xy;
    if (w.derivatives.z != 0u) slope += sample_bindless_grad(w.derivatives.z, w.displacement.w, c2 / w.tiles.z + w.texel.y, fx * (turn / w.tiles.z), fy * (turn / w.tiles.z)).xy;
#endif
    slope *= turn;
    slope += fine;
    return slope;
}
#if JAGE_SLOT_SEPARATE
// WGSL's flow reads its ripples in one loop: sums a (up to two reads), b (two, turned) and c (one), one slot ladder site for all of them
struct RippleSums { float2 a; float2 b; float2 c; };
// source: own, manual 37 "Fine ripples"
RippleSums ripple_sums(WaterWaves w, float2 a0, float2 a1, uint na, float2 b0, float2 b1, uint nb, float2 c0, uint nc, float2 dx, float2 dy, float world, float detail, float scale) {
    RippleSums r;
    r.a = float2(0.0, 0.0);
    r.b = float2(0.0, 0.0);
    r.c = float2(0.0, 0.0);
    for (uint j = 0u; j < 5u; ++j) {
        const bool to_a = j < 2u, to_b = j >= 2u && j < 4u;
        const uint k = to_a ? j : (to_b ? j - 2u : 0u);
        if (to_a ? k >= na : (to_b ? k >= nb : nc == 0u)) continue;
        const float2 at = to_a ? (k == 0u ? a0 : a1) : (to_b ? (k == 0u ? b0 : b1) : c0);
        const float2 slope = ripple_slopes(w, at, dx, dy, world, to_b ? -1.0 : 1.0, detail, scale);
        r.a += to_a ? slope : float2(0.0, 0.0);
        r.b += to_b ? slope : float2(0.0, 0.0);
        r.c += !to_a && !to_b ? slope : float2(0.0, 0.0);
    }
    return r;
}
#endif

// The flow's noise at an advected world point: x foam (two octaves drawn out along the stream, holed by a lace of finer noise), y
// where the streak lines break, z boils (upwellings: round glassy patches), w the streaks' waver. `colour` false (the pre-pass): no foam
float4 flow_noise(float2 p, float2 along, float pixel, bool colour) {
    // source: own, manual 37 "Flow foam"
    float breaks = foam_noise(p / 4.5 + 31.3), boils = foam_noise(p / 6.5 + 51.7), waver = foam_noise(p / 9.0 + 17.9);
    if (!colour) return float4(0.0, breaks, boils, waver);
    float coarse = 0.5 * (foam_noise((p + along * 0.9) / 2.6) + foam_noise((p - along * 0.9) / 2.6 + 7.3));
    float fine = 0.5 * (foam_noise((p + along * 0.3) / 0.75 + 3.1) + foam_noise((p - along * 0.3) / 0.75 + 11.7));
    // what the pixel cannot resolve averages out
    fine = lerp(fine, 0.5, saturate(pixel / 0.4 - 0.5));
    return float4(0.62 * coarse + 0.38 * fine, breaks, boils, waver);
}
// The eddies a shear layer rolls up (manual 37): cells of kEddyCell metres riding with the water, each turning what lies
// within kEddyRadius of its jittered centre by half the vorticity its core gathers times `age`, at most kEddyTurn; dx and dy follow the warp
public static const float kEddyCell = 6.0;
static const float kEddyJitter = 0.6, kEddyRadius = 2.4, kEddyCore = 3.0, kEddyTurn = 12.566371;
// the drift's Jacobian of a parallel layer after `age`: x - v(x) age shifts a footprint step along the flow by age vorticity (side . step)
// source: own, manual 37 "Flow foam"
public void drift_footprint(float2 dir, float vorticity, float age, inout float2 dx, inout float2 dy) {
    float2 side = float2(-dir.y, dir.x);
    float s = vorticity * age;
    dx += s * dot(side, dx) * dir;
    dy += s * dot(side, dy) * dir;
}
// source: own, manual 37 "Flow foam"
public float2 eddy_centre(float2 p) {
    float2 c = floor(p / kEddyCell);
    return (c + 0.5) * kEddyCell + 2.0 * kEddyJitter * (float2(hash12(c + 17.3), hash12(c + 71.9)) - 0.5);
}
// source: own, manual 37 "Flow foam"
public float2 eddy_wound(float2 p, float vorticity, float age, inout float2 dx, inout float2 dy) {
    float k = clamp(-0.5 * kEddyCore * vorticity * age, -kEddyTurn, kEddyTurn);
    if (k == 0.0) return p;
    float2 centre = eddy_centre(p);
    float2 d = p - centre;
    float r = length(d);
    float w = saturate(1.0 - r / kEddyRadius);
    if (w <= 0.0) return p;
    float turn = k * w * w;
    float st = sin(turn), ct = cos(turn);
    float2 rd = float2(d.x * ct - d.y * st, d.x * st + d.y * ct);
    // the warp's Jacobian: the rotation, and the turn's change with the radius along the rotated perpendicular
    float2 grad = (-2.0 * k * w / kEddyRadius) * d / max(r, 1e-6), perp = float2(-rd.y, rd.x);
    dx = float2(dx.x * ct - dx.y * st, dx.x * st + dx.y * ct) + perp * dot(grad, dx);
    dy = float2(dy.x * ct - dy.y * st, dy.x * st + dy.y * ct) + perp * dot(grad, dy);
    return centre + rd;
}
// Thin lines strung along the flow, in frames of kFoamFrame metres that each turn about their own middle; dx, dy the footprint (m)
// source: own, manual 37 "Flow foam"
float shear_foam(float2 p, float2 dir, float2 dx, float2 dy, float amount) {
    float2 across = float2(-dir.y, dir.x);
    float span = max(abs(dot(dx, across)), abs(dot(dy, across)));
    float threshold = 0.78 - 0.06 * amount, soft = clamp(2.5 * span, 0.05, 0.25);
    // the 0.1 m octave fades to its mean before a pixel spans it
    float fade = saturate(span / 0.07 - 0.4);
    float cover = 0.0;
    for (uint k = 0u; k < 2u; ++k) {
        float2 at = p / kFoamFrame + 0.5 * float(k), cell = floor(at), local = at - cell - 0.5;
        // two lattices half a frame apart: where one's window closes the other's is open
        float window = saturate(1.6 - 3.2 * max(abs(local.x), abs(local.y)));
        float2 q = kFoamFrame * float2(dot(local, dir), dot(local, across)) + 64.0 * float2(hash12(cell + 7.0 * float(k) + 3.1), hash12(cell + 11.0 * float(k) + 47.3));
        float g = 0.65 * foam_noise(float2(q.x / 4.0, q.y / 0.3)) + 0.35 * lerp(foam_noise(float2(q.x / 1.4, q.y / 0.1) + 41.3), 0.5, fade);
        cover = max(cover, window * smoothstep(threshold - soft, threshold + soft, g));
    }
    return lerp(cover, kFoamCover, saturate(span / 0.3 - 0.3)) * amount;
}
// a frame of the lines (m): the flow's direction changes little across it
static const float kFoamFrame = 7.0;
// the lines' mean cover of the water where they foam fully
static const float kFoamCover = 0.1;
// the foam's amount from the shear (1/s): none under kShearOnset, all from kShearFull
static const float kShearOnset = 0.15, kShearFull = 0.4;
static const float kChurnFoam = 0.6;  // the foam's amount where a baked river breaks without shear

// Foam as bubbles and the walls between holes, `white` its mean, of which a phase of the flow shows `share` by wider holes
// source: own, manual 37 "Flow foam"
float4 foam_bubbles(uint2 texture, float2 p, float2 dx, float2 dy, float white, float share) {
    // the read is anisotropic: it blurs over the pixel's span across the view or a quarter of its span along it
    float across = length(dx), along = length(dy), blur = max(min(across, along), 0.25 * max(across, along));
    float wide = smoothstep(0.02, 0.1, blur), far = smoothstep(0.04, 0.16, blur);
    float density = saturate(white / 0.9) * share;
    if (density <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    const float4 even = density * float4(0.85, 0.0, 0.0, 0.6);
    float4 near = even, mid = even;
#if !JAGE_BINDLESS_SLOTS
    float2 at = p / kBubbleTile, ax = dx / kBubbleTile, ay = dy / kBubbleTile;
    if (wide < 1.0) near = foam_walls(sample_bindless_grad(texture.x, texture.y, frac(at), ax, ay), density, blur);
    if (wide > 0.0 && far < 1.0) mid = foam_walls(sample_bindless_grad(texture.x, texture.y, frac(0.25 * at), 0.25 * ax, 0.25 * ay), density, 0.25 * blur);
#endif
    return lerp(lerp(near, mid, wide), even, far) * 0.9;
}
// the walls between the holes, which cover the share `density` of the water at any softness: every value of the texture is as frequent
// source: own, manual 37 "Flow foam"
float4 foam_walls(float4 foam, float density, float blur) {
    float soft = max(min(0.7 + 300.0 * blur * blur, 2.0 * min(density, 1.0 - density)), 1e-3);
    float over = foam.r + (foam.g - 0.5) * 0.2 * (1.0 - smoothstep(0.005, 0.03, blur)) - 1.0 + density;
    // a film at the rim that lets the water through, thick and bright in the middle of a wall
    float thick = saturate(over / (0.9 * density + 0.15)), cover = saturate(over / soft + 0.5) * lerp(saturate(0.3 + 25.0 * min(blur, 0.02)), 1.0, saturate(2.5 * thick));
    return cover * float4(1.0, 5.0 * (foam.ba - 0.5), lerp(0.55, 1.0, thick) * (0.7 + 0.3 * foam.g));
}
// metres a repeat of the foam's texture: holes of 4 to 40 cm, bubbles of 2 and 5 cm
static const float kBubbleTile = 2.0;

// Foam torn into lace: threads along the ridges of a noise at two scales, their holes wider where the cover is thin
// source: own, manual 37 "Flow foam"
float4 foam_lace(uint2 bubbles, float2 p, float2 dx, float2 dy, float cover, float share, float pixel) {
    if (cover <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    if (bubbles.x != 0u) return foam_bubbles(bubbles, p, dx, dy, kFoamTorn * cover, share);
    float far = saturate(pixel / 0.12 - 0.5);
    if (far >= 1.0) return flat_foam(kFoamTorn * cover * share);
    float2 turned = float2(0.8 * p.x - 0.6 * p.y, 0.6 * p.x + 0.8 * p.y);
    float ridge = 1.0 - 0.6 * abs(2.0 * foam_noise(turned / 0.34 + 71.3) - 1.0) - 0.4 * abs(2.0 * foam_noise(p / 0.11 + 5.9) - 1.0);
    float hole = 0.5 + 0.3 * (1.0 - cover);
    return flat_foam(lerp(smoothstep(hole, hole + 0.2, ridge) * saturate(4.0 * cover), kFoamTorn * cover, far) * share);
}
static const float kFoamTorn = 0.65;
// source: own, manual 37 "Flow foam"
float4 flat_foam(float cover) { return float4(cover, 0.0, 0.0, cover); }

// Foam where a river's water breaks and at its edge: patches a few decimetres wide torn into threads, at `p` that rides with the water
// source: own, manual 37 "Flow foam"
public float4 torn_foam(uint2 bubbles, float2 p, float2 dx, float2 dy, float amount, float share) {
    if (amount <= 0.0 || share <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    float pixel = max(length(dx), length(dy));
    float far = saturate(pixel / 0.12 - 0.5);
    float2 turned = float2(0.8 * p.x - 0.6 * p.y, 0.6 * p.x + 0.8 * p.y);
    float patches = 0.55 * foam_noise(p / 0.9 + 23.7) + 0.45 * foam_noise(turned / 0.37 + 41.3);
    float cover = lerp(smoothstep(0.5, 0.85, patches + 0.22 * amount), kPatchCover * amount, saturate(pixel / 0.4 - 0.5)) * amount;
    if (bubbles.x != 0u) return foam_bubbles(bubbles, p, dx, dy, kPatchTorn * cover, share);
    if (far >= 1.0) return flat_foam(kPatchTorn * cover * share);
    float ridge = 1.0 - 0.55 * abs(2.0 * foam_noise(turned / 0.26 + 71.3) - 1.0) - 0.45 * abs(2.0 * foam_noise(p / 0.09 + 5.9) - 1.0);
    float hole = 0.72 - 0.14 * cover;
    return flat_foam(lerp(smoothstep(hole, hole + 0.14, ridge) * saturate(3.0 * cover), kPatchTorn * cover, far) * share);
}
// the foam of a pixel, its look weighted by what covers it
// source: own, manual 37 "Flow foam"
void lay_foam(inout FlowShade fs, float4 foam, float strength) {
    float cover = saturate(foam.x * strength);
    if (cover <= fs.foam) return;
    fs.foam = cover;
    fs.look = foam.yzw / foam.x;
}
// the patches' mean cover at full amount, and the share of it that the threads leave white
static const float kPatchCover = 0.59, kPatchTorn = 0.52;
// foam of one phase where the noise passes the threshold the speed and turbulence lower; the streaks' breaks and waver; the boils
// source: own, manual 37 "Flow foam"
float4 flow_marks(float4 n, float amount, float boiling) {
    float threshold = 0.74 - 0.4 * amount;
    float foam = smoothstep(threshold, threshold + 0.12, n.x) * saturate((amount - kFoamAmount) * 10.0);
    return float4(foam, smoothstep(0.42, 0.66, n.y), smoothstep(0.7, 0.84, n.z) * boiling, n.w);
}
// streak lines along the streamlines: contours of the stream function at two spacings, wavering and of changing width, faded where a
// pixel spans a line
float stream_lines(float stream, float speed, float pixel, float waver) {
    // source: own, manual 37 "Flow foam"
    float across = speed * pixel;  // m2/s of the stream function a pixel spans
    float at = stream + (waver - 0.5) * 1.6;
    float fine = lerp(foam_noise(float2(at / 1.3, 0.37)), 0.5, saturate(across / 0.65 - 0.5));
    float coarse = lerp(foam_noise(float2(at / 4.6, 5.71)), 0.5, saturate(across / 2.3 - 0.5));
    float edge = 0.5 + 0.12 * waver;
    return smoothstep(edge, edge + 0.22, 0.7 * fine + 0.3 * coarse);
}

// the band's width wavers by noise at 9 m, up to 0.35 of it
static const float kBandWaver = 0.35;
// source: own, manual 37 "Flow foam"
float band_waver(FlowInput fi, float2 rest) { return 1.0 + kBandWaver * (2.0 * foam_noise((rest + fi.world_origin) / 9.0 + 5.3) - 1.0); }
// How far inside its bank band a river's point is, `banks` bands from the left and the right bank that meets a lake: 0 on one, 1 from the
// band's inner edge in
float bank_band(FlowInput fi, float2 banks, float2 rest) {
    // source: own, manual 37 "Flow foam"
    float d = min(banks.x, banks.y);
    if (fi.ripple_sides.z < 0.5 || d >= 1.0 + kBandWaver) return 1.0;
    return smoothstep(0.0, band_waver(fi, rest), d);
}
// A side's stretch another body meets as fractions of the side from its least end: start * 4096 + end in 4095ths, exact in a float
// source: own, manual 37 "A body's own ripples"
float2 ripple_stretch(float packed) {
    uint q = uint(packed);
    return float2(float(q >> 12u), float(q & 4095u)) / 4095.0;
}
static const float kRippleMapSize = 256.0;  // ripple_map.hpp's

// How far inside a lake's own-ripple band a point is: its distance to the stretches of its sides another body meets, 0 on one, 1 from
// the band's inner edge in (wavering by noise at 9 m, up to 0.35 of its width), past a stretch's ends, and for the world's ripples
float ripple_band(FlowInput fi, uint sampler, float2 uv, float2 rest, float scale, float strength) {
    // source: own, manual 37 "A body's own ripples"
    bool mapped = fi.ripple_map > 0.5;
    if (fi.ripple_edge <= 0.0 || (scale == 1.0 && strength == 1.0) || !(any(fi.ripple_sides > 0.5) || mapped)) return 1.0;
    float2 h = fi.ripple_half;
    float d = 1e30;
    [unroll]
    for (uint side = 0u; side < 4u; ++side) {
        float packed = fi.ripple_sides[side];
        float2 st = ripple_stretch(packed);
        bool x_side = side < 2u;
        float across = x_side ? (side == 0u ? h.x + uv.x : h.x - uv.x) : (side == 2u ? h.y + uv.y : h.y - uv.y);
        float along = x_side ? uv.y + h.y : uv.x + h.x, span = x_side ? 2.0 * h.y : 2.0 * h.x;
        float beyond = max(max(st.x * span - along, along - st.y * span), 0.0);
        float off = beyond > 0.0 ? sqrt(across * across + beyond * beyond) : across;
        if (packed > 0.5) d = min(d, off);
    }
#if !JAGE_BINDLESS_SLOTS
    if (mapped) {
        float2 part_x = ripple_stretch(fi.ripple_part.x), part_z = ripple_stretch(fi.ripple_part.y);
        float2 at = ((uv + h) / (2.0 * h) - float2(part_x.x, part_z.x)) / float2(part_x.y - part_x.x, part_z.y - part_z.x);
        if (all(at >= 0.0) && all(at <= 1.0)) {
            float2 texel = (at * (kRippleMapSize - 1.0) + 0.5) / kRippleMapSize;
            d = min(d, max(sample_bindless_level(uint(fi.ripple_map + 0.5), sampler, texel, 0.0).x, 0.0) * 1.5 * fi.ripple_edge);
        }
    }
#endif
    return smoothstep(0.0, fi.ripple_edge * band_waver(fi, rest), d);
}
// slopes in the wave phase frame, turned into the current world
// source: own, manual 37 "The wave phase frame"
float2 slope_from_phase(WaterWaves w, float2 slope) {
    float3 current_normal = normalize(phase_to_current(w, normalize(float3(-slope.x, 1.0, -slope.y))));
    return -current_normal.xz / max(current_normal.y, 1e-4);
}
// The water's shading normal (the colour pass and the pre-pass): every cascade on the ocean, two flow phases of ripples on lakes and
// rivers (with a flow field per point, manual 37), the wake's slope over all
public float3 water_normal<Z : IZoneSeas>(WaterWaves w, Z zones, uint kind, float2 rest, float4 uv, float3 flow, float3 up, float distance, float4 clock, float4 p1, float2 flow_xz, float3 position, float3 ray, float view_depth, FlowInput fi, out WaveSlopes s, out FlowShade fs) {
    // source: own, manual 37 "Surface detail"
    WaveFootprint foot = wave_footprint(w, ray, view_depth, up);
    fs = (FlowShade)0;
    float4 calmer = float4(0.0, 0.0, 0.0, 0.0);  // the part of the fine ripples that does not bend the bed, now and a frame before
    if (kind == 2u && fi.falling) {
        float speed = max(abs(p1.y), 0.2);
        float flight = (sqrt(speed * speed + 19.62 * max(uv.y, 0.0)) - speed) / 9.81;
        float phase = clock_phase(clock, 1.0) - flight;
        float lane = foam_noise(float2(uv.x * 6.0, flight * 1.4));
        float bend = 0.04 * sin(6.2831853 * (phase + lane));
        float strand = foam_noise(float2((uv.x + bend) * 21.0, flight * 2.0));
        float surge = 0.5 + 0.5 * sin(6.2831853 * (3.0 * phase + 1.6 * lane));
        fs.foam = saturate((0.08 + 0.78 * smoothstep(0.27, 0.83, strand) * (0.25 + 0.75 * surge)) * fi.field.w);
        fs.streak = smoothstep(0.4, 0.9, lane) * (0.4 + 0.6 * surge);
        fs.roughness = 0.07 + 0.2 * fs.foam;
        s.slope = float2(0.38 * (strand - 0.5), 0.12 * (surge - 0.5));
        s.stretch = float2(0.0, 0.0);
        s.foam = 0.0;
        return normalize(up + cross(up, flow) * s.slope.x + flow * s.slope.y);
    }
    float ripples = 1.0 - 0.8 * saturate(fi.wake_turbulence);
    if (kind == 0u) {
        s = ocean_slopes_zoned(w, zones, rest, foot.dx.xz, foot.dy.xz, distance);
        s.slope *= ripples;
        float3 current_normal = normalize(phase_to_current(w, slope_normal(s)));
        float inverse_y = 1.0 / max(current_normal.y, 1e-4);
        s.slope = -current_normal.xz * inverse_y * max(float2(1.0, 1.0) + s.stretch, float2(0.2, 0.2));
    } else {
        // a body with its own ripples blends them in from the world's over a band inside its edge, a river its current's from those of the
        // lake its banks meet (manual 37)
        float own_scale = fi.ripple_scale, own_strength = p1.w;
        float inner = kind == 2u ? bank_band(fi, uv.zw, rest) : ripple_band(fi, w.displacement.w, uv.xy, rest, own_scale, own_strength);
        // a river's coordinates run across and along it
        float3 along = normalize(float3(flow.x, 0.0, flow.z) + float3(0.0, 0.0, 1e-5));
        float3 across = float3(-along.z, 0.0, along.x);
        // the same pattern at another strength blends in one read
        uint reads = inner < 1.0 && (own_scale != 1.0 || kind == 2u) ? 2u : 1u;
        float first_strength = reads == 2u || inner >= 1.0 ? own_strength : 1.0 + (own_strength - 1.0) * inner;
        float2 first_slope = float2(0.0, 0.0);
        FlowShade first_shade = fs;
        // the fine ripples: how far each layer rode with the current, their shares, the mean square slope
        float2 near_a = float2(0.0, 0.0), near_b = float2(0.0, 0.0), near_weight = float2(1.0, 1.0);
        float2 near_run = float2(0.0, 0.0), near_span = float2(0.0, 0.0);  // the current now, and the one the ripples blur over
        float near_square = kNearWind * w.slope_variance.z;
#if JAGE_BINDLESS_SLOTS
        const bool near = false;
#else
        const bool near = fi.detail > 0.0 && w.slope_variance.w > 0.5;
#endif
        const float fine_detail = near ? 0.0 : fi.detail;
        for (uint pass = 0u; pass < reads; ++pass) {
            // a river's second read is the lake's at that place: the world's coordinates, the lake's drift
            uint frame = pass == 0u ? kind : 1u;
            bool own = pass == 0u || (kind == 2u && fi.ripple_sides.w > 0.5);
            bool fielded = fi.field.x >= 0.5 && !(kind == 2u && (pass == 0u ? fi.ripple_sides.x : fi.ripple_sides.y) > 0.5);
            fs = (FlowShade)0;
            fi.ripple_scale = own ? own_scale : 1.0;
            float strength = pass == 0u ? first_strength : own ? own_strength : 1.0;
            // the body's own flow in the world, m/s
            float2 current = frame == 2u ? along.xz * p1.y : kind == 2u ? flow_xz : flow_xz * p1.y;
            float2 velocity = frame == 2u ? float2(0.0, p1.y) : current;
            float2 coords = frame == 2u ? uv.xy : rest;
            float river = frame == 2u ? 0.0 : 1.0;
            float2 dx = frame == 2u ? float2(dot(foot.dx, across), dot(foot.dx, along)) : foot.dx.xz;
            float2 dy = frame == 2u ? float2(dot(foot.dy, across), dot(foot.dy, along)) : foot.dy.xz;
            if (frame == 1u) {
                coords = current_to_phase(w, position).xz + float2(w.phase[0].w, w.phase[2].w) * (position.y + w.phase[1].w);
                dx = current_to_phase(w, foot.dx).xz;
                dy = current_to_phase(w, foot.dy).xz;
                velocity = current_to_phase(w, float3(velocity.x, 0.0, velocity.y)).xz;
            }
            if (!fielded) {
                FlowPhases f = flow_phases(velocity, clock, p1.z);
                // a river's second read carries the lake's drift, not its own
                bool lakes = kind == 2u && frame == 1u;
                if ((lakes ? fi.drift_state.z : fi.drift_state.x) > 0.5) {
                    float4 drift = lakes ? fi.lake_drift : fi.drift;
                    drift.zw -= kSecondPhase;
                    if (frame == 1u) drift = float4(current_to_phase(w, float3(drift.x, 0.0, drift.y)).xz, current_to_phase(w, float3(drift.z, 0.0, drift.w)).xz);
                    f.offset0 = drift.xy;
                    f.offset1 = drift.zw + kSecondPhase;
                    f.blend = lakes ? fi.drift_state.z - 1.0 : fi.drift_state.y;
                }
                if (near && pass == 0u) {
                    float run = length(velocity);
                    near_a = frame == 2u ? current_to_phase(w, across * f.offset0.x + along * f.offset0.y).xz : f.offset0;
                    const float2 rode = f.offset1 - kSecondPhase;  // two unlike layers need no shift, and a neighbour's read has none
                    near_b = frame == 2u ? current_to_phase(w, across * rode.x + along * rode.y).xz : rode;
                    near_run = frame == 2u ? current_to_phase(w, along * velocity.y).xz : velocity;
                    near_span = near_run;
                    if (fi.drift_state.x > 0.5) {
                        // a flow that changed comes in as its mean since the phases began, each without weight at its reset: no jump
                        near_span = lerp(near_a, near_b, f.blend) / -lerp(f.age.x, f.age.y, f.blend);
                        run = length(near_span);
                    }
                    near_weight = lerp(float2(1.0, 1.0), float2(1.0 - f.blend, f.blend), smoothstep(0.0, kFlowStill, run));
                    near_square += kNearCurrent * saturate(run / 1.5) * saturate(run / 1.5);
                }
#if JAGE_SLOT_SEPARATE
                // both phases in one loop on WGSL: one slot ladder site for the two
                float2 phase_slope[2], phase_fine[2];
                const bool fine = fine_detail > 0.0 && !fi.low;
                for (uint k = 0u; k < 2u; ++k) {
                    const float2 at = coords + (k == 0u ? f.offset0 : f.offset1);
                    phase_slope[k] = ocean_slopes_phase(w, at, dx, dy, distance, 1u, river, fi.ripple_scale).slope;
                    phase_fine[k] = fine ? fine_ripples(w, at, dx, dy, river, 1.0, fi.ripple_scale) : float2(0.0, 0.0);
                }
                s.slope = lerp(phase_slope[0], phase_slope[1], f.blend) * strength * ripples;
                if (fine) s.slope += lerp(phase_fine[0], phase_fine[1], f.blend) * (fine_detail * strength * ripples);
#else
                WaveSlopes a = ocean_slopes_phase(w, coords + f.offset0, dx, dy, distance, 1u, river, fi.ripple_scale), b = ocean_slopes_phase(w, coords + f.offset1, dx, dy, distance, 1u, river, fi.ripple_scale);
                s.slope = lerp(a.slope, b.slope, f.blend) * strength * ripples;
                if (fine_detail > 0.0 && !fi.low) s.slope += lerp(fine_ripples(w, coords + f.offset0, dx, dy, river, 1.0, fi.ripple_scale), fine_ripples(w, coords + f.offset1, dx, dy, river, 1.0, fi.ripple_scale), f.blend) * (fine_detail * strength * ripples);
#endif
            } else {
                // the field's velocity per point in the world, in the river's coordinates for a river
                float2 world_xz = flow_position(fi, float3(rest.x + fi.origin.x, position.y + w.phase[1].w, rest.y + fi.origin.y));
                // Low takes the field's velocity, turbulence and phase offset the vertices read: no read the ripples' reads wait for
                FlowSample fl;
                float offset;
                if (fi.low) {
                    fl.velocity = fi.vertex_flow.xy;
                    fl.turbulence = fi.vertex_flow.z;
                    fl.shear = 0.0;
                    fl.white = 0.0;
                    fl.breaks = 1.0;
                    fl.churn = 0.0;
                    fl.vorticity = 0.0;
                    fl.stream = 0.0;
                    fl.inside = 1.0;
                    offset = fi.vertex_flow.w;
                } else {
                    fl = flow_sample(fi, w.displacement.w, world_xz, current);
                    offset = flow_phase_offset(world_xz);
                }
                // the field's right half in one read for both forms: its shear and vorticity, which Low leaves out, and the white water below a drop
                if (!fi.low || (fi.colour && fi.impact)) {
                    float2 uv_field = world_xz * fi.rect.zw, at = clamp(uv_field, fi.field.yz, 1.0 - fi.field.yz);
                    float2 edge = saturate(min(uv_field, 1.0 - uv_field) / max(fi.field.yz, float2(1e-6, 1e-6)));
                    float4 slopes = sample_bindless_level(uint(fi.field.x + 0.5), w.displacement.w, float2(0.5 + at.x * 0.5, at.y), 0.0);
                    float rim = edge.x * edge.y;
                    fl.shear = fi.low ? 0.0 : slopes.x * rim;
                    fl.vorticity = fi.low ? 0.0 : slopes.y * rim;
                    fl.white = slopes.z * rim;
                    // a river baked from its banks says where its water breaks (render.cpp, flow_texels); a field set by hand foams by its shear
                    if (slopes.w > 0.5) fl.breaks = fl.churn = saturate(slopes.w - 1.0);
                    fs.calm = 1.0 - fl.breaks;
                }
                float speed = length(fl.velocity);
                float2 v = frame == 2u ? float2(dot(fl.velocity, across.xz), dot(fl.velocity, along.xz)) : fl.velocity;
                if (frame == 1u) v = current_to_phase(w, float3(v.x, 0.0, v.y)).xz;
                // each point's phases start at a time of their own: the cross-fade never runs over the whole surface at once
                float cycle = max(p1.z, 0.1);
                float phase = clock_phase(clock, 1.0 / cycle) + offset;
                float p0 = frac(phase), q0 = frac(phase + 0.5);
                // each phase's drift since its last reset: the offset shifts when a point resets, never where its ripples are
                float da = (p0 - offset) * cycle, db = (q0 - offset) * cycle;
                float blend = abs(1.0 - 2.0 * p0), keep = 1.0 - blend;
                float moving = smoothstep(0.0, kFlowStill, speed);
                float2 apart = kFlowDecorrelate * moving;
                float amount = saturate(fl.turbulence + 0.3 * saturate((speed - 2.0) / 2.0));
                float2 pa = world_xz - fl.velocity * da, pb = world_xz - fl.velocity * db + apart;
                if (near && pass == 0u) {
                    float2 ride = current_to_phase(w, float3(fl.velocity.x, 0.0, fl.velocity.y)).xz;
                    near_run = ride;
                    near_span = ride;
                    near_a = -ride * da;
                    near_b = -ride * db;
                    near_weight = lerp(float2(1.0, 1.0), float2(keep, blend), moving);
                    near_square += kNearCurrent * saturate(speed / 1.5) * saturate(speed / 1.5);
                }
                // the foam drifts on phases three times as long, each by the time since its own reset: its lines fade slowly enough not to pulse
                float fcycle = 3.0 * cycle;
                float fphase = clock_phase(clock, 1.0 / fcycle) + offset;
                float fp0 = frac(fphase), fq0 = frac(fphase + 0.5);
                float fblend = abs(1.0 - 2.0 * fp0);
                float2 fa_at = world_xz - fl.velocity * ((fp0 - offset) * fcycle), fb_at = world_xz - fl.velocity * ((fq0 - offset) * fcycle) + apart;
                float sheared = smoothstep(kShearOnset, kShearFull, fl.shear) * fl.breaks;
                if (fl.churn > 0.0) sheared = lerp(kChurnFoam * fl.churn, fl.churn, sheared / fl.churn);
                if (fi.colour && fl.white > 0.0) fs.foam = saturate(fl.white * fi.field.w);
                if (fi.low) {
                    // low detail: the two phases of the small cascades and the white water below a drop; the shear shows in the ripples alone
#if JAGE_SLOT_SEPARATE
                    const RippleSums rs = ripple_sums(w, coords - v * da, coords, 1u, coords - v * db, coords, moving > 0.0 ? 1u : 0u, coords - v * db, moving < 1.0 ? 1u : 0u, dx, dy, river, 0.0, fi.ripple_scale);
                    float2 a = rs.a, b = moving > 0.0 ? rs.b * moving : float2(0.0, 0.0);
                    if (moving < 1.0) b += rs.c * (1.0 - moving);
#else
                    float2 a = ripple_slopes(w, coords - v * da, dx, dy, river, 1.0, 0.0, fi.ripple_scale), b = float2(0.0, 0.0);
                    if (moving > 0.0) b = ripple_slopes(w, coords - v * db, dx, dy, river, -1.0, 0.0, fi.ripple_scale) * moving;
                    if (moving < 1.0) b += ripple_slopes(w, coords - v * db, dx, dy, river, 1.0, 0.0, fi.ripple_scale) * (1.0 - moving);
#endif
                    float gain = lerp(1.0, rsqrt(keep * keep + blend * blend), moving);
                    fs.roughness = 0.28 * fs.foam + 0.06 * fl.turbulence;
                    float rough = (1.0 + 0.6 * saturate(speed / 1.5)) * (1.0 + 0.6 * fl.turbulence);
                    s.slope = (a + (b - a) * blend) * (gain * strength * ripples * rough);
                } else {
                    float2 dir = speed > 1e-4 ? fl.velocity / speed : float2(1.0, 0.0);
                    float pixel = max(length(foot.dx.xz), length(foot.dy.xz));
                    // the lines stay on their streamlines while their breaks drift with the water; churned water has none
                    float streaky = saturate(speed / 0.6) * fl.inside * (1.0 - 0.6 * fl.turbulence) * (1.0 - saturate(fi.wake_turbulence)) * fi.streaks;
                    // upwellings in running and turbulent water
                    float boiling = saturate(speed / 1.2) * (0.5 + 0.5 * fl.turbulence) * fl.inside;
                    // each phase's noise: foam, streak breaks, boils; the boils and the eddies shape the normal, so the pre-pass reads them too
                    bool foams = false;
                    float4 ma = float4(0.0, 0.0, 0.0, 0.5), mb = ma;
                    if (foams || streaky > 0.0 || boiling > 0.0) {
                        ma = flow_marks(flow_noise(pa, dir, pixel, foams), amount, boiling);
                        mb = flow_marks(flow_noise(pb, dir, pixel, foams), amount, boiling);
                    }
                    // turbulent and shearing water curls: each phase's ripples swirl about its own noise, a metre and a half at full turbulence
                    // or shear, so a row of small eddies turns along a shear layer
                    float swirl = 1.5 * saturate(fl.turbulence + sheared);
                    float2 ea = swirl > 0.0 ? (float2(foam_noise(pa / 5.0 + 91.1), foam_noise(pa / 5.0 + 13.7)) - 0.5) * swirl : float2(0.0, 0.0);
                    float2 eb = swirl > 0.0 ? (float2(foam_noise(pb / 5.0 + 91.1), foam_noise(pb / 5.0 + 13.7)) - 0.5) * swirl : float2(0.0, 0.0);
                    if (frame == 1u) {
                        ea = current_to_phase(w, float3(ea.x, 0.0, ea.y)).xz;
                        eb = current_to_phase(w, float3(eb.x, 0.0, eb.y)).xz;
                    }
                    // fast water draws its ripples out along the stream: two reads apart along it, up to 0.7 m at 1.5 m/s
                    float2 along_c = frame == 2u ? float2(dot(dir, across.xz), dot(dir, along.xz)) : dir;
                    if (frame == 1u) along_c = current_to_phase(w, float3(along_c.x, 0.0, along_c.y)).xz;
                    float reach = 0.7 * saturate(speed / 1.5);
                    float2 ca = coords - v * da + ea, cb = coords - v * db + eb;
                    // the second phase reads the ripples turned half a turn where the water moves, the same ripples where it stands
#if JAGE_SLOT_SEPARATE
                    const bool apart_reads = reach > 0.05;
                    const RippleSums rs = ripple_sums(w, apart_reads ? ca + along_c * reach : ca, ca - along_c * reach, apart_reads ? 2u : 1u, apart_reads ? cb + along_c * reach : cb, cb - along_c * reach,
                                                      apart_reads ? 2u : (moving > 0.0 ? 1u : 0u), cb, moving < 1.0 ? 1u : 0u, dx, dy, river, fine_detail, fi.ripple_scale);
                    float2 a, b = float2(0.0, 0.0);
                    if (apart_reads) {
                        a = 0.5 * rs.a;
                        b = 0.5 * rs.b * moving;
                        a *= 1.0 + 0.25 * saturate(speed / 1.5);
                        b *= 1.0 + 0.25 * saturate(speed / 1.5);
                    } else {
                        a = rs.a;
                        if (moving > 0.0) b = rs.b * moving;
                    }
                    if (moving < 1.0) b += rs.c * (1.0 - moving);
#else
                    float2 a, b = float2(0.0, 0.0);
                    if (reach > 0.05) {
                        a = 0.5 * (ripple_slopes(w, ca + along_c * reach, dx, dy, river, 1.0, fine_detail, fi.ripple_scale) + ripple_slopes(w, ca - along_c * reach, dx, dy, river, 1.0, fine_detail, fi.ripple_scale));
                        b = 0.5 * (ripple_slopes(w, cb + along_c * reach, dx, dy, river, -1.0, fine_detail, fi.ripple_scale) + ripple_slopes(w, cb - along_c * reach, dx, dy, river, -1.0, fine_detail, fi.ripple_scale)) * moving;
                        // two reads apart keep 1 + their correlation of the energy over 2: the drawn-out ripples keep their strength
                        a *= 1.0 + 0.25 * saturate(speed / 1.5);
                        b *= 1.0 + 0.25 * saturate(speed / 1.5);
                    } else {
                        a = ripple_slopes(w, ca, dx, dy, river, 1.0, fine_detail, fi.ripple_scale);
                        if (moving > 0.0) b = ripple_slopes(w, cb, dx, dy, river, -1.0, fine_detail, fi.ripple_scale) * moving;
                    }
                    if (moving < 1.0) b += ripple_slopes(w, cb, dx, dy, river, 1.0, fine_detail, fi.ripple_scale) * (1.0 - moving);
#endif
                    // two unrelated patterns blended by weights summing to one keep keep^2 + blend^2 of the energy: the gain restores it
                    float gain = lerp(1.0, rsqrt(keep * keep + blend * blend), moving);
                    // where the two phases agree (still water) the blend is a to the bit
                    float4 marks = ma + (mb - ma) * blend;
                    if (fi.colour && sheared > 0.0 && fl.churn > 0.0) {
                        // water that breaks tears its foam anew with every ripple phase: half a cycle each way draws it out little
                        float2 ax = foot.dx.xz, ay = foot.dy.xz, bx = ax, by = ay;
                        float ta = (p0 - 0.5) * cycle, tb = (q0 - 0.5) * cycle;
                        drift_footprint(dir, fl.vorticity, ta, ax, ay);
                        drift_footprint(dir, fl.vorticity, tb, bx, by);
                        float4 fa = torn_foam(fi.bubbles, world_xz - fl.velocity * ta, ax, ay, sheared, 1.0 - blend), fb = torn_foam(fi.bubbles, world_xz - fl.velocity * tb + apart, bx, by, sheared, blend);
                        lay_foam(fs, fa + fb, fi.field.w);
                    } else if (fi.colour && sheared > 0.0) {
                        // the lines wind into the layer's eddies over each foam phase's age; the footprint first takes the drift's shear
                        float2 ax = foot.dx.xz, ay = foot.dy.xz, bx = ax, by = ay;
                        drift_footprint(dir, fl.vorticity, (fp0 - offset) * fcycle, ax, ay);
                        drift_footprint(dir, fl.vorticity, (fq0 - offset) * fcycle, bx, by);
                        float2 wa_at = eddy_wound(fa_at, fl.vorticity, fp0 * fcycle, ax, ay), wb_at = eddy_wound(fb_at, fl.vorticity, fq0 * fcycle, bx, by);
                        float4 fa = foam_lace(fi.bubbles, fa_at, foot.dx.xz, foot.dy.xz, shear_foam(wa_at, dir, ax, ay, sheared), 1.0 - fblend, pixel), fb = foam_lace(fi.bubbles, fb_at, foot.dx.xz, foot.dy.xz, shear_foam(wb_at, dir, bx, by, sheared), fblend, pixel);
                        lay_foam(fs, fa + fb, fi.field.w);
                    }
                    if (streaky > 0.0) fs.streak = saturate(stream_lines(fl.stream, speed, pixel, marks.w) * marks.y * streaky);
                    // a boil is glassy with a rippled rim
                    float boil = marks.z, rim = saturate(4.0 * boil * (1.0 - boil));
                    fs.roughness = 0.28 * fs.foam + 0.12 * fs.streak + 0.06 * fl.turbulence - 0.03 * boil;
                    fs.drift = fl.velocity;
                    // running water, its streak lines and turbulent water carry stronger ripples; boils are smooth
                    float rough = (1.0 + 0.6 * saturate(speed / 1.5)) * (1.0 + 1.2 * fs.streak + 0.6 * fl.turbulence) * (1.0 - 0.8 * boil + 0.7 * rim);
                    s.slope = (a + (b - a) * blend) * (gain * strength * ripples * rough);
                }
            }
            s.stretch = float2(0.0, 0.0);
            s.foam = 0.0;
            if (fi.detail > 0.0 && !fi.low) fs.variance = lost_variance(w, dx, dy, fine_detail, fi.ripple_scale) * (strength * strength * ripples * ripples);
            // a river's two reads lie in two frames, along its course and in the wave phase frame: each turns into the current world by its own
            if (kind == 2u) s.slope = frame == 2u ? float2(dot(float2(across.x, along.x), s.slope), dot(float2(across.z, along.z), s.slope)) : slope_from_phase(w, s.slope);
            if (pass == 0u) {
                first_slope = s.slope;
                first_shade = fs;
            }
        }
        if (reads == 2u) {
            // the two are unrelated patterns: weights summing to one keep inner^2 + (1 - inner)^2 of the energy, the gain restores it
            float gain = rsqrt(inner * inner + (1.0 - inner) * (1.0 - inner));
            s.slope = (s.slope + (first_slope - s.slope) * inner) * gain;
            fs.look = (fs.look * (fs.foam * (1.0 - inner)) + first_shade.look * (first_shade.foam * inner)) / max(fs.foam * (1.0 - inner) + first_shade.foam * inner, 1e-4);
            fs.foam += (first_shade.foam - fs.foam) * inner;
            fs.streak += (first_shade.streak - fs.streak) * inner;
            fs.roughness += (first_shade.roughness - fs.roughness) * inner;
            fs.variance += (first_shade.variance - fs.variance) * inner;
            fs.calm += (first_shade.calm - fs.calm) * inner;
        }
        if (kind == 1u) s.slope = slope_from_phase(w, s.slope);
        // where a pixel spans them they are roughness alone
        if (near) {
            float2 at = current_to_phase(w, position).xz + float2(w.phase[0].w, w.phase[2].w) * (position.y + w.phase[1].w), slope = float2(0.0, 0.0), earlier = float2(0.0, 0.0);
            float even = rsqrt(max(inner * inner + (1.0 - inner) * (1.0 - inner), 1e-4));
            // at an edge with a neighbour the world's, as the larger ripples
            [unroll] for (uint k = 0u; k < 2u; ++k) {
                const bool own = k == 0u;
                if (own ? reads == 2u && inner <= 0.0 : reads == 1u) continue;
                float2 dx = current_to_phase(w, foot.dx).xz, dy = current_to_phase(w, foot.dy).xz;
                blur_along(dx, dy, own ? near_span * kNearExposure : float2(0.0, 0.0));
                float share = reads == 2u ? (own ? inner : 1.0 - inner) : 1.0, scale = own ? own_scale : 1.0;
                float gain = (own ? first_strength : 1.0) * ripples * fi.detail, square = (own ? near_square : kNearWind * w.slope_variance.z) * gain * gain;
                float lost = near_lost(w, sqrt(abs(dx.x * dy.y - dx.y * dy.x)), scale);
                fs.variance += square * lost * share;
                if (lost >= 1.0) continue;
                const float2 a = own ? at + near_a : at, b = own ? at + near_b : at, weight = own ? near_weight : float2(1.0, 1.0), back = own ? near_run * fi.step : float2(0.0, 0.0);
                const float size = sqrt(square) * share * (reads == 2u ? even : 1.0);
                slope += near_ripples(w, a, b, weight, dx, dy, scale, clock, 0.0) * size;
                if (fi.step > 0.0) earlier += near_ripples(w, a + back, b + back, weight, dx, dy, scale, clock, fi.step) * size;
            }
            const float2 fine = slope_from_phase(w, slope);
            s.slope += fine;
            calmer = float4(fine, fi.step > 0.0 ? slope_from_phase(w, earlier) : fine) * (1.0 - kNearBend);
        }
    }
    s.slope += fi.wake_slope;
    float3 tangent_x = normalize(float3(up.y, -up.x, 0.0) + float3(1e-5, 0.0, 0.0));
    float3 tangent_z = cross(tangent_x, up);
    float3 n = slope_normal(s);
    n = normalize(tangent_x * n.x + up * n.y - tangent_z * n.z);
    calmer *= dot(n, up);
    fs.unbent = float4(tangent_x.xz * calmer.x - tangent_z.xz * calmer.y, tangent_x.xz * calmer.z - tangent_z.xz * calmer.w);
    return n;
}

// value noise for the shore foam's breakup, its cells hashed as integers
// source: gonzalez2015, own, manual 37 "Flow foam"
public float foam_noise(float2 p, uint2 shift) {
    float2 floored = floor(p), f = p - floored;
    uint2 i = uint2(int2(floored)) + shift;
    f = f * f * (3.0 - 2.0 * f);
    float a = hash_cell(i, 0x51u), b = hash_cell(i + uint2(1u, 0u), 0x51u), c = hash_cell(i + uint2(0u, 1u), 0x51u), d = hash_cell(i + uint2(1u, 1u), 0x51u);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
