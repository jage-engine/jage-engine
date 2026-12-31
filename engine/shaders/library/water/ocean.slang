// The ocean's GPU half (manual 37): per set of cascades of one table size, the spectrum evolved to the frame's time, the inverse FFT
// (Stockham radix 2, one dispatch per direction in groupshared memory) and the cascade textures with their mips; the depth pre-pass.
import bindless;
import water_surface;
import water_wake;
import water_dry;
#if !JAGE_BINDLESS_SLOTS
import shore_profile;
#endif

static const float kPi = 3.14159265358979;
static const float kGravity = 9.81;

struct OceanPush {
    uint n;            // table size, or the retained shore field in the depth pre-pass
    uint ns;           // FFT: the stages this direction runs; downsample: the level's size; normal pre-pass: flow quaternion x
    uint vertical;     // FFT: 1 along columns; depth pre-pass: the bits of the draw's wake slope gain (water.slang's flow_look.z)
    uint cascades;     // depth pre-pass: the bits of the swash reach
    float time;        // presentation seconds; depth pre-pass: the draw's own-ripple band (water.slang's ripple.y)
    float depth;       // water depth (finite-depth dispersion); depth pre-pass: a lake's half size in x
    float choppiness;  // depth pre-pass: a lake's half size in z
    float dt;          // seconds since the last evolution (foam decay); depth pre-pass: the draw's fine ripple band
    float4 tiles;      // xyz tile sizes, w foam bias, or the surf parameters in the depth pre-pass
    uint cascade;      // unpack: the set's cascade the dispatch writes; normal pre-pass: flow quaternion y
    uint field;           // depth pre-pass: the draw's flow field (water.slang's record rows 7 to 9), 0 none
    float field_texel_u;  // half a texel of it in u and v
    float field_texel_v;
    float streaks;        // the streaks' strength
    uint grid;            // normal pre-pass: flow quaternion z
    uint displaced;       // depth pre-pass: bit 0 an ocean-kind mesh riding the waves, from bit 8 the surf's look (shore_profile.slang surf_look)
    uint first;           // first cascade or bit 0 a river's own read takes no flow field, from bit 4 the lens, grid, low and ripple scale bits
    float4 surface;       // depth pre-pass: the draw's kind, flow speed, flow cycle and normal strength (water.slang's p1)
    float2 flow;          // depth pre-pass: a lake's drift xz (water.slang's p2.xy)
    float roughness;      // depth pre-pass: the draw's perceptual roughness
    float flow_rotation_w;      // normal pre-pass: flow quaternion w
    float4 field_rect;    // the flow field's least world x and z, one over its size
};
ConstantBuffer<OceanPush> gPush;

StructuredBuffer<float4> gSpectrum;        // per cascade, row (z) and column (x): h0(k), conj(h0(-k)); then the displacement mask, four to a float4
StructuredBuffer<float2> gFftIn;           // per cascade and packed field: row-major complex tables
RWStructuredBuffer<float2> gFftOut;
RWStructuredBuffer<float> gFoam;           // per cascade texel: the whitecap that decays
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gDisplacementOut;       // a cascade's RGBA16F textures: the mip a dispatch writes
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gDerivativesOut;
Texture2D<float4> gDisplacementIn;         // and the mip above it, which a downsample reads
Texture2D<float4> gDerivativesIn;

// Complex arithmetic. source: own, manual 37 "Rendering"
float2 cmul(float2 a, float2 b) { return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
// tanh of x >= 0 from exp2: D3D12's tanh is only as exact as sinh/cosh (1.92 for tanh(20) on WARP); float tanh is 1 above 9.01
// Hyperbolic tangent from exponentials. source: own, manual 37 "The sea state and the spectrum"
float tanh_nonnegative(float x) { float e = exp2(-2.885390082 * min(x, 10.0)); return (1.0 - e) / (1.0 + e); }
// two real fields' spectra as one complex one: A + iB
// Complex arithmetic. source: own, manual 37 "Rendering"
float2 pack_fields(float2 a, float2 b) { return float2(a.x - b.y, a.y + b.x); }

// h(k, t) = h0 e^{iwt} + conj(h0(-k)) e^{-iwt} and its seven partners: four complex tables of two real fields each. The displacement
// (x, height, z) carries only the masked modes (the CPU sampler's in the two large cascades), the slopes, stretch and foam every mode.
[shader("compute")]
[numthreads(64, 1, 1)]
void csEvolve(uint3 id : SV_DispatchThreadID) {
    // source: tessendorf2001, own, manual 37 "The sea state and the spectrum"
    uint n = gPush.n, n2 = n * n;
    if (id.x >= n2 * gPush.cascades) return;
    uint c = id.x / n2, at = id.x % n2, i = at % n, j = at / n;
    float4 h0 = gSpectrum[id.x];
    float dk = 2.0 * kPi / gPush.tiles[c + gPush.first];
    float kx = (float(i) - float(n / 2u)) * dk, kz = (float(j) - float(n / 2u)) * dk;
    float k = sqrt(kx * kx + kz * kz);
    float w = sqrt(kGravity * k * tanh_nonnegative(k * gPush.depth));
    float s, co;
    // the phase reduced to [-pi, pi] before sincos (D3D specifies them within 100 pi); the time counts from the spectrum's epoch
    float ph = w * gPush.time;
    sincos(ph - 6.28318531 * round(ph * 0.159154943), s, co);
    float2 h =float2(h0.x * co - h0.y * s + h0.z * co + h0.w * s, h0.x * s + h0.y * co + h0.w * co - h0.z * s);
    float ik = k > 1e-6 ? 1.0 / k : 0.0;
    float2 ih = float2(-h.y, h.x);
    float2 hd = h * gSpectrum[n2 * gPush.cascades + id.x / 4u][id.x & 3u];
    float2 minus_ihd = float2(hd.y, -hd.x);
    float2 dx = minus_ihd * kx * ik, dz = minus_ihd * kz * ik;
    float2 sx = ih * kx, sz = ih * kz;
    float2 dxx = h * kx * kx * ik, dzz = h * kz * kz * ik, dxz = h * kx * kz * ik;
    uint base = c * 4u * n2 + at;
    gFftOut[base] = pack_fields(dx, hd);
    gFftOut[base + n2] = pack_fields(dz, sx);
    gFftOut[base + 2u * n2] = pack_fields(sz, dxx);
    gFftOut[base + 3u * n2] = pack_fields(dzz, dxz);
}

// a threadgroup's lines: 256 complex values (render.cpp's kFftLineCapacity), one line of 256, two of 128 or four of 64, ping-ponged
static const uint kFftLineCapacity = 256u;
groupshared float2 gLines[2][kFftLineCapacity];

// the inverse transform along the rows or the columns of every table: a line's Stockham radix-2 stages in groupshared memory, one
// butterfly per thread and stage (gPush.ns stages: all log2(n), fewer for the stage report, 0 copies the line through)
[shader("compute")]
[numthreads(kFftLineCapacity / 2, 1, 1)]
void csFftLines(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    // source: govindaraju2007, own, manual 37 "Rendering"
    uint n = gPush.n, half_n = n / 2u;
    uint sub = local.x / half_n, b = local.x % half_n;
    uint at = group.x * (kFftLineCapacity / n) + sub, table = at / n, line = at % n;
    uint base = table * n * n + line * (gPush.vertical != 0u ? 1u : n), step = gPush.vertical != 0u ? n : 1u;
    uint slot = sub * n;
    gLines[0][slot + b] = gFftIn[base + b * step];
    gLines[0][slot + b + half_n] = gFftIn[base + (b + half_n) * step];
    GroupMemoryBarrierWithGroupSync();
    uint from = 0u, ns = 1u;
    for (uint stage = 0u; stage < gPush.ns; ++stage) {
        uint k = b & (ns - 1u);
        float2 a = gLines[from][slot + b];
        float2 c = gLines[from][slot + b + half_n];
        float s, co;
        sincos(kPi * float(k) / float(ns), s, co);
        c = cmul(c, float2(co, s));
        uint o = ((b - k) << 1u) + k;
        gLines[1u - from][slot + o] = a + c;
        gLines[1u - from][slot + o + ns] = a - c;
        GroupMemoryBarrierWithGroupSync();
        from = 1u - from;
        ns *= 2u;
    }
    gFftOut[base + b * step] = gLines[from][slot + b];
    gFftOut[base + (b + half_n) * step] = gLines[from][slot + b + half_n];
}

// the half each value rounds to, as a float: pure 32-bit IEEE binary16 round-to-even so ES 3.10 needs no FP16 extension
// source: khronos-data-format, own, manual 37 "Rendering"
float to_half1(float x) {
    uint u = asuint(x);
    uint sign = u & 0x80000000u;
    uint au = u & 0x7FFFFFFFu;
    if (au == 0x7F800000u) return x;
    if (au > 0x7F800000u) return asfloat(sign | 0x7FC00000u | (au & 0x007FE000u));
    if (au >= 0x477FF000u) return asfloat(sign | 0x7F800000u);
    if (au < 0x38800000u) {
        if (au < 0x33000000u) return asfloat(sign);
        uint shift = 126u - (au >> 23u);
        uint sig = (au & 0x007FFFFFu) | 0x00800000u;
        uint round_bit = 1u << (shift - 1u);
        uint sticky = (sig & (round_bit - 1u)) != 0u ? 1u : 0u;
        uint lsb = (sig >> shift) & 1u;
        uint m = (sig >> shift) + (((sig & round_bit) != 0u && (sticky != 0u || lsb != 0u)) ? 1u : 0u);
        return asfloat(sign | asuint(float(m) * 5.9604644775390625e-8));
    }
    uint r = au + 0x00000FFFu + ((au >> 13u) & 1u);
    return asfloat(sign | (r & 0xFFFFE000u));
}
// source: khronos-data-format, own, manual 37 "Rendering"
float4 to_half4(float4 v) { return float4(to_half1(v.x), to_half1(v.y), to_half1(v.z), to_half1(v.w)); }

// the tables' real fields at the texels (the (-1)^(x+z) of a centred spectrum), choppiness and the whitecaps' Jacobian; one cascade a dispatch
// source: own, manual 37 "Rendering"
[shader("compute")]
[numthreads(64, 1, 1)]
void csUnpack(uint3 id : SV_DispatchThreadID) {
    uint n = gPush.n, n2 = n * n;
    if (id.x >= n2) return;
    uint c = gPush.cascade, at = id.x, i = at % n, j = at / n;
    float sign = ((i + j) & 1u) != 0u ? -1.0 : 1.0;
    uint base = c * 4u * n2 + at;
    float2 p0 = gFftIn[base] * sign, p1 = gFftIn[base + n2] * sign, p2 = gFftIn[base + 2u * n2] * sign, p3 = gFftIn[base + 3u * n2] * sign;
    float l = gPush.choppiness;
    float dxx = l * p2.y, dzz = l * p3.x, dxz = l * p3.y;
    float jacobian = (1.0 + dxx) * (1.0 + dzz) - dxz * dxz;
    float foam = max(gFoam[c * n2 + at] - gPush.dt * 0.35, saturate((gPush.tiles.w - jacobian) * 2.5));
    gFoam[c * n2 + at] = foam;
    gDisplacementOut.Store(uint2(i, j), to_half4(float4(l * p0.x, p0.y, l * p1.x, foam)));
    gDerivativesOut.Store(uint2(i, j), to_half4(float4(p1.y, p2.x, dxx, dzz)));
}

// one mip of a cascade's two textures: the box average of the mip above, read through a view of it
// source: own, manual 37 "Rendering"
[shader("compute")]
[numthreads(64, 1, 1)]
void csDownsample(uint3 id : SV_DispatchThreadID) {
    uint size = gPush.ns, s2 = size * size;
    if (id.x >= s2) return;
    uint x = id.x % size, y = id.x / size;
    float4 d = float4(0.0, 0.0, 0.0, 0.0), g = float4(0.0, 0.0, 0.0, 0.0);
    for (uint t = 0u; t < 4u; ++t) {
        int3 p = int3(int(x * 2u + (t & 1u)), int(y * 2u + (t >> 1u)), 0);
        d += gDisplacementIn.Load(p);
        g += gDerivativesIn.Load(p);
    }
    d *= 0.25;
    g *= 0.25;
    gDisplacementOut.Store(uint2(x, y), to_half4(d));
    gDerivativesOut.Store(uint2(x, y), to_half4(g));
}

// ---- the water depth pre-pass: the nearest water surface's linear view depth ----
struct PassFrame {
    float4 view_projection[4];  // columns
    float4 view[4];
    float4 camera;                            // xyz the camera
    float4 corner;                            // the view ray through the target's corner at unit view depth (waves.pixel_x and pixel_y step it)
    WaterWaves waves;
    uint4 zone_info;                          // the weather zones whose seas the frame draws, the zone sea sets (1 to y)
    uint4 sea_displacement[kZoneSeaSets];     // per zone sea set its cascades 0 to 2
    uint4 sea_derivatives[kZoneSeaSets];
    WeatherZoneRecord zones[kWeatherZones];
    float4 origin;                            // the render origin: camera, views, rest positions and the zones' x and z are relative to it
    float4 clock;                             // the flow phases' seconds (the water clock when set) as shader_clock.slang splits them
    float4 surf_ground;                     // the retained field, its level in origin.w
    float4 wake[kWakeSlots];                  // the wake field's slots (water_wake.slang); wake[0].x its index, 0 none
    DryWords dry;                             // the volumes the ocean stays out of (water_dry.slang)
    float4 surf_phase;                        // the shore surf's place (shore_profile.slang, surf_turned)
    float4 surf_place;
    float4 world_origin;                      // xy: the world's origin in x and z, which the flow's patterns lie on
};
ConstantBuffer<PassFrame> gWaterPass;
// what a draw carries beside its push (water.slang's record rows 11 and 16 to 19): its own-ripple sides, its map of the rivers inside it and
// its drift, then a lake's patch, its radius in patch_centre.w (LakePatch); zeros without them
struct WaterBody { float4 sides; float4 ripple_map; float4 drift; float4 drift_state; float4 lake_drift; float4 patch_x, patch_z, patch_up, patch_centre, patch_sides, patch_uv; };
ConstantBuffer<WaterBody> gWaterBody;
struct PassZones : IZoneSeas {
    // source: own, manual 37 "The sea in weather zones"
    uint zone_count() { return gWaterPass.zone_info.x; }
    // source: own, manual 37 "The sea in weather zones"
    WeatherZoneRecord zone(uint i) { return gWaterPass.zones[i]; }
    // source: own, manual 37 "The sea in weather zones"
    uint sea_sets() { return gWaterPass.zone_info.y; }
    // source: own, manual 37 "Rendering"
    uint4 sea_displacement(uint k) { return gWaterPass.sea_displacement[k - 1u]; }
    // source: own, manual 37 "Rendering"
    uint4 sea_derivatives(uint k) { return gWaterPass.sea_derivatives[k - 1u]; }
};

struct DepthOut { float4 position : SV_Position; float depth : TEXCOORD0; };

// a pre-pass vertex in the world: the ocean grid's, an ocean-kind mesh riding the waves, a lake or river as it stands
// source: own, manual 37 "The depth pre-pass"
float3 front_world(float3 position, float2 axis, inout float2 uv, float2 scales, out float2 rest, out float still) {
    WaterWaves w = gWaterPass.waves;
    float3 world = position - gWaterPass.origin.xyz;  // a lake's or river's vertices are the world's
    rest = world.xz;
    still = world.y;
    PassZones zones;
    if ((gPush.first & 32u) != 0u) world = ocean_grid_position(w, zones, position, gWaterPass.camera.xyz, gWaterPass.origin.xyz, rest);
    else if ((gPush.displaced & 1u) != 0u) world += ocean_displacement_zoned(w, zones, rest, length(rest - gWaterPass.camera.xz));
#if !JAGE_BINDLESS_SLOTS
    // a lake near a wake: the tier's patch mesh, placed as the colour pass places it
    else if (gWaterBody.patch_centre.w > 0.0) {
        LakePatch p;
        p.x = gWaterBody.patch_x.xyz; p.z = gWaterBody.patch_z.xyz; p.up = gWaterBody.patch_up.xyz; p.centre = gWaterBody.patch_centre.xyz;
        p.sides = gWaterBody.patch_sides; p.uv = gWaterBody.patch_uv; p.radius = gWaterBody.patch_centre.w;
        LakePatchPoint v = lake_patch_point(p, position.xz);
        world = v.world;
        still = world.y;
        rest = world.xz;
        uv = v.uv;
        if (v.weight > 0.0) world.y += v.weight * wake_height_slots(gWaterPass.wake, world.xz);
    }
    bool outlined = gPush.surface.x == 1.0 && scales.y < 0.0 && scales.y > -0.5;
    if (outlined && gPush.tiles.x <= 0.0) world.y += wake_height_slots(gWaterPass.wake, world.xz);
    if (gPush.tiles.x > 0.0 && gPush.surface.x < 1.5) {
        if (gPush.surface.x > 0.5 && !outlined) {
            surf_grid(world, uv, scales, float2(gPush.depth, gPush.choppiness), axis, gWaterPass.camera.xz);
            rest = world.xz;
        }
        float level = gPush.surface.x < 0.5 ? w.ocean.x - gWaterPass.origin.y : world.y;
        world.y += surf_lift(gPush.n, gWaterPass.surf_ground, level - gWaterPass.origin.w, gPush.tiles, asfloat(gPush.cascades), gPush.displaced >> 8u,
                             gWaterPass.clock, world.xz, gWaterPass.surf_phase, gWaterPass.surf_place.xy, gWaterPass.camera.xz);
    }
#endif
    return world;
}
// source: own, manual 37 "The depth pre-pass"
float4 front_clip(float3 world) { return gWaterPass.view_projection[0] * world.x + gWaterPass.view_projection[1] * world.y + gWaterPass.view_projection[2] * world.z + gWaterPass.view_projection[3]; }
// source: own, manual 37 "The depth pre-pass"
float front_view_depth(float3 world) { return -(gWaterPass.view[0].z * world.x + gWaterPass.view[1].z * world.y + gWaterPass.view[2].z * world.z + gWaterPass.view[3].z); }

// source: own, manual 37 "The depth pre-pass"
[shader("vertex")]
DepthOut vsFrontDepth(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0) {
    float2 rest;
    float still;
    float3 world = front_world(position, tangent.xz, uv0, uv1, rest, still);
    DepthOut o;
    o.position = front_clip(world);
    o.depth = front_view_depth(world);
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
float fsFrontDepth(DepthOut i) : SV_Target0 { return i.depth; }

// Beside volumes the ocean stays out of (manual 37, "Dry volumes") its surface inside them is left out, so what lies behind it is the nearest
struct DepthDryOut { float4 position : SV_Position; float depth : TEXCOORD0; float3 world : TEXCOORD1; float still : TEXCOORD2; };
// source: own, manual 37 "How dry volumes work"
bool left_out(float3 world, float still) {
    bool fresh = gPush.surface.x > 0.5;
    return water_dry_at(gWaterPass.dry, world, fresh ? still : gWaterPass.waves.ocean.x - gWaterPass.origin.y, fresh);
}

// source: own, manual 37 "The depth pre-pass"
[shader("vertex")]
DepthDryOut vsFrontDepthDry(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0) {
    float2 rest;
    DepthDryOut o;
    o.world = front_world(position, tangent.xz, uv0, uv1, rest, o.still);
    o.position = front_clip(o.world);
    o.depth = front_view_depth(o.world);
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
float fsFrontDepthDry(DepthDryOut i) : SV_Target0 {
    if (left_out(i.world, i.still)) discard;
    return i.depth;
}

// ---- the reflection tiers' pre-pass (manual 37): the depth and the water's shading normal with its roughness ----
struct DepthNormalOut {
    float4 position : SV_Position;
    float depth : TEXCOORD0;
    float2 rest : TEXCOORD1;
    float4 uv : TEXCOORD2;     // water.slang's VSOut::uv
    float3 flow : TEXCOORD3;
    float3 normal : NORMAL;
    float4 field : TEXCOORD4;  // at low surface detail the flow field at the vertex (water.slang's VSOut::field)
    float3 world : TEXCOORD5;
    float still : TEXCOORD6;
};

// source: own, manual 37 "The depth pre-pass"
[shader("vertex")]
DepthNormalOut vsFrontDepthNormal(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0) {
    DepthNormalOut o;
    float3 world = front_world(position, tangent.xz, uv0, uv1, o.rest, o.still);
    o.position = front_clip(world);
    o.depth = front_view_depth(world);
    o.world = world;
    o.uv = float4(uv0, -uv1.x, uv1.y);
#if !JAGE_BINDLESS_SLOTS
    if (gWaterBody.patch_centre.w > 0.0) { tangent.xyz = gWaterBody.patch_x.xyz; normal = gWaterBody.patch_up.xyz; }
#endif
    o.flow = normalize(tangent.xyz + float3(0.0, 0.0, 1e-6));
    o.normal = (gPush.first & 32u) != 0u ? float3(0.0, 1.0, 0.0) : normalize(normal);
    o.field = float4(0.0, 0.0, 0.0, 0.0);
    if ((gPush.first & 64u) != 0u && gPush.field != 0u && gPush.surface.x > 0.5) {
        FlowInput fi = no_flow(gWaterPass.origin.xz);
        fi.world_origin = gWaterPass.world_origin.xy;
        fi.rect = gPush.field_rect; fi.rotation = float4(asfloat(gPush.ns), asfloat(gPush.cascade), asfloat(gPush.grid), gPush.flow_rotation_w);
        fi.field = float4(float(gPush.field), gPush.field_texel_u, gPush.field_texel_v, 0.0);
        fi.low = true;
        float2 world_xz = flow_position(fi, world + gWaterPass.origin.xyz);
        float3 along = normalize(float3(o.flow.x, 0.0, o.flow.z) + float3(0.0, 0.0, 1e-5));
        FlowSample fl = flow_sample(fi, gWaterPass.waves.displacement.w, world_xz, gPush.surface.x > 1.5 ? ((gPush.first & 1u) != 0u ? gPush.flow : along.xz * gPush.surface.y) : gPush.flow * gPush.surface.y);
        o.field = float4(fl.velocity, fl.turbulence, flow_phase_offset(world_xz));
    }
    return o;
}

struct FrontOut { float depth : SV_Target0; float4 normal : SV_Target1; };

// the pre-pass fragment at full surface detail (LOW false) or low (the flow read at the vertices, as the colour pass at low detail)
// source: own, manual 37 "The depth pre-pass"
FrontOut front_depth_normal<let LOW : bool>(DepthNormalOut i) {
    PassZones zones;
    WaveSlopes s;
    FrontOut o;
    o.depth = i.depth;
    float3 ray = gWaterPass.corner.xyz + gWaterPass.waves.pixel_x.xyz * i.position.x + gWaterPass.waves.pixel_y.xyz * i.position.y;
    FlowInput fi = no_flow(gWaterPass.origin.xz);
    fi.world_origin = gWaterPass.world_origin.xy;
    fi.rect = gPush.field_rect; fi.rotation = float4(asfloat(gPush.ns), asfloat(gPush.cascade), asfloat(gPush.grid), gPush.flow_rotation_w);
    fi.field = float4(float(gPush.field), gPush.field_texel_u, gPush.field_texel_v, 0.0);
    fi.streaks = gPush.streaks;
    fi.detail = gPush.dt;
    fi.ripple_scale = max(float(gPush.first >> 7u), 1.0);
    fi.ripple_edge = gPush.time;
    fi.ripple_half = float2(gPush.depth, gPush.choppiness);
    fi.ripple_sides = gWaterBody.sides;
    fi.drift = gWaterBody.drift;
    fi.drift_state = gWaterBody.drift_state.xyz;
    fi.lake_drift = gWaterBody.lake_drift;
    fi.ripple_part = gWaterBody.ripple_map.xy;
    fi.ripple_map = gWaterBody.ripple_map.z;
    fi.low = LOW;
    fi.vertex_flow = i.field;
    // the wake field: its slope and churned water shape the normal the screen's reflection marches from
    if (asuint(gWaterPass.wake[0].x) != 0u) {
        WaveFootprint foot = wave_footprint(gWaterPass.waves, ray, i.depth, normalize(i.normal));
        WakeSample k = wake_sample_slots(gWaterPass.wake, i.rest + gWaterPass.origin.xz, foot.dx.xz, foot.dy.xz);
        fi.wake_slope = k.slope * asfloat(gPush.vertical);
        fi.wake_turbulence = k.turbulence;
    }
    FlowShade fs;
    fi.falling = i.uv.w < -0.5;
    float3 n = water_normal(gWaterPass.waves, zones, uint(gPush.surface.x + 0.5), i.rest, i.uv, i.flow, normalize(i.normal), length(i.rest - gWaterPass.camera.xz), gWaterPass.clock, gPush.surface, gPush.flow, i.world, ray, i.depth, fi, s, fs);
    o.normal = float4(n, rough_with(gPush.roughness + fs.roughness, fs.variance));
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormal(DepthNormalOut i) { return front_depth_normal<false>(i); }

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormalLow(DepthNormalOut i) { return front_depth_normal<true>(i); }

// With the camera at or in the water (manual 37, "Under water") a surface seen from below writes its depth below 0; every one of the body over the lens is.
// Its volumes are left out too, an index of none leaves nothing out.

// source: own, manual 37 "The depth pre-pass"
float sided(float depth, bool above) { return above && (gPush.first & 16u) == 0u ? depth : -depth; }

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
float fsFrontDepthSided(DepthDryOut i, bool above : SV_IsFrontFace) : SV_Target0 {
    if (left_out(i.world, i.still)) discard;
    return sided(i.depth, above);
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormalSided(DepthNormalOut i, bool above : SV_IsFrontFace) {
    FrontOut o = front_depth_normal<false>(i);
    o.depth = sided(o.depth, above);
    if (left_out(i.world, i.still)) discard;  // last: Metal's compiler dies on it before the normal
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormalLowSided(DepthNormalOut i, bool above : SV_IsFrontFace) {
    if (left_out(i.world, i.still)) discard;
    FrontOut o = front_depth_normal<true>(i);
    o.depth = sided(o.depth, above);
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormalDry(DepthNormalOut i) {
    FrontOut o = front_depth_normal<false>(i);
    if (left_out(i.world, i.still)) discard;  // last, as above
    return o;
}

// source: own, manual 37 "The depth pre-pass"
[shader("fragment")]
FrontOut fsFrontDepthNormalLowDry(DepthNormalOut i) {
    if (left_out(i.world, i.still)) discard;
    return front_depth_normal<true>(i);
}
