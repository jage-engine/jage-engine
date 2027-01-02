// Octahedral impostors (manual 15): the last LOD of vegetation and distant props.
// the GL device's texture units by type (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_2D_WGSL 5
#define JAGE_SLOTS_ARRAY 5
#define JAGE_SLOTS_CUBE 1
import bindless;
import bindless_array;
import derivatives;
import common;
import lighting;
import sample_share;
import terrain_sample;
#include "camera_depth.slang"
#ifdef JAGE_SNOW
import snow;
#endif
#ifdef JAGE_WET
import wet;
#endif
// WGSL has no conservative depth: the same depth, written as plain depth
#if JAGE_TARGET_WGSL
#define JAGE_DEPTH_BEHIND SV_Depth
#else
#define JAGE_DEPTH_BEHIND SV_DepthGreaterEqual
#endif
#include "instance_id.slang"
#include "records_ops.slang"

// Push block matching DrawPush of lit.slang; impostor_opts holds march steps (0..5), transmission (6), wind (7), several samples a pixel (8), the debug view's level (9..); view holds shadow view in shadows.
struct ImpostorPush { uint instance_base; uint ssao; uint ssao_sampler; uint impostor_opts; uint material; uint depth; uint opaque; uint view; };
ConstantBuffer<ImpostorPush> gPush;
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordGraphGlobals, 2)] StructuredBuffer<float4> gGraphGlobals;
#define imp_global_at(i) asfloat(record_load4(kRecordGraphGlobals, (i) * 16u))
#else
StructuredBuffer<float4> gGraphGlobals;
#if JAGE_VULKAN_BINDINGS
// clamped to the bound range's last value, as light_record is (manual 08): the reads take a slot minus one
// source: own, manual 15 "Impostors"
uint imp_globals_last() { uint n, stride; gGraphGlobals.GetDimensions(n, stride); return n - 1u; }
#define imp_global_at(i) gGraphGlobals[min(i, imp_globals_last())]
#else
#define imp_global_at(i) gGraphGlobals[i]
#endif
#endif

// Reused Lit fields: splat (albedo+emission), normal (+occlusion), mask (half surface), control (depth), detail_tiling_offset (crop, mips)
#if JAGE_PROFILE_LOW
ConstantBuffer<Material> gMaterial;
// source: own, manual 15 "Impostors"
Material impostor_material() { return gMaterial; }
#else
// source: own, manual 15 "Impostors"
Material impostor_material() { return material_at(gPush.material); }
#endif
// source: own, manual 15 "Impostors"
Material impostor_shadow_material() { return material_at(gPush.material); }

// ImpostorVariant (gpu.hpp)
static const uint kImpostorBlend = 1u << 0;     // three frames blended by the view; else the nearest
static const uint kImpostorParallax = 1u << 1;  // one parallax step through the baked depth
static const uint kImpostorSphere = 1u << 2;    // the full octahedral grid; else the hemisphere grid
static const uint kImpostorEmission = 1u << 3;  // the emission atlas
static const uint kImpostorMarch = 1u << 4;     // parallax depth march with neighbour agreement blend
// LitVariant bits the impostor takes (lit.slang)
static const uint kLitShadows = 1u << 12;
static const uint kLitReflections = 1u << 13;
static const uint kLitLodFade = 1u << 16;
static const uint kLitDebug = 1u << 17;
static const uint kLitProbeBlend = 1u << 18;
static const uint kLitReduced = 1u << 20;
static const uint kLitVertexLights = 1u << 23;
static const uint kLitPcf0 = 1u << 24;
static const uint kLitPcf1 = 1u << 25;

// Sign treating zero as positive. source: own, manual 07 "Shader arithmetic"
float imp_sign(float v) { return v >= 0.0 ? 1.0 : -1.0; }

// ---- the view grid (impostor.cpp's mirror) ----

// the grid coordinate (0..frames - 1 on each axis) of a direction towards the viewer, object space
// source: cigolle2014, own, manual 15 "Impostors"
float2 impostor_grid(float3 d, float frames, bool sphere) {
    float px = d.x, py = d.z, pz = d.y;
    if (!sphere) pz = max(pz, 0.0);
    float l1 = abs(px) + abs(py) + abs(pz);
    float last = frames - 1.0;
    float2 g = float2(last * 0.5, last * 0.5);
    if (l1 > 1e-12) {
        px = px / l1; py = py / l1; pz = pz / l1;
        float u, v;
        if (sphere) {
            float ox = px, oy = py;
            if (pz < 0.0) { ox = (1.0 - abs(py)) * imp_sign(px); oy = (1.0 - abs(px)) * imp_sign(py); }
            u = ox * 0.5 + 0.5; v = oy * 0.5 + 0.5;
        } else {
            u = (px + py) * 0.5 + 0.5; v = (px - py) * 0.5 + 0.5;
        }
        g = clamp(float2(u, v) * last, float2(0.0, 0.0), float2(last, last));
    }
    return g;
}
// the direction of the frame at grid point `frame`
// source: cigolle2014, own, manual 15 "Impostors"
float3 impostor_direction(float2 frame, float frames, bool sphere) {
    float2 f = frame / max(frames - 1.0, 1.0) * 2.0 - 1.0;
    float px, py, pz;
    if (sphere) {
        px = f.x; py = f.y; pz = 1.0 - abs(f.x) - abs(f.y);
        if (pz < 0.0) { float ox = (1.0 - abs(f.y)) * imp_sign(f.x), oy = (1.0 - abs(f.x)) * imp_sign(f.y); px = ox; py = oy; }
    } else {
        px = (f.x + f.y) * 0.5; py = (f.x - f.y) * 0.5; pz = 1.0 - abs(px) - abs(py);
    }
    return normalize(float3(px, pz, py));
}
// the frame's image plane: right and up of an orthographic camera looking along -d
// Perpendicular axes from cross products. source: own, manual 07 "Shader arithmetic"
void impostor_basis(float3 d, out float3 right, out float3 up) {
    float3 up_ref = abs(d.y) > 0.9999 ? float3(0.0, 0.0, -1.0) : float3(0.0, 1.0, 0.0);
    right = normalize(cross(up_ref, d));
    up = cross(d, right);
}
// the frames a view takes: three grid points and their weights, or the nearest grid point with weight 1
struct FrameChoice { float2 f0; float2 f1; float2 f2; float3 w; };
// source: brucks2018, own, manual 15 "Impostors"
FrameChoice impostor_select(float3 to_viewer, float frames, bool sphere, bool blend) {
    FrameChoice c;
    float2 g = impostor_grid(to_viewer, frames, sphere);
    float last = frames - 1.0;
    if (!blend) {
        float2 n = clamp(floor(g + 0.5), float2(0.0, 0.0), float2(last, last));
        c.f0 = n; c.f1 = n; c.f2 = n; c.w = float3(1.0, 0.0, 0.0);
        return c;
    }
    float2 cell = clamp(floor(g), float2(0.0, 0.0), float2(last - 1.0, last - 1.0));
    float2 f = clamp(g - cell, float2(0.0, 0.0), float2(1.0, 1.0));
    if (f.x + f.y <= 1.0) {
        c.f0 = cell; c.f1 = cell + float2(1.0, 0.0); c.f2 = cell + float2(0.0, 1.0);
        c.w = float3(1.0 - f.x - f.y, f.x, f.y);
    } else {
        c.f0 = cell + float2(1.0, 1.0); c.f1 = cell + float2(1.0, 0.0); c.f2 = cell + float2(0.0, 1.0);
        c.w = float3(f.x + f.y - 1.0, 1.0 - f.y, 1.0 - f.x);
    }
    return c;
}

// ---- object-space inverse of an instance (affine 3 x 4) ----

struct ObjectSpace { float4 r0; float4 r1; float4 r2; };  // rows of world^-1
// Inverse of an affine transform. source: own, manual 07 "Shader arithmetic"
ObjectSpace object_space(Instance inst) {
    float3 c0 = float3(inst.world[0][0], inst.world[1][0], inst.world[2][0]);
    float3 c1 = float3(inst.world[0][1], inst.world[1][1], inst.world[2][1]);
    float3 c2 = float3(inst.world[0][2], inst.world[1][2], inst.world[2][2]);
    float3 t = float3(inst.world[0][3], inst.world[1][3], inst.world[2][3]);
    float3 x0 = cross(c1, c2), x1 = cross(c2, c0), x2 = cross(c0, c1);
    float det = dot(c0, x0);
    float inv = abs(det) > 1e-12 ? 1.0 / det : 1.0;
    float3 r0 = x0 * inv, r1 = x1 * inv, r2 = x2 * inv;
    ObjectSpace o;
    o.r0 = float4(r0, -dot(r0, t));
    o.r1 = float4(r1, -dot(r1, t));
    o.r2 = float4(r2, -dot(r2, t));
    return o;
}
// Affine point transform. source: own, manual 07 "Shader arithmetic"
float3 to_object_point(ObjectSpace o, float3 p) { return float3(dot(o.r0.xyz, p) + o.r0.w, dot(o.r1.xyz, p) + o.r1.w, dot(o.r2.xyz, p) + o.r2.w); }
// Linear vector transform. source: own, manual 07 "Shader arithmetic"
float3 to_object_vector(ObjectSpace o, float3 v) { return float3(dot(o.r0.xyz, v), dot(o.r1.xyz, v), dot(o.r2.xyz, v)); }
// Normal transform by (M^-1)^T: rows of world^-1 become columns of the normal matrix.
// Inverse transpose for a normal. source: own, manual 07 "Shader arithmetic"
float3 to_world_normal(ObjectSpace o, float3 n) {
    float3 w = o.r0.xyz * n.x + o.r1.xyz * n.y + o.r2.xyz * n.z;
    float len = length(w);
    return len > 1e-6 ? w / len : float3(0.0, 1.0, 0.0);
}
// Largest basis vector length. source: own, manual 07 "Shader arithmetic"
float max_scale(Instance inst) {
    float s0 = length(float3(inst.world[0][0], inst.world[1][0], inst.world[2][0]));
    float s1 = length(float3(inst.world[0][1], inst.world[1][1], inst.world[2][1]));
    float s2 = length(float3(inst.world[0][2], inst.world[1][2], inst.world[2][2]));
    return max(max(s0, s1), s2);
}

// ---- the vertex stage: one facing quad per instance, the frames chosen once ----

struct ImpVOut {
    centroid float4 position : SV_Position;  // centroid for SV_DepthGreaterEqual (DXIL requires linear_noperspective_centroid)
    float3 world_point : TEXCOORD0;
    nointerpolation float4 inv0 : TEXCOORD1;
    nointerpolation float4 inv1 : TEXCOORD2;
    nointerpolation float4 inv2 : TEXCOORD3;
    nointerpolation float4 frames01 : TEXCOORD4;  // f0.xy, f1.xy
    nointerpolation float3 frame2 : TEXCOORD5;    // f2.xy, lod_fade
    nointerpolation float3 weights : TEXCOORD6;
    float3 prev_offset : TEXCOORD7;               // where the rigid motion of last frame puts this point, relative to it
    float3 vertex_lights : TEXCOORD8;             // the additional lights per vertex (kLitVertexLights)
    nointerpolation float4 terrain_plane : TEXCOORD9;  // root ground plane: xyz unit normal, w dot(normal, ground)
    nointerpolation float4 terrain_color : TEXCOORD10; // root ground colour (rgb), a 1 when root form active
    nointerpolation float4 wind_xz : TEXCOORD11;       // xy full-height wind sway xz now, zw last frame (0 in shadow pass)
    nointerpolation uint2 masks : TEXCOORD12;          // instance flags, rendering layers: as float bits a mask is a NaN or a denormal
};

// A quad facing `toward` in front of the sphere, large enough for its silhouette from `dist` (0: orthographic)
// source: own, manual 15 "Impostors"
float3 quad_point(float2 corner, float3 centre, float radius, float3 toward, float dist) {
    float offset = dist > 0.0 ? min(radius, dist * 0.5) : radius;
    float half_size = dist > 0.0 ? (dist - offset) * radius / sqrt(max(dist * dist - radius * radius, radius * radius * 0.0625)) : radius;
    float3 up_ref = abs(toward.y) > 0.999 ? float3(0.0, 0.0, -1.0) : float3(0.0, 1.0, 0.0);
    float3 qr = normalize(cross(up_ref, toward));
    float3 qu = cross(toward, qr);
    return centre + toward * offset + (qr * corner.x + qu * corner.y) * half_size;
}

// source: own, manual 15 "Impostors"
ImpVOut impostor_vertex<let V : uint>(float3 corner, Instance inst, Material m, float3 toward, float dist, float4x4 view_projection, float3 origin, float radius_pad) {
    ImpVOut o;
    ObjectSpace os = object_space(inst);
    float3 centre = mul(inst.world, float4(m.tiling_offset.xyz, 1.0)).xyz;
    float radius = m.tiling_offset.w * max_scale(inst) + radius_pad;
    float3 p = quad_point(corner.xy, centre, radius, toward, dist);
    o.world_point = p;
    o.position = mul(view_projection, float4(p - origin, 1.0));
    o.inv0 = os.r0; o.inv1 = os.r1; o.inv2 = os.r2;
    FrameChoice c = impostor_select(normalize(to_object_vector(os, toward)), m.stylised.x, (V & kImpostorSphere) != 0u, (V & kImpostorBlend) != 0u);
    o.frames01 = float4(c.f0, c.f1);
    o.frame2 = float3(c.f2, inst.lod_fade);
    o.weights = c.w;
    o.masks = uint2(inst.flags, inst.layers);
    o.prev_offset = mul(inst.prev_world, float4(to_object_point(os, p), 1.0)).xyz - p;
    o.vertex_lights = float3(0.0, 0.0, 0.0);
    o.terrain_plane = float4(0.0, 1.0, 0.0, 0.0);
    o.terrain_color = float4(0.0, 0.0, 0.0, 0.0);
    o.wind_xz = float4(0.0, 0.0, 0.0, 0.0);
    return o;
}

// `globals`: slots from this frame's global values to the ones the lean reads (shadergraph_globals.slang)
// source: own, manual 15 "One impostor for a whole tree"
float3 tree_wind_lean(Material m, float4x4 world, uint globals, float3 root_abs) {
    float4 tw = imp_global_at(gCamera.terrain_sample.y - 1u + globals);
    if (tw.x <= 0.5) return float3(0.0, 0.0, 0.0);
    float wind_offset = frac(0.6180340 * root_abs.x + 0.4142136 * root_abs.z);
    float3 crown_w = mul((float3x3)world, m.color_add_sub_diff.xyz);
    float h = max(crown_w.y, 0.0);
    float sway_x = radians(1.0 + 8.0 * tw.z) * (0.65 + 0.35 * sin(6.2831853 * 0.3 * tw.w + 6.2831853 * wind_offset)) * h * saturate(h / 8.0);
    float3 lean = float3(sway_x, 0.0, 0.0);
    if (gCamera.terrain_sample.z != 0u && m.camera_fade.z > 0.0) {
        uint forest = uint(max(m.camera_fade.x, 0.0) + 0.5);
        uint n_mat = max(uint(m.camera_fade.y + 0.5), 1u);
        uint i0 = uint(fmod(floor(wind_offset * float(n_mat)), float(n_mat)));
        uint base = (gCamera.terrain_sample.z - 1u) + globals + (forest * 6u + i0) * 3u;
        float3x3 w0m = float3x3(imp_global_at(base).xyz, imp_global_at(base + 1u).xyz, imp_global_at(base + 2u).xyz);
        lean += (mul(w0m, crown_w) - crown_w) * m.camera_fade.z;
    }
    return lean;
}

// source: own, manual 15 "Impostors"
[shader("vertex")]
ImpVOut vsImpostor<let V : uint>(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = impostor_material();
    float3 centre = mul(inst.world, float4(m.tiling_offset.xyz, 1.0)).xyz;
    bool ortho = gCamera.projection[3][3] != 0.0;
    float3 forward = -gCamera.view[2].xyz;
    float3 to_camera = gCamera.position.xyz - centre;
    float dist = length(to_camera);
    float3 toward = ortho ? -forward : to_camera / max(dist, 1e-5);
    bool wind_enabled = (gPush.impostor_opts & 128u) != 0u;
    bool tree_wind_on = wind_enabled && m.camera_fade.y > 0.5 && gCamera.terrain_sample.y != 0u;
    bool lit_wind_on = wind_enabled && !tree_wind_on && m.wind.x > 0.0;
    float3 wn = float3(0.0, 0.0, 0.0), wp = float3(0.0, 0.0, 0.0);
    float lean_pad = 0.0;
    if (tree_wind_on) {
        float4 tw_now = imp_global_at(gCamera.terrain_sample.y - 1u);
        if (tw_now.x > 0.5) {
            float3 root_now = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz + gCamera.world_origin.xyz;
            float3 root_prev = mul(inst.prev_world, float4(0.0, 0.0, 0.0, 1.0)).xyz + gCamera.world_origin.xyz;
            wn = tree_wind_lean(m, inst.world, 0u, root_now);
            wp = tree_wind_lean(m, inst.prev_world, uint(imp_global_at(0u).x), root_prev);
            float top_k = m.color_add_sub_diff.w > 0.5 ? 1.0 : clamp((m.tiling_offset.y + m.tiling_offset.w) / max(m.camera_fade.w, 1e-4), 1.0, 2.0);
            lean_pad = length(wn.xz) * top_k * 1.25;
        }
    } else if (lit_wind_on) {
        float3 root_now = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz + gCamera.world_origin.xyz;
        float3 root_prev = mul(inst.prev_world, float4(0.0, 0.0, 0.0, 1.0)).xyz + gCamera.world_origin.xyz;
        float full_h = max(m.wind.z, 1e-4);
        float2 gust = wind_sway_gust(m.wind, root_now - gCamera.world_origin.xyz);
        wn = wind_sway(m.wind, gCamera.wind, gCamera.clock, root_now, full_h, gust.x);
        wp = wind_sway(m.wind, gCamera.prev_wind, gCamera.prev_clock, root_prev, full_h, gust.y);
        lean_pad = 1.5 * m.wind.x;
    }
    ImpVOut o = impostor_vertex<V>(position, inst, m, toward, ortho ? 0.0 : dist, gCamera.view_projection, float3(0.0, 0.0, 0.0), lean_pad);
    if (tree_wind_on || lit_wind_on) o.wind_xz = float4(wn.xz, wp.xz);
    // The per-vertex additional lights with the quad's normal (towards the viewer)
    if ((V & kLitVertexLights) != 0u) o.vertex_lights = vertex_lighting(o.world_point, toward, o.position, inst.layers);
    if (m.soft_particle_fade.x > 0.0) {
        uint tb_block = gCamera.terrain_sample.x;
        uint tb_mode = terrain_sample_mode(tb_block);
#if JAGE_BINDLESS_SLOTS
        bool root_form = tb_mode != 0u;
#else
        bool root_form = tb_mode == 1u;
#endif
        if (root_form) {
            terrain_sample_textures(0u, m.holes_map, 0u);
            float3 root = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz;
            TerrainRootSample tr = terrain_sample_root(tb_block, root);
            o.terrain_plane = tr.plane;
            o.terrain_color = tr.color;
        }
    }
    return o;
}

// ---- the reconstruction, per pixel ----

struct FrameSample { float4 albedo; float3 normal; float occlusion; float4 surface; float3 emission; float t; };
// source: own, manual 15 "Impostors"
float2 impostor_crop(Material m) { return max(m.detail_tiling_offset.xy, float2(0.25, 0.25)); }
// Projection onto the frame axes. source: own, manual 07 "Shader arithmetic"
float2 frame_uv(float3 local, float3 right, float3 up, float radius, float2 crop) {
    return float2(0.5 + dot(local, right) / (2.0 * radius * crop.x), 0.5 - dot(local, up) / (2.0 * radius * crop.y));
}
// source: own, manual 15 "Impostors"
float2 frame_step(float3 local, float3 right, float3 up, float radius, float2 crop) {
    return float2(dot(local, right) / (2.0 * radius * crop.x), -dot(local, up) / (2.0 * radius * crop.y));
}
// How far the ray's point on the frame plane (object-space normal dir, denom = dot(object ray, dir)) moves in the world for a step of the ray.
// source: own, manual 15 "Impostors"
float3 plane_step(ObjectSpace os, float3 ray_step, float3 d, float3 dir, float denom) {
    return ray_step - d * (dot(to_object_vector(os, ray_step), dir) / denom);
}
// The frame-uv inset that keeps the sampled mip's bilinear footprint inside the cropped frame: half a texel of that mip
// source: own, manual 15 "Impostors"
float2 frame_inset(Material m, float2 dx, float2 dy, float2 crop) {
    float2 frame_texels = crop / m.stylised.z;
    float2 foot = max(abs(dx), abs(dy)) * frame_texels / m.stylised.y;
    float footprint = max(foot.x, foot.y);
    float mip_texel = exp2(ceil(log2(max(footprint, 1.0))));
    return min(0.5 * mip_texel / frame_texels, float2(0.5, 0.5));
}
// source: own, manual 15 "Impostors"
float2 frame_inset_mip(Material m, float mip, float2 crop) {
    float2 frame_texels = crop / m.stylised.z;
    return min(0.5 * exp2(ceil(max(mip, 0.0))) / frame_texels, float2(0.5, 0.5));
}
// Scale and offset in the atlas. source: own, manual 07 "Shader arithmetic"
float2 atlas_uv(float2 frame, float2 uv, float2 inset, Material m) { return (frame + clamp(uv, inset, float2(1.0, 1.0) - inset)) * m.stylised.y; }
// source: own, manual 15 "Impostors"
float decode_depth_z(float raw, float radius) {
    if (raw <= 0.5 / 255.0) return 0.0;
    float d = saturate((raw * 255.0 - 1.0) / 254.0);
    return (d * 2.0 - 1.0) * radius;
}
// source: own, manual 15 "One impostor for a whole tree"
float imp_wind_k(Material m, float y_obj) {
    if (m.camera_fade.y > 0.5) {
        float h = max(m.camera_fade.w, 1e-4);
        return m.color_add_sub_diff.w > 0.5 ? saturate(y_obj / h) : clamp(max(y_obj, 0.0) / h, 0.0, 2.0);
    }
    float k = saturate(y_obj / max(m.wind.z, 1e-4));
    return k * k;
}
// source: own, manual 15 "One impostor for a whole tree"
float3 unsway_obj(float3 p_obj, float3 wind_obj, Material m) {
    return p_obj - wind_obj * imp_wind_k(m, p_obj.y);
}

// Picks the frame of the largest barycentric weight first (impostor_select does not order weights).
// Put the largest barycentric weight first. source: own, manual 07 "Shader arithmetic"
void order_frames<let V : uint>(ImpVOut i, out float2 f0, out float2 f1, out float2 f2, out float3 w) {
    if ((V & kImpostorBlend) == 0u) {
        f0 = i.frames01.xy; f1 = f0; f2 = f0; w = float3(1.0, 0.0, 0.0);
        return;
    }
    float3 bw = i.weights.xyz;
    if (bw.y >= bw.x && bw.y >= bw.z) {
        f0 = i.frames01.zw; f1 = i.frames01.xy; f2 = i.frame2.xy; w = float3(bw.y, bw.x, bw.z);
    } else if (bw.z >= bw.x && bw.z >= bw.y) {
        f0 = i.frame2.xy; f1 = i.frames01.xy; f2 = i.frames01.zw; w = float3(bw.z, bw.x, bw.y);
    } else {
        f0 = i.frames01.xy; f1 = i.frames01.zw; f2 = i.frame2.xy; w = bw;
    }
}

// One frame along the ray o + t d (object space): legacy 1-step parallax or flat card when kImpostorMarch is off.
// source: own, manual 15 "Impostors"
FrameSample sample_frame_legacy<let V : uint>(Material m, float2 frame, float3 o, float3 d, float3 wind_obj, bool emission) {
    float3 centre = m.tiling_offset.xyz;
    float radius = m.tiling_offset.w;
    float2 crop = impostor_crop(m);
    float3 dir = impostor_direction(frame, m.stylised.x, (V & kImpostorSphere) != 0u);
    float3 right, up;
    impostor_basis(dir, right, up);
    float denom = dot(d, dir);
    denom = abs(denom) < 1e-6 ? -1e-6 : denom;
    float t0 = dot(centre - o, dir) / denom;
    float3 p0 = unsway_obj(o + d * t0, wind_obj, m);
    float2 uv0 = frame_uv(p0 - centre, right, up, radius, crop);
    float2 dx = material_gradient(fine_ddx(uv0) * m.stylised.y), dy = material_gradient(fine_ddy(uv0) * m.stylised.y);
    float2 inset = frame_inset(m, dx, dy, crop);
    float2 uv_hit = uv0;
    float2 a = atlas_uv(frame, uv_hit, inset, m);
    if ((V & kImpostorParallax) != 0u) {
        float raw = sample_bindless_array_grad(m.control_array, m.control_sampler, a, 0.0, dx, dy).r;
        if (raw <= 0.5 / 255.0) {
            float2 a_coarse = atlas_uv(frame, uv_hit, min(inset * 2.0, float2(0.5, 0.5)), m);
            raw = sample_bindless_array_grad(m.control_array, m.control_sampler, a_coarse, 0.0, dx * 2.0, dy * 2.0).r;
        }
        float depth = decode_depth_z(raw, radius);
        float3 p1 = unsway_obj(o + d * (t0 + depth / denom), wind_obj, m);
        uv_hit = frame_uv(p1 - centre, right, up, radius, crop);
        a = atlas_uv(frame, uv_hit, inset, m);
    }
    float2 a_surf = atlas_uv(frame, uv_hit, min(inset * 2.0, float2(0.5, 0.5)), m);
    FrameSample s;
    bool inside = uv_hit.x >= 0.0 && uv_hit.x <= 1.0 && uv_hit.y >= 0.0 && uv_hit.y <= 1.0;
    s.albedo = sample_bindless_array_grad(m.splat_array, m.sampler, a, 0.0, dx, dy);
    if (!inside) s.albedo.a = 0.0;
    float4 no = sample_bindless_array_grad(m.normal_array, m.sampler, a, 0.0, dx, dy);
    s.normal = no.xyz * 2.0 - 1.0;
    s.occlusion = no.a;
    s.surface = sample_bindless_array_grad(m.mask_array, m.sampler, a_surf, 0.0, dx, dy);
    s.emission = float3(0.0, 0.0, 0.0);
    if (emission && (V & kImpostorEmission) != 0u) s.emission = sample_bindless_array_grad(m.splat_array, m.sampler, a, 1.0, dx, dy).rgb * m.stylised.w;
    float raw_hit = sample_bindless_array_grad(m.control_array, m.control_sampler, a, 0.0, dx, dy).r;
    if (raw_hit <= 0.5 / 255.0) raw_hit = sample_bindless_array_grad(m.control_array, m.control_sampler, atlas_uv(frame, uv_hit, min(inset * 2.0, float2(0.5, 0.5)), m), 0.0, dx * 2.0, dy * 2.0).r;
    float hit_z = decode_depth_z(raw_hit, radius);
    s.t = t0 + hit_z / denom;
    return s;
}

// Shadow-only legacy frame sample: reads only albedo+coverage (splat_array) and sentinel depth (control_array) for 2 array units on GL.
// source: own, manual 15 "Impostors"
FrameSample sample_frame_shadow_legacy<let V : uint>(Material m, float2 frame, float3 o, float3 d) {
    float3 centre = m.tiling_offset.xyz;
    float radius = m.tiling_offset.w;
    float2 crop = impostor_crop(m);
    float3 dir = impostor_direction(frame, m.stylised.x, (V & kImpostorSphere) != 0u);
    float3 right, up;
    impostor_basis(dir, right, up);
    float denom = dot(d, dir);
    denom = abs(denom) < 1e-6 ? -1e-6 : denom;
    float t0 = dot(centre - o, dir) / denom;
    float2 uv0 = frame_uv(o + d * t0 - centre, right, up, radius, crop);
    float2 dx = fine_ddx(uv0) * m.stylised.y, dy = fine_ddy(uv0) * m.stylised.y;
    float2 inset = frame_inset(m, dx, dy, crop);
    float2 uv_hit = uv0;
    float2 a = atlas_uv(frame, uv_hit, inset, m);
    if ((V & kImpostorParallax) != 0u) {
        float raw = sample_bindless_array_grad(m.control_array, m.control_sampler, a, 0.0, dx, dy).r;
        if (raw <= 0.5 / 255.0) {
            float2 a_coarse = atlas_uv(frame, uv_hit, min(inset * 2.0, float2(0.5, 0.5)), m);
            raw = sample_bindless_array_grad(m.control_array, m.control_sampler, a_coarse, 0.0, dx * 2.0, dy * 2.0).r;
        }
        float depth = decode_depth_z(raw, radius);
        uv_hit = frame_uv(o + d * (t0 + depth / denom) - centre, right, up, radius, crop);
        a = atlas_uv(frame, uv_hit, inset, m);
    }
    FrameSample s;
    bool inside = uv_hit.x >= 0.0 && uv_hit.x <= 1.0 && uv_hit.y >= 0.0 && uv_hit.y <= 1.0;
    s.albedo = sample_bindless_array_grad(m.splat_array, m.sampler, a, 0.0, dx, dy);
    if (!inside) s.albedo.a = 0.0;
    s.normal = float3(0.0, 1.0, 0.0);
    s.occlusion = 1.0;
    s.surface = float4(0.0, 0.0, 0.0, 1.0);
    s.emission = float3(0.0, 0.0, 0.0);
    float raw_hit = sample_bindless_array_grad(m.control_array, m.control_sampler, a, 0.0, dx, dy).r;
    if (raw_hit <= 0.5 / 255.0) raw_hit = sample_bindless_array_grad(m.control_array, m.control_sampler, atlas_uv(frame, uv_hit, min(inset * 2.0, float2(0.5, 0.5)), m), 0.0, dx * 2.0, dy * 2.0).r;
    float hit_z = decode_depth_z(raw_hit, radius);
    s.t = t0 + hit_z / denom;
    return s;
}

struct ImpostorSurface {
    float share;  // what the texel covers of a pixel with several samples
    float3 position;
    float3 normal;
    float coherence;
    float3 albedo;
    float alpha;
    float metallic;
    float smoothness;
    float transmission;
    float visibility;
    float occlusion;
    float3 emission;
    float3 wind_motion;
    float2 pos_dx;
    float2 pos_dy;
    float contact;  // the share of a pixel's samples that take the contact shadow of its middle
};

// What a ray meets in one frame: hit false where it is empty or only ran behind a surface, hidden where it met the layer that goes on behind another.
struct FrameHit { bool hit; bool behind; bool hidden; float t; float2 uv; float3 rest; };

// Where two readings of one surface still are the same: the step of the stored depth.
float march_thin(float radius) { return radius * (2.0 / 254.0); }  // source: own, manual 15 "Impostors"
bool in_frame(float2 uv) { return all(uv >= 0.0) && all(uv <= 1.0); }  // source: own, manual 15 "Impostors"
float frame_depth(Material m, float2 frame, float2 uv, float2 inset, float mip) {  // source: own, manual 15 "Impostors"
    return sample_bindless_array_level(m.control_array, m.control_sampler, atlas_uv(frame, uv, inset, m), 0.0, mip).r;
}

// Walks a ray through one frame texel by texel, at most `cap` of them. What a frame saw past the edge of a leaf goes on behind the leaf at its own depth.
FrameHit walk_frame(Material m, float2 frame, float3 dir, float3 right, float3 up, float2 crop, float mip_m, float max_depth_mip,
                    float3 oo, float3 od, float3 wind_obj, float t_quad, uint cap) {  // source: own, manual 15 "Impostors"
    FrameHit r;
    r.hit = r.behind = r.hidden = false;
    r.t = 0.0; r.uv = float2(0.5, 0.5); r.rest = m.tiling_offset.xyz;
    float3 centre = m.tiling_offset.xyz;
    float radius = m.tiling_offset.w;
    float bound = radius + length(wind_obj);
    float3 oc = oo - centre;
    float a_q = dot(od, od), b_q = dot(oc, od);
    float disc = b_q * b_q - a_q * (dot(oc, oc) - bound * bound);
    if (disc <= 0.0 || a_q <= 1e-12) return r;
    float sq = sqrt(disc);
    float t0 = max((-b_q - sq) / a_q, t_quad), t1 = (-b_q + sq) / a_q;
    if (t1 <= t0) return r;

    // the sway bends the ray too little within the sphere to tell from the line between its ends
    float3 p0 = unsway_obj(oo + od * t0, wind_obj, m) - centre, p1 = unsway_obj(oo + od * t1, wind_obj, m) - centre;
    float2 uv0 = frame_uv(p0, right, up, radius, crop), duv = frame_uv(p1, right, up, radius, crop) - uv0;
    duv = float2(abs(duv.x) < 1e-6 ? 1e-6 : duv.x, abs(duv.y) < 1e-6 ? 1e-6 : duv.y);
    float2 in0 = (0.0 - uv0) / duv, in1 = (1.0 - uv0) / duv, lo = min(in0, in1), hi = max(in0, in1);
    float f0 = max(max(lo.x, lo.y), 0.0), f1 = min(min(hi.x, hi.y), 1.0);
    if (f1 <= f0) return r;

    float2 texels = crop / m.stylised.z, seg = abs(duv) * (f1 - f0) * texels;
    float crossed = seg.x + seg.y, wide = max(max(seg.x, seg.y), 1.0);
    float eo_mip = clamp(ceil(log2(wide)), min(mip_m, max_depth_mip), max_depth_mip);
    // one filtered read is 0 only where every texel under it is empty
    if (wide <= exp2(eo_mip) && sample_bindless_array_level(m.control_array, m.sampler, atlas_uv(frame, uv0 + duv * (0.5 * (f0 + f1)), frame_inset_mip(m, eo_mip, crop), m), 0.0, eo_mip).r <= 0.0) return r;

    float mip = min(max(floor(max(mip_m - 1.0, 0.0)), ceil(log2(max(crossed / float(cap), 1.0)))), max_depth_mip);
    float2 cells = texels / exp2(mip), turn = float2(imp_sign(duv.x), imp_sign(duv.y)), each = abs(1.0 / (duv * cells));
    float2 cell = clamp(floor((uv0 + duv * f0) * cells), float2(0.0, 0.0), cells - 1.0);
    float2 next = ((cell + max(turn, float2(0.0, 0.0))) / cells - uv0) / duv;
    float z_first = dot(p0, dir), z_all = dot(p1, dir) - z_first;
    float thin = march_thin(radius), nothing = -4.0 * radius;
    float f = f0, z = z_first + z_all * f0;
    float layer = nothing, front = nothing;
    float2 layer_uv = float2(0.5, 0.5);
    for (uint s = 0u; s < cap + 3u; ++s) {
        float f_out = min(min(next.x, next.y), f1), z_out = z_first + z_all * f_out;
        float2 mid = (cell + 0.5) / cells;
        float raw = frame_depth(m, frame, mid, float2(0.0, 0.0), mip);
        float zs = decode_depth_z(raw, radius);
        if (raw <= 0.5 / 255.0) {
            layer = front = nothing;
        } else if (z_out > zs) {
            layer = zs; layer_uv = mid; front = nothing;
        } else if (z >= zs - (layer == nothing ? 4.0 : 1.0) * thin) {
            // a little inside the texel, so that its reading finds it again
            float at = max(lerp(f, f_out, saturate((z - zs) / max(z - z_out, 1e-6))), lerp(f, f_out, 0.05));
            r.hit = true;
            r.uv = uv0 + duv * at;
            f = at;
            break;
        } else {
            r.behind = true;
            front = max(front, zs);
            if (z_out <= layer) {
                r.hit = true;
                r.hidden = front - layer > 4.0 * thin;
                r.uv = layer_uv;
                f = lerp(f, f_out, saturate((z - layer) / max(z - z_out, 1e-6)));
                break;
            }
        }
        if (f_out >= f1) break;
        f = f_out; z = z_out;
        if (next.x < next.y) { cell.x += turn.x; next.x += each.x; }
        else { cell.y += turn.y; next.y += each.y; }
    }
    r.t = lerp(t0, t1, f);
    r.rest = centre + lerp(p0, p1, f);
    return r;
}

// How far a point lies before a frame's surface, negative behind it; false where the frame is empty.
bool frame_gap(Material m, float2 frame, float3 dir, float3 right, float3 up, float2 crop, float mip_d, float3 rel, out float gap, out float2 uv) {  // source: own, manual 15 "Impostors"
    uv = frame_uv(rel, right, up, m.tiling_offset.w, crop);
    gap = 0.0;
    if (!in_frame(uv)) return false;
    float raw = frame_depth(m, frame, uv, frame_inset_mip(m, mip_d, crop), mip_d);
    gap = dot(rel, dir) - decode_depth_z(raw, m.tiling_offset.w);
    return raw > 0.5 / 255.0;
}

// The nearest frame's walk; a ray that only ran behind it, or met a hidden layer where the second frame is empty, asks the second one. The frame hit is f0 after.
FrameHit walk_frames<let V : uint>(Material m, inout float2 f0, inout float2 f1, float3 dir, float3 right, float3 up, float2 crop, float mip_m, float max_depth_mip,
                                   float3 oo, float3 od, float3 wind_obj, float t_quad, uint cap) {  // source: own, manual 15 "Impostors"
    FrameHit first = walk_frame(m, f0, dir, right, up, crop, mip_m, max_depth_mip, oo, od, wind_obj, t_quad, cap);
    if ((V & kImpostorBlend) == 0u || (first.hit ? !first.hidden : !first.behind)) return first;
    float3 dir1 = impostor_direction(f1, m.stylised.x, (V & kImpostorSphere) != 0u), right1, up1;
    impostor_basis(dir1, right1, up1);
    float gap;
    float2 uv;
    if (first.hit && frame_gap(m, f1, dir1, right1, up1, crop, min(floor(max(mip_m - 1.0, 0.0)), max_depth_mip), first.rest - m.tiling_offset.xyz, gap, uv)) return first;
    float2 f = f0;
    f0 = f1; f1 = f;
    return walk_frame(m, f0, dir1, right1, up1, crop, mip_m, max_depth_mip, oo, od, wind_obj, t_quad, cap);
}

// A mesh takes the contact shadow where a sample's surface is the one its pixel's middle shows: the share of the four samples whose depth in the frame is the hit's.
float contact_share(Material m, float2 frame, float2 uv, float2 dx, float2 dy, float mip_d, float2 crop, float tolerance) {  // source: own, manual 15 "Impostors"
    static const float2 kSamples[4] = {float2(-0.125, -0.375), float2(0.375, -0.125), float2(-0.375, 0.125), float2(0.125, 0.375)};
    float2 inset = frame_inset_mip(m, mip_d, crop);
    float z = decode_depth_z(frame_depth(m, frame, uv, inset, mip_d), m.tiling_offset.w), same = 0.0, there = 0.0;
    for (uint k = 0u; k < 4u; ++k) {
        float raw = frame_depth(m, frame, uv + (dx * kSamples[k].x + dy * kSamples[k].y) / m.stylised.y, inset, mip_d);
        if (raw <= 0.5 / 255.0) continue;
        there += 1.0;
        if (abs(decode_depth_z(raw, m.tiling_offset.w) - z) <= tolerance) same += 1.0;
    }
    return there > 0.0 ? same / there : 1.0;
}

// Samples the marched primary frame and joins up to two neighbours by pow(w, 4) * smoothstep(shell, shell/2, |dz|).
// source: wolfe2022, own, manual 15 "Impostors"
ImpostorSurface shade_marched_point<let V : uint>(Material m, ObjectSpace os, float2 f0, float2 f1, float2 f2, float3 w,
                                                  float2 uv_hit, float3 p_rest_hit, bool hidden, float3 world_hit, float3 wind_delta_w,
                                                  float2 dx, float2 dy, float footprint, float mip_m, float max_depth_mip, float2 pos_dx, float2 pos_dy, bool emission) {
    float3 centre = m.tiling_offset.xyz;
    float radius = m.tiling_offset.w;
    float2 crop = impostor_crop(m);
    float mip_d = min(floor(max(mip_m - 1.0, 0.0)), max_depth_mip);
    float mip_c = max(mip_m + gCamera.texture_lod.x, 0.0);  // the colour's level under the camera's bias; the march keeps the footprint's
    float2 inset_c = frame_inset_mip(m, mip_c, crop);
    float2 inset_d = frame_inset_mip(m, mip_d, crop);
    float surf_mip = max(mip_c - 1.0, 0.0);
    float2 inset_s = frame_inset_mip(m, surf_mip + 1.0, crop);
    float2 a0 = atlas_uv(f0, uv_hit, inset_c, m);
    float2 a0_s = atlas_uv(f0, uv_hit, inset_s, m);

    float4 alb0 = sample_bindless_array_level(m.splat_array, m.sampler, a0, 0.0, mip_c);
    float4 no0 = sample_bindless_array_level(m.normal_array, m.sampler, a0, 0.0, mip_c);
    float4 surf0 = sample_bindless_array_level(m.mask_array, m.sampler, a0_s, 0.0, surf_mip);
    float3 emi0 = (emission && (V & kImpostorEmission) != 0u) ? sample_bindless_array_level(m.splat_array, m.sampler, a0, 1.0, mip_c).rgb * m.stylised.w : float3(0.0, 0.0, 0.0);

    float3 n0 = no0.xyz * 2.0 - 1.0;
    if (hidden && (m.features & 8u) != 0u) {
        // a normal that does not turn to the viewer leans to the frame only where the frame sees it: of the hidden ones every other leans away
        float2 cell = floor((f0 + uv_hit) * crop / m.stylised.z);
        float3 dir0 = impostor_direction(f0, m.stylised.x, (V & kImpostorSphere) != 0u);
        if (frac(52.9829189 * frac(dot(cell, float2(0.06711056, 0.00583715)))) < 0.5) n0 -= 2.0 * dot(n0, dir0) * dir0;
    }

    float w0 = pow(max(w.x, 1e-4), 4.0);
    float4 alb_acc = alb0 * w0;
    float3 n_acc = n0 * w0;
    float occ_acc = no0.a * w0;
    float3 emi_acc = emi0 * w0;
    float w_sum = w0;

    if ((V & kImpostorBlend) != 0u) {
        float shell_r = 0.12 * radius;
        float3 rel = p_rest_hit - centre;
        for (uint k = 0u; k < 2u; ++k) {
            const float2 fk = k == 0u ? f1 : f2;
            const float nk = k == 0u ? w.y : w.z;
            if (nk <= 1e-4) continue;
            float3 dk = impostor_direction(fk, m.stylised.x, (V & kImpostorSphere) != 0u);
            float3 rk, uk;
            impostor_basis(dk, rk, uk);
            float2 uvk = frame_uv(rel, rk, uk, radius, crop);
            if (uvk.x < 0.0 || uvk.x > 1.0 || uvk.y < 0.0 || uvk.y > 1.0) continue;
            float raw_k = sample_bindless_array_level(m.control_array, m.control_sampler, atlas_uv(fk, uvk, inset_d, m), 0.0, mip_d).r;
            if (raw_k <= 0.5 / 255.0) continue;
            float zk = decode_depth_z(raw_k, radius);
            float dz = abs(dot(rel, dk) - zk);
            float agree = smoothstep(shell_r, shell_r * 0.5, dz);
            float wk = pow(nk, 4.0) * agree;
            if (wk <= 1e-4) continue;
            float2 ak = atlas_uv(fk, uvk, inset_c, m);
            float4 albk = sample_bindless_array_level(m.splat_array, m.sampler, ak, 0.0, mip_c);
            float4 nok = sample_bindless_array_level(m.normal_array, m.sampler, ak, 0.0, mip_c);
            alb_acc += albk * wk;
            n_acc += (nok.xyz * 2.0 - 1.0) * wk;
            occ_acc += nok.a * wk;
            if (emission && (V & kImpostorEmission) != 0u) emi_acc += sample_bindless_array_level(m.splat_array, m.sampler, ak, 1.0, mip_c).rgb * m.stylised.w * wk;
            w_sum += wk;
        }
    }

    float inv_w = 1.0 / max(w_sum, 1e-8);
    float4 albedo = alb_acc * inv_w;
    float3 n = n_acc * inv_w;
    ImpostorSurface r;
    r.position = world_hit;
    r.normal = to_world_normal(os, n);
    r.coherence = saturate(length(n));
    r.albedo = albedo.rgb;
    r.alpha = albedo.a;
    r.share = r.alpha;
    if ((gPush.impostor_opts & 256u) != 0u) {
        // the texel hit covers its own share; a texel larger than a pixel is cut on the filtered coverage instead
        float own = sample_bindless_array_level(m.splat_array, m.control_sampler, atlas_uv(f0, uv_hit, inset_d, m), 0.0, mip_d).a;
        r.share = lerp(saturate((r.alpha - m.alpha_cutoff) / max(footprint, 1e-3) + 0.5), own, saturate(2.0 * footprint - 1.0));
    }
    r.metallic = surf0.r;
    r.smoothness = surf0.g;
    r.transmission = surf0.b;
    r.visibility = surf0.a;
    r.occlusion = occ_acc * inv_w;
    r.emission = emi_acc * inv_w;
    r.wind_motion = wind_delta_w;
    r.pos_dx = pos_dx;
    r.pos_dy = pos_dy;
    r.contact = 1.0;
    return r;
}

// source: own, manual 15 "Impostors"
ImpostorSurface empty_surface() {
    ImpostorSurface r;
    r.position = float3(0.0, 0.0, 0.0);
    r.normal = float3(0.0, 1.0, 0.0);
    r.coherence = 1.0;
    r.albedo = float3(0.0, 0.0, 0.0);
    r.alpha = r.share = 0.0;
    r.metallic = 0.0; r.smoothness = 0.0; r.transmission = 0.0; r.visibility = 1.0; r.occlusion = 1.0;
    r.emission = float3(0.0, 0.0, 0.0);
    r.wind_motion = float3(0.0, 0.0, 0.0);
    r.pos_dx = float2(0.0, 0.0);
    r.pos_dy = float2(0.0, 0.0);
    r.contact = 1.0;
    return r;
}

// source: own, manual 15 "Impostors"
ImpostorSurface reconstruct_shadow<let V : uint>(ImpVOut i, Material m, float3 o, float3 d, bool perspective) {
    ObjectSpace os;
    os.r0 = i.inv0; os.r1 = i.inv1; os.r2 = i.inv2;
    float3 oo = to_object_point(os, o), od = to_object_vector(os, d);
    if ((V & kImpostorMarch) != 0u) {
        float2 f0, f1, f2; float3 w;
        order_frames<V>(i, f0, f1, f2, w);
        float3 centre = m.tiling_offset.xyz;
        float radius = m.tiling_offset.w;
        float2 crop = impostor_crop(m);
        float3 dir = impostor_direction(f0, m.stylised.x, (V & kImpostorSphere) != 0u);
        float3 right, up;
        impostor_basis(dir, right, up);
        float denom = dot(od, dir);
        denom = abs(denom) < 1e-6 ? -1e-6 : denom;
        float t0 = dot(centre - oo, dir) / denom;
        float2 uv0 = frame_uv(oo + od * t0 - centre, right, up, radius, crop);
        float2 dx = fine_ddx(uv0) * m.stylised.y, dy = fine_ddy(uv0) * m.stylised.y;
        float2 frame_texels = crop / m.stylised.z;
        float2 foot = max(abs(dx), abs(dy)) * frame_texels / m.stylised.y;
        float mip_m = max(0.0, log2(max(max(foot.x, foot.y), 1.0)));
        float max_depth_mip = max(m.detail_tiling_offset.z - 1.0, 0.0);
        uint sh_cap = clamp(gPush.impostor_opts & 63u, 2u, 32u);
        FrameHit at = walk_frame(m, f0, dir, right, up, crop, mip_m, max_depth_mip, oo, od, float3(0.0, 0.0, 0.0), perspective ? 1.0 : 0.0, sh_cap);
        if (!at.hit) return empty_surface();
        float t_hit = at.t;
        float2 uv_hit = at.uv;
        float2 inset_c = frame_inset_mip(m, mip_m, crop);
        float4 alb = sample_bindless_array_level(m.splat_array, m.sampler, atlas_uv(f0, uv_hit, inset_c, m), 0.0, mip_m);
        ImpostorSurface r = empty_surface();
        r.position = o + d * t_hit;
        r.albedo = alb.rgb;
        r.alpha = alb.a;
        float3 normal = sample_bindless_array_level(m.normal_array, m.sampler, atlas_uv(f0, uv_hit, inset_c, m), 0.0, mip_m).xyz * 2.0 - 1.0;
        r.coherence = saturate(length(normal));
        r.normal = to_world_normal(os, normalize(normal));
        return r;
    }
    float3 w = i.weights.xyz;
    FrameSample s0 = sample_frame_shadow_legacy<V>(m, i.frames01.xy, oo, od);
    FrameSample s1 = s0, s2 = s0;
    if ((V & kImpostorBlend) != 0u) {
        s1 = sample_frame_shadow_legacy<V>(m, i.frames01.zw, oo, od);
        s2 = sample_frame_shadow_legacy<V>(m, i.frame2.xy, oo, od);
    } else {
        w = float3(1.0, 0.0, 0.0);
    }
    ImpostorSurface r = empty_surface();
    float4 albedo = s0.albedo * w.x + s1.albedo * w.y + s2.albedo * w.z;
    float t = s0.t * w.x + s1.t * w.y + s2.t * w.z;
    r.position = o + d * t;
    r.albedo = albedo.rgb;
    r.alpha = albedo.a;
    return r;
}

static uint gFadeKept = 0xFFFFFFFFu;  // the samples the level fade leaves the pixel
void impostor_fade(float2 pixel, float fade, bool forward) {  // source: own, manual 15 "LOD cross-fade"
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    if (forward) { gFadeKept = lod_fade_samples(pixel, fade, gCamera.jitter.z, gCamera.sun_visibility.w); return; }
#endif
    lod_fade_clip(pixel, fade, gCamera.jitter.z);
}

// Reconstructs surface along world ray o + t d; when prepass_reuse is true on marched forward-opaque, reuses gPush.depth.
// source: own, manual 15 "Impostors"
ImpostorSurface reconstruct<let V : uint>(ImpVOut i, Material m, float3 o, float3 d, bool ortho, bool emission, bool prepass_reuse) {
    ObjectSpace os;
    os.r0 = i.inv0; os.r1 = i.inv1; os.r2 = i.inv2;
    float3 oo = to_object_point(os, o), od = to_object_vector(os, d);
    float3 wind_now_w = float3(i.wind_xz.x, 0.0, i.wind_xz.y);
    float3 wind_prev_w = float3(i.wind_xz.z, 0.0, i.wind_xz.w);
    float3 wind_obj = to_object_vector(os, wind_now_w);

    if ((V & kImpostorMarch) != 0u) {
        float2 f0, f1, f2; float3 w;
        order_frames<V>(i, f0, f1, f2, w);
        float3 centre = m.tiling_offset.xyz;
        float radius = m.tiling_offset.w;
        float2 crop = impostor_crop(m);
        float3 dir = impostor_direction(f0, m.stylised.x, (V & kImpostorSphere) != 0u);
        float3 right, up;
        impostor_basis(dir, right, up);
        float denom = dot(od, dir);
        denom = abs(denom) < 1e-6 ? -1e-6 : denom;
        float t0 = dot(centre - oo, dir) / denom;
        float2 uv0 = frame_uv(unsway_obj(oo + od * t0, wind_obj, m) - centre, right, up, radius, crop);
        // the footprint comes from the ray's step, not from the quad, whose derivatives differ between two runs of one frame under shader validation
        float reach = ortho ? 1.0 : -dot(d, gCamera.view[2].xyz) * t0;
        float3 step_x = plane_step(os, camera_pixel_x().xyz, d, dir, denom) * reach, step_y = plane_step(os, camera_pixel_y().xyz, d, dir, denom) * reach;
        float2 dx = frame_step(to_object_vector(os, step_x), right, up, radius, crop) * m.stylised.y;
        float2 dy = frame_step(to_object_vector(os, step_y), right, up, radius, crop) * m.stylised.y;
        float2 pos_dx = step_x.xz, pos_dy = step_y.xz;
        float2 frame_texels = crop / m.stylised.z;
        float2 foot = max(abs(dx), abs(dy)) * frame_texels / m.stylised.y;
        float mip_m = max(0.0, log2(max(max(foot.x, foot.y), 1.0)));
        float max_depth_mip = max(m.detail_tiling_offset.z - 1.0, 0.0);

        if ((V & kLitLodFade) != 0u) impostor_fade(i.position.xy, i.frame2.z, prepass_reuse);

#if !JAGE_BINDLESS_SLOTS
        float t_kept = -1.0;
        if (prepass_reuse && gPush.depth != 0xFFFFFFFFu) {
            float pd = bindless_texture(gPush.depth).Load(int3(int2(i.position.xy), 0)).r;
            float z0 = -mul(gCamera.view, float4(o, 1.0)).z;
            t_kept = (pd - z0) / max(-dot(gCamera.view[2].xyz, d), 1e-6);
            float3 p_world = o + d * t_kept;
            float3 p_rest = unsway_obj(to_object_point(os, p_world), wind_obj, m);
            float3 rel = p_rest - centre;
            float gap; float2 uv_kept;
            if (t_kept >= (ortho ? -1e-4 : 1.0 - 1e-4) && dot(rel, rel) <= radius * radius * 1.02 &&
                frame_gap(m, f0, dir, right, up, crop, min(floor(max(mip_m - 1.0, 0.0)), max_depth_mip), rel, gap, uv_kept) && abs(gap) <= 1.5 * march_thin(radius)) {
                float3 w_delta = (wind_prev_w - wind_now_w) * imp_wind_k(m, p_rest.y);
                return shade_marched_point<V>(m, os, f0, f1, f2, w, uv_kept, p_rest, false, p_world, w_delta, dx, dy, max(foot.x, foot.y), mip_m, max_depth_mip, pos_dx, pos_dy, emission);
            }
        }
#endif

        uint cap = clamp(gPush.impostor_opts & 63u, 2u, 32u);
        FrameHit at = walk_frames<V>(m, f0, f1, dir, right, up, crop, mip_m, max_depth_mip, oo, od, wind_obj, ortho ? 0.0 : 1.0, cap);
        if (!at.hit) return empty_surface();
#if !JAGE_BINDLESS_SLOTS
        // something nearer stands in the prepass here; of several samples it stood for one only
        if (t_kept >= 0.0 && (gPush.impostor_opts & 256u) == 0u && abs(at.t - t_kept) * length(od) > 2.0 * march_thin(radius)) return empty_surface();
#endif
        float3 world_hit = o + d * at.t;
        float3 w_delta = (wind_prev_w - wind_now_w) * imp_wind_k(m, at.rest.y);
        ImpostorSurface marched = shade_marched_point<V>(m, os, f0, f1, f2, w, at.uv, at.rest, at.hidden, world_hit, w_delta, dx, dy, max(foot.x, foot.y), mip_m, max_depth_mip, pos_dx, pos_dy, emission);
        if (emission && (gPush.impostor_opts & 256u) != 0u && gCamera.contact_shadows.x != kNoContactShadow)
            marched.contact = contact_share(m, f0, at.uv, dx, dy, min(floor(max(mip_m - 1.0, 0.0)), max_depth_mip), crop, contact_shadow_depth_tolerance(-mul(gCamera.view, float4(world_hit, 1.0)).z) * length(od) / max(length(d), 1e-6));
        return marched;
    }

    float3 w = i.weights.xyz;
    FrameSample s0 = sample_frame_legacy<V>(m, i.frames01.xy, oo, od, wind_obj, emission);
    FrameSample s1 = s0, s2 = s0;
    if ((V & kImpostorBlend) != 0u) {
        s1 = sample_frame_legacy<V>(m, i.frames01.zw, oo, od, wind_obj, emission);
        s2 = sample_frame_legacy<V>(m, i.frame2.xy, oo, od, wind_obj, emission);
    } else {
        w = float3(1.0, 0.0, 0.0);
    }
    ImpostorSurface r;
    float4 albedo = s0.albedo * w.x + s1.albedo * w.y + s2.albedo * w.z;
    float3 n = s0.normal * w.x + s1.normal * w.y + s2.normal * w.z;
    float4 surface = s0.surface * w.x + s1.surface * w.y + s2.surface * w.z;
    float t = s0.t * w.x + s1.t * w.y + s2.t * w.z;
    r.position = o + d * t;
    r.pos_dx = fine_ddx(r.position.xz);
    r.pos_dy = fine_ddy(r.position.xz);
    r.contact = 1.0;
    if ((V & kLitLodFade) != 0u) impostor_fade(i.position.xy, i.frame2.z, prepass_reuse);
    r.normal = to_world_normal(os, n);
    r.coherence = saturate(length(n));
    r.albedo = albedo.rgb;
    r.alpha = r.share = albedo.a;
    r.metallic = surface.r;
    r.smoothness = surface.g;
    r.transmission = surface.b;
    r.visibility = surface.a;
    r.occlusion = s0.occlusion * w.x + s1.occlusion * w.y + s2.occlusion * w.z;
    r.emission = s0.emission * w.x + s1.emission * w.y + s2.emission * w.z;
    float3 p_rest_l = unsway_obj(oo + od * t, wind_obj, m);
    float k_l = saturate(p_rest_l.y / max(m.wind.z, 1e-4));
    r.wind_motion = (wind_prev_w - wind_now_w) * (k_l * k_l);
    return r;
}
// the camera's ray through a quad point: from the camera, or along the view for an orthographic camera
// source: own, manual 15 "Impostors"
void camera_ray(float3 world_point, out float3 o, out float3 d, out bool ortho) {
    ortho = gCamera.projection[3][3] != 0.0;
    o = ortho ? world_point : gCamera.position.xyz;
    d = ortho ? -gCamera.view[2].xyz : world_point - gCamera.position.xyz;
}

// The device depth of a view depth. The prepass and the forward write theirs through it from one stored value, so LessEqual
// passes on the bits the prepass left (manual 15).

// source: own, manual 15 "Impostors"
float impostor_device_depth(float view_depth, float quad_z) {
    float4x4 p = gCamera.projection;
    return camera_farther(camera_project(p, view_depth), quad_z, kCameraReversed);
}

#define IMPOSTOR_KERNEL(V) ((V & kLitPcf0) != 0u ? 0 : (V & kLitPcf1) != 0u ? 1 : -1)

// Conservative depth (SV_DepthGreaterEqual): the surface lies behind the quad's plane, the max keeps the promise exact
struct ImpostorOut {
    float4 color : SV_Target0;
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    uint samples : SV_Coverage;
#endif
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
    float z : CAMERA_DEPTH_BEHIND;
};

// source: own, manual 15 "Impostors"
[shader("fragment")]
ImpostorOut fsImpostor<let V : uint>(ImpVOut i) {
    Material m = impostor_material();
    float3 o, d; bool ortho;
    camera_ray(i.world_point, o, d, ortho);
    ImpostorSurface is = reconstruct<V>(i, m, o, d, ortho, true, true);
    float2 pixel = i.position.xy;
    bool samples = (gPush.impostor_opts & 256u) != 0u;
    if (samples ? is.share <= 0.0 : is.alpha < m.alpha_cutoff) discard;
    float covered = samples ? is.share : 1.0;  // alpha to coverage
    if (m.soft_particle_fade.x > 0.0) {
        float tb_noise = terrain_base_blend_noise((is.position + gCamera.world_origin.xyz).xz);
        if (i.terrain_color.a > 0.5) {
            float ground_y = (i.terrain_plane.w - i.terrain_plane.x * is.position.x - i.terrain_plane.z * is.position.z) / max(i.terrain_plane.y, 1e-4);
            float bw = terrain_base_blend_weight(is.position.y - ground_y, is.normal, m.soft_particle_fade.x, m.soft_particle_fade.y, m.soft_particle_fade.z, m.soft_particle_fade.w, tb_noise);
            if (bw > 1e-3) is.albedo = lerp(is.albedo, i.terrain_color.rgb, bw);
        }
#if !JAGE_BINDLESS_SLOTS
        else {
            uint tb_block = gCamera.terrain_sample.x;
            if (terrain_sample_mode(tb_block) == 2u) {
                TerrainSampleSite site = terrain_sample_locate(tb_block, is.position);
                if (site.source != 0u) {
                    float bw = terrain_base_blend_weight(is.position.y - site.height, is.normal, m.soft_particle_fade.x, m.soft_particle_fade.y, m.soft_particle_fade.z, m.soft_particle_fade.w, tb_noise);
                    if (bw > 1e-3) {
                        float tdist = length(float3(is.position.x, site.height, is.position.z) - gCamera.position.xyz);
                        TerrainSurfaceOut ts = terrain_sample_surface(tb_block, site, is.position.xz, is.pos_dx, is.pos_dy, tdist);
                        is.albedo = lerp(is.albedo, ts.albedo, bw);
                        if (site.source == 2u) {
                            is.normal = normalize(lerp(is.normal, ts.normal, bw));
                            is.smoothness = lerp(is.smoothness, ts.smoothness, bw);
                        }
                    }
                }
            }
        }
#endif
    }
    uint inst_flags = i.masks.x, layers = i.masks.y;
    Surface s;
    s.position = is.position;
    s.normal = is.normal;
    s.geometric_normal = s.vertex_normal = is.normal;
#ifdef JAGE_SNOW
    // the lying snow (manual 38, "Lying snow") on the baked surface
    SnowCover snow = snow_on(is.position, is.normal, is.normal, is.occlusion, snow_takes(0u, m.features), m.wind.x <= 0.0);
    is.albedo = snow_over(is.albedo, kSnowColour, snow.cover);
    is.metallic *= 1.0 - snow.cover;
    is.smoothness = snow_over(is.smoothness, kSnowSmoothness, snow.cover);
    is.occlusion = snow_over(is.occlusion, snow.occlusion, snow.cover);
    is.emission *= 1.0 - snow.cover;
    is.transmission *= 1.0 - snow.cover;
    s.normal = snow.normal;
#endif
#ifdef JAGE_WET
    // the rain's film (manual 38) on the baked surface; no puddle stands on what turns towards the camera
#ifdef JAGE_SNOW
    const float wet_share = wet_takes(m.features) * (1.0 - snow.cover);
#else
    const float wet_share = wet_takes(m.features);
#endif
    WetSurface wet = wet_surface(is.albedo, is.smoothness, s.normal, is.metallic, is.occlusion, is.position, is.normal, float2(0.0, 0.0), float2(0.0, 0.0), -1.0, wet_share, false);
#endif
    s.view = normalize(ortho ? gCamera.view[2].xyz : gCamera.position.xyz - is.position);
    if ((m.features & 4u) != 0u) {
        float3 f0 = lerp(m.specular_color.yzw, is.albedo, is.metallic);
        init_brdf(s, is.albedo, 1.0, f0, is.smoothness, true);
    } else {
        init_brdf(s, is.albedo, is.metallic, float3(0.0, 0.0, 0.0), is.smoothness, false);
    }
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    specular_aa(s, is.normal);
    float view_depth = -mul(gCamera.view, float4(is.position, 1.0)).z;
    s.occlusion = is.occlusion;
    float ao_distance = asfloat(gCamera.local_shadows.z);
    if (gPush.ssao != 0xFFFFFFFFu && ao_distance > 0.0) {
        float ao_fade = saturate((ao_distance - view_depth) / max(0.1 * ao_distance, 1e-3));
        s.occlusion *= lerp(1.0, is.visibility, 1.0 - ao_fade);
    }
    s.receive_shadows = (V & kLitShadows) != 0u && (inst_flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    s.contact_missed = 1.0 - is.contact;
    take_sun_visibility(s, pixel, view_depth);
    // the screen's ambient occlusion, as Lit
    if (gPush.ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, sample_bindless_level(gPush.ssao, gPush.ssao_sampler, pixel / gCamera.viewport.xy, 0.0));
    uint probe = (inst_flags >> 8u) & 0xFFu;
    ImpostorOut r;
#if defined(JAGE_FADE_SAMPLES) && !JAGE_BINDLESS_SLOTS
    r.samples = (samples ? share_samples(is.share, gCamera.sun_visibility.w, is.position + gCamera.world_origin.xyz) : 0xFFFFFFFFu) & gFadeKept;
    covered = 1.0;
#endif
    float written_depth = view_depth;
#if !JAGE_BINDLESS_SLOTS
    if (gPush.depth != 0xFFFFFFFFu) {
        float prepass_depth = bindless_texture(gPush.depth).Load(int3(int2(pixel), 0)).r;
        if (abs(prepass_depth - view_depth) <= 1e-4 * prepass_depth) written_depth = prepass_depth;
    }
#endif
    r.z = impostor_device_depth(written_depth, i.position.z);
#ifdef JAGE_FORWARD_MOTION
    float4 clip = mul(gCamera.view_projection, float4(is.position, 1.0));
    float4 clip_prev = mul(gCamera.prev_view_projection, float4(is.position + i.prev_offset + is.wind_motion, 1.0));
    r.velocity = motion_out(clip, clip_prev, 0.0);
    r.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    r.depth = view_depth;
#endif
    if ((V & kLitDebug) != 0u) { r.color = debug_color(s, pixel, view_depth, probe, debug_lod(gPush.impostor_opts >> 9u, inst_flags, pixel), -1.0, layers); r.color.a = covered; return r; }
    float3 lit;
    float3 gi;
    bool have_ms = false;
    float ms = 1.0;
    // the direct diffuse light of differing normals is the mean of theirs, from the length of their mean
    float3 diffuse = s.diffuse, specular = s.specular, scatter = normal_scatter(is.coherence);
    s.diffuse = diffuse * scatter.x;
    s.specular = specular * scatter.x;
    bool passes = (gPush.impostor_opts & 64u) != 0u && m.base_color.w > 0.0 && is.transmission > 0.0, through_leaf = m.emission_color.y < 0.0;
    float3 leaf = float3(0.0, 0.0, 0.0);
    if (passes && through_leaf) leaf = saturate(is.transmission * m.base_color.w * m.base_color.rgb) * (m.emission_color.x > 0.0 ? saturate(4.0 - 4.0 * view_depth / m.emission_color.x) : 1.0);
    if ((V & kLitReduced) != 0u) {
        bool shadows = s.receive_shadows != 0u;
        lit = shade_main_light_through<false, (V & kLitShadows) != 0u, IMPOSTOR_KERNEL(V)>(s, pixel, view_depth, layers, shadows, passes || scatter.x < 1.0, have_ms, ms);
        if ((V & kLitVertexLights) == 0u) {
            s.diffuse = diffuse * is.coherence;
            lit += shade_additional_lights<(V & kLitShadows) != 0u, IMPOSTOR_KERNEL(V)>(s, pixel, view_depth, layers, shadows, have_ms, ms);
        }
        if (gCamera.main_light != 0u) {
            LightData sun = light_record(gCamera.main_light - 1u);
            if ((asuint(sun.spot.z) & layers) != 0u) lit += scattered_light(s, diffuse, specular, scatter, leaf, -normalize(sun.direction_type.xyz), sun.color_intensity.rgb * sun.color_intensity.w * ms * main_light_through(s.position));
        }
        s.diffuse = diffuse * (1.0 + leaf);
        if ((V & kLitVertexLights) != 0u) lit += i.vertex_lights * s.diffuse;
        s.specular = specular;
        gi = global_illumination_reduced<(V & kLitReflections) != 0u, false, (V & kLitProbeBlend) != 0u>(s, m.flags, pixel, view_depth, probe, sample_sh(ambient_normal(s)));
    } else {
        lit = shade_clustered_scattered(s, diffuse, specular, scatter, leaf, pixel, view_depth, layers);
        s.diffuse = diffuse * (1.0 + leaf);
        s.specular = specular;
        gi = global_illumination(s, m.flags, pixel, view_depth, probe);
    }
    if (passes && !through_leaf) {
        float3 trans = shade_translucency<(V & kLitShadows) != 0u, (V & kLitReduced) != 0u>(is.position, is.normal, s.view, indirect_irradiance(is.position, is.normal, sample_sh(is.normal)), pixel, view_depth, layers, s.receive_shadows != 0u,
                                          m.emission_color.x, m.emission_color.y, m.emission_color.z, m.emission_color.w, m.specular_color.x,
                                          is.coherence, have_ms, ms);
        lit += trans * is.albedo * (is.transmission * m.base_color.w) * m.base_color.rgb;
    }
    // hc_track: the indirect light the captured graph adds on its own, its colour over the albedo and the side it comes from
    if (m.hc_track.w != 0.0) {
        float3 from = is.normal * m.hc_track.w;
        gi += indirect_irradiance(is.position, from, sample_sh(from * is.coherence)) * is.albedo * m.hc_track.rgb * (m.base_color.w > 0.0 ? is.transmission * m.base_color.w : 1.0);
    }
    // Lit's order: the lighting, the global illumination and the emission, times the exposure
    float3 color = (lit + gi + is.emission) * gCamera.position.w;
    r.color = float4(ldr_display_transform(mix_fog(color, view_depth, is.position)), covered);
    return r;
}

// The depth-normals prepass: the reconstructed world normal and linear depth
struct ImpostorDepthNormalsOut {
    float4 normal : SV_Target0; float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;  // the instance's rendering layers, when a feature asks for them (decal layers, lit.slang)
#endif
    PREPASS_PLANE_TARGET
    float z : CAMERA_DEPTH_BEHIND;
};
// source: own, manual 15 "Impostors"
[shader("fragment")]
ImpostorDepthNormalsOut fsImpostorDepthNormals<let V : uint>(ImpVOut i) {
    Material m = impostor_material();
    float3 o, d; bool ortho;
    camera_ray(i.world_point, o, d, ortho);
    ImpostorSurface is = reconstruct<V>(i, m, o, d, ortho, false, false);
    if (is.alpha < m.alpha_cutoff) discard;
    ImpostorDepthNormalsOut r;
    r.normal = float4(is.normal, 1.0);
    if (prepass_marks()) r.normal.a = prepass_mark((m.flags & kFlagEnvironmentReflectionsOff) != 0u ? 1.0 : 1.0 - is.smoothness, kMarkFogged);
    r.depth = -mul(gCamera.view, float4(is.position, 1.0)).z;
#ifdef JAGE_PREPASS_LAYERS
    r.layers = layers_target(i.masks.y);
#endif
    prepass_plane_out(r, is.normal);
    r.z = impostor_device_depth(r.depth, i.position.z);
    return r;
}

// ---- the shadow caster: the impostor facing the shadow view, its frames by the light (rest pose) ----

// A cascade (kind 0) is orthographic; a spot or point face (kinds 2, 1) looks from the light's position (shadows.cpp)
// source: own, manual 15 "Impostors"
bool shadow_perspective(ShadowData sd) { return sd.params.z > 0.5; }

// source: own, manual 15 "Impostors"
[shader("vertex")]
ImpVOut vsImpostorShadow<let V : uint>(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = impostor_shadow_material();
    ShadowData sd = caster_view(gPush.view);
    float3 centre = mul(inst.world, float4(m.tiling_offset.xyz, 1.0)).xyz;
    float3 to_light = sd.sphere.xyz - centre;
    float dist = length(to_light);
    bool perspective = shadow_perspective(sd);
    float3 toward = perspective ? to_light / max(dist, 1e-5) : -normalize(sd.forward.xyz);
    return impostor_vertex<V>(position, inst, m, toward, perspective ? dist : 0.0, sd.view_projection, sd.sphere.xyz, 0.0);
}

struct ImpostorShadowOut { float4 depth : SV_Target0; float z : JAGE_DEPTH_BEHIND; };
// source: own, manual 15 "Impostors"
[shader("fragment")]
ImpostorShadowOut fsImpostorShadow<let V : uint>(ImpVOut i) {
    Material m = impostor_shadow_material();
    ShadowData sd = caster_view(gPush.view);
    bool perspective = shadow_perspective(sd);
    float3 o = perspective ? sd.sphere.xyz : i.world_point;
    float3 d = perspective ? i.world_point - sd.sphere.xyz : normalize(sd.forward.xyz);
    ImpostorSurface is = reconstruct_shadow<V>(i, m, o, d, perspective);
    if ((V & kLitLodFade) != 0u) lod_fade_clip(i.position.xy, i.frame2.z, 0.0);
    if (is.alpha < m.alpha_cutoff) discard;
    if ((V & kImpostorMarch) != 0u) {
        // the slope bias of a mesh's caster (1.5 in shadows.cpp), which a depth the shader writes does not get, up to 45 degrees; params.x is a texel, per metre from a lamp
        float3 ray = normalize(d);
        float facing = max(abs(dot(is.normal, ray)) * is.coherence, 0.7071);
        is.position += ray * (sd.params.x * (perspective ? length(is.position - o) : 1.0) * 1.5 * sqrt(1.0 - facing * facing) / facing);
    }
    float4 clip = mul(sd.view_projection, float4(is.position - sd.sphere.xyz, 1.0));
    ImpostorShadowOut r;
    r.depth = float4(max(clip.z / clip.w, i.position.z), 0.0, 0.0, 1.0);
    r.z = r.depth.x;
    return r;
}
