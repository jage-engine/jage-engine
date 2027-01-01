// JAGE/Water (manual 37): the ocean, lakes and rivers; the FFT cascades of the water renderer, the look of the record.
#define JAGE_SLOTS_2D_WGSL 10
import bindless;
import common;
import lighting;
import scene_clipmap_lookup;
import water_common;
import water_surface;
import water_wake;
import water_dry;
import shore_surf;
import water_under;
import rain_rings;
#include "camera_depth.slang"
#include "instance_id.slang"
#include "records_ops.slang"
#include "water_light.slang"

// WaterMaterial: GpuWaterSurface of water_material.hpp
struct WaterMaterial {
    float4 deep_color, scatter_color, shallow_color, foam_color;
    float4 p0;  // roughness, clarity, refraction, shore fade
    float4 p1;  // kind (0 ocean, 1 lake, 2 river), flow speed, flow cycle, normal strength
    float4 p2;  // flow xz (a river: the drift of the lake its banks meet, m/s), foam, scatter
    float4 flow_rotation;
    float4 flow_rect;   // the flow field's least world x and z, one over its size (manual 37)
    float4 flow_field;  // its bindless index (0 none), half a texel in u and v, the flow foam's strength
    float4 flow_look;   // the streaks' strength, the fine ripple band's, the wake's slope and foam gains
    float4 ripple;      // x the ripples this many times shorter (Water.ripple_scale), y the band they blend in over, zw a lake's half size
    float4 ripple_sides;  // per side of a lake (-x, +x, -z, +z) the stretch another body meets; a river's banks (water_surface.slang)
    float4 surf;          // shore surf (shore_surf.slang): height (0 none), wavelength, speed, band
    float4 surf2;         // its swash reach, foam and look (surf_look)
    float4 ripple_map;     // a lake: xy the part of its box its map of the rivers inside it covers, z the map's bindless index
    float4 flow_drift;     // the drift since each flow phase began: xy the first, zw the second
    float4 flow_drift_state;  // x 1 while flow_drift holds, y the phases' blend, z a river's: 1 plus the blend of the lake its banks meet while lake_drift holds
    float4 lake_drift;     // that lake's flow_drift
};
// source: own, manual 37 "The water material"
WaterMaterial water_material() {
    WaterMaterial m;
    m.deep_color = record_row(0); m.scatter_color = record_row(1); m.shallow_color = record_row(2); m.foam_color = record_row(3);
    m.p0 = record_row(4); m.p1 = record_row(5); m.p2 = record_row(6);
    m.flow_rect = record_row(7); m.flow_field = record_row(8); m.flow_look = record_row(9); m.ripple = record_row(10); m.ripple_sides = record_row(11);
    m.surf = record_row(12); m.surf2 = record_row(13); m.flow_rotation = record_row(15);
    m.ripple_map = record_row(16); m.flow_drift = record_row(17); m.flow_drift_state = record_row(18); m.lake_drift = record_row(19);
    return m;
}
// source: own, manual 37 "The cascades"
WaterWaves frame_waves() {
    WaterWaves w;
    w.displacement = gWater.water_displacement;
    w.derivatives = gWater.water_derivatives;
    w.tiles = gWater.water_tiles;
    w.ocean = gWater.water_ocean;
    w.texel = float4(0.5 / float2(max(gWater.water_targets.zw, uint2(1u, 1u))), 0.0, 0.0);
    w.pixel_x = camera_pixel_x();
    w.pixel_y = camera_pixel_y();
    w.wrap01 = gWater.water_wrap[0];
    w.wrap2 = gWater.water_wrap[1];
    w.phase = gWater.water_phase;
    w.slope_variance = gWater.water_slope_variance;
    return w;
}
// the weather zones whose seas the frame draws and their sea sets
struct FrameZones : IZoneSeas {
    // source: own, manual 37 "The sea in weather zones"
    uint zone_count() { return gWater.water_zone_info.x; }
    // source: own, manual 37 "The sea in weather zones"
    WeatherZoneRecord zone(uint i) { return gWater.water_zones[i]; }
    // source: own, manual 37 "The sea in weather zones"
    uint sea_sets() { return gWater.water_zone_info.y; }
    // source: own, manual 37 "The sea in weather zones"
    uint4 sea_displacement(uint k) { return gWater.water_sea_displacement[k - 1u]; }
    // source: own, manual 37 "The sea in weather zones"
    uint4 sea_derivatives(uint k) { return gWater.water_sea_derivatives[k - 1u]; }
};

struct VSOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float2 rest : TEXCOORD1;            // the undisplaced xz: the cascades' coordinates
    float4 uv : TEXCOORD2;              // rivers: across and along the river, metres; how far the left and the right met bank are, in bands, w -1 on a fall
    float3 flow : TEXCOORD3;            // rivers: the direction along the river (world)
    float4 clip_now : TEXCOORD4;
    float4 clip_prev : TEXCOORD5;
    float view_depth : TEXCOORD6;
    float level : TEXCOORD12;
    float crest : TEXCOORD7;            // the displaced height above the body's own level
    float4 field : TEXCOORD8;           // a lake's or river's flow field at the vertex: velocity xz, turbulence, phase offset (the Low tier's)
    float3 bounce : TEXCOORD13;
    float4 sky : TEXCOORD9;             // low detail: the scene clipmap's sky visibility L1 at the vertex, interpolated
    nointerpolation uint inst_flags : TEXCOORD10;
    nointerpolation uint material : TEXCOORD11;  // the base record: its temporal response
};

// An outlined lake stores metres to its shore in the second UV and keeps its vertices in place.
bool lake_outline(float kind, float marker) { return kind == 1.0 && marker < 0.0 && marker > -0.5; }  // source: own, manual 37 "Lake outlines"
void lake_rim(float distance_to_shore, inout float under, inout float edge) {  // source: own, manual 37 "Lake outlines"
    edge = min(edge, distance_to_shore);
    under = lerp(min(under, distance_to_shore * 2.0), under, smoothstep(0.0, 1.5, distance_to_shore));
}

// source: own, manual 37 "The ocean grid and lakes"
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    WaterWaves w = frame_waves();
    WaterMaterial m = water_material();
    VSOut o;
    float3 world;
    float2 rest;
    float3 up = uv1.x > 0.5 ? float3(0.0, 1.0, 0.0) : mul((float3x3)inst.world_inverse_transpose, normal);
    FrameZones zones;
    if (uv1.x > 1.5) {
        // a triangle over the picture, in front of everything (the medium, the line across the lens)
        o = (VSOut)0;
        o.position = float4(position.xy, camera_near(kCameraReversed), 1.0);
        o.clip_now = o.clip_prev = float4(0.0, 0.0, 0.0, 1.0);
        o.material = inst.material;
        return o;
    }
    if (uv1.x > 0.5) {
        // the ocean grid: rings around the camera
        world = ocean_grid_position(w, zones, position, gCamera.position.xyz, gCamera.render_origin.xyz, rest);
        o.level = w.ocean.x - gCamera.render_origin.y;
#if !JAGE_BINDLESS_SLOTS
    } else if ((inst.flags & kInstanceWaterPatch) != 0u) {
        // a lake near a wake: the tier's patch mesh about this camera, whose vertices take the wake's height (manual 37, "Wakes")
        LakePatch p = lake_patch_of(inst.world, inst.world_inverse_transpose);
        LakePatchPoint v = lake_patch_point(p, position.xz);
        world = v.world;
        rest = world.xz;
        o.level = world.y;
        if (v.weight > 0.0) world.y += v.weight * wake_field_height(gWater.water_wake.w, gWater.water_wake.z, gWater.water_wake_rect[0], world.xz);
        uv0 = v.uv;
        up = p.up;
#endif
    } else {
        world = mul(inst.world, float4(position, 1.0)).xyz;
        rest = world.xz;
        o.level = world.y;
        // an ocean-kind mesh rides the waves where it stands
        if (m.p1.x < 0.5) world += ocean_displacement_zoned(w, zones, rest, length(rest - gCamera.position.xz));
    }
    o.crest = world.y - o.level;
#if !JAGE_BINDLESS_SLOTS
    bool outlined = lake_outline(m.p1.x, uv1.y);
    if (outlined && m.surf.x <= 0.0 && gWater.water_wake.x != 0u)
        world.y += wake_field_height(gWater.water_wake.w, gWater.water_wake.z, gWater.water_wake_rect[0], world.xz);
    if (m.surf.x > 0.0 && m.p1.x < 1.5) {
        if (m.p1.x > 0.5 && !outlined) {
            surf_grid(world, uv0, uv1, m.ripple.zw, tangent.xz, gCamera.position.xz);
            rest = world.xz;
        }
        world.y += surf_lift(gCamera.surf_header.x, gCamera.surf_ground, o.level - gCamera.surf_body.x, m.surf, m.surf2.x, uint(m.surf2.z),
                             gWater.water_clock, world.xz, gCamera.surf_phase, gCamera.surf_place.xy, gCamera.position.xz);
    }
#endif
    o.position = mul(gCamera.view_projection, float4(world, 1.0));
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, float4(world, 1.0));
    o.view_depth = -mul(gCamera.view, float4(world, 1.0)).z;
    o.world_position = world;
    o.normal = uv1.x > 0.5 ? up : normalize(up);
    o.rest = rest;
    o.uv = float4(uv0, -uv1.x, uv1.y);
    o.flow = normalize(mul((float3x3)inst.world, tangent.xyz + float3(0.0, 0.0, 1e-6)));
    // the flow field at the vertex, which Low interpolates (manual 37); the body's own flow outside its rectangle
    o.field = float4(0.0, 0.0, 0.0, 0.0);
    if (m.p1.x > 0.5 && m.flow_field.x > 0.5) {
        FlowInput fi = no_flow(gCamera.render_origin.xz);
        fi.world_origin = gCamera.world_origin.xz;
        fi.rect = m.flow_rect; fi.rotation = m.flow_rotation;
        fi.field = m.flow_field;
        fi.low = true;
        float2 world_xz = flow_position(fi, world + gCamera.render_origin.xyz);
        float3 along = normalize(float3(o.flow.x, 0.0, o.flow.z) + float3(0.0, 0.0, 1e-5));
        FlowSample fl = flow_sample(fi, w.displacement.w, world_xz, m.p1.x > 1.5 ? (m.ripple_sides.x > 0.5 ? m.p2.xy : along.xz * m.p1.y) : m.p2.xy * m.p1.y);
        o.field = float4(fl.velocity, fl.turbulence, flow_phase_offset(world_xz));
    }
    // low detail interpolates the clipmap's sky from the vertices, the open sky's L1 above it (manual 37)
    o.sky = kOpenSky;
    o.bounce = 0.0;
    if (gWater.water_detail.x < 1.5) o.sky = clipmap_indirect<true>(world, o.normal, o.normal, clipmap_bounce_lit(), o.bounce);
    o.inst_flags = inst.flags;
    o.material = inst.material;
    return o;
}

// river foam's colour over the foam colour: a little yellow-grey
static const float3 kRiverFoamTint = float3(0.86, 0.82, 0.7);
// the tone of a wake's merged glints per unit of slope (manual 37, "Wakes")
static const float kWakeCrestTone = 0.7;

// source: own, manual 37 "The scatter colour"
float3 crest_light(SurfWater surf, float3 absorption, float3 sun, float3 V, float3 N, float ground) {
    const float eta = 1.0 / 1.33, scattering = 1.2;
    float into = sqrt(1.0 - eta * eta * saturate(1.0 - sun.y * sun.y));
    float down = max(-refract(-V, N, eta).y, 0.05);
    // The path goes to zero at either end of the profile.
    float way = min(surf.thick * surf.over / max(surf.over + down * surf.thick, 1e-6), ground);
    float3 loss = absorption + scattering, rate = loss * (1.0 + down / into);
    return 4.0 * scattering / rate * exp(-loss * surf.below / into) * (1.0 - exp(-rate * way));
}

// the screen-space reflection at a pixel (water_reflection.slang): four bilinear reads weigh its 3 x 3 texels 1, 2, 1, `wide` adds four
// 1.5 texels apart at half weight; a read that touches a texel without water (alpha below 0) drops out, it is no missed ray
float4 reflection_at(float2 pixel, bool wide) {
    // source: own, manual 37 "Reflection per tier"
    float span = float(max(gWater.water_reflection.w, 1u));
    float2 size = ceil(gCamera.viewport.xy / span);
    float2 at = (pixel - 0.5) / span + 0.5;
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float weight = 0.0;
    // the outer four also where the inner ones all touch dry texels, last the pixel's own; one read in the text, WebGPU's budget counts them
    for (int k = 0; k < 9; ++k) {
        if (weight > 0.0 && (k == 8 || (k >= 4 && !wide))) break;
        float r = k < 4 ? 0.5 : 1.5;
        float2 from = k == 8 ? floor(at - 0.5) + 0.5 : at + float2((k & 1) != 0 ? r : -r, (k & 2) != 0 ? r : -r);
        float4 read = sample_bindless_level(gWater.water_reflection.x, gWater.water_reflection.y, from / size, 0.0);
        float w = read.a < 0.0 ? 0.0 : k < 4 || k == 8 ? 1.0 : 0.5;
        sum += read * w;
        weight += w;
    }
    return sum / max(weight, 0.5);
}

// Whether the depth `scene_z` before the water is an opaque edge's that covers the pixel in part, `below` the water's height over the
// eye's. No higher above the water than a pixel shows the two touch there: a waterline
bool edge_before(WaterWaves w, float below, float surface, float scene_z) {  // source: own, manual 37 "Opaque edges before the water"
    float gap = surface - scene_z, rise = abs(w.pixel_x.y) + abs(w.pixel_y.y);
    bool touch = w.pixel_x.w > 0.5 ? gap * abs(gCamera.view[2].y) < rise : gap * abs(below) < surface * surface * rise;
    return gap > surface * 0.0001 + 0.005 && !(touch && gap < 0.1 * surface);
}
// source: own, manual 37 "Opaque edges before the water"
float2 beside(float2 uv, uint k) {
    float2 px = ((k & 1u) == 0u ? 1.0 : -1.0) / gCamera.viewport.xy;
    return uv + (k < 2u ? float2(px.x, 0.0) : float2(0.0, px.y));
}
// The depth of what lies behind the water along the refracted ray, `at` its place, `scene_z` the pixel's own depth. A ray that meets
// something before the water looks straight on instead; before an opaque edge the farthest neighbour counts, else deep water
float ground_behind(WaterWaves w, float2 screen, float below, float surface, inout float2 at, inout float scene_z) {  // source: own, manual 37 "Opaque edges before the water"
#if JAGE_SLOT_SEPARATE
    // one read in the text for the ray and the neighbours: WebGPU's budget counts them
    float2 there = at;
    float z = 0.0;
    for (uint k = 0u; k < 5u; ++k) {
        float found = scene_depth_at(there);
        if (k == 0u) {
            if (found >= surface) return found;
            at = screen;
            if (!edge_before(w, below, surface, scene_z)) return scene_z;
        } else if (found > z) { z = found; at = there; }
        there = beside(screen, k);
    }
#else
    float z = scene_depth_at(at);
    if (z >= surface) return z;
    at = screen;
    if (!edge_before(w, below, surface, scene_z)) return scene_z;
    z = 0.0;
    for (uint k = 0u; k < 4u; ++k) {
        float2 there = beside(screen, k);
        float found = scene_depth_at(there);
        if (found > z) { z = found; at = there; }
    }
#endif
    scene_z = z < surface ? gCamera.viewport.w : z;
    return scene_z;
}

// The program variant (the material record's _FlowField, _WakeField, _SurfaceDetail, _SurfHeight and _DryVolumes): water compiles
// without the code it does not run, so that costs no registers there
interface IWaterVariant { static bool flow(); static bool wake(); static bool low(); static bool surf(); static bool dry(); static bool caustics(); static bool hull(); }
struct WaterVariant<let V : int> : IWaterVariant {
    // source: own, manual 37 "Reading a field"
    static bool flow() { return (V & 1) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool wake() { return (V & 2) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool low() { return (V & 4) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool surf() { return (V & 8) != 0; }
    // source: own, manual 37 "How dry volumes work"
    static bool dry() { return false; }
    static bool hull() { return false; }  // source: own, manual 37 "How dry volumes work"
    // source: own, manual 37 "Reading a field"
    static bool caustics() { return false; }
}
// the ocean beside volumes it stays out of; it has no flow field
struct DryVariant<let V : int> : IWaterVariant {
    // source: own, manual 37 "Reading a field"
    static bool flow() { return false; }
    // source: own, manual 37 "Reading a field"
    static bool wake() { return (V & 1) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool low() { return (V & 2) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool surf() { return (V & 4) != 0; }
    // source: own, manual 37 "How dry volumes work"
    static bool dry() { return true; }
    static bool hull() { return false; }  // source: own, manual 37 "How dry volumes work"
    // source: own, manual 37 "Reading a field"
    static bool caustics() { return false; }
}
// both with the caustics on the ground (manual 37, "Under water"), at full surface detail alone
struct CausticVariant<let V : int> : IWaterVariant {
    // source: own, manual 37 "Reading a field"
    static bool flow() { return V < 8 && (V & 1) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool wake() { return (V & (V < 8 ? 2 : 1)) != 0; }
    // source: own, manual 37 "Reading a field"
    static bool low() { return false; }
    // source: own, manual 37 "Reading a field"
    static bool surf() { return (V & (V < 8 ? 4 : 2)) != 0; }
    // source: own, manual 37 "How dry volumes work"
    static bool dry() { return V >= 8; }
    static bool hull() { return false; }  // source: own, manual 37 "How dry volumes work"
    // source: own, manual 37 "Reading a field"
    static bool caustics() { return true; }
}
struct HullVariant<let V : int> : IWaterVariant {
    static bool flow() { return true; }  // source: own, manual 37 "How dry volumes work"
    static bool wake() { return (V & 1) != 0; }  // source: own, manual 37 "How dry volumes work"
    static bool low() { return V < 8 && (V & 2) != 0; }  // source: own, manual 37 "How dry volumes work"
    static bool surf() { return (V & (V < 8 ? 4 : 2)) != 0; }  // source: own, manual 37 "How dry volumes work"
    static bool dry() { return false; }  // source: own, manual 37 "How dry volumes work"
    static bool hull() { return true; }  // source: own, manual 37 "How dry volumes work"
    static bool caustics() { return V >= 8; }  // source: own, manual 37 "How dry volumes work"
}
// source: own, manual 37 "How dry volumes work"
DryWords frame_dry() {
    DryWords d;
    d.at = gWater.water_dry;
    d.place = gWater.water_dry_place;
    return d;
}

// past its focus a bundle of rays has turned over and lies on its neighbours: the ground there stays bright
// source: own, manual 37 "Underwater"
float folded(float area) { return area < 0.0 ? area * -0.45 : area; }
// The light the waves gather on a point `depth` metres under the surface, 1 where they were still (manual 37, "Under water"): the smallest
// cascade's ripples and, above `low`, the middle one's; `pixel` the metres a pixel covers there
float caustic_light(WaterWaves w, WaterMaterial m, float3 p, float depth, float3 sun, float pixel, bool low) {  // source: own, manual 37 "Underwater"
    // where the sun's ray to the point crossed the surface, bent by the water
    float3 down = refract(-sun, float3(0.0, 1.0, 0.0), 1.0 / 1.33);
    float2 rest = p.xz - down.xz * (depth / max(-down.y, 0.3));
    float scale = m.p1.x > 0.5 ? max(m.ripple.x, 1.0) : 1.0, gain = (low ? 1.6 : 0.7) * m.p1.w;
    // the sun's disc and the water blur the pattern with the depth; the small waves' focus lies within a few metres
    float foot = max(max(0.02 + 0.012 * depth, pixel), w.tiles.z * (low ? 2.0 : 4.0) * w.texel.y);
    float area = folded(focus_area(w, 2u, rest, gain * min(depth, 6.0), foot, scale));
    if (!low) area *= folded(focus_area(w, 1u, rest, gain * min(depth, 24.0), max(2.0 * foot, w.tiles.y * 2.0 * w.texel.x), scale));
    float light = 1.0 / sqrt(area * area + 0.02 + 0.004 * depth);
    return min(light, 7.0) * 0.8;
}
// the gain on the lit ground: the pattern on the sun's share of its light, none at the waterline and fading with the light
// source: own, manual 37 "Underwater"
float3 caustic_gain(WaterWaves w, WaterMaterial m, float3 p, float depth, float strength, float3 sun, float3 sun_color, float3 ambient, float pixel, bool low) {
    if (depth <= 0.0 || strength <= 0.0 || sun.y <= 0.02) return float3(1.0, 1.0, 1.0);
    float3 direct = sun_color * sun.y;
    float3 share = direct / max(direct + ambient, 1e-5);
    float shown = strength * smoothstep(0.0, 0.5, depth) * exp(-depth * 0.035) * saturate(1.0 - pixel / 0.6);
    if (shown <= 0.002) return float3(1.0, 1.0, 1.0);
    return 1.0 + share * (shown * (caustic_light(w, m, p, depth, sun, pixel, low) - 1.0));
}

#if JAGE_SLOT_SEPARATE
// source: own, manual 37 "Opaque edges before the water"
float4 front_neighbours(float2 uv) {
    float2 px = 1.0 / gCamera.viewport.xy;
    float4 around;
    for (uint k = 0u; k < 4u; ++k) {
        float step = (k & 1u) == 0u ? 1.0 : -1.0;
        around[k] = front_at(uv + (k < 2u ? float2(step * px.x, 0.0) : float2(0.0, step * px.y)));
    }
    return around;
}
// source: own, manual 37 "Opaque edges before the water"
float nearest_side(float2 uv) {
    float4 around = front_neighbours(uv);
    return min(min(around.x, around.y), min(around.z, around.w));
}
// source: own, manual 37 "Opaque edges before the water"
bool behind_crest(float2 uv, float front, float side) {
    float4 around = side * front_neighbours(uv);
    return any(around > max(side * front, 0.0) * 1.01 + 0.25 && around < 1e29);
}
#else
// the front depths around a pixel: the least, below 0 where a neighbour shows the surface from below
// source: own, manual 37 "Opaque edges before the water"
float nearest_side(float2 uv) {
    float2 px = 1.0 / gCamera.viewport.xy;
    return min(min(front_at(uv + float2(px.x, 0.0)), front_at(uv - float2(px.x, 0.0))), min(front_at(uv + float2(0.0, px.y)), front_at(uv - float2(0.0, px.y))));
}
// a pixel at a crest's edge: a neighbour shows farther water from the same side (1 above, -1 below). There every surface shades and the
// depth test sorts the samples; a fragment's own depth does not tell, an edge-on wave's is that beside its samples
bool behind_crest(float2 uv, float front, float side) {
    // source: own, manual 37 "Opaque edges before the water"
    float2 px = 1.0 / gCamera.viewport.xy;
    float4 around = side * float4(front_at(uv + float2(px.x, 0.0)), front_at(uv - float2(px.x, 0.0)), front_at(uv + float2(0.0, px.y)), front_at(uv - float2(0.0, px.y)));
    return any(around > max(side * front, 0.0) * 1.01 + 0.25 && around < 1e29);
}
#endif

// The bed as a pixel shows it, for the temporal method: its share of the pixel, where it stands in the opaque copy, the slope that bent it
// there and by how much, how far the bed and not the mirror makes the picture
struct ShownBed { float share; float2 at; float2 slope; float bend; float seen; float foam; float2 drift; };

static const uint kInstanceWaterWindow = 0x200000u;
float sky_window(float cosine) { return smoothstep(0.62, 0.80, cosine) * 0.98; }  // source: own, manual 37 "Underwater"

// source: devries2026, pharr2023-transmittance, w3c2018, own, manual 37 "The water material"
float4 shade<K : IWaterVariant>(VSOut i, out ShownBed bed) {
    bed.share = 0.0; bed.at = float2(0.0, 0.0); bed.slope = float2(0.0, 0.0); bed.bend = 0.0; bed.seen = 0.0; bed.foam = 0.0; bed.drift = float2(0.0, 0.0);
    WaterMaterial m = water_material();
    WaterWaves w = frame_waves();
    float2 pixel = i.position.xy;
    float2 screen = pixel / gCamera.viewport.xy;
    // the depth pre-pass: only the water surface nearest the camera shades a pixel
    float front = gWater.water_targets.x != 0u ? sample_bindless_level(gWater.water_targets.x, gWater.water_targets.y, screen, 0.0).r : 1e30;
    // a surface behind it shades nothing; a tolerance for the pixel-centre attributes of multisampled edges against the single-sample front depth
    if (i.view_depth > front * 1.01 + 0.25 && !behind_crest(screen, front, 1.0)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // past the rim of a wave seen from below its free samples are that side's
    if (front > 1e29 && nearest_side(screen) < 0.0) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // the volumes the ocean stays out of (manual 37, "Dry volumes"), as the pre-pass leaves them out
    float occlusion = 0.0;
    if (K.hull()) {
        float footprint = (w.pixel_x.w > 0.5 ? 1.0 : i.view_depth) * length(w.pixel_x.xyz);
        float reach = clamp(0.14 + 2.4 * footprint, 0.14, 0.55);
        if (water_cut(frame_dry(), i.world_position, i.level, m.p1.x > 0.5, reach, occlusion)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    }
    if (K.dry() && m.p1.x < 0.5 && sea_dry(frame_dry(), i.world_position, w.ocean.x - gCamera.render_origin.y)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 camera = gCamera.position.xyz;
    float3 V = normalize(camera - i.world_position);
    float distance = length(i.rest - camera.xz);
    uint kind = uint(m.p1.x + 0.5);
    // lakes and rivers run on the water clock when the game sets one (manual 37); the ocean on the presentation clock
    float4 clock = kind != 0u ? gWater.water_clock : gCamera.clock;
    // the wake field at the point (water_wake.slang): its slope joins the normal, its foam the foam, its turbulence damps the ripples
    float3 up = normalize(i.normal);
    // the sun's shadow, sampled once and before the rest: after the waves the pass costs a fifth more (manual 37)
    float main_shadow = 1.0;
    if (gCamera.main_light != 0u && (i.inst_flags & kInstanceNoReceiveShadows) == 0u) main_shadow = shadow_directional_on<1>(light_record(gCamera.main_light - 1u), i.world_position, up, up);
    float wake_variance = 0.0;
    WakeSample wake;
    wake.slope = float2(0.0, 0.0);
    wake.foam = 0.0;
    wake.turbulence = 0.0;
    wake.height = 0.0;
    if (K.wake() && gWater.water_wake.x != 0u) {
        WaveFootprint foot = wave_footprint(w, i.world_position - camera, i.view_depth, up);
        float2 at = i.rest + gCamera.render_origin.xz;
        float2 dx = foot.dx.xz, dy = foot.dy.xz;
        wake = wake_sample(at, dx, dy);
        // Step on the water plane with the same filter at all three points.
        float2 sx = wake_sample(at + dx, dx, dy).slope;
        float2 sy = wake_sample(at + dy, dx, dy).slope;
        float4 turn = float4(sx - wake.slope, sy - wake.slope) * m.flow_look.z;
        wake_variance = min(dot(turn, turn), 0.12);
        wake.slope *= m.flow_look.z;
        wake.foam *= m.flow_look.w;
        // seen from far (a footprint of 0.2 to 0.8 m and more) a wave's glints merge into a tone along the crests; seen steeply from above
        // they reflect a sky without gradient, from 0.05 to 0.15 m a line of 1080 at any resolution: a near camera's crests keep their glints
        float footprint = max(length(foot.dx.xz), length(foot.dy.xz));
        float far = max(smoothstep(0.2, 0.8, footprint), smoothstep(0.6, 0.95, dot(V, up)) * smoothstep(0.05, 0.15, footprint * gCamera.viewport.y / 1080.0));
        wake.foam += far * kWakeCrestTone * saturate(length(wake.slope) - 0.01);
    }
    FlowInput fi = no_flow(gCamera.render_origin.xz);
    fi.world_origin = gCamera.world_origin.xz;
    fi.rect = m.flow_rect; fi.rotation = m.flow_rotation;
    fi.field = K.flow() ? m.flow_field : float4(0.0, 0.0, 0.0, 0.0);
    fi.streaks = m.flow_look.x;
    fi.detail = m.flow_look.y;
    fi.ripple_scale = round(max(m.ripple.x, 1.0));
    fi.ripple_edge = m.ripple.y;
    fi.ripple_half = m.ripple.zw;
    fi.ripple_sides = m.ripple_sides;
    fi.drift = m.flow_drift;
    fi.drift_state = m.flow_drift_state.xyz;
    fi.lake_drift = m.lake_drift;
    fi.ripple_part = m.ripple_map.xy;
    fi.ripple_map = m.ripple_map.z;
    fi.low = K.low();
    fi.impact = record_row(14).w > 0.5;
    fi.vertex_flow = i.field;
    fi.wake_slope = wake.slope;
    fi.wake_turbulence = wake.turbulence;
    fi.colour = true;
#ifdef JAGE_FORWARD_MOTION
    fi.step = gWater.water_surface.w;
#endif
#if !JAGE_BINDLESS_SLOTS
    fi.bubbles = uint2(gCamera.surf_header.w, (gCamera.surf_header.z >> 4u) & 0x1FFFu);
#endif
    // the surface normal: every cascade on the ocean, the small ones as ripples on lakes and rivers (in the mesh's plane)
    WaveSlopes s;
    FlowShade fs;
    FrameZones zones;
    fi.falling = i.uv.w < -0.5;
    float3 N = water_normal(w, zones, kind, i.rest, i.uv, i.flow, up, distance, clock, m.p1, m.p2.xy, i.world_position, i.world_position - camera, i.view_depth, fi, s, fs);
    bed.slope = N.xz + fs.unbent.xy - fs.unbent.zw;
    bed.drift = fs.drift;
    // the share of the generic depth outline the surf leaves, the lace on a steep bank after a wave's hit; 0 where next to none of the swell arrives
    float sheet_blend = 0.0, outline = 1.0, bank_lace = 0.0, arrives = 1.0;
    // for props standing in the surf: how far offshore, the bed's depth there, a top over the water that is no shore
    float3 prop = 0.0;
    SurfWater surf;
    surf.slope = 0.0; surf.foam = 0.0; surf.crest = 0u; surf.next = 0.0; surf.height = 0.0; surf.age = 0.0;
    surf.over = 0.0; surf.below = 0.0; surf.thick = 0.0;
#if !JAGE_BINDLESS_SLOTS
    // shore surf (manual 37, "Shore surf"): metres offshore from the camera's shore field, which this frame's opaques gave
    if (K::surf() && m.surf.x > 0.0 && kind != 2u && gCamera.surf_header.y != 0u && abs(i.level - gCamera.surf_body.x) < 0.05) {
        ShoreField f = shore_field_at(gCamera.surf_header.y, gCamera.surf_water, i.world_position.xz);
        arrives = smoothstep(0.0, 0.1, f.exposure);
        // the wave train fades out three wavelengths beyond the band: deeper water pays only the field's reads
        if (f.inside > 0.0 && f.exposure > 0.0 && -f.distance < m.surf.w + 3.0 * m.surf.y) {
            SurfParams sp;
            sp.a = m.surf;
            sp.b = m.surf2.xy;
            sp.look = surf_look(uint(m.surf2.z));
            sp.exposure = f.exposure;
            float high = max(sp.a.x * f.exposure, 1e-4);
            // the waves, the noises and the foam lie in the wave phase frame (shore_surf.slang)
            float2 at = surf_turned(gCamera.surf_phase, i.rest), way_up = surf_turned(gCamera.surf_phase, f.up), world_xz = at + gCamera.surf_place.xy;
            ClockCycles tide = clock_cycles(gWater.water_clock, m.surf.z / m.surf.y);
            float along = surf_alongshore(world_xz, tide, sp.look.x);
            surf = surf_water(sp, max(-f.distance, 0.0), tide, along);
            // The thin sheet hands its foam and colour to the ground film as it runs up the beach; in channels the bore's mirror goes further up.
            float hand = clamp(0.35 * sp.b.x, 0.25, 2.8), wash = smoothstep(-0.18 * high, 0.26 * high, surf.height);
            sheet_blend = f.inside * lerp(smoothstep(0.0, min(2.0, max(0.25, 0.5 * sp.b.x)), f.distance), smoothstep(-0.26 * hand, hand * lerp(0.22, 1.0, wash), f.distance), sp.look.z);
            sheet_blend *= arrives;
            // the crest's foam rides ahead with it, stays behind and shears along the shore
            float2 drift = float2(0.0, 0.0);
            if (sp.look.y > 0.0) {
                float2 aside = float2(way_up.y, -way_up.x);
                float shear = surf_noise(world_xz * 0.31, 83u) - 0.5;
                drift = sp.look.y * (way_up * (surf.age * (1.65 - 2.4 * surf.age)) + aside * (surf.age * shear));
                surf.foam *= lerp(1.0, 0.45 + 0.68 * surf_noise((world_xz - drift) * 0.62, surf.crest), sp.look.y);
                // a bank that drops away steeply under water: broken lace that spreads offshore after the hit
                float bank = smoothstep(0.28, 0.85, max(-f.height, 0.0) / max(-f.distance, 0.4)) * (1.0 - smoothstep(0.4, 2.2, -f.distance));
                if (bank > 0.0) {
                    float hit = frac(surf_phase(tide, along, 0.0, sp.look.x) + 0.5 * kContactWidth);
                    float2 eddy = world_xz + hit * (1.8 * way_up - 2.2 * shear * aside);
                    float lace = surf_noise(eddy * 1.65, 41u) * surf_noise(eddy * 4.2, 53u);
                    bank_lace = sp.look.y * bank * smoothstep(0.0, 0.09, hit) * (1.0 - smoothstep(0.13, 0.66, hit)) * smoothstep(0.08, 0.56, lace) * saturate(sp.b.y) * f.inside * arrives;
                }
                outline = 1.0 - sp.look.y * f.inside * saturate(sp.b.y) * arrives;
                prop = float3(smoothstep(0.5, 2.0, -f.distance), i.world_position.y - i.level - f.height, smoothstep(0.0, 0.2, f.height));
            }
            // the band's foam: each crest leaves its own on the water, read with the pixel's footprint on the water's plane
            if (surf.foam > 0.03) {
                WaveFootprint foot = wave_footprint(w, i.world_position - camera, i.view_depth, up);
                float density = surf.foam, blur = sqrt(max(dot(foot.dx.xz, foot.dx.xz), dot(foot.dy.xz, foot.dy.xz)));
                ShoreFoam tile = shore_foam_flat(surf_turned(gCamera.surf_phase, foot.dx.xz), surf_turned(gCamera.surf_phase, foot.dy.xz));
                float lace = shore_foam_on_water(tile, at - drift + shore_foam_place(surf.crest), density, blur);
                if (surf.next > 0.0) lace = lerp(lace, shore_foam_on_water(tile, at - drift + shore_foam_place(surf.crest + 1u), density, blur), surf.next);
                // bubbles below a pixel would blink: there the foam is its density
                surf.foam = smoothstep(0.03, 0.09, density) * lerp(lace, density, 0.82 * smoothstep(0.035, 0.19, blur));
            } else {
                surf.foam = 0.0;
            }
            surf.foam *= f.inside * (1.0 - smoothstep(-0.15, 0.25, f.distance)); surf.slope *= f.inside * (1.0 - sp.look.z * smoothstep(-0.45, 0.55, f.distance));
            surf.thick *= f.inside;
            N = normalize(N + float3(f.up.x, 0.0, f.up.y) * surf.slope);
        }
    }
#endif
    float rained = 0.0;
    if (gCamera.rain.w >= 0.0) {
        WaveFootprint foot = wave_footprint(w, i.world_position - camera, i.view_depth, up);
        RainRings rings = rain_rings(N, i.world_position, i.rest, foot.dx.xz, foot.dy.xz, K.low());
        N = rings.normal;
        rained = rings.variance;
    }
    // flow foam and streaks roughen the surface they lie on: its glint spreads and its mirror blurs
    // the wake's churned water is smooth: it mirrors the sky more coherently (manual 37, "Wakes")
    float roughness = (m.p0.x + fs.roughness) * (1.0 - 0.5 * saturate(wake.turbulence));
    // the fine band's ripples and the rain's rings a pixel cannot show roughen it instead (manual 37)
    roughness = rough_with(roughness, fs.variance + rained);
    if (dot(N, V) < 0.0) N = normalize(N - V * dot(N, V) * 1.01);
    float NoV = saturate(dot(N, V));
    // what lies under the surface: the opaque ground along the refracted ray, absorbed by the water between
    float scene_z = scene_depth_at(screen);
    bed.bend = m.p0.z * 0.04 * saturate((scene_z - i.view_depth) * 0.5);
    float2 refracted_uv = saturate(screen + (N.xz + fs.unbent.xy) * bed.bend);
    bed.at = refracted_uv;
    float ground_z = ground_behind(w, screen, i.world_position.y - camera.y, i.view_depth, refracted_uv, scene_z);
    if (any(bed.at != refracted_uv)) { bed.at = refracted_uv; bed.bend = 0.0; }
    float under = max(0.0, ground_z - i.view_depth);
    float edge = max(0.0, scene_z - i.view_depth);
    if (lake_outline(m.p1.x, i.uv.w)) lake_rim(i.uv.z, under, edge);
    float3 absorption = float3(2.2, 0.8, 0.55) / max(m.p0.y, 0.1);
    float3 transmittance = exp(-absorption * under);
    float3 tint = lerp(float3(1.0, 1.0, 1.0), m.shallow_color.rgb * 4.0, saturate(under / max(m.p0.y, 0.1)));
    float3 ground = scene_color_at(refracted_uv);
    // the light: the main light (sun), the cluster's spot and point lights and the ambient probe
    Surface sf;
    sf.position = i.world_position;
    sf.normal = N;
    sf.geometric_normal = sf.vertex_normal = normalize(i.normal);
    sf.view = V;
    sf.occlusion = 1.0;
    // Subpixel wake slopes spread direct highlights without blurring the sky reflection.
    float glint_roughness = rough_with(roughness, wake_variance);
    init_brdf(sf, float3(0.0, 0.0, 0.0), 0.0, float3(0.02, 0.02, 0.02), 1.0 - glint_roughness, true);
    sf.receive_shadows = (i.inst_flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    // the sun's shadow darkens the glint and, above Low, the light the body, its scatter and the foam take
    float3 sun_direction = float3(0.0, 1.0, 0.0), sun_color = float3(0.0, 0.0, 0.0);
    float3 specular = float3(0.0, 0.0, 0.0);
    if (gCamera.main_light != 0u) {
        LightData light = light_record(gCamera.main_light - 1u);
        sun_direction = -normalize(light.direction_type.xyz);
        // a fill light that shares the sun's shadow takes the value read above
        float shadow = (asuint(light.spot.z) & 0xFFFFFFFFu) != 0u ? main_shadow : 1.0;
        float through = main_light_through(i.world_position);
        if ((asuint(light.spot.z) & 0xFFFFFFFFu) != 0u) specular = shade_light(sf, sun_direction, light.color_intensity.rgb * light.color_intensity.w * shadow * through);
        sun_color = light.color_intensity.rgb * light.color_intensity.w * through;
        // at Medium and High the shadow of a hull, a quay or a crane darkens the water's body, its scatter and its foam too
        if (gWater.water_surface.z > 1.5) sun_color *= shadow;
    }
    specular *= water_glint_fresnel(sf, sun_direction);
    // the cluster's lights: their glints join the sun's, the light they bring lights the body, its scatter and the foam
    float3 punctual;
    specular += additional_lights(sf, pixel, i.view_depth, main_shadow, punctual);
    // the scene clipmap's sky visibility (manual 15): per vertex at low detail, per pixel above
    float4 sky_l1;
    float3 bounce = i.bounce;
    if (K.low()) sky_l1 = i.sky;
    else sky_l1 = clipmap_indirect<kBounceForm>(i.world_position, N, N, clipmap_bounce_on(), bounce);
    if (gCamera.debug_view == 45u) return float4(bounce, 1.0);
    float3 ambient = sample_sh(float3(0.0, 1.0, 0.0)) * clipmap_diffuse_visibility(sky_l1, float3(0.0, 1.0, 0.0)) + bounce;
    // the water body: deep colour lit from above, light scattered through the crests towards the viewer
    float3 body = m.deep_color.rgb * (ambient + sun_color * saturate(sun_direction.y) * 0.3 + punctual * 0.3);
    if (clipmap_bounce_on()) body += (indirect_colour(m.deep_color.rgb) - m.deep_color.rgb) * ambient;
    float towards = pow(saturate(dot(sun_direction, -V) * 0.5 + 0.5), 4.0);
    float crest = max(0.0, i.crest) * 0.35 + 0.15;
    float3 scatter = m.scatter_color.rgb * m.p2.w * (sun_color * towards * crest * pow(saturate(0.5 - 0.5 * dot(sun_direction, N)), 2.0) + ambient * 0.25 * pow(NoV, 2.0) + punctual * 0.25);
    if (clipmap_bounce_on()) scatter += (indirect_colour(m.scatter_color.rgb) - m.scatter_color.rgb) * m.p2.w * ambient * 0.25 * pow(NoV, 2.0);
    float3 refraction = (body + scatter) * gCamera.position.w * (1.0 - transmittance);  // the ground joins after the fog
    if (surf.thick > 0.0) refraction += m.scatter_color.rgb * m.p2.w * sun_color * (towards * gCamera.position.w * crest_light(surf, absorption, sun_direction, V, N, under));
    // the reflection (manual 37): the sky over its map's ground, the nearest probe over it, the screen's where its ray hit
    float3 R = reflect(-V, N);
    float3 lifted = normalize(float3(R.x, max(abs(R.y), lowest_mirrored_sky(roughness)), R.z));
    const float2 shares = clipmap_mirror_visibility(sky_l1, lifted, N, m.p0.x, kind == 0u || gWater.water_surface.z > 1.5);
    float3 sky = environment_reflection(lifted, roughness) * shares.x + ambient * (kBlockerReflectance * shares.y);
    float3 reflection = water_probe_reflection(sky, normalize(float3(R.x, abs(R.y), R.z)), i.world_position, roughness, pixel, i.view_depth);
    float4 hit = float4(0.0, 0.0, 0.0, 0.0);
    if (gWater.water_reflection.z != 0u && gWater.water_reflection.x != 0u) {
        hit = reflection_at(pixel, !K.low());
        hit.a = saturate(hit.a);
        reflection *= 1.0 - hit.a;
    }
    float fresnel = 0.02 + 0.98 * pow(1.0 - NoV, 5.0);
    fresnel *= lerp(1.0, 0.65, saturate(roughness * 4.0));
    if (K.hull()) { refraction *= 1.0 - occlusion; reflection *= 1.0 - occlusion; }
    float3 color = lerp(refraction, reflection * gCamera.position.w, fresnel) + specular * gCamera.position.w;
    // foam: whitecaps where the cascades fold, a broken band at the shore
    // the cascades fold together where none folds alone: the summed stretch's Jacobian beside each cascade's decaying foam
    float fold = 1.0 - smoothstep(w.ocean.w - 0.08, w.ocean.w, (1.0 + s.stretch.x) * (1.0 + s.stretch.y));
    float whitecap = saturate(max(s.foam, fold) * m.p2.z);
    // the shore foam drifts 0.21 and -0.13 cells a second on the water's clock: whole cells to the lattice, the fraction to the coordinate
    ClockCycles drift_x = clock_cycles(clock, 0.21), drift_z = clock_cycles(clock, -0.13);
    float shore = (1.0 - smoothstep(0.0, max(m.p0.w, 0.01) * 0.8, edge)) * smoothstep(0.35, 0.75, foam_noise((i.rest + gCamera.world_origin.xz) * 1.7 + float2(drift_x.fraction, drift_z.fraction), uint2(drift_x.whole, drift_z.whole)));
    // a river laps at its bank in torn threads and only where it breaks, a lake and the sea in a broken band
    if (kind == 2u) shore *= 1.0 - fs.calm;
    if (kind == 2u && shore > 0.0) {
        WaveFootprint reach = wave_footprint(w, i.world_position - camera, i.view_depth, up);
        float4 torn = torn_foam(fi.bubbles, i.rest + gCamera.world_origin.xz, reach.dx.xz, reach.dy.xz, shore, 1.0);
        shore = torn.x;
        if (shore * m.p2.z * 0.6 > fs.foam) fs.look = torn.yzw / torn.x;
    }
#if !JAGE_BINDLESS_SLOTS
    // the breaker owns the beach's edge; at a prop the wave train passes, a narrow broken contact stays
    outline = max(outline, prop.x * max(smoothstep(0.25, 0.6, prop.y - edge), prop.z));
    if (K::surf() && m.surf.x > 0.0 && kind != 2u) shore *= outline * lerp(1.0, 0.32 * (1.0 - smoothstep(0.04, 0.26, edge)), surf_look(uint(m.surf2.z)).y * arrives);
    surf.foam = max(surf.foam, bank_lace);
#endif
    float foam = saturate(whitecap + shore * m.p2.z * 0.6 + fs.foam + wake.foam + surf.foam) * m.foam_color.a;
    // river foam is a little yellow-grey, a wake's too (manual 37, "Wakes")
    bed.foam = foam;
    float3 foam_colour = m.foam_color.rgb * lerp(float3(1.0, 1.0, 1.0), kRiverFoamTint, saturate((fs.foam + wake.foam) / max(whitecap + shore * m.p2.z * 0.6 + fs.foam + wake.foam + surf.foam, 1e-4)));
    // a river's foam has thick and thin parts and a relief of its own
    float3 foam_normal = N;
    if (fs.look.z > 0.0) {
        foam_colour *= fs.look.z;
        foam_normal = normalize(N - float3(fs.look.x, 0.0, fs.look.y));
    }
    // foam is a diffuse white surface lit like the Lit family's (the albedo times light and N.L, the ambient probe)
    float3 foam_light = foam_colour * (ambient + sun_color * saturate(dot(foam_normal, sun_direction)) + punctual);
    if (clipmap_bounce_on()) foam_light += (indirect_colour(foam_colour) - foam_colour) * ambient;
    color = lerp(color, foam_light * gCamera.position.w, foam);
    // the shore: the surface fades in over the shore fade's depth
    float alpha = m.p0.w > 0.0 ? saturate(edge / m.p0.w) : 1.0;
    alpha = max(alpha, foam * 0.8 * smoothstep(0.0, 0.14, edge)) * (1.0 - sheet_blend);
#if !JAGE_BINDLESS_SLOTS
    // Keep the window overhead while the view from above draws in place of the underside.
    if ((i.inst_flags & kInstanceWaterWindow) != 0u) alpha *= 1.0 - sky_window(-V.y);
#endif
#if JAGE_WATER_DEBUG
    float3 view_color;
    if (water_view_color(N, i.world_position, m.deep_color.rgb, roughness, (ambient + sun_color * saturate(dot(N, sun_direction)) + punctual) * gCamera.position.w, view_color)) return float4(view_color, 1.0);
#endif
    // a lower body seen from under water has the camera's water before it, not the air
    bool in_water = lens_state() > 1.5 && lens_state() < 2.5;
    float3 veil = float3(0.0, 0.0, 0.0), water_through = float3(1.0, 1.0, 1.0);
    if (in_water) {
        WaterPath path = water_path(camera, -V, length(i.world_position - camera));
        water_through = path.through;
        veil = (water_sky_glow(-V) + water_sun_glow(water_sun(), -V)) * path.share * gCamera.position.w;
        color = color * water_through + veil;
    } else if (K::low()) {
        color = mix_fog(color, i.view_depth, i.world_position);
    } else if (gCamera.fog_mode != 0u) {
        // The surface and the black behind the opaque copy see the same medium and lamps.
        if (gCamera.fog_mode == 4u) {
            float3 keep;
            fog_terms(i.view_depth, i.world_position, keep, veil);
            color = color * keep + veil;
        } else {
            float3 fog;
            float visible;
            environment_fog_terms(i.view_depth, i.world_position, fog, visible);
            color = fog_lerp(fog * gCamera.position.w, color, visible);
            veil = fog_lerp(fog * gCamera.position.w, veil, visible);
        }
        float3 lamps = camera_fog_lights(i.world_position);
        color += lamps;
        veil += lamps;
    }
    // the ground and the screen's reflection are the opaque copy, exposed and fogged from the camera already: they join after the fog,
    // in place of the in-scatter they cover
    float3 clear = (1.0 - fresnel) * (1.0 - foam) * transmittance * tint;
    if (K.hull()) clear *= 1.0 - occlusion;
    if (K::caustics() && transmittance.b > 0.01) {
        float3 bed = camera + (i.world_position - camera) * (ground_z / max(i.view_depth, 1e-3));
        float3 lit_by = gWater.water_surface.z > 1.5 ? sun_color : sun_color * main_shadow;
        ground *= caustic_gain(w, m, bed, i.level - bed.y, record_row(14).x, sun_direction, lit_by, ambient, ground_z * length(w.pixel_x.xyz), false);
    }
    if (transmittance.b > 0.0005 || hit.a > 0.0) {
        if (K::low() && !in_water && gCamera.fog_mode != 0u) veil = mix_fog(float3(0.0, 0.0, 0.0), i.view_depth, i.world_position);
        color += clear * (ground * water_through - veil);
        if (hit.a > 0.0) color += fresnel * (1.0 - foam) * (hit.rgb - hit.a * veil);
    }
    float3 luma = float3(0.2126, 0.7152, 0.0722);
    bed.share = 1.0 - alpha + alpha * dot(clear, luma);
    bed.seen = smoothstep(0.3, 0.5, dot(clear * ground * water_through, luma) / max(dot(color, luma), 1e-6));
    return float4(color, alpha);
}

#ifdef JAGE_FORWARD_MOTION
// How far the bed at a pixel came since the frame before: with the camera and its own surface, and with the ripples over it, whose
// slope the pre-pass kept
float2 bed_motion(ShownBed bed, float2 screen) {  // source: own, manual 37 "The bed under moving ripples"
    float2 moved = sample_bindless_level(gPush.opaque_motion, gWater.scene_samplers.x, bed.at, 0.0).xy;
#if !JAGE_BINDLESS_SLOTS
    uint before = uint(gWater.water_surface.x);
    if (before != 0u && bed.bend * bed.seen > 0.0) {
        float4 was = sample_bindless_level(before, gWater.scene_samplers.y, screen - moved, 0.0);
        if (was.w <= 1.0) moved += (was.xz - bed.slope) * bed.bend * bed.seen;
    }
#endif
    return moved;
}
#endif

// source: own, manual 37 "The water material"
ForwardOut surface_out<K : IWaterVariant>(VSOut i) {
    ShownBed bed;
    float4 color = shade<K>(i, bed);
    ForwardOut o = forward_shown_as(i.material, color, i.clip_now, i.clip_prev, i.view_depth);
#ifdef JAGE_FORWARD_MOTION
    if (bed.share > 0.25 && gPush.opaque_motion != 0xFFFFFFFFu) o.velocity.xy = bed_motion(bed, i.position.xy / gCamera.viewport.xy);
    // foam rides on the current
    if (bed.foam > 0.4 && any(bed.drift != 0.0)) {
        float3 ridden = float3(bed.drift.x, 0.0, bed.drift.y) * gWater.water_surface.w;
        o.velocity.xy = motion_out(i.clip_now, i.clip_prev - mul(gCamera.prev_view_projection, float4(ridden, 0.0)), 0.0).xy;
    }
#endif
    return o;
}

// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain0(VSOut i) { return surface_out<WaterVariant<0> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain1(VSOut i) { return surface_out<WaterVariant<1> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain2(VSOut i) { return surface_out<WaterVariant<2> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain3(VSOut i) { return surface_out<WaterVariant<3> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain4(VSOut i) { return surface_out<WaterVariant<4> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain5(VSOut i) { return surface_out<WaterVariant<5> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain6(VSOut i) { return surface_out<WaterVariant<6> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain7(VSOut i) { return surface_out<WaterVariant<7> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain8(VSOut i) { return surface_out<WaterVariant<8> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain9(VSOut i) { return surface_out<WaterVariant<9> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain10(VSOut i) { return surface_out<WaterVariant<10> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain11(VSOut i) { return surface_out<WaterVariant<11> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain12(VSOut i) { return surface_out<WaterVariant<12> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain13(VSOut i) { return surface_out<WaterVariant<13> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain14(VSOut i) { return surface_out<WaterVariant<14> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain15(VSOut i) { return surface_out<WaterVariant<15> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain16(VSOut i) { return surface_out<DryVariant<0> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain17(VSOut i) { return surface_out<DryVariant<1> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain18(VSOut i) { return surface_out<DryVariant<2> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain19(VSOut i) { return surface_out<DryVariant<3> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain20(VSOut i) { return surface_out<DryVariant<4> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain21(VSOut i) { return surface_out<DryVariant<5> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain22(VSOut i) { return surface_out<DryVariant<6> >(i); }
// source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain23(VSOut i) { return surface_out<DryVariant<7> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain24(VSOut i) { return surface_out<CausticVariant<0> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain25(VSOut i) { return surface_out<CausticVariant<1> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain26(VSOut i) { return surface_out<CausticVariant<2> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain27(VSOut i) { return surface_out<CausticVariant<3> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain28(VSOut i) { return surface_out<CausticVariant<4> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain29(VSOut i) { return surface_out<CausticVariant<5> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain30(VSOut i) { return surface_out<CausticVariant<6> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain31(VSOut i) { return surface_out<CausticVariant<7> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain32(VSOut i) { return surface_out<CausticVariant<8> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain33(VSOut i) { return surface_out<CausticVariant<9> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain34(VSOut i) { return surface_out<CausticVariant<10> >(i); }
// source: own, manual 37 "Reading a field"
[shader("fragment")]
ForwardOut fsMain35(VSOut i) { return surface_out<CausticVariant<11> >(i); }

[shader("fragment")]
ForwardOut fsMain41(VSOut i) { return surface_out<HullVariant<0> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain42(VSOut i) { return surface_out<HullVariant<1> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain43(VSOut i) { return surface_out<HullVariant<2> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain44(VSOut i) { return surface_out<HullVariant<3> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain45(VSOut i) { return surface_out<HullVariant<4> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain46(VSOut i) { return surface_out<HullVariant<5> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain47(VSOut i) { return surface_out<HullVariant<6> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain48(VSOut i) { return surface_out<HullVariant<7> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain49(VSOut i) { return surface_out<HullVariant<8> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain50(VSOut i) { return surface_out<HullVariant<9> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain51(VSOut i) { return surface_out<HullVariant<10> >(i); }  // source: own, manual 37 "How dry volumes work"
[shader("fragment")]
ForwardOut fsMain52(VSOut i) { return surface_out<HullVariant<11> >(i); }  // source: own, manual 37 "How dry volumes work"

// ---- a camera in the water (manual 37, "Under water") ----

// The first stretch of water on `t` metres of a ray: from the camera where it is in water, to a volume the sea stays out of; from where
// the ray leaves the volume the camera is in. x its start, y its length
float2 wet_stretch(float3 dir, float t, bool fresh) {
    // source: own, manual 37 "Underwater"
    bool inside = lens_state() > 2.5;
    if (gWater.water_dry.x == 0u) return inside ? float2(0.0, 0.0) : float2(0.0, t);
    DryWords dry = frame_dry();
    float3 eye = gCamera.position.xyz;
    float level = gWater.water_ocean.x - gCamera.render_origin.y;
    float reach = min(t, 120.0), lo = 0.0, hi = -1.0;
    for (int k = 1; k <= 24 && hi < 0.0; ++k) {
        float u = float(k) / 24.0, at = u * u * reach;
        if (water_dry_at(dry, eye + dir * at, fresh ? eye.y + dir.y * at : level, fresh) != inside) hi = at;
        else lo = at;
    }
    if (hi < 0.0) return inside ? float2(t, 0.0) : float2(0.0, t);
    for (int b = 0; b < 7; ++b) {
        float mid = 0.5 * (lo + hi);
        if (water_dry_at(dry, eye + dir * mid, fresh ? eye.y + dir.y * mid : level, fresh) != inside) hi = mid;
        else lo = mid;
    }
    if (!inside) return float2(0.0, lo);
    return water_over(eye + dir * hi) > 0.0 ? float2(hi, t - hi) : float2(t, 0.0);
}

// what the waves let through of the sun at a point of a shaft: one read of the middle cascade's stretch, which gathers at the crests
// source: own, manual 37 "Underwater"
float shaft_light(WaterWaves w, float3 p, float depth, float3 down) {
    float2 rest = p.xz - down.xz * (depth / max(-down.y, 0.3));
    float2 at = current_to_phase(w, float3(rest.x, 0.0, rest.y)).xz;
    if (w.derivatives.y == 0u || w.derivatives.w == 0u) return 1.0;
    float level = 2.0 + log2(1.0 + 0.15 * depth);
    float4 d = sample_bindless_level(w.derivatives.y, w.displacement.w, (at + w.wrap01.zw) / w.tiles.y + w.texel.x, level);
    float gather = saturate(0.5 - 0.9 * (d.z + d.w) / sqrt(w.slope_variance.y + 1e-6));
    return 3.0 * gather * gather;
}

// The sun's part of the glow along a stretch of water: what the waves over it gather on its way down
// source: demofox2022, pharr2023-transmittance, own, manual 37 "Underwater"
float shafts(WaterWaves w, float strength, float3 sun, float3 from, float3 dir, float t, float2 pixel) {
    if (strength <= 0.0 || sun.y <= 0.02) return 1.0;
    float3 down = refract(-sun, float3(0.0, 1.0, 0.0), 1.0 / 1.33);
    float reach = min(t, 2.5 / max(gCamera.water_medium.b, 0.01));
    const int kSteps = 10;
    float jitter = frac(52.9829189 * frac(dot(floor(pixel) + 5.588238 * (gCamera.jitter.z > 0.0 ? float(gCamera.frame & 63u) : 0.0), float2(0.06711056, 0.00583715))));
    float sum = 0.0, total = 0.0;
    for (int k = 0; k < kSteps; ++k) {
        float at = (float(k) + jitter) / float(kSteps) * reach;
        float3 q = from + dir * at;
        float depth = max(water_over(q), 0.0);
        float weight = exp(-gCamera.water_medium.g * at);
        sum += lerp(shaft_light(w, q, depth, down), 1.0, saturate(depth / 40.0)) * weight;
        total += weight;
    }
    float seen = saturate(dot(dir, sun) * 0.5 + 0.6);
    return max(1.0 + strength * 2.4 * seen * (sum / max(total, 1e-4) - 1.0), 0.15);
}

// the picture's colour at a point without the air's fog on it
// source: own, manual 37 "Underwater"
float3 clear_of_air(float3 color, float z, float3 p) {
    if (gCamera.fog_mode == 0u || fog_mixes_in_display()) return color;
    float3 veil = mix_fog(float3(0.0, 0.0, 0.0), z, p);
    return max(color - veil, 0.0) / max(mix_fog(float3(1.0, 1.0, 1.0), z, p) - veil, 0.05);
}
// source: own, manual 37 "Underwater"
float4 shade_medium<let LOW : bool>(VSOut i) {
    WaterMaterial m = water_material();
    WaterWaves w = frame_waves();
    float4 look = record_row(14);
    float2 pixel = i.position.xy, screen = pixel / gCamera.viewport.xy;
    float front = front_at(screen);
    float3 ray = view_ray(pixel);
    bool dry_lens = lens_state() > 2.5;
    // a rim pixel whose centre meets the top side of the surface belongs to the water its neighbours are in, one beside a surface at the near
    // plane to the water that plane cuts open
    float beside = nearest_side(screen);
    bool rim = front < 1e29 ? beside < 0.0 : beside > 0.0 && beside < gCamera.viewport.z * 1.1;
    if (!dry_lens && !lens_wet(ray, front, gWater.water_targets.y) && !rim) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // the picture sways where the swayed pixel shows water too
    float2 uv = screen;
    if (look.z > 0.0 && !dry_lens) {
        float2 q = pixel / gCamera.viewport.y;
        float a = 6.2831853 * clock_phase(gCamera.clock, 0.23), b = 6.2831853 * clock_phase(gCamera.clock, 0.31);
        float2 sway = float2(sin(q.y * 17.0 + a) + 0.5 * sin(q.y * 41.0 - q.x * 9.0 + b), sin(q.x * 13.0 + b) + 0.5 * sin(q.x * 37.0 + q.y * 7.0 - a));
        float2 rim = min(screen, 1.0 - screen);
        float2 there = screen + sway * (0.0024 * look.z * smoothstep(0.0, 0.03, min(rim.x, rim.y))) * float2(gCamera.viewport.y / gCamera.viewport.x, 1.0);
        float seen = front_at(there);
        if (lens_wet(view_ray(there * gCamera.viewport.xy), seen, gWater.water_targets.y) && (seen < 0.0) == (front < 0.0)) { uv = there; ray = view_ray(there * gCamera.viewport.xy); front = seen; }
    }
    float3 eye = gCamera.position.xyz;
    float z = scene_depth_at(uv), far = gCamera.viewport.w, ray_length = length(ray);
    float3 dir = ray / ray_length;
    bool open = z >= far * 0.999, covered = front < 0.0 && -front < z;
    // at the surface's rim the samples it leaves free show the ground behind it
    if (covered) {
        float2 px = 1.0 / gCamera.viewport.xy;
        float edge = max(max(front_at(uv + float2(px.x, 0.0)), front_at(uv - float2(px.x, 0.0))), max(front_at(uv + float2(0.0, px.y)), front_at(uv - float2(0.0, px.y))));
        covered = edge < 0.0 && z > -front * 1.02 + 0.3;
    }
    if (covered) z = -front;
    float t = z * ray_length;
    float2 wet = wet_stretch(dir, t, m.p1.x > 0.5);
    // from a dry volume a wall at its very end is still dry
    if (wet.y <= (dry_lens ? 0.05 : 0.0)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float exposure = gCamera.position.w;
    WaterSun sun = water_sun();
    float3 p = eye + ray * z;
    WaterPath path = water_path(eye + dir * wet.x, dir, wet.y);
    float3 color = float3(0.0, 0.0, 0.0);
    // the opaques: out of the air's fog, lit as deep as they lie, the caustics on them
    if (!open && !covered) {
        color = clear_of_air(scene_color_at(uv), z, p);
        float depth = water_over(p);
        if (depth > 0.0) {
            color *= water_light_at(p);
            if (look.x > 0.0 && path.through.b > 0.01) {
                float shadow = 1.0;
                if (gCamera.main_light != 0u) {
                    Surface sf;
                    sf = (Surface)0;
                    sf.position = p;
                    sf.normal = sf.geometric_normal = sf.vertex_normal = float3(0.0, 1.0, 0.0);
                    shadow = directional_shadow<LOW ? 0 : 1>(light_record(gCamera.main_light - 1u), sf);
                }
                color *= caustic_gain(w, m, p, depth, look.x, sun.direction, sun.color * shadow, sample_sh(float3(0.0, 1.0, 0.0)), z * length(w.pixel_x.xyz), LOW);
            }
        }
    }
    float3 lit = water_sun_glow(sun, dir);
    float3 glow = water_sky_glow(dir);
    if (!LOW) lit *= shafts(w, look.y, sun.direction, eye + dir * wet.x, dir, wet.y, pixel);
    color = color * path.through + (lit + glow) * path.share * exposure;
    return float4(color, 1.0);
}

// the ground a pixel shows: its colour and place; returns 1 where it lies below `level`, 0 above it or in the sky
// source: own, manual 37 "Underwater"
float shown_ground(float2 at, float level, out float3 color, out float3 place, out float z) {
    z = scene_depth_at(at);
    place = gCamera.position.xyz + view_ray(at * gCamera.viewport.xy) * z;
    color = scene_color_at(at);
    return z < gCamera.viewport.w * 0.999 ? smoothstep(0.0, 0.5, level - place.y) : 0.0;
}
// The ground the surface mirrors from below: a march through the picture's depth, past its border along the edge's pixels. A ray
// that passes its reach meets the ground last seen, or that at the lower edge, where it sinks to its height; returns the share of it
float mirrored_ground(float3 from, float3 dir, bool low, out float3 color, out float t) {
    // source: own, manual 37 "Underwater"
    int steps = low ? 6 : 20, halvings = low ? 1 : 5;
    float reach = min(60.0, 4.0 / max(gCamera.water_medium.b, 0.01)), lo = 0.0, hi = -1.0, over = 0.0, under = 0.0;
    float2 at = float2(0.5, 0.5);
    for (int k = 1; k <= steps + halvings; ++k) {
        if (k > steps && hi < 0.0) break;
        float u = float(k) / float(steps), s = hi < 0.0 ? u * u * reach : 0.5 * (lo + hi);
        float4 clip = mul(gCamera.view_projection, float4(from + dir * s, 1.0));
        if (clip.w <= gCamera.viewport.z) break;
        float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
        at = clamp(uv, 0.01, 0.99);
        float gap = scene_depth_at(at) - clip.w;
        if (gap < 0.0) { hi = s; under = -gap; k = max(k, steps); }
        else { lo = s; over = gap; }
    }
    // between the last two points by their distances from the ground, so the steps leave no contours
    if (hi >= 0.0) {
        hi = lerp(lo, hi, over / max(over + under, 1e-4));
        float4 clip = mul(gCamera.view_projection, float4(from + dir * hi, 1.0));
        if (clip.w > gCamera.viewport.z) at = clamp(clip.xy / clip.w * float2(0.5, -0.5) + 0.5, 0.01, 0.99);
    }
    float3 place, low_color, low_place;
    float z, low_z;
    float seen = shown_ground(at, from.y, color, place, z), low_seen = shown_ground(float2(at.x, 0.97), from.y, low_color, low_place, low_z);
    // what the ray truly meets keeps its colour up to the surface; the rest is what stands before it in the picture
    if (hi >= 0.0 && place.y < from.y) seen = max(seen, 1.0 - smoothstep(0.3, 1.0, length(place - from - dir * hi)));
    // the air's fog on far pixels does not belong into the water: taken off, at low the near ground's colour stands for them
    if (!low) color = clear_of_air(color, z, place);
    else color = lerp(color, low_color, low_seen * smoothstep(15.0, 60.0, z));
    float down = max(-dir.y, 0.02);
    t = hi >= 0.0 ? hi : clamp((from.y - place.y) / down, lo, reach);
    color = lerp(low_color, color, seen);
    // a hit on the shore above the water still tells how far the ground is
    if (hi < 0.0) t = lerp(clamp((from.y - low_place.y) / down, lo, reach), t, seen);
    return max(seen, low_seen);
}

// source: khronos2026, own, manual 37 "Underwater"
float4 shade_below<let LOW : bool>(VSOut i) {
    float2 pixel = i.position.xy, screen = pixel / gCamera.viewport.xy;
    float front = front_at(screen);
    // the nearest surface alone, and only where it is seen from below
    if ((front >= 0.0 || i.view_depth > -front * 1.01 + 0.25) && !behind_crest(screen, front, -1.0)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // at a dry volume's end a slanted surface has samples in front of the wall that hides its centre
    if (lens_state() > 2.5 && scene_depth_at(screen) < i.view_depth) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    WaterMaterial m = water_material();
    WaterWaves w = frame_waves();
    if (water_dry_at(frame_dry(), i.world_position, i.level, m.p1.x > 0.5)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 eye = gCamera.position.xyz, V = normalize(eye - i.world_position);
    uint kind = uint(m.p1.x + 0.5);
    float4 clock = kind != 0u ? gWater.water_clock : gCamera.clock;
    float distance = length(i.rest - eye.xz);
    FlowInput fi = no_flow(gCamera.render_origin.xz);
    fi.world_origin = gCamera.world_origin.xz;
    fi.rect = m.flow_rect; fi.rotation = m.flow_rotation;
    fi.field = m.flow_field;
    fi.detail = m.flow_look.y;
    fi.ripple_scale = round(max(m.ripple.x, 1.0));
    fi.ripple_edge = m.ripple.y;
    fi.ripple_half = m.ripple.zw;
    fi.ripple_sides = m.ripple_sides;
    fi.low = LOW;
    fi.impact = record_row(14).w > 0.5;
    fi.vertex_flow = i.field;
    fi.colour = true;
    WaveSlopes s;
    FlowShade fs;
    FrameZones zones;
    float3 up = normalize(i.normal);
    fi.falling = i.uv.w < -0.5;
    float3 N = -water_normal(w, zones, kind, i.rest, i.uv, i.flow, up, distance, clock, m.p1, m.p2.xy, i.world_position, i.world_position - eye, i.view_depth, fi, s, fs);
    // small ripples the waves' tables do not hold, faded where a pixel cannot show them
    if (!LOW) {
        WaveFootprint foot = wave_footprint(w, i.world_position - eye, i.view_depth, up);
        float2 fine = fine_ripples(w, i.rest, foot.dx.xz, foot.dy.xz, 1.0, 1.0, fi.ripple_scale) * 0.6;
        N = normalize(N + float3(fine.x, 0.0, fine.y));
    }
    if (dot(N, V) < 0.0) N = normalize(N - V * dot(N, V) * 1.01);
    float NoV = saturate(dot(N, V)), exposure = gCamera.position.w;
    WaterSun sun = water_sun();
    float3 R = reflect(-V, N);
    // beside the window the surface mirrors the water below it and the ground in it
    float3 a = gCamera.water_medium.rgb;
    float3 around = (water_sky_glow(R) + water_sun_glow(sun, R)) * exposure;
    float3 mirror = around * a / (a - a * gCamera.water_scatter.w * min(R.y, 0.0));
    float3 ground;
    float far;
    float shown = mirrored_ground(i.world_position, R, LOW, ground, far);
    if (shown > 0.0) {
        WaterPath back = water_path(i.world_position, R, far);
        mirror = lerp(mirror, ground * water_light_at(i.world_position + R * far) * back.through + around * back.share, shown);
    }
    float3 color = mirror;
    float k = 1.0 - 1.7689 * (1.0 - NoV * NoV);
    float shadow = 1.0;
    if (gCamera.main_light != 0u) {
        Surface sf = (Surface)0;
        sf.position = i.world_position;
        sf.normal = sf.geometric_normal = sf.vertex_normal = float3(0.0, 1.0, 0.0);
        shadow = directional_shadow<LOW ? 0 : 1>(light_record(gCamera.main_light - 1u), sf);
    }
    // Fresnel over the slopes within a pixel: from total reflection to the clear window without a hard edge
    float open = sky_window(NoV);
    if (open > 0.0) {
        // the window: the light of the air through the surface, the sky's or what stands over the water
        float out_cos = sqrt(max(k, 0.0));
        float3 T = normalize(-1.33 * V + (1.33 * NoV - out_cos) * N);
        float3 above = float3(T.x, max(T.y, 0.02), T.z);
        float3 seen = environment_reflection(normalize(above), m.p0.x) * exposure;
        float glint = saturate(dot(T, sun.direction));
        seen += sun.color * (shadow * exposure * (LOW ? 6.0 * pow(glint, 220.0) : 14.0 * pow(glint, 700.0) + 1.2 * pow(glint, 60.0)));
        float beyond = scene_depth_at(screen) - i.view_depth;
        if (beyond > 0.0) {
            float3 q = i.world_position + T * clamp(beyond * length(view_ray(pixel)), 0.2, 80.0);
            float4 clip = mul(gCamera.view_projection, float4(q, 1.0));
            float2 at = clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5;
            float2 inside = min(at, 1.0 - at);
            if (clip.w > 0.0 && min(inside.x, inside.y) > 0.0) {
                float z = scene_depth_at(at);
                float3 there = eye + view_ray(at * gCamera.viewport.xy) * z;
                if (z > i.view_depth && z < gCamera.viewport.w * 0.999 && water_over(there) < 0.1) seen = lerp(seen, scene_color_at(at), smoothstep(0.0, 0.04, min(inside.x, inside.y)));
            }
        }
        color = lerp(mirror, seen, open);
    }
    // foam lets a dull light through
    float fold = 1.0 - smoothstep(w.ocean.w - 0.08, w.ocean.w, (1.0 + s.stretch.x) * (1.0 + s.stretch.y));
    float foam = saturate(max(s.foam, fold) * m.p2.z + fs.foam) * m.foam_color.a;
    float3 bounce = i.bounce;
    if (!LOW && foam > 0.0 && clipmap_bounce_on()) bounce = clipmap_bounce(i.world_position, up, up);
    float3 through = m.foam_color.rgb * (sample_sh(float3(0.0, 1.0, 0.0)) + bounce + sun.color * shadow * saturate(sun.direction.y)) * 0.45;
    color = lerp(color, through * exposure, foam * 0.8);
    float t = length(i.world_position - eye);
    float2 wet = wet_stretch(-V, t, m.p1.x > 0.5);
    WaterPath path = water_path(eye - V * wet.x, -V, wet.y);
    float3 lit = water_sun_glow(sun, -V);
    if (!LOW) lit *= shafts(w, record_row(14).y, sun.direction, eye - V * wet.x, -V, wet.y, pixel);
    color = color * path.through + (water_sky_glow(-V) + lit) * path.share * exposure;
    return float4(color, 1.0);
}

// what the lens shows at a point, the water before the opaques included: from the camera in water, from the surface on out of it
// source: own, manual 37 "Underwater"
float3 lens_picture(float2 uv, WaterSun sun) {
    float3 ray = view_ray(uv * gCamera.viewport.xy);
    float front = front_at(uv), z = scene_depth_at(uv), len = length(ray);
    bool wet = lens_wet(ray, front, gWater.water_targets.y), open = z >= gCamera.viewport.w * 0.999;
    float3 color = scene_color_at(uv), dir = ray / len;
    // a surface the near plane cut away leaves no front depth: the water begins at the lens
    float from = wet || (front > 1e29 && water_over(gCamera.position.xyz + ray * z) > 0.0) ? 0.0 : front;
    if (wet && front < 0.0) z = min(z, -front);
    if (z <= from) return color;
    WaterPath path = water_path(gCamera.position.xyz + ray * from, dir, (z - from) * len);
    float3 bed = open || (wet && front < 0.0 && z >= -front) ? float3(0.0, 0.0, 0.0) : clear_of_air(color, z, gCamera.position.xyz + ray * z) * water_light_at(gCamera.position.xyz + ray * z);
    return bed * path.through + (water_sky_glow(dir) + water_sun_glow(sun, dir)) * path.share * gCamera.position.w;
}
// the water at the lens: a dark film along the surface's line with a bright lower rim, the picture bent behind it
// source: own, manual 37 "Underwater"
float4 shade_line(VSOut i) {
    float2 pixel = i.position.xy, size = gCamera.viewport.xy;
    float r = max(1.5, 0.0055 * size.y);
    bool here = lens_wet(view_ray(pixel), front_at(pixel / size), gWater.water_targets.y);
    float near = 1.0;
    float2 way = float2(0.0, 0.0);
    // four taps at the line's width tell most of the picture that the line is not there
    for (int k = 0; k < 28; ++k) {
        if (k == 4 && near >= 1.0) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
        float angle = k < 4 ? 1.5707963 * float(k) : 0.785398 * float(k & 7), ring = k < 4 ? 0.98 : float((k - 4) / 8 + 1) * 0.25;
        float2 o = float2(cos(angle), sin(angle)) * ring;
        float2 at = clamp(pixel + o * r, float2(0.5, 0.5), size - 0.5);
        if (lens_wet(view_ray(at), front_at(at / size), gWater.water_targets.y) != here) { near = min(near, ring); way += o; }
    }
    float3 dir = normalize(view_ray(pixel));
    WaterSun sun = water_sun();
    float3 water = (water_sky_glow(dir) + water_sun_glow(sun, dir)) * gCamera.position.w;
    float2 bent = saturate((pixel - normalize(way + float2(0.0, 1e-4)) * r * 5.0) / size);
    float3 film = lerp(lens_picture(bent, sun) * 0.55, water, 0.55);
    if (here) film += water * 0.6;
    return float4(film, 1.05 - near * 0.8);
}
// source: own, manual 37 "Underwater"
[shader("fragment")]
ForwardOut fsMain36(VSOut i) { return forward_shown_as(i.material, shade_medium<false>(i), i.clip_now, i.clip_prev, i.view_depth); }
// source: own, manual 37 "Underwater"
[shader("fragment")]
ForwardOut fsMain37(VSOut i) { return forward_shown_as(i.material, shade_medium<true>(i), i.clip_now, i.clip_prev, i.view_depth); }
// source: own, manual 37 "Underwater"
[shader("fragment")]
ForwardOut fsMain38(VSOut i) { return forward_shown_as(i.material, shade_below<false>(i), i.clip_now, i.clip_prev, i.view_depth); }
// source: own, manual 37 "Underwater"
[shader("fragment")]
ForwardOut fsMain39(VSOut i) { return forward_shown_as(i.material, shade_below<true>(i), i.clip_now, i.clip_prev, i.view_depth); }
// source: own, manual 37 "Underwater"
[shader("fragment")]
ForwardOut fsMain40(VSOut i) { return forward_shown_as(i.material, shade_line(i), i.clip_now, i.clip_prev, i.view_depth); }
