// Decals (manual 15): projectors and decal meshes in both techniques.
#define JAGE_SLOTS_2D_WGSL 10
import bindless;
import common;
import lighting;
import snow;
#include "bindless_ops.slang"

// One decal of a draw: a projector's box or a decal mesh (GpuDecal in decals.hpp)
#include "camera_depth.slang"
struct DecalInstance {
    float4 box_to_world[3];   // rows of the box (mesh: object) to world matrix
    float4 world_to_box[3];   // rows of its inverse
    float4 uv;                // projector: uv scale xy, bias zw (v up)
    float fade;               // opacity times the distance fade
    float angle_end;          // radians
    float angle_inverse_range;
    uint layers;              // rendering layers
};
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<DecalInstance> gDecals;
#define decal_at(i) record_at<DecalInstance, 8>(7u, i)
#else
StructuredBuffer<DecalInstance> gDecals;
#define decal_at(i) gDecals[i]
#endif

// The draw's decal material (GpuDecalMaterial), a constant-buffer slot bound per draw
struct DecalMaterial {
    float4 base_color;
    float4 emission;
    float normal_blend;
    float normal_scale;
    float metallic;
    float occlusion;
    float smoothness;
    float maos_opacity;
    float depth_bias;
    float view_bias;
    uint base_map;
    uint normal_map;
    uint mask_map;
    uint emission_map;
    uint base_sampler;      // each map's own sampler state
    uint normal_sampler;
    uint mask_sampler;
    uint emission_sampler;
    uint flags;
    int draw_order;
    uint pad0;
    uint pad1;
};
ConstantBuffer<DecalMaterial> gDecalMaterial;

static const uint kDecalAlbedo = 1u, kDecalNormal = 2u, kDecalNormalBlend = 4u, kDecalMAOS = 8u, kDecalEmission = 16u, kDecalViewBias = 64u, kDecalBaseMapPremultiplied = 128u, kDecalEmissionMapPremultiplied = 256u, kDecalNoSnow = 512u;

// layers: 0xFFFFFFFF means decal layers off; mode bits 0-1: screen space normal reconstruction 0 Low, 1 Medium, 2 High
struct DecalPush { uint instance_base; uint depth; uint normals; uint layers; uint mode; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<DecalPush> gPush;

// ---- the box -------------------------------------------------------------------------------------

// The unit cube's 36 corners, two triangles per face, counter-clockwise seen from outside
static const float3 kCube[36] = {
    float3(0.5, -0.5, -0.5), float3(0.5, 0.5, -0.5), float3(0.5, 0.5, 0.5), float3(0.5, -0.5, -0.5), float3(0.5, 0.5, 0.5), float3(0.5, -0.5, 0.5),
    float3(-0.5, -0.5, 0.5), float3(-0.5, 0.5, 0.5), float3(-0.5, 0.5, -0.5), float3(-0.5, -0.5, 0.5), float3(-0.5, 0.5, -0.5), float3(-0.5, -0.5, -0.5),
    float3(-0.5, 0.5, -0.5), float3(-0.5, 0.5, 0.5), float3(0.5, 0.5, 0.5), float3(-0.5, 0.5, -0.5), float3(0.5, 0.5, 0.5), float3(0.5, 0.5, -0.5),
    float3(-0.5, -0.5, 0.5), float3(-0.5, -0.5, -0.5), float3(0.5, -0.5, -0.5), float3(-0.5, -0.5, 0.5), float3(0.5, -0.5, -0.5), float3(0.5, -0.5, 0.5),
    float3(-0.5, -0.5, 0.5), float3(0.5, -0.5, 0.5), float3(0.5, 0.5, 0.5), float3(-0.5, -0.5, 0.5), float3(0.5, 0.5, 0.5), float3(-0.5, 0.5, 0.5),
    float3(0.5, -0.5, -0.5), float3(-0.5, -0.5, -0.5), float3(-0.5, 0.5, -0.5), float3(0.5, -0.5, -0.5), float3(-0.5, 0.5, -0.5), float3(0.5, 0.5, -0.5)};

// The decal's record as flat interpolants
struct DecalVOut {
    float4 position : SV_Position;
    nointerpolation float4 box0 : TEXCOORD0;   // world_to_box rows
    nointerpolation float4 box1 : TEXCOORD1;
    nointerpolation float4 box2 : TEXCOORD2;
    nointerpolation float4 uv : TEXCOORD3;     // scale xy, bias zw
    nointerpolation float3 fade : TEXCOORD4;   // opacity, end in radians, inverse angular range
    nointerpolation uint layers : TEXCOORD5;   // an integer: as float bits a mask is a NaN or a denormal
    nointerpolation float3 tangent : TEXCOORD6;
    nointerpolation float3 bitangent : TEXCOORD7;
    nointerpolation float3 back : TEXCOORD8;
};

// Affine transform by rows (source: own, manual 15 "Decals")
float3 row_transform(float4 r0, float4 r1, float4 r2, float3 p) { return float3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w); }

// source: own, manual 15 "The Decal Projector"
[shader("vertex")]
DecalVOut vsDecal(uint vertex_id : SV_VertexID, uint instance_id : SV_InstanceID) {
    DecalInstance d = decal_at(gPush.instance_base + instance_id);
    float3 world = row_transform(d.box_to_world[0], d.box_to_world[1], d.box_to_world[2], kCube[vertex_id]);
    DecalVOut o;
    o.position = mul(gCamera.view_projection, float4(world, 1.0));
    o.box0 = d.world_to_box[0]; o.box1 = d.world_to_box[1]; o.box2 = d.world_to_box[2];
    o.uv = d.uv;
    o.fade = float3(d.fade, d.angle_end, d.angle_inverse_range);
    o.layers = d.layers;
    o.tangent = normalize(o.box0.xyz);
    o.bitangent = normalize(o.box1.xyz);
    o.back = normalize(o.box2.xyz);
    return o;
}

// The world position of a pixel at a linear eye depth (JAGE's projections: perspective w = -z, or orthographic)
// Pixel and linear depth to world coordinates (source: own, manual 15 "Decals")
float3 world_position(float2 pixel, float depth) {
    float2 ndc = float2(pixel.x / gCamera.viewport.x * 2.0 - 1.0, 1.0 - pixel.y / gCamera.viewport.y * 2.0);
    float4x4 p = gCamera.projection;
    float3 v = p[3][3] == 0.0 ? float3(depth * (ndc.x + p[0][2]) / p[0][0], depth * (ndc.y + p[1][2]) / p[1][1], -depth)
                              : float3((ndc.x - p[0][3]) / p[0][0], (ndc.y - p[1][3]) / p[1][1], -depth);
    return gCamera.position.xyz + mul(transpose((float3x3)gCamera.view), v);
}

// source: own, manual 15 "Decals"
float linear_depth_at(float2 pixel) { return bindless_load(gPush.depth, int3(int2(pixel), 0)).r; }

// ---- the decal's surface -------------------------------------------------------------------------------

// What a decal puts on the pixel: colour and alpha, the world normal and its alpha, MAOS and its alpha, emission
struct DecalOut {
    float3 albedo; float albedo_alpha;
    float3 normal; float normal_alpha;
    float3 maos; float maos_alpha;      // metallic, occlusion, smoothness
    float3 emission;
};

// Unsigned RGB to signed normal (source: own, manual 15 "Decals")
float3 unpack_decal_normal(float4 packed, float scale) {
    float3 n = packed.xyz * 2.0 - 1.0;
    n.xy *= scale;
    return normalize(n);
}

// The decal material at `uv` (v down) in the frame t, b, n, alphas times `fade`; blend off keeps the decal's normal
// source: own, manual 15 "The decal material"
DecalOut decal_material(float2 uv, float3 t, float3 b, float3 n, float fade) {
    DecalMaterial m = gDecalMaterial;
    float4 base_tex = sample_or(m.base_map, m.base_sampler, uv, float4(1.0, 1.0, 1.0, 1.0));
    if ((m.flags & kDecalBaseMapPremultiplied) != 0u) base_tex = float4(base_tex.a > 0.0 ? base_tex.rgb / base_tex.a : float3(0.0, 0.0, 0.0), base_tex.a);
    float4 base = base_tex * m.base_color;
    float alpha = base.a * fade;
    DecalOut o;
    o.albedo = base.rgb;
    o.albedo_alpha = (m.flags & kDecalAlbedo) != 0u ? alpha : 0.0;
    float3 ts = m.normal_map != 0u ? unpack_decal_normal(sample_material(m.normal_map, m.normal_sampler, uv), m.normal_scale) : float3(0.0, 0.0, 1.0);
    o.normal = normalize(t * ts.x + b * ts.y + n * ts.z);
    o.normal_alpha = (m.flags & kDecalNormal) == 0u ? 0.0 : (m.flags & kDecalNormalBlend) != 0u ? alpha * m.normal_blend : fade;
    float4 mask = sample_or(m.mask_map, m.mask_sampler, uv, float4(1.0, 1.0, 1.0, 1.0));
    o.maos = float3(m.metallic * mask.r, m.occlusion * mask.g, m.smoothness * mask.a);
    o.maos_alpha = (m.flags & kDecalMAOS) != 0u ? alpha * m.maos_opacity : 0.0;
    float4 emissive_tex = (m.flags & kDecalEmission) != 0u ? sample_or(m.emission_map, m.emission_sampler, uv, float4(1.0, 1.0, 1.0, 1.0)) : float4(0.0, 0.0, 0.0, 0.0);
    if ((m.flags & kDecalEmissionMapPremultiplied) != 0u) emissive_tex = float4(emissive_tex.a > 0.0 ? emissive_tex.rgb / emissive_tex.a : float3(0.0, 0.0, 0.0), emissive_tex.a);
    o.emission = (m.flags & kDecalEmission) != 0u ? emissive_tex.rgb * m.emission.rgb * alpha : float3(0.0, 0.0, 0.0);
    return o;
}

// source: own, manual 15 "The Decal Projector"
float angle_fade(float3 fade, float3 receiver, float3 back) {
    if (fade.z == 0.0) return 1.0;
    float theta = acos(clamp(dot(receiver, back), -1.0, 1.0));
    float t = saturate((fade.y - theta) * fade.z);
    return t * t * (3.0 - 2.0 * t);
}

// What the lying snow leaves of a decal it lies on (manual 38, "Lying snow"): the receiver's own cover at the point
// source: own, manual 38 "Lying snow"
float snow_leaves(float3 world, float3 receiver) {
    if ((gDecalMaterial.flags & kDecalNoSnow) != 0u || gCamera.snow.x <= 0.0) return 1.0;
    return 1.0 - snow_on(world, receiver, receiver, 1.0).cover;
}

// A projector at the pixel; `inside` is false outside the box or off the decal's rendering layers
struct Projected { float2 uv; float fade; bool inside; };
// source: unity2026-projector, own, manual 15 "The Decal Projector"
Projected project(DecalVOut i, float3 world, float3 receiver) {
    Projected p;
    float3 box = row_transform(i.box0, i.box1, i.box2, world);
    float2 uv = (box.xy + 0.5) * i.uv.xy + i.uv.zw;
    p.uv = float2(uv.x, 1.0 - uv.y);  // v points up on the box and down in the image
    p.fade = i.fade.x * angle_fade(i.fade, receiver, i.back) * snow_leaves(world, receiver);
    bool layers = true;
    if (gPush.layers != 0xFFFFFFFFu) layers = (layers_of(bindless_load(gPush.layers, int3(int2(i.position.xy), 0))) & i.layers) != 0u;
    p.inside = all(abs(box) <= float3(0.5, 0.5, 0.5)) && layers;
    return p;
}

// ---- DBuffer -------------------------------------------------------------------------------------

struct DBufferAlbedo { float4 albedo : SV_Target0; };
struct DBufferAlbedoNormal { float4 albedo : SV_Target0; float4 normal : SV_Target1; };
struct DBufferAll { float4 albedo : SV_Target0; float4 normal : SV_Target1; float4 maos : SV_Target2; };

// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
DBufferAll dbuffer_of(DecalOut d) {
    DBufferAll o;
    o.albedo = float4(d.albedo * d.albedo_alpha, d.albedo_alpha);
    o.normal = float4(d.normal * d.normal_alpha, d.normal_alpha);
    o.maos = float4(d.maos * d.maos_alpha, d.maos_alpha);
    return o;
}

// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
DBufferAll dbuffer_projector(DecalVOut i) {
    float3 world = world_position(i.position.xy, linear_depth_at(i.position.xy));
    float3 receiver = normalize(bindless_load(gPush.normals, int3(int2(i.position.xy), 0)).xyz);
    Projected p = project(i, world, receiver);
    DBufferAll o = dbuffer_of(decal_material(p.uv, i.tangent, i.bitangent, i.back, p.fade));
    if (!p.inside) discard;
    return o;
}
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAlbedo fsDBufferAlbedo(DecalVOut i) { DBufferAll a = dbuffer_projector(i); DBufferAlbedo o; o.albedo = a.albedo; return o; }
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAlbedoNormal fsDBufferAlbedoNormal(DecalVOut i) { DBufferAll a = dbuffer_projector(i); DBufferAlbedoNormal o; o.albedo = a.albedo; o.normal = a.normal; return o; }
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAll fsDBufferAll(DecalVOut i) { return dbuffer_projector(i); }

// ---- decal meshes in both techniques -----------------------------------------------------------

struct DecalMeshVOut {
    float4 position : SV_Position;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float2 uv : TEXCOORD0;
    float view_depth : TEXCOORD1;
};

// View Bias moves the vertex towards the camera in metres, Depth Bias offsets clip depth (negative: nearer)
// source: own, manual 15 "Decal meshes"
[shader("vertex")]
DecalMeshVOut vsDecalMesh(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, uint instance_id : SV_InstanceID) {
    DecalInstance d = decal_at(gPush.instance_base + instance_id);
    DecalMaterial m = gDecalMaterial;
    float3 world = row_transform(d.box_to_world[0], d.box_to_world[1], d.box_to_world[2], position);
    if ((m.flags & kDecalViewBias) != 0u) world += normalize(gCamera.position.xyz - world) * m.view_bias;
    DecalMeshVOut o;
    o.position = mul(gCamera.view_projection, float4(world, 1.0));
    if ((m.flags & kDecalViewBias) == 0u) o.position.z += camera_bias(m.depth_bias, kCameraReversed);
    // the normal through the inverse transpose: the inverse's columns
    float3x3 inv = float3x3(d.world_to_box[0].xyz, d.world_to_box[1].xyz, d.world_to_box[2].xyz);
    o.normal = normalize(mul(transpose(inv), normal));
    float3x3 fwd = float3x3(d.box_to_world[0].xyz, d.box_to_world[1].xyz, d.box_to_world[2].xyz);
    o.tangent = float4(normalize(mul(fwd, tangent.xyz)), tangent.w);
    o.uv = uv0;
    o.view_depth = -mul(gCamera.view, float4(world, 1.0)).z;
    return o;
}

// source: own, manual 15 "Decal meshes"
DecalOut mesh_surface(DecalMeshVOut i) {
    float3 n = normalize(i.normal);
    float3 t = normalize(i.tangent.xyz);
    float3 b = cross(n, t) * i.tangent.w;
    return decal_material(i.uv, t, b, n, snow_leaves(world_position(i.position.xy, i.view_depth), n));
}
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAlbedo fsDBufferMeshAlbedo(DecalMeshVOut i) { DBufferAll a = dbuffer_of(mesh_surface(i)); DBufferAlbedo o; o.albedo = a.albedo; return o; }
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAlbedoNormal fsDBufferMeshAlbedoNormal(DecalMeshVOut i) { DBufferAll a = dbuffer_of(mesh_surface(i)); DBufferAlbedoNormal o; o.albedo = a.albedo; o.normal = a.normal; return o; }
// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")] DBufferAll fsDBufferMeshAll(DecalMeshVOut i) { return dbuffer_of(mesh_surface(i)); }

// The DBuffer decals' emission, added onto the opaques after them (fogged and exposed as the surfaces are)
// source: own, manual 15 "The Decal Renderer Feature"
float3 fogged_emission(float3 emission, float view_depth, float3 world) { return (mix_fog(emission, view_depth, world) - mix_fog(float3(0.0, 0.0, 0.0), view_depth, world)) * gCamera.position.w; }
// source: own, manual 15 "The Decal Renderer Feature"
[shader("fragment")]
float4 fsEmissive(DecalVOut i) : SV_Target0 {
    float depth = linear_depth_at(i.position.xy);
    float3 world = world_position(i.position.xy, depth);
    float3 receiver = normalize(bindless_load(gPush.normals, int3(int2(i.position.xy), 0)).xyz);
    Projected p = project(i, world, receiver);
    float4 o = float4(ldr_display_transform(fogged_emission(decal_material(p.uv, i.tangent, i.bitangent, i.back, p.fade).emission, depth, world)), 0.0);
    if (!p.inside) discard;
    return o;
}
// source: own, manual 15 "The Decal Renderer Feature"
[shader("fragment")]
float4 fsEmissiveMesh(DecalMeshVOut i) : SV_Target0 { return float4(ldr_display_transform(fogged_emission(mesh_surface(i).emission, i.view_depth, world_position(i.position.xy, i.view_depth))), 0.0); }

// ---- Screen Space ---------------------------------------------------------------------------------

// From a pixel's point to its neighbour's one pixel along `way`; at the image's last column or row the other neighbour's, turned round
// source: own, manual 15 "The Decal Renderer Feature"
float3 to_neighbour(float2 pixel, float2 way, float3 world) {
    float side = all(pixel + way < gCamera.viewport.xy) ? 1.0 : -1.0;
    float2 at = pixel + way * side;
    return (world_position(at, linear_depth_at(at)) - world) * side;
}

// Low uses quad neighbours, Medium forward differences and High the closer depth on each axis.
// source: unity2026-decals, turanszki2019, own, manual 15 "The Decal Renderer Feature"
float3 reconstructed_normal(float2 pixel, float3 world) {
    uint quality = gPush.mode & 3u;
    float3 n;
    if (quality == 0u) {
        // the pixel quad's differences by reads: beside an uncovered pixel Metal's validation gives a derivative no value
        float2 side = float2((int(pixel.x) & 1) == 0 ? 1.0 : -1.0, (int(pixel.y) & 1) == 0 ? 1.0 : -1.0);
        n = normalize(cross(to_neighbour(pixel, float2(0.0, side.y), world) * side.y, to_neighbour(pixel, float2(side.x, 0.0), world) * side.x));
    } else if (quality == 1u) {
        n = normalize(cross(to_neighbour(pixel, float2(0.0, 1.0), world), to_neighbour(pixel, float2(1.0, 0.0), world)));
    } else {
        float c = linear_depth_at(pixel);
        float dl = linear_depth_at(pixel - float2(1.0, 0.0)), dr = linear_depth_at(pixel + float2(1.0, 0.0));
        float du = linear_depth_at(pixel - float2(0.0, 1.0)), dd = linear_depth_at(pixel + float2(0.0, 1.0));
        float3 h = abs(dr - c) < abs(dl - c) ? world_position(pixel + float2(1.0, 0.0), dr) - world : world - world_position(pixel - float2(1.0, 0.0), dl);
        float3 v = abs(dd - c) < abs(du - c) ? world_position(pixel + float2(0.0, 1.0), dd) - world : world - world_position(pixel - float2(0.0, 1.0), du);
        n = normalize(cross(v, h));
    }
    // towards the camera (a reconstruction sees the visible side)
    return dot(n, gCamera.position.xyz - world) < 0.0 ? -n : n;
}

// Screen Space variant bits: shadow kernel radius fixed at 0 or 1, reflection probe blending (manual 15)
static const uint kDecalPcf0 = 1u, kDecalPcf1 = 2u, kDecalProbeBlend = 4u;
#define DECAL_KERNEL(V) ((V & kDecalPcf0) != 0u ? 0 : (V & kDecalPcf1) != 0u ? 1 : -1)

// A Screen Space decal lit as its own surface over the receiver, premultiplied, its emission added
// source: own, manual 15 "The Decal Renderer Feature"
float4 screen_space_color<let V : uint>(float2 pixel, float depth, float3 world, float3 receiver, DecalOut d) {
    Surface s;
    s.position = world;
    s.normal = normalize(lerp(receiver, d.normal, d.normal_alpha));
    s.geometric_normal = s.vertex_normal = receiver;
    s.view = normalize(gCamera.position.xyz - world);
    // Without Affect MAOS use a rough dielectric with no occlusion.
    bool maos = (gDecalMaterial.flags & kDecalMAOS) != 0u;
    init_brdf(s, d.albedo, maos ? d.maos.x : 0.0, float3(0.04, 0.04, 0.04), maos ? d.maos.z : 0.0, false);
    specular_aa(s, receiver);
    s.occlusion = maos ? d.maos.y : 1.0;
    s.contact_shadow = 1u;
    uint layers = gPush.layers == 0xFFFFFFFFu ? 0xFFFFFFFFu : layers_of(bindless_load(gPush.layers, int3(int2(pixel), 0)));
#if JAGE_PROFILE_LOW
    // the reduced lighting of Lit's low-profile variants: the main light split from the cluster loop, the record's shadow kernel
    bool have_main_shadow;
    float main_shadow;
    float3 lit = shade_main_light<false, true, DECAL_KERNEL(V)>(s, pixel, depth, layers, true, have_main_shadow, main_shadow);
    lit += shade_additional_lights<true, DECAL_KERNEL(V)>(s, pixel, depth, layers, true, have_main_shadow, main_shadow);
    float3 gi = global_illumination_reduced<true, false, (V & kDecalProbeBlend) != 0u>(s, 0u, pixel, depth, 0u, sample_sh(s.normal));
#else
    float3 lit = shade_clustered(s, pixel, depth, layers);
    float3 gi = global_illumination(s, 0u, pixel, depth, 0u);
#endif
    float3 color = ldr_display_transform(mix_fog((lit + gi) * gCamera.position.w, depth, world));
    // premultiplied: the lit decal over the colour by its albedo alpha, its emission added
    return float4(color * d.albedo_alpha + ldr_display_transform(fogged_emission(d.emission, depth, world)), d.albedo_alpha);
}

// source: unity2026-decals, own, manual 15 "The Decal Renderer Feature"
[shader("fragment")]
float4 fsScreenSpace<let V : uint>(DecalVOut i) : SV_Target0 {
    float2 pixel = i.position.xy;
    float depth = linear_depth_at(pixel);
    float3 world = world_position(pixel, depth);
    float3 receiver = reconstructed_normal(pixel, world);
    Projected p = project(i, world, receiver);
    DecalOut d = decal_material(p.uv, i.tangent, i.bitangent, i.back, p.fade);
    // the box's pixels outside it end before the lighting, which samples at explicit levels only
    if (!p.inside) discard;
    return screen_space_color<V>(pixel, depth, world, receiver, d);
}

// A decal mesh in Screen Space over the receiver, depth-tested with its bias
// source: own, manual 15 "Decal meshes"
[shader("fragment")]
float4 fsScreenSpaceMesh<let V : uint>(DecalMeshVOut i) : SV_Target0 {
    float2 pixel = i.position.xy;
    float depth = linear_depth_at(pixel);
    float3 world = world_position(pixel, depth);
    return screen_space_color<V>(pixel, depth, world, reconstructed_normal(pixel, world), mesh_surface(i));
}
