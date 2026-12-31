// The vegetation domain (manual 48): the engine places each instance from its 16-byte record, the graph shades it.
module shadergraph_vegetation;
__exported import shadergraph_terrain;
import vegetation_core;
import vegetation_gusts;
import bindless_array;
#include "bindless_ops.slang"
#include "covered_inputs.slang"

// The draw buffer of a class (VegetationRenderer): a head, the type table, the frame, the slots' chunk origins, the layer means,
// the class rows, then the instance lists at gPush.draw_base; gPush.draw_stride is the buffer's words, every read clamped to it.
public static const uint kVegHeadWords = 20u, kVegClassWords = 4u, kVegMeanWords = 4u;
// metres a foot goes up and down to the slope; it goes up no more than the height over which it fades, so nothing folds
static const float kVegFootRise = 0.5, kVegFootFall = 1.0;
// source: own, manual 48 "Drawing"
uint veg_word(uint i) { return sg_draw_word(min(i, max(gPush.draw_stride, 1u) - 1u)); }
// source: own, manual 48 "Drawing"
float veg_float(uint i) { return asfloat(veg_word(i)); }

public struct VegValues {
    public float growth, size, value, bend;
    public float3 tint, ground_normal;
    public float4 layers;
    public float4 values0, values1;
};
public static VegValues sg_veg = (VegValues)0;
// an IEEE half from its 16 bits in integer steps: GLSL ES has no 16-bit unpack without an extension
// source: khronos-data-format
float veg_half(uint h) {
    uint e = (h >> 10u) & 31u, m = h & 1023u;
    float v = e == 0u ? float(m) * 5.9604645e-8 : asfloat(e == 31u ? (0x7F800000u | (m << 13u)) : (((e + 112u) << 23u) | (m << 13u)));
    return (h & 0x8000u) != 0u ? -v : v;
}

public struct VegVaryings {
    public float4 position : SV_Position;
    public float3 world_position : TEXCOORD0;
    IF_COVERED(public centroid float3 covered_position : TEXCOORD8;)
    public COVERED_INPUT float3 world_normal : NORMAL;
    public COVERED_INPUT float4 world_tangent : TANGENT;
    public float4 uv0 : TEXCOORD1;
    public float4 uv1 : TEXCOORD2;
    public COVERED_INPUT float4 color : COLOR0;
    public nointerpolation uint4 record : TEXCOORD3;
    public float4 clip_now : TEXCOORD4;
    public float4 clip_prev : TEXCOORD5;
    public float view_depth : TEXCOORD6;
    public nointerpolation float4 tint : TEXCOORD7;  // the ground tint at the root, the value in w
    public nointerpolation float gust_bend : TEXCOORD9;  // how far a gust front lays the plant down
};

// What one record places: the root relative to the render origin, the yaw's sine and cosine, the drawn scale, the ground normal
struct VegPlace {
    float3 root;
    float s, c, scale, height, strength, contact, tint_surface, variation, lean;
    float3 up;
    uint plant;
};

// source: own, manual 48 "Drawing"
uint4 veg_record(uint instance) {
    uint at = gPush.draw_base + instance * 4u;
    return uint4(veg_word(at), veg_word(at + 1u), veg_word(at + 2u), veg_word(at + 3u));
}
// source: own, manual 48 "Drawing"
uint veg_plant_row(uint plant) {
    uint table = veg_word(0u);
    uint plants = max(veg_word(table + 1u), 1u);
    return table + veg_word(table + 7u) + min(plant, plants - 1u) * kVegPlantWords;
}

struct DrawFrame : IVegFrame {
    uint at;
    uint word(uint i) { return veg_word(at + i); }  // source: own, manual 48 "Drawing"
};

// The block of the drawn ground's relief (TerrainRenderer::ground_relief): the rings' words, the eye, a quad row's count, each slot's chunk
static const uint kVegReliefEye = 24u, kVegReliefQuads = 27u, kVegReliefSlots = 28u;
#if !JAGE_BINDLESS_SLOTS
// source: asirvatham2005
float veg_ring_height(uint heights, uint ring, int side, float2 at) {
    int2 a = int2(floor(at));
    float2 t = at - float2(a);
    int2 b = (a + 1) & int2(side - 1, side - 1);
    a &= int2(side - 1, side - 1);
    float h00 = bindless_array_load(heights, int4(a, int(ring), 0)).r, h10 = bindless_array_load(heights, int4(b.x, a.y, int(ring), 0)).r;
    float h01 = bindless_array_load(heights, int4(a.x, b.y, int(ring), 0)).r, h11 = bindless_array_load(heights, int4(b, int(ring), 0)).r;
    return lerp(lerp(h00, h10, t.x), lerp(h01, h11, t.x), t.y);
}
#endif
// How far the drawn ground lies over the terrain's own at a plant's root, faded with the way to the eye as the ground is
// source: strugar2010, own, manual 42 "Relief"
float veg_relief(uint4 r, float3 root) {
#if JAGE_BINDLESS_SLOTS
    return 0.0;
#else
    uint at = veg_word(veg_word(1u) + kVegReliefWord);
    if (at == 0u) return 0.0;
    uint heights = veg_word(at), rings = min(veg_word(at + 3u), 7u);
    float d = length(root - float3(veg_float(at + kVegReliefEye), veg_float(at + kVegReliefEye + 1u), veg_float(at + kVegReliefEye + 2u)));
    float fade = saturate((d - veg_float(at + 7u)) * veg_float(at + 8u));
    if (heights == 0u || rings == 0u || fade >= 1.0) return 0.0;
    uint ring = 0u;
    float k = saturate((d - veg_float(at + 9u)) * veg_float(at + 10u));
    while (k >= 1.0 && ring + 1u < rings) { ++ring; k = saturate((d - veg_float(at + 9u + 2u * ring)) * veg_float(at + 10u + 2u * ring)); }
    uint slot = min((r.z >> 10u) & 0xFu, kVegSlots - 1u);
    int side = int(veg_word(at + 5u)), scale = 1 << int(rings - ring);
    int2 chunk = int2(asint(veg_word(at + kVegReliefSlots + slot * 2u)), asint(veg_word(at + kVegReliefSlots + slot * 2u + 1u)));
    // whole chunks leave as integers, so a large world keeps the root's place
    float2 place = float2((chunk * int(veg_word(at + kVegReliefQuads)) * scale) & int2(side - 1, side - 1)) + float2(float(r.x & 0xFFFFu), float(r.x >> 16u)) * (float(scale) / 128.0);
    float h = veg_ring_height(heights, ring, side, place);
    if (k > 0.0) h = lerp(h, ring + 1u < rings ? veg_ring_height(heights, ring + 1u, side, place * 0.5) : 0.0, k);
    return h * (1.0 - fade * fade * (3.0 - 2.0 * fade));
#endif
}

// source: own, manual 48 "Drawing"
VegPlace veg_place(uint4 r) {
    VegPlace o;
    uint row = veg_plant_row(r.z & 0x3FFu);
    uint classes = max(veg_word(13u), 1u);
    uint cls = veg_word(12u) + min(veg_word(row + 1u), classes - 1u) * kVegClassWords;
    float spacing = veg_float(8u), quantum = veg_float(6u);
    uint slot = min((r.z >> 10u) & 0xFu, kVegSlots - 1u);
    float2 origin = float2(veg_float(veg_word(3u) + slot * 2u), veg_float(veg_word(3u) + slot * 2u + 1u));
    float sink = veg_float(row + 7u);
    float y = veg_float(7u) + float(r.y & 0xFFFFFFu) * (quantum / 256.0) - sink;
    o.root = float3(origin.x + float(r.x & 0xFFFFu) * (spacing / 128.0), y, origin.y + float(r.x >> 16u) * (spacing / 128.0));
    o.root.y += veg_relief(r, o.root);
    float yaw = float(r.y >> 24u) * (6.2831853 / 256.0);
    o.s = sin(yaw);
    o.c = cos(yaw);
    float size = float((r.z >> 22u) & 0xFFu) / 255.0, growth = float(r.w & 0xFFu) / 255.0;
    o.height = lerp(veg_float(row + 4u), veg_float(row + 5u), size) * growth;
    DrawFrame frame;
    frame.at = veg_word(1u);
    float fade = veg_fade(frame, r);
    o.scale = o.height / max(veg_float(row + 6u), 1e-4) * fade;
    o.height *= fade;
    float still = float((r.z >> 30u) & 1u);
    o.strength = veg_float(row + 8u) * (1.0 - still);
    o.variation = veg_float(row + 9u);
    o.lean = veg_float(row + 14u);
    o.contact = float(veg_word(cls + 1u) & 1u);
    o.tint_surface = float(veg_word(cls) & 1u);
    float k = veg_float(9u);
    float gx = (float((r.w >> 8u) & 0xFFu) - 128.0) * k, gz = (float((r.w >> 16u) & 0xFFu) - 128.0) * k;
    o.up = normalize(float3(-gx, 1.0, -gz));
    o.plant = r.z & 0x3FFu;
    return o;
}

// source: own, manual 48 "Drawing"
float4x4 veg_object_to_world(VegPlace p) {
    return float4x4(p.c * p.scale, 0, p.s * p.scale, p.root.x, 0, p.scale, 0, p.root.y, -p.s * p.scale, 0, p.c * p.scale, p.root.z, 0, 0, 0, 1);
}
// source: own, manual 48 "Drawing"
float4x4 veg_world_to_object(VegPlace p) {
    float i = 1.0 / max(p.scale, 1e-6);
    float3 t = -p.root;
    return float4x4(p.c * i, 0, -p.s * i, (p.c * t.x - p.s * t.z) * i, 0, i, 0, t.y * i, p.s * i, 0, p.c * i, (p.s * t.x + p.c * t.z) * i, 0, 0, 0, 1);
}

// the wave and gust on the squared share of the mesh's height, along the scene wind, metres of bend
// source: own, manual 48 "In the gust fronts"
float3 veg_blown(float3 p, float3 root_abs, float h, float bend_scale, float4 wind, float wave_phase, float gust_phase) {
    float speed = wind.w;
    float2 dir = speed > 0.0 ? wind.xz / speed : float2(0.0, 0.0);
    float wavelength = max(veg_float(4u), 1.0), gust_share = veg_float(5u);
    float wave = sin(6.2831853 * wave_phase + dot(root_abs.xz, dir) * 6.2831853 / wavelength);
    float gust = sin(6.2831853 * gust_phase + dot(root_abs.xz, float2(0.071, 0.053))) * 0.5 + 0.5;
    float bend = bend_scale * min(speed, 20.0) * 0.02 * h * h * (1.0 + (1.0 - gust_share) * wave + gust_share * gust * wave);
    p.xz += dir * bend;
    p.y -= bend * bend * 0.5;
    return p;
}
// waves a metre of wind: a wave runs at half the wind's speed
// source: own, manual 48 "In the gust fronts"
float veg_wave_rate() { return 0.5 / max(veg_float(4u), 1.0); }

// The angle a plant's top is bent by, now and in the last frame: the GPU stage's word of this record, else the sums themselves
float2 veg_lean(VegPlace p, float3 root_abs, uint4 r, uint instance) {
    // source: own, manual 48 "In the gust fronts"
    uint leans = veg_word(16u), most = veg_word(17u);
    if (leans != 0u && instance < most) return veg_unpack_angles(veg_word(leans + instance));
    VegSway v;
    v.place = p.root;
    v.world = root_abs.xz;
    v.height = p.height;
    v.strength = p.strength;
    v.period = veg_float(veg_plant_row(p.plant) + 15u);
    v.wavelength = veg_float(4u);
    v.own = 1.0 - veg_float(5u);
    v.seed = veg_gust_seed(r);
    return veg_angles(v);
}
// a point of the plant on the arc its stem lies in, the leaves about it turned along; the length stays
float3 veg_arc(float3 p, float h, float height, float2 dir, float angle) {
    // source: own, manual 48 "In the gust fronts"
    float turn = angle * h;
    float c = cos(turn), s = sin(turn);
    float off = abs(angle) > 1e-3 ? height * (1.0 - c) / angle : 0.5 * height * h * turn;
    float up = abs(turn) > 1e-3 ? s / turn : 1.0;
    float side = dot(p.xz, dir);
    p.xz += dir * (off + side * (c - 1.0));
    p.y = max(p.y * up - side * s, min(p.y, 0.0));
    return p;
}
float3 veg_turned(float3 n, float2 dir, float turn) {
    // source: own, manual 48 "In the gust fronts"
    float c = cos(turn), s = sin(turn), side = dot(n.xz, dir);
    n.xz += dir * (side * (c - 1.0) + n.y * s);
    n.y = n.y * c - side * s;
    return n;
}

// source: own, manual 48 "Drawing"
float3 veg_layer_mean(uint layer) {
    uint at = veg_word(2u) + min(layer, max(veg_word(10u), 1u) - 1u) * kVegMeanWords;
    return float3(veg_float(at), veg_float(at + 1u), veg_float(at + 2u));
}

// The engine's vertex stage of every pass: placement, slope lean, wind now and at the last frame, the tint at the root
// source: own, manual 48 "Drawing"
public VegVaryings veg_vertex(SGAttributes input, uint instance_id, bool shadow) {
    uint instance = gPush.instance_base + instance_id;
    uint4 r = veg_record(instance);
    VegPlace p = veg_place(r);
    sg_begin_vegetation_draw(veg_object_to_world(p), veg_world_to_object(p), uint(p.contact));
    float mesh_height = max(veg_float(veg_plant_row(p.plant) + 6u), 1e-4);
    float3 local = input.position * p.scale;
    local = float3(p.c * local.x + p.s * local.z, local.y, -p.s * local.x + p.c * local.z);
    // the foot stands on the ground under it: each blade of a tuft, the width of a trunk
    local.y -= (1.0 - p.lean) * saturate(1.0 - local.y / kVegFootRise) * clamp(dot(p.up.xz, local.xz) / p.up.y, -kVegFootRise, kVegFootFall);
    local.xz += p.up.xz * (local.y * p.lean);
    float h = saturate(input.position.y / mesh_height);
    float3 root_abs = p.root + sg_render_origin;
    float3 now = p.root + local, before = now;
    // the gust fronts take over from the regular wave within the first twentieth of gustiness
    float fronts = saturate(20.0 * gCamera.gusts.wind.w), turn = 0.0, laid = 0.0;
    if (fronts < 1.0) {
        float bend = p.strength * p.height, rate = veg_wave_rate();
        now = p.root + veg_blown(local, root_abs, h, bend, gCamera.wind, wind_phase(rate), wind_phase(rate * 0.37));
        before = p.root + veg_blown(local, root_abs, h, bend, gCamera.prev_wind, prev_wind_phase(rate), prev_wind_phase(rate * 0.37));
    }
    float2 lean_dir = float2(0.0, 0.0);
    if (fronts > 0.0 && p.strength > 0.0) {
        float2 angle = veg_lean(p, root_abs, r, instance);
        lean_dir = veg_wind_dir();
        turn = angle.x * h * fronts;
        laid = sin(clamp(angle.x, 0.0, 1.5707963)) * fronts;
        now = lerp(now, p.root + veg_arc(local, h, p.height, lean_dir, angle.x), fronts);
        before = lerp(before, p.root + veg_arc(local, h, p.height, lean_dir, angle.y), fronts);
    }
    VegVaryings o;
    o.world_position = now;
    IF_COVERED(o.covered_position = now;)
    o.position = mul(gCamera.view_projection, float4(now, 1.0));
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, float4(before, 1.0));
    o.view_depth = -mul(gCamera.view, float4(now, 1.0)).z;
    if (shadow) o.position = mul(caster_view(gPush.ssao).view_projection, float4(now - caster_view(gPush.ssao).sphere.xyz, 1.0));
    float3 n = input.normal.xyz, t = input.tangent.xyz;
    o.world_normal = float3(p.c * n.x + p.s * n.z, n.y, -p.s * n.x + p.c * n.z);
    o.world_tangent = float4(p.c * t.x + p.s * t.z, t.y, -p.s * t.x + p.c * t.z, input.tangent.w);
    if (turn != 0.0) {
        o.world_normal = veg_turned(o.world_normal, lean_dir, turn);
        o.world_tangent.xyz = veg_turned(o.world_tangent.xyz, lean_dir, turn);
    }
#ifdef JAGE_GRAPH_UV23
    o.uv0 = float4(input.uv0, input.uv2);
    o.uv1 = float4(input.uv1, input.uv3);
#else
    o.uv0 = float4(input.uv0, 0, 1);
    o.uv1 = float4(input.uv1, 0, 1);
#endif
    o.color = input.color;
    o.record = r;
    o.gust_bend = laid;
    // the ground under one place of a cell's sixteen: a quarter quad, so the surface's own detail reaches each plant
    float foot = 0.25 * veg_float(8u);
    SGTerrainAt at = sg_terrain_surface_at_position_gradient(p.root, 0.0, float2(foot, 0.0), float2(0.0, foot));
    float3 mean = veg_layer_mean(r.w >> 24u);
    float3 surface = lerp(mean, at.albedo, at.terrain);
    float3 tint = lerp(mean, surface, p.tint_surface);
    float value = 1.0 + p.variation * (float(veg_mix32(r.x) & 0xFFFFu) / 32767.5 - 1.0);
    o.tint = float4(tint, value);
    return o;
}

// The fragment stages' start: the plant's matrices and VegetationInstance values, then the graph's varyings
// source: own, manual 48 "Drawing"
public SGVaryings veg_begin_fragment(VegVaryings v) {
    VegPlace p = veg_place(v.record);
    sg_begin_vegetation_draw(veg_object_to_world(p), veg_world_to_object(p), uint(p.contact));
    uint row = veg_plant_row(p.plant);
    sg_veg.growth = float(v.record.w & 0xFFu) / 255.0;
    sg_veg.size = float((v.record.z >> 22u) & 0xFFu) / 255.0;
    sg_veg.tint = v.tint.rgb;
    sg_veg.value = v.tint.a;
    sg_veg.bend = v.gust_bend;
    sg_veg.ground_normal = p.up;
    uint l01 = veg_word(row + 2u), l23 = veg_word(row + 3u);
    sg_veg.layers = float4(float(l01 & 0xFFFFu), float(l01 >> 16u), float(l23 & 0xFFFFu), float(l23 >> 16u));
    uint w0 = veg_word(row + 10u), w1 = veg_word(row + 11u), w2 = veg_word(row + 12u), w3 = veg_word(row + 13u);
    sg_veg.values0 = float4(veg_half(w0 & 0xFFFFu), veg_half(w0 >> 16u), veg_half(w1 & 0xFFFFu), veg_half(w1 >> 16u));
    sg_veg.values1 = float4(veg_half(w2 & 0xFFFFu), veg_half(w2 >> 16u), veg_half(w3 & 0xFFFFu), veg_half(w3 >> 16u));
    SGVaryings o;
    o.position = v.position;
#ifdef JAGE_COVERED_INPUTS
    o.world_position_depth = float4(v.world_position, v.view_depth);
    o.covered_position = v.covered_position;
#else
    o.world_position = v.world_position;
#endif
    o.world_normal = v.world_normal;
    o.world_tangent = v.world_tangent;
    o.uv0 = v.uv0;
    o.uv1 = v.uv1;
    o.color = v.color;
    o.instance = 0u;
    o.clip_now = v.clip_now;
    o.clip_prev = v.clip_prev;
#ifndef JAGE_COVERED_INPUTS
    o.view_depth = v.view_depth;
#endif
    o.world_position_predisplacement = v.world_position;
    o.custom0 = float4(0, 0, 0, 0);
    o.custom1 = float4(0, 0, 0, 0);
    o.custom2 = float4(0, 0, 0, 0);
    o.custom3 = float4(0, 0, 0, 0);
    return o;
}
