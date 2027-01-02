// Shader graph runtime (manual 21).
module shadergraph;
__exported import bindless;
__exported import common;
__exported import jage_gi_geometry;
__exported import lighting;
__exported import shadergraph_noise;
import scene_clipmap_lookup;
import derivatives;
import stochastic;
import sample_share;
import skin;
import shore_surf;
import water_under;
#include "camera_depth.slang"
#ifdef JAGE_SNOW
import snow;
#endif
// the relief's own form near the camera; JAGE_RELIEF_FLAT keeps the layers' joins and the patches alone
#if defined(JAGE_TERRAIN_RELIEF) && !defined(JAGE_RELIEF_FLAT)
#define JAGE_RELIEF_FIELD 1
#endif
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
import wet;
#endif
#ifdef JAGE_TERRAIN_RELIEF
import terrain_relief;
#endif
// the prepass, the shadow casters and the clips of the forward pass write no light
#if defined(JAGE_FORWARD_COVERAGE) && !defined(JAGE_NO_LIGHT)
#define JAGE_NO_LIGHT 1
#endif
#include "bindless_ops.slang"
#include "records_ops.slang"
#include "covered_inputs.slang"

// ---- the draw ------------------------------------------------------------------------------------

// The push block of every graph pass: lit.slang's DrawPush (shadow view in ssao); draw_base/stride for gDrawBuffer, graph_instance_base for per-instance overrides.
public struct SGPush { public uint instance_base; public uint ssao; public uint ssao_sampler; public uint pad1; public uint material; public uint depth; public uint opaque; public uint scene_sampler; public uint draw_base; public uint draw_stride; public uint graph_instance_base; public uint samples; };
public ConstantBuffer<SGPush> gPush;
#include "depth_behind.slang"
public static const uint kNoDrawData = 0xFFFFFFFFu;
public static const uint kNoGraphInstanceBase = 0xFFFFFFFFu;
// The buffer of an indirect draw (Renderer::draw_mesh_indirect), as words; a graph reads its instance's element through sg_draw_*.
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordDrawBuffer, 2)] public StructuredBuffer<uint> gDrawBuffer;
#else
public StructuredBuffer<uint> gDrawBuffer;
#endif
// Material property blocks, one float4 per slot; a material's block starts at Material.graph_properties.
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordGraphProperties, 2)] public StructuredBuffer<float4> gGraphProperties;
#define graph_property_at(i) asfloat(record_load4(kRecordGraphProperties, (i) * 16u))
#else
public StructuredBuffer<float4> gGraphProperties;
#define graph_property_at(i) gGraphProperties[i]
#endif

static const float4x4 kIdentity = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
// The draw's and the camera's values, set by sg_begin_draw (module statics: one copy per invocation)
public static float4x4 sg_matrix_object_to_world = kIdentity;
public static float4x4 sg_matrix_world_to_object = kIdentity;
public static float4x4 sg_matrix_prev_object_to_world = kIdentity;
public static float4x4 sg_matrix_world_to_view = kIdentity;
public static float4x4 sg_matrix_view_to_world = kIdentity;
public static float4x4 sg_matrix_view_to_clip = kIdentity;
public static float4x4 sg_matrix_clip_to_view = kIdentity;
public static float4x4 sg_matrix_world_to_clip = kIdentity;
public static float4x4 sg_matrix_clip_to_world = kIdentity;
public static float3 sg_camera_position = float3(0, 0, 0);           // the camera's position in World space
public static float3 sg_absolute_camera_position = float3(0, 0, 0);  // in Absolute World space
public static float3 sg_render_origin = float3(0, 0, 0);             // World space is relative to it, Absolute World adds it
public static float4 sg_screen_params = float4(1, 1, 2, 2);        // width, height, 1 + 1 / width, 1 + 1 / height
public static float4 sg_projection_params = float4(1, 0.1, 1000, 0.001);  // 1 (JAGE's projection is not flipped), near, far, 1 / far
public static float4 sg_depth_params = float4(0, 0, 0, 0);       // graph depth runs near to far: 1 - far / near, far / near, x / far, y / far
public static float4 sg_ortho_params = float4(0, 0, 0, 0);    // orthographic width, height, unused, 1 when orthographic
public static float4 sg_time_parameters = float4(0, 0, 0, 0);      // t, sin t, cos t
public static float4 sg_time = float4(0, 0, 0, 0);                // t / 20, t, 2t, 3t
public static float4 sg_sin_time = float4(0, 0, 0, 0);
public static float4 sg_cos_time = float4(0, 0, 0, 0);
public static float4 sg_delta_time = float4(0, 0, 0, 0);      // dt, 1 / dt, smooth dt, 1 / smooth dt
public static float4 sg_fog_color = float4(0, 0, 0, 0);
public static uint sg_stereo_eye = 0;
public static float4 sg_world_transform_params = float4(0, 0, 0, 1);  // w: -1 for a mirrored (odd negative scale) transform
public static uint sg_ambient = 0u;
public static uint sg_instance = 0;      // the draw's instance record
public static uint sg_draw_element = 0;  // vertex stage: this instance's element in the draw's buffer
public static float sg_vertex_normal_w = 1.0;  // vertex stage: the fourth component of a mesh's normal (1 where it has three)

// The instance record of a vertex: one per instance, or the draw's one record when its instances come from the draw's buffer.
// source: own, manual 21 "Graph runtime inputs"
public uint sg_draw_record(uint instance_id) {
    if (gPush.draw_base == kNoDrawData) return gPush.instance_base + instance_id;
    sg_draw_element = gPush.draw_base + instance_id;
    return gPush.instance_base;
}
// Word `word` of this instance's element in an indirect draw's buffer (vertex stage), as bits, a float or a vector; 0 outside it.
// source: own, manual 21 "Graph runtime inputs"
public bool sg_draw_has_data() { return gPush.draw_base != kNoDrawData; }
// source: own, manual 21 "Graph runtime inputs"
public uint sg_draw_uint(uint word) {
    // outside a draw with data or past the element the read goes to word 0, which every bound buffer has, and answers 0
    bool inside = gPush.draw_base != kNoDrawData && word < gPush.draw_stride;
    uint value = draw_word(gDrawBuffer, inside ? sg_draw_element * gPush.draw_stride + word : 0u);
    return inside ? value : 0u;
}
// source: own, manual 21 "Graph runtime inputs"
public float sg_draw_float(uint word) { return asfloat(sg_draw_uint(word)); }
// source: own, manual 21 "Graph runtime inputs"
public float2 sg_draw_float2(uint word) { return float2(sg_draw_float(word), sg_draw_float(word + 1u)); }
// source: own, manual 21 "Graph runtime inputs"
public float3 sg_draw_float3(uint word) { return float3(sg_draw_float(word), sg_draw_float(word + 1u), sg_draw_float(word + 2u)); }
// source: own, manual 21 "Graph runtime inputs"
public float4 sg_draw_float4(uint word) { return float4(sg_draw_float(word), sg_draw_float(word + 1u), sg_draw_float(word + 2u), sg_draw_float(word + 3u)); }
public static uint sg_material = 0;      // the draw's material record
public static uint sg_block_base = 0;    // first float4 slot of this instance's property block in gGraphProperties
public static float3 sg_fragment_position = float3(0, 0, 0);  // the fragment's world position and interpolated normal (set by sg_surface_inputs)
public static float3 sg_fragment_normal = float3(0, 0, 0);
IF_COVERED(static float3 sg_fragment_covered = float3(0, 0, 0);)  // the same position inside the covered part, for the lookups of light and shadow
static float4 sg_kept_shadow = float4(0, 0, 0, 0);  // the main light's shadow sg_light_translucency read: value, entry, unused, 3 when set (Surface.shadow_at)
static float3 sg_kept_plane = float3(0, 0, 0);
public static float2 sg_fragment_pixel = float2(0, 0);  // the fragment's raster position, origin top left (set by sg_surface_inputs)
static float sg_fragment_depth = 0.0;
public static uint sg_terrain_draw_flags = 0;    // terrain domain: material flags without reading gMaterials
public static uint sg_terrain_draw_layers = 1;   // terrain domain: rendering layers without reading gInstances
public static uint sg_vegetation = 0u;  // vegetation domain: no instance record; its class's contact shadow flag in sg_contact
public static uint sg_contact = 1u;
// The draw's buffer word i, unclamped: the caller clamps (manual 08, robust buffer access off)
// source: own, manual 21 "Graph runtime inputs"
public uint sg_draw_word(uint i) { return draw_word(gDrawBuffer, i); }

#ifdef JAGE_IMPOSTOR_CAPTURE
// source: own, manual 15 "Impostors"
public bool sg_impostor_capture() { return true; }
public static float sg_capture_trans_value = 0.0;
public static float4 sg_capture_trans_args0 = float4(0.0, 0.0, 0.0, 0.0);
public static float2 sg_capture_trans_args1 = float2(0.0, 0.0);
public static float4 sg_capture_terrain_args = float4(0.0, 0.0, 0.0, 0.0);
public static float sg_capture_terrain_called = 0.0;
public static uint sg_capture_flags = 0u;
public static float sg_capture_sky_value = 0.0;
public static float3 sg_capture_sky_normal = float3(0.0, 0.0, 0.0);
// source: own, manual 15 "Impostors"
public void sg_capture_reset() {
    sg_capture_trans_args0 = float4(0.0, 0.0, 0.0, 0.0);
    sg_capture_trans_args1 = float2(0.0, 0.0);
    sg_capture_terrain_args = float4(0.0, 0.0, 0.0, 0.0);
    sg_capture_terrain_called = 0.0;
    sg_capture_flags = 0u;
    sg_capture_sky_normal = float3(0.0, 0.0, 0.0);
}
float3 sg_capture_sky(float3 normalWS) {  // source: own, manual 15 "Impostors"
    sg_capture_sky_normal += normalWS;
    return float3(sg_capture_sky_value, sg_capture_sky_value, sg_capture_sky_value);
}
// The indirect light the graph adds on its own, packed whole for one 32-bit channel: its colour as three square roots of a quarter, negative when it arrives from behind the normal
float sg_capture_sky_packed(float3 share, float3 n) {  // source: own, manual 15 "Impostors"
    float3 code = round(sqrt(saturate(share * 0.25)) * 255.0);
    float packed = code.x + 256.0 * code.y + 65536.0 * code.z;
    return dot(sg_capture_sky_normal, n) < 0.0 ? -packed : packed;
}
#else
// source: own, manual 15 "Impostors"
public bool sg_impostor_capture() { return false; }
#endif

public struct SGTerrainSurface {
    public float3 albedo;
    public float3 normal_ws;
    public float3 normal_ts;
    public float3 height_normal;
    public float specular;
    public float smoothness;
    public float metallic;
    public float2 planar_uv;
    public float far_blend;
    public float specular_off;
    public float occlusion;
};
public static SGTerrainSurface sg_terrain = (SGTerrainSurface)0;

// source: unity2022, own, manual 21 "Graph runtime inputs"
public void sg_begin_camera() {
    sg_matrix_world_to_view = gCamera.view;
    bool rev = kCameraReversed && gCamera.reflections_glass.w == 0u;
    sg_matrix_view_to_clip = camera_graph_projection(gCamera.projection, rev);
    sg_matrix_world_to_clip = camera_graph_projection(gCamera.view_projection, rev);
    sg_matrix_view_to_world = inverse_affine(gCamera.view);
    sg_matrix_clip_to_view = inverse4(sg_matrix_view_to_clip);
    sg_matrix_clip_to_world = inverse4(sg_matrix_world_to_clip);
    sg_camera_position = gCamera.position.xyz;
    sg_absolute_camera_position = gCamera.position.xyz + gCamera.world_origin.xyz;
    sg_render_origin = gCamera.world_origin.xyz;
    float w = gCamera.viewport.x, h = gCamera.viewport.y, n = gCamera.viewport.z, f = gCamera.viewport.w;
    sg_screen_params = float4(w, h, 1.0 + 1.0 / w, 1.0 + 1.0 / h);
    sg_projection_params = float4(1.0, n, f, 1.0 / f);
    bool ortho = gCamera.projection[3][3] == 1.0;
    // the z buffer parameters of a depth that is not reversed (Unity Manual, "Built-in shader variables")
    float zx = 1.0 - f / n, zy = f / n;
    sg_depth_params = float4(zx, zy, zx / f, zy / f);
    sg_ortho_params = ortho ? float4(1.0 / gCamera.projection[0][0], 1.0 / gCamera.projection[1][1], 0.0, 1.0) : float4(0, 0, 0, 0);
    sg_time_parameters = float4(gCamera.time.y, gCamera.sin_time.w, gCamera.cos_time.w, 0.0);
    sg_time = gCamera.time;
    sg_sin_time = gCamera.sin_time;
    sg_cos_time = gCamera.cos_time;
    sg_delta_time = gCamera.delta_time;
    sg_fog_color = gCamera.fog_color;
}

#ifndef JAGE_TERRAIN_DOMAIN
// The camera and instance values of a draw (call first in every entry point).
// source: own, manual 21 "Graph runtime inputs"
public void sg_begin_draw(uint instance) {
    sg_instance = instance;
    sg_material = gPush.material;
    Instance inst = instance_at(instance);
    sg_ambient = instance_ambient(instance);
    uint inst_block = asuint(inst.bounds_min.w);
    sg_block_base = (inst_block != 0u && gPush.graph_instance_base != kNoGraphInstanceBase) ? (gPush.graph_instance_base + inst_block - 1u) : material_at(sg_material).graph_properties;
    sg_matrix_object_to_world = inst.world;
    sg_matrix_world_to_object = transpose(inst.world_inverse_transpose);
    sg_matrix_prev_object_to_world = inst.prev_world;
    sg_begin_camera();
    float det = determinant((float3x3)inst.world);
    sg_world_transform_params = float4(0, 0, 0, det < 0.0 ? -1.0 : 1.0);
}
// The last frame's clock and object matrices for a second run of the graph's vertex stage; false where the first run serves:
// in a pass or frame that writes no motion (only the forward pass has a sample count), and where nothing it reads changed.
public bool sg_begin_previous(bool globals_changed) {
    // source: own, manual 21 "Motion of a moving vertex"
    if (gPush.samples == 0u || !any(gCamera.prev_cos_time != float4(0.0, 0.0, 0.0, 0.0))) return false;
    Instance inst = instance_at(sg_instance);
    bool moved = any(inst.prev_world[0] != inst.world[0]) || any(inst.prev_world[1] != inst.world[1]) || any(inst.prev_world[2] != inst.world[2]);
    if (!moved && !globals_changed && all(gCamera.prev_time == gCamera.time) && all(gCamera.prev_sin_time == gCamera.sin_time)) return false;
    sg_time_parameters = float4(gCamera.prev_time.y, gCamera.prev_sin_time.w, gCamera.prev_cos_time.w, 0.0);
    sg_time = gCamera.prev_time;
    sg_sin_time = gCamera.prev_sin_time;
    sg_cos_time = gCamera.prev_cos_time;
    float det = determinant((float3x3)inst.prev_world);
    if (moved && abs(det) > 1e-18) {  // an object scaled to nothing has no way back into its space: it keeps this frame's
        sg_matrix_object_to_world = inst.prev_world;
        sg_matrix_world_to_object = inverse4(inst.prev_world);
        sg_world_transform_params = float4(0, 0, 0, det < 0.0 ? -1.0 : 1.0);
    }
    return true;
}
// Where the last frame drew an object space position of this instance.
// source: own, manual 21 "Motion of a moving vertex"
public float4 sg_previous_clip(float3 position) { return mul(gCamera.prev_view_projection, mul(instance_at(sg_instance).prev_world, float4(position, 1.0))); }
#endif

#ifndef JAGE_TERRAIN_DOMAIN
// Vegetation-domain draw setup: the plant's object matrices, the material block, no instance record.
// source: own, manual 21 "Vegetation domain and `VegetationInstance`"
public void sg_begin_vegetation_draw(float4x4 object_to_world, float4x4 world_to_object, uint contact) {
    sg_vegetation = 1u;
    sg_contact = contact;
    sg_instance = 0u;
    sg_material = gPush.material;
    sg_block_base = material_at(sg_material).graph_properties;
    sg_matrix_object_to_world = object_to_world;
    sg_matrix_world_to_object = world_to_object;
    sg_matrix_prev_object_to_world = object_to_world;
    sg_begin_camera();
    sg_world_transform_params = float4(0, 0, 0, 1.0);
}
// The draw's instance record; the vegetation domain's stand-in: no fade, default flags, rendering layer 1
// source: own, manual 21 "Vegetation domain and `VegetationInstance`"
Instance sg_draw_instance(uint instance) {
    if (sg_vegetation != 0u) {
        Instance v = (Instance)0;
        v.layers = 1u;
        return v;
    }
    return instance_at(instance);
}
static uint4 sg_flat_instance;
// The record in a fragment stage; FLAT: the words that SGFlatVaryings carries
Instance sg_stage_instance<let FLAT : bool>(uint instance) {  // source: own, manual 21 "A Lit graph with one colour"
    if (!FLAT) return sg_draw_instance(instance);
    Instance v = (Instance)0;
    v.flags = sg_flat_instance.x;
    v.layers = sg_flat_instance.y;
    v.ambient = sg_flat_instance.z;
    v.lod_fade = asfloat(sg_flat_instance.w);
    return v;
}
#endif

// Terrain-domain draw setup: initializes camera and material block without reading gInstances or gMaterials.
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
public void sg_begin_terrain_draw(uint material_index, uint graph_properties_slot, uint material_flags, uint rendering_layers) {
    sg_material = material_index;
    sg_block_base = graph_properties_slot;
    sg_terrain_draw_flags = material_flags;
    sg_terrain_draw_layers = rendering_layers;
    float3 ro = gCamera.world_origin.xyz;
    sg_matrix_object_to_world = float4x4(1, 0, 0, -ro.x, 0, 1, 0, -ro.y, 0, 0, 1, -ro.z, 0, 0, 0, 1);
    sg_matrix_world_to_object = float4x4(1, 0, 0, ro.x, 0, 1, 0, ro.y, 0, 0, 1, ro.z, 0, 0, 0, 1);
    sg_matrix_prev_object_to_world = sg_matrix_object_to_world;
    sg_begin_camera();
    sg_world_transform_params = float4(0, 0, 0, 1.0);
}

// Of a turn and a shift alone; a matrix that scales takes inverse4
// Rigid inverse by transposition and translation (source: own, manual 21 "Graph arithmetic")
float4x4 inverse_affine(float4x4 m) {
    float3x3 r = transpose((float3x3)m);
    float3 t = -mul(r, float3(m[0][3], m[1][3], m[2][3]));
    return float4x4(float4(r[0], t.x), float4(r[1], t.y), float4(r[2], t.z), float4(0, 0, 0, 1));
}
// adjugate over the determinant via Laplace expansion (Eberly, Geometric Tools 2008)
// source: eberly2007
float4x4 inverse4(float4x4 m) {
    float u0 = m[0][0] * m[1][1] - m[0][1] * m[1][0];
    float u1 = m[0][0] * m[1][2] - m[0][2] * m[1][0];
    float u2 = m[0][0] * m[1][3] - m[0][3] * m[1][0];
    float u3 = m[0][1] * m[1][2] - m[0][2] * m[1][1];
    float u4 = m[0][1] * m[1][3] - m[0][3] * m[1][1];
    float u5 = m[0][2] * m[1][3] - m[0][3] * m[1][2];
    float l0 = m[2][0] * m[3][1] - m[2][1] * m[3][0];
    float l1 = m[2][0] * m[3][2] - m[2][2] * m[3][0];
    float l2 = m[2][0] * m[3][3] - m[2][3] * m[3][0];
    float l3 = m[2][1] * m[3][2] - m[2][2] * m[3][1];
    float l4 = m[2][1] * m[3][3] - m[2][3] * m[3][1];
    float l5 = m[2][2] * m[3][3] - m[2][3] * m[3][2];
    float det = u0 * l5 - u1 * l4 + u2 * l3 + u3 * l2 - u4 * l1 + u5 * l0;
    float4x4 adj = float4x4(
        m[1][1] * l5 - m[1][2] * l4 + m[1][3] * l3, -m[0][1] * l5 + m[0][2] * l4 - m[0][3] * l3, m[3][1] * u5 - m[3][2] * u4 + m[3][3] * u3, -m[2][1] * u5 + m[2][2] * u4 - m[2][3] * u3,
        -m[1][0] * l5 + m[1][2] * l2 - m[1][3] * l1, m[0][0] * l5 - m[0][2] * l2 + m[0][3] * l1, -m[3][0] * u5 + m[3][2] * u2 - m[3][3] * u1, m[2][0] * u5 - m[2][2] * u2 + m[2][3] * u1,
        m[1][0] * l4 - m[1][1] * l2 + m[1][3] * l0, -m[0][0] * l4 + m[0][1] * l2 - m[0][3] * l0, m[3][0] * u4 - m[3][1] * u2 + m[3][3] * u0, -m[2][0] * u4 + m[2][1] * u2 - m[2][3] * u0,
        -m[1][0] * l3 + m[1][1] * l1 - m[1][2] * l0, m[0][0] * l3 - m[0][1] * l1 + m[0][2] * l0, -m[3][0] * u3 + m[3][1] * u1 - m[3][2] * u0, m[2][0] * u3 - m[2][1] * u1 + m[2][2] * u0);
    return adj * (1.0 / det);
}

// ---- the material property block ----------------------------------------------------------------

// Draw-uniform material block (texture handles, samplers, flags, texel sizes, global indices) and per-instance block (values, tiling).
// source: own, manual 21 "Change a property for one renderer"
public uint sg_material_block() {
#ifdef JAGE_TERRAIN_DOMAIN
    return sg_block_base;
#else
    return material_at(sg_material).graph_properties;
#endif
}
// source: own, manual 21 "Change a property for one renderer"
public float4 sg_material_slot(uint slot) { return graph_property_at(sg_material_block() + slot); }
// source: own, manual 21 "Change a property for one renderer"
public uint sg_material_slot_uint(uint slot) { return asuint(graph_property_at(sg_material_block() + slot).x); }
// source: own, manual 21 "Change a property for one renderer"
public uint sg_block() { return sg_block_base; }
// source: own, manual 21 "Change a property for one renderer"
public float4 sg_slot(uint slot) { return graph_property_at(sg_block() + slot); }
// source: own, manual 21 "Change a property for one renderer"
public uint sg_slot_uint(uint slot) { return asuint(graph_property_at(sg_block() + slot).x); }
// source: own, manual 21 "Change a property for one renderer"
public uint sg_slot_uint_y(uint slot) { return asuint(graph_property_at(sg_block() + slot).y); }
// source: own, manual 21 "Change a property for one renderer"
public float4x4 sg_slot_matrix(uint slot) { return float4x4(sg_slot(slot), sg_slot(slot + 1), sg_slot(slot + 2), sg_slot(slot + 3)); }
// source: own, manual 21 "Change a property for one renderer"
public float3x3 sg_slot_matrix3(uint slot) { return float3x3(sg_slot(slot).xyz, sg_slot(slot + 1).xyz, sg_slot(slot + 2).xyz); }
// source: own, manual 21 "Change a property for one renderer"
public float2x2 sg_slot_matrix2(uint slot) { float4 v = sg_slot(slot); return float2x2(v.xy, v.zw); }

// ---- textures and samplers: handles are bindless indices ---------------------------------

public struct SGSamplerState {
    public uint sampler;
};
// source: own, manual 21 "Textures"
public SGSamplerState sg_sampler_state(uint sampler) {
    SGSamplerState s = { sampler };
    return s;
}
// texture slots read no sampler word: a Sampler State's names its (texture, twin) list, ended by 0 (manual 07, "Texture slots")
// source: own, manual 07 "Texture slots"
public uint sg_paired(uint texture, uint s) {
#if JAGE_BINDLESS_SLOTS
    if ((s & 0x80000000u) == 0u || s == 0xFFFFFFFFu) return texture;
    uint at = s & 0x7FFFFFFFu;
    for (uint i = 0u; i < 16u; ++i) {
        uint w = at + 2u * i;
        uint t = asuint(graph_property_at(w >> 2u))[w & 3u];
        if (t == 0u) break;
        if (t == texture) return asuint(graph_property_at((w + 1u) >> 2u))[(w + 1u) & 3u];
    }
#endif
    return texture;
}
// The camera's texture bias (manual 15) on every read without an explicit level; none in the shadow stage
static bool sg_unbiased = false;
public void sg_begin_shadow() { sg_unbiased = true; }  // source: own, manual 15 "Mip bias"
public float sg_lod_bias() { return sg_unbiased ? 0.0 : gCamera.texture_lod.x; }  // source: own, manual 15 "Mip bias"
public float2 sg_gradient(float2 d) { return sg_unbiased ? d : material_gradient(d); }  // source: own, manual 15 "Mip bias"
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d(uint texture, uint s, float2 uv) {
    return sample_bindless_bias(sg_paired(texture, s), s, uv, sg_lod_bias());
}
// the reads of a node that leaves the camera's bias out
public float4 sg_sample_texture2d_plain(uint texture, uint s, float2 uv) { return sample_bindless(sg_paired(texture, s), s, uv); }  // source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_plain_bias(uint texture, uint s, float2 uv, float bias) { return sample_bindless_bias(sg_paired(texture, s), s, uv, bias); }  // source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_plain_grad(uint texture, uint s, float2 uv, float2 dpdx, float2 dpdy) { return sample_bindless_grad(sg_paired(texture, s), s, uv, dpdx, dpdy); }  // source: own, manual 15 "Mip bias"
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_lod(uint texture, uint s, float2 uv, float lod) {
    return sample_bindless_level(sg_paired(texture, s), s, uv, lod);
}
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_bias(uint texture, uint s, float2 uv, float bias) {
    return sample_bindless_bias(sg_paired(texture, s), s, uv, bias + sg_lod_bias());
}
// source: own, manual 15 "Mip bias"
public float4 sg_sample_texture2d_grad(uint texture, uint s, float2 uv, float2 dpdx, float2 dpdy) {
    return bindless_sample_grad(sg_paired(texture, s), s, uv, sg_gradient(dpdx), sg_gradient(dpdy));
}
// The Stochastic Sample node (manual 21): the texture through Voronoi cells (manual 15, "Stochastic sampling") around `mean` or, with
// mean.w below 0, around the texture's last level, where a texture of one level has none and mixes plainly; normals turned with their cells
float4 sg_stochastic_read(uint texture, uint s, StochasticCell at, StochasticCells c) {
    // source: own, manual 21 "Stochastic Sample"
    float2 one = float2(1.0, 1.0);
    return bindless_sample_grad(sg_paired(texture, s), s, stochastic_uv(at, one), stochastic_grad(at, c.dx, one), stochastic_grad(at, c.dy, one));
}
// The lean of a normal map's mean: with mean.w below 0 of its last level, unless that is the one level of a texture that varies
// source: own, manual 21 "Stochastic Sample"
float2 sg_stochastic_lean(uint texture, uint s, float4 mean) {
    if (mean.w < 0.0) {
        uint t = sg_paired(texture, s);
        mean = sample_bindless_level(t, s, float2(0.5, 0.5), 16.0);
        if (all(mean == sample_bindless_level(t, s, float2(0.5, 0.5), 0.0)) && any(mean != sample_bindless_level(t, s, float2(0.19, 0.71), 16.0))) return float2(0.0, 0.0);
    }
    return stochastic_mean_lean(sg_unpack_normal(mean));
}
// source: own, manual 21 "Stochastic Sample"
public float4 sg_stochastic_sample(uint texture, uint s, float2 uv, uint mode, float band, float jitter, float scale, float4 mean, bool normal) {
    StochasticParams p;
    p.mode = mode; p.band = saturate(band); p.jitter = clamp(jitter, 0.0, 0.85); p.scale = max(scale, 1e-3);
    StochasticCells c = stochastic_cells(uv, sg_gradient(fine_ddx(uv)), sg_gradient(fine_ddy(uv)), p);
    float4 a = sg_stochastic_read(texture, s, c.a, c);
    float4 b = a, e = a;
    if (c.count > 1u) b = sg_stochastic_read(texture, s, c.b, c);
    if (c.count > 2u) e = sg_stochastic_read(texture, s, c.c, c);
    if (normal) {
        float2 lean = sg_stochastic_lean(texture, s, mean);
        return float4(stochastic_normals(stochastic_upright(sg_unpack_normal(a), lean), stochastic_upright(sg_unpack_normal(b), lean), stochastic_upright(sg_unpack_normal(e), lean), c), 1.0);
    }
    if (mean.w < 0.0) {
        mean = sample_bindless_level(sg_paired(texture, s), s, float2(0.5, 0.5), 16.0);
        if (all(mean == sample_bindless_level(sg_paired(texture, s), s, float2(0.5, 0.5), 0.0))) return max(stochastic_mix(a, b, e, c), 0.0);
    }
    return max(stochastic_blend(a, b, e, c, mean), 0.0);
}
// source: own, manual 21 "Textures"
public float4 sg_load_texture2d_lod(uint texture, uint2 pixel, uint lod) {
    return bindless_load(texture, int3(int2(pixel), int(lod)));
}
// source: own, manual 21 "Textures"
public float4 sg_load_texture2d(uint texture, uint2 pixel) {
    return sg_load_texture2d_lod(texture, pixel, 0u);
}
// source: own, manual 21 "Textures"
public float sg_texture2d_level_of_detail(uint texture, uint s, float2 uv) {
    return bindless_lod(sg_paired(texture, s), s, uv) + sg_lod_bias();
}
// source: own, manual 21 "Textures"
public float4 sg_gather_texture2d(uint texture, uint s, float2 uv) {
    return bindless_gather(sg_paired(texture, s), s, uv);
}
// source: own, manual 21 "Textures"
public float4 sg_gather_red_texture2d(uint texture, uint s, float2 uv) {
    return bindless_gather_red(sg_paired(texture, s), s, uv);
}
// source: own, manual 21 "Textures"
public float4 sg_gather_green_texture2d(uint texture, uint s, float2 uv) {
    return bindless_gather_green(sg_paired(texture, s), s, uv);
}
// source: own, manual 21 "Textures"
public float4 sg_gather_blue_texture2d(uint texture, uint s, float2 uv) {
    return bindless_gather_blue(sg_paired(texture, s), s, uv);
}
// source: own, manual 21 "Textures"
public float4 sg_gather_alpha_texture2d(uint texture, uint s, float2 uv) {
    return bindless_gather_alpha(sg_paired(texture, s), s, uv);
}
// source: own, manual 21 "Textures"
public float4 sg_sample_texture_cube(uint texture, uint s, float3 dir) {
    return bindless_cube_sample_bias(sg_paired(texture, s), s, dir, sg_lod_bias());
}
// source: own, manual 21 "Textures"
public float4 sg_sample_texture_cube_lod(uint texture, uint s, float3 dir, float lod) {
    return bindless_cube_sample_level(sg_paired(texture, s), s, dir, lod);
}
// source: own, manual 21 "Textures"
public float4 sg_sample_texture_cube_bias(uint texture, uint s, float3 dir, float bias) {
    return bindless_cube_sample_bias(sg_paired(texture, s), s, dir, bias + sg_lod_bias());
}

public static const uint kSGTexturePremultiplied = 1u;

// A sampled 2D texel as straight colour: a premultiplied one (a render texture) divided by its filtered alpha
// Divide premultiplied RGB by alpha (source: own, manual 21 "Textures")
public float4 sg_straight(float4 texel, uint flags) {
    if ((flags & kSGTexturePremultiplied) == 0u) return texel;
    return float4(texel.a > 0.0 ? texel.rgb / texel.a : float3(0.0, 0.0, 0.0), texel.a);
}

public struct SGTexture2D {
    public uint handle;
    public uint sampler;
    public uint flags;
    public float4 texel_size;
    public float4 tiling_offset;
    public float4 hdr_decode;
    // source: own, manual 21 "Textures"
    public float4 sample(SGSamplerState s, float2 uv) {
        return sg_straight(sample_bindless_bias(sg_paired(handle, s.sampler), s.sampler, uv, sg_lod_bias()), flags);
    }
    // source: own, manual 21 "Textures"
    public float4 sample_level(SGSamplerState s, float2 uv, float lod) {
        return sg_straight(sample_bindless_level(sg_paired(handle, s.sampler), s.sampler, uv, lod), flags);
    }
    // source: own, manual 21 "Textures"
    public float4 sample_bias(SGSamplerState s, float2 uv, float bias) {
        return sg_straight(sample_bindless_bias(sg_paired(handle, s.sampler), s.sampler, uv, bias + sg_lod_bias()), flags);
    }
    // source: own, manual 21 "Textures"
    public float4 sample_grad(SGSamplerState s, float2 uv, float2 dpdx, float2 dpdy) {
        return sg_straight(bindless_sample_grad(sg_paired(handle, s.sampler), s.sampler, uv, sg_gradient(dpdx), sg_gradient(dpdy)), flags);
    }
    // the texture's tiling (xy) and offset (zw)
    // Scale and offset UV (source: own, manual 21 "Textures")
    public float2 transformed_uv(float2 uv) {
        return uv * tiling_offset.xy + tiling_offset.zw;
    }
    // xy the texel, z the mip
    // source: own, manual 21 "Textures"
    public float4 load(int3 pixel) {
        return sg_straight(bindless_load(handle, pixel), flags);
    }
    // source: own, manual 21 "Textures"
    public float level_of_detail(SGSamplerState s, float2 uv) {
        return bindless_lod(sg_paired(handle, s.sampler), s.sampler, uv) + sg_lod_bias();
    }
    // source: own, manual 21 "Textures"
    public float4 gather(SGSamplerState s, float2 uv) {
        return bindless_gather(sg_paired(handle, s.sampler), s.sampler, uv);
    }
    // source: own, manual 21 "Textures"
    public float4 gather_red(SGSamplerState s, float2 uv) {
        return bindless_gather_red(sg_paired(handle, s.sampler), s.sampler, uv);
    }
    // source: own, manual 21 "Textures"
    public float4 gather_green(SGSamplerState s, float2 uv) {
        return bindless_gather_green(sg_paired(handle, s.sampler), s.sampler, uv);
    }
    // source: own, manual 21 "Textures"
    public float4 gather_blue(SGSamplerState s, float2 uv) {
        return bindless_gather_blue(sg_paired(handle, s.sampler), s.sampler, uv);
    }
    // source: own, manual 21 "Textures"
    public float4 gather_alpha(SGSamplerState s, float2 uv) {
        return bindless_gather_alpha(sg_paired(handle, s.sampler), s.sampler, uv);
    }
};
// source: own, manual 21 "Textures"
public SGTexture2D sg_texture2d(uint handle, uint sampler, float4 texel_size, float4 tiling_offset, float4 hdr_decode, uint flags = 0u) {
    SGTexture2D t = { handle, sampler, flags, texel_size, tiling_offset, hdr_decode };
    return t;
}
// the legacy sampling calls read the texture's own sampler; the lod and bias ride in w
// source: own, manual 21 "Textures"
public float4 sg_tex2d(SGTexture2D t, float2 uv) {
    return t.sample(sg_sampler_state(t.sampler), uv);
}
// source: own, manual 21 "Textures"
public float4 sg_tex2d_lod(SGTexture2D t, float4 uv0l) {
    return t.sample_level(sg_sampler_state(t.sampler), uv0l.xy, uv0l.w);
}
// source: own, manual 21 "Textures"
public float4 sg_tex2d_bias(SGTexture2D t, float4 uv0b) {
    return t.sample_bias(sg_sampler_state(t.sampler), uv0b.xy, uv0b.w);
}

public struct SGTextureCube {
    public uint handle;
    public uint sampler;
    public float4 hdr_decode;
    // source: own, manual 21 "Textures"
    public float4 sample(SGSamplerState s, float3 dir) {
        return bindless_cube_sample_bias(sg_paired(handle, s.sampler), s.sampler, dir, sg_lod_bias());
    }
    // source: own, manual 21 "Textures"
    public float4 sample_level(SGSamplerState s, float3 dir, float lod) {
        return bindless_cube_sample_level(sg_paired(handle, s.sampler), s.sampler, dir, lod);
    }
    // source: own, manual 21 "Textures"
    public float4 sample_bias(SGSamplerState s, float3 dir, float bias) {
        return bindless_cube_sample_bias(sg_paired(handle, s.sampler), s.sampler, dir, bias + sg_lod_bias());
    }
};
// cube, array and 3D properties carry no HDR decode vector: their samples stay as stored
// source: own, manual 21 "Textures"
public SGTextureCube sg_texture_cube(uint handle, uint sampler) {
    SGTextureCube t = { handle, sampler, float4(0, 0, 0, 0) };
    return t;
}

// ---- transforms --------------------------------------------------------------------------

// source: own, manual 21 "Master stack"
public float4x4 sg_object_to_world_matrix() { return sg_matrix_object_to_world; }
// source: own, manual 21 "Master stack"
public float4x4 sg_world_to_object_matrix() { return sg_matrix_world_to_object; }
// source: own, manual 21 "Master stack"
public float4x4 sg_world_to_view_matrix() { return sg_matrix_world_to_view; }
// source: own, manual 21 "Master stack"
public float4x4 sg_view_to_world_matrix() { return sg_matrix_view_to_world; }
// source: own, manual 21 "Master stack"
public float4x4 sg_world_to_clip_matrix() { return sg_matrix_world_to_clip; }
// source: own, manual 21 "Master stack"
public float4x4 sg_view_to_clip_matrix() { return sg_matrix_view_to_clip; }
// sg_begin_draw stores +1 or -1 (mirrored) in w
// source: own, manual 21 "Master stack"
public float sg_odd_negative_scale() {
    return sg_world_transform_params.w;
}
// source: own, manual 21 "Choose the right world space"
public float3 sg_absolute_world_position(float3 positionRWS) { return positionRWS + sg_render_origin; }
// source: own, manual 21 "Choose the right world space"
public float3 sg_camera_relative_world_position(float3 positionWS) { return positionWS - sg_render_origin; }
// source: own, manual 21 "Choose the right world space"
public float3 sg_current_view_position() { return sg_camera_position; }
// the view looks down its -z axis: the third row of the world to view rotation, negated
// source: own, manual 21 "Choose the right world space"
public float3 sg_view_forward() {
    return -sg_matrix_world_to_view[2].xyz;
}
// source: own, manual 21 "Choose the right world space"
public bool sg_is_perspective() { return sg_ortho_params.w == 0.0; }

// positions
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_object_to_world(float3 p) {
    return mul(sg_matrix_object_to_world, float4(p, 1.0)).xyz;
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_object(float3 p) {
    return mul(sg_matrix_world_to_object, float4(p, 1.0)).xyz;
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_view(float3 p) {
    return mul(sg_matrix_world_to_view, float4(p, 1.0)).xyz;
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_view_to_world(float3 p) {
    return mul(sg_matrix_view_to_world, float4(p, 1.0)).xyz;
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float4 sg_transform_object_to_clip(float3 p) {
    return sg_transform_world_to_clip(sg_transform_object_to_world(p));
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float4 sg_transform_world_to_clip(float3 p) {
    return mul(sg_matrix_world_to_clip, float4(p, 1.0));
}
// Homogeneous position transform (source: own, manual 21 "Graph arithmetic")
public float4 sg_transform_view_to_clip(float3 p) {
    return mul(sg_matrix_view_to_clip, float4(p, 1.0));
}

// directions: the upper 3x3 of the position transform
// Direction times the linear part (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_object_to_world_dir(float3 d, bool doNormalize = true) {
    float3 w = mul((float3x3)sg_matrix_object_to_world, d);
    return doNormalize ? sg_safe_normalize(w) : w;
}
// Direction times the linear part (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_object_dir(float3 d, bool doNormalize = true) {
    float3 o = mul((float3x3)sg_matrix_world_to_object, d);
    return doNormalize ? sg_safe_normalize(o) : o;
}
// Direction times the linear part (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_view_dir(float3 d, bool doNormalize = false) {
    float3 v = mul((float3x3)sg_matrix_world_to_view, d);
    return doNormalize ? sg_safe_normalize(v) : v;
}
// Direction times the linear part (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_view_to_world_dir(float3 d, bool doNormalize = false) {
    float3 w = mul((float3x3)sg_matrix_view_to_world, d);
    return doNormalize ? sg_safe_normalize(w) : w;
}
// Direction times the linear part (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_clip_dir(float3 d, bool doNormalize = false) {
    float3 c = mul((float3x3)sg_matrix_world_to_clip, d);
    return doNormalize ? sg_safe_normalize(c) : c;
}

// normals: the inverse transpose of the position transform, n M^-1 written as a row vector times the inverse
// Inverse transpose for a normal (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_view_normal(float3 n, bool doNormalize = false) {
    float3 v = mul(n, (float3x3)sg_matrix_view_to_world);
    return doNormalize ? sg_safe_normalize(v) : v;
}
// Inverse transpose for a normal (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_view_to_world_normal(float3 n, bool doNormalize = false) {
    float3 w = mul(n, (float3x3)sg_matrix_world_to_view);
    return doNormalize ? sg_safe_normalize(w) : w;
}
// Inverse transpose for a normal (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_object_to_world_normal(float3 n, bool doNormalize = true) {
    float3 w = mul(n, (float3x3)sg_matrix_world_to_object);
    return doNormalize ? sg_safe_normalize(w) : w;
}
// Inverse transpose for a normal (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_object_normal(float3 n, bool doNormalize = true) {
    float3 o = mul(n, (float3x3)sg_matrix_object_to_world);
    return doNormalize ? sg_safe_normalize(o) : o;
}

// tangent frames: rows tangent, bitangent, normal; the bitangent's sign carries the odd negative scale
// Signed cross product for the bitangent (source: own, manual 21 "Graph arithmetic")
public float3x3 sg_tangent_to_world_frame(float3 normal, float3 tangent, float flipSign) {
    float3 bitangent = cross(normal, tangent) * (flipSign * sg_odd_negative_scale());
    return float3x3(tangent, bitangent, normal);
}
// Tangent basis product (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_tangent_to_world(float3 normalTS, float3x3 tangentToWorld, bool doNormalize = false) {
    float3 w = mul(normalTS, tangentToWorld);
    return doNormalize ? sg_safe_normalize(w) : w;
}
// Cramer's rule on the frame F (rows t, b, n): det F = t . (b x n), kept away from zero with its sign
struct SGFrameInverse { float3 ct, cb, cn; float det; };
// Cofactors and signed determinant (source: own, manual 21 "Graph arithmetic")
SGFrameInverse sg_frame_inverse(float3x3 f) {
    SGFrameInverse r;
    r.ct = cross(f[1], f[2]);
    r.cb = cross(f[2], f[0]);
    r.cn = cross(f[0], f[1]);
    float det = dot(f[0], r.ct);
    r.det = det < 0.0 ? min(det, -kSGFloatMin) : max(det, kSGFloatMin);
    return r;
}
// the inverse of sg_transform_world_to_tangent_dir: F x = d solved by Cramer's rule
// Cramer's rule for the tangent basis (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_tangent_to_world_dir(float3 dirTS, float3x3 tangentToWorld, bool doNormalize = false) {
    SGFrameInverse r = sg_frame_inverse(tangentToWorld);
    float3 w = (r.ct * dirTS.x + r.cb * dirTS.y + r.cn * dirTS.z) / r.det;
    return doNormalize ? sg_safe_normalize(w) : w;
}
// the inverse of sg_transform_tangent_to_world (x F = n solved for x), so frames that are not orthonormal round trip
// Cramer's rule for the tangent basis (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_tangent(float3 normalWS, float3x3 tangentToWorld, bool doNormalize = true) {
    SGFrameInverse r = sg_frame_inverse(tangentToWorld);
    float3 ts = float3(dot(r.ct, normalWS), dot(r.cb, normalWS), dot(r.cn, normalWS)) / r.det;
    return doNormalize ? sg_safe_normalize(ts) : ts;
}
// a direction into tangent space: its components along the frame's axes
// Tangent basis product (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_world_to_tangent_dir(float3 dirWS, float3x3 tangentToWorld, bool doNormalize = false) {
    float3 ts = mul(tangentToWorld, dirWS);
    return doNormalize ? sg_safe_normalize(ts) : ts;
}
// Change of normal basis (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_tangent_to_object(float3 dirTS, float3x3 tangentToWorld) {
    return sg_transform_world_to_object_normal(sg_transform_tangent_to_world(dirTS, tangentToWorld));
}
// Change of normal basis (source: own, manual 21 "Graph arithmetic")
public float3 sg_transform_object_to_tangent(float3 dirOS, float3x3 tangentToWorld) {
    return sg_transform_world_to_tangent(sg_transform_object_to_world_normal(dirOS), tangentToWorld);
}

// towards the camera; an orthographic camera's rays are parallel, against its forward axis
// Parallel or converging view rays (source: own, manual 21 "Graph arithmetic")
public float3 sg_world_view_dir(float3 positionWS) {
    return sg_is_perspective() ? sg_camera_position - positionWS : -sg_view_forward();
}
// Vector normalization (source: own, manual 21 "Graph arithmetic")
public float3 sg_world_view_dir_normalized(float3 positionWS) {
    return normalize(sg_world_view_dir(positionWS));
}
// 2^-126 keeps a zero vector at zero
// Vector normalization (source: own, manual 21 "Graph arithmetic")
public float3 sg_safe_normalize(float3 v) {
    return v / sqrt(max(kSGFloatMin, dot(v, v)));
}
// Vector normalization (source: own, manual 21 "Graph arithmetic")
public float2 sg_safe_normalize(float2 v) {
    return v / sqrt(max(kSGFloatMin, dot(v, v)));
}
// Vector normalization (source: own, manual 21 "Graph arithmetic")
public float3 sg_normalize_per_pixel(float3 n) {
    return normalize(n);
}

// screen positions run y up (uv starts at the bottom); device depth is 0 at the near plane
// Scale and bias between clip and screen (source: own, manual 21 "Graph arithmetic")
public float4 sg_screen_position(float4 pos, float projectionSign) {
    return float4((pos.xy * float2(1.0, projectionSign) + pos.w) * 0.5, pos.zw);
}
// Scale and bias between clip and screen (source: own, manual 21 "Graph arithmetic")
public float4 sg_clip_position_from_ndc(float2 positionNDC, float deviceDepth) {
    return float4(positionNDC * 2.0 - 1.0, deviceDepth, 1.0);
}
// Homogeneous transform and perspective divide (source: own, manual 21 "Graph arithmetic")
public float3 sg_world_position_from_ndc(float2 positionNDC, float deviceDepth, float4x4 invViewProjMatrix) {
    float4 h = mul(invViewProjMatrix, sg_clip_position_from_ndc(positionNDC, deviceDepth));
    return h.xyz / h.w;
}
// Homogeneous transform and perspective divide (source: own, manual 21 "Graph arithmetic")
public float3 sg_ndc_with_depth(float3 position, float4x4 clipSpaceTransform) {
    float4 clip = mul(clipSpaceTransform, float4(position, 1.0));
    float3 ndc = clip.xyz / clip.w;
    return float3(ndc.xy * 0.5 + 0.5, ndc.z);
}
// source: unity2022, own, manual 21 "Graph arithmetic"
public float sg_linear01_depth(float depth, float4 zBufferParam) {
    if (!sg_is_perspective()) return lerp(sg_projection_params.y, sg_projection_params.z, depth) * sg_projection_params.w;
    return 1.0 / (zBufferParam.x * depth + zBufferParam.y);
}
// source: unity2022, own, manual 21 "Graph arithmetic"
public float sg_linear_eye_depth(float depth, float4 zBufferParam) {
    if (!sg_is_perspective()) return lerp(sg_projection_params.y, sg_projection_params.z, depth);
    return 1.0 / (zBufferParam.z * depth + zBufferParam.w);
}
// the distance in front of the camera along its view axis
// Negative view Z (source: own, manual 21 "Graph arithmetic")
public float sg_linear_eye_depth(float3 positionWS, float4x4 viewMatrix) {
    return -mul(viewMatrix, float4(positionWS, 1.0)).z;
}
// source: own, manual 21 "Master stack"
public float4x4 sg_raw_object_to_world() { return sg_matrix_object_to_world; }
// source: own, manual 21 "Master stack"
public float4x4 sg_raw_world_to_object() { return sg_matrix_world_to_object; }

// ---- colour ----------------------------------------------------------------------------

// source: own, manual 21 "Graph materials"
public bool sg_is_gamma_space() { return false; }  // JAGE renders in linear space
// IEC 61966-2-1
public float sg_srgb_to_linear(float c) {
    // source: w3c2026, own, manual 21 "Graph arithmetic"
    return c <= 0.04045 ? c / 12.92 : sg_positive_pow((c + 0.055) / 1.055, 2.4);
}
// source: w3c2026, own, manual 21 "Graph arithmetic"
public float3 sg_srgb_to_linear(float3 c) {
    return float3(sg_srgb_to_linear(c.x), sg_srgb_to_linear(c.y), sg_srgb_to_linear(c.z));
}
// source: w3c2026, own, manual 21 "Graph arithmetic"
public float4 sg_srgb_to_linear(float4 c) {
    return float4(sg_srgb_to_linear(c.rgb), c.a);
}
// source: w3c2026, own, manual 21 "Graph arithmetic"
public float sg_linear_to_srgb(float c) {
    return c <= 0.0031308 ? 12.92 * c : 1.055 * sg_positive_pow(c, 1.0 / 2.4) - 0.055;
}
// source: w3c2026, own, manual 21 "Graph arithmetic"
public float3 sg_linear_to_srgb(float3 c) {
    return float3(sg_linear_to_srgb(c.x), sg_linear_to_srgb(c.y), sg_linear_to_srgb(c.z));
}
// source: w3c2026, own, manual 21 "Graph arithmetic"
public float4 sg_linear_to_srgb(float4 c) {
    return float4(sg_linear_to_srgb(c.rgb), c.a);
}
// Ottosson, "A perceptual color space for image processing" (2020): linear sRGB to cone responses, cube root, to Lab
// source: ottosson2020
public float3 sg_linear_to_oklab(float3 rgb) {
    float3 lms = mul(float3x3(0.4122214708, 0.5363325363, 0.0514459929,
                              0.2119034982, 0.6806995451, 0.1073969566,
                              0.0883024619, 0.2817188376, 0.6299787005), rgb);
    lms = sign(lms) * pow(abs(lms), 1.0 / 3.0);
    return mul(float3x3(0.2104542553, 0.7936177850, -0.0040720468,
                        1.9779984951, -2.4285922050, 0.4505937099,
                        0.0259040371, 0.7827717662, -0.8086757660), lms);
}
// source: ottosson2020
public float3 sg_oklab_to_linear(float3 lab) {
    float3 lms = mul(float3x3(1.0, 0.3963377774, 0.2158037573,
                              1.0, -0.1055613458, -0.0638541728,
                              1.0, -0.0894841775, -1.2914855480), lab);
    lms = lms * lms * lms;
    return mul(float3x3(4.0767416621, -3.3077115913, 0.2309699292,
                        -1.2684380046, 2.6097574011, -0.3413193965,
                        -0.0041960863, -0.7034186147, 1.7076147010), lms);
}
// Magnitude to a power with a positive floor (source: own, manual 21 "Graph arithmetic")
public float sg_positive_pow(float base, float power) { return pow(max(abs(base), 1.192092896e-07), power); }
// k: multiplier, exponent, unused, alpha weight of the encoded sample
// source: own, manual 21 "Graph arithmetic"
public float4 sg_decode_hdr(float4 encoded, float4 decodeInstructions) {
    float a = decodeInstructions.w * (encoded.a - 1.0) + 1.0;
    return float4(decodeInstructions.x * sg_positive_pow(a, decodeInstructions.y) * encoded.rgb, 1.0);
}

// ---- normals ---------------------------------------------------------------------------

// two stored channels, the third rebuilt on the unit sphere before the scale
// Unit sphere from two coordinates (source: own, manual 21 "Graph arithmetic")
float3 sg_normal_from_xy(float2 stored, float scale) {
    float2 xy = stored * 2.0 - 1.0;
    float z = max(1.0e-16, sqrt(1.0 - saturate(dot(xy, xy))));
    return float3(xy * scale, z);
}
// Unsigned RGB to signed components (source: own, manual 21 "Graph arithmetic")
public float3 sg_unpack_normal_rgb(float4 packedNormal, float scale = 1.0) {
    float3 n = packedNormal.rgb * 2.0 - 1.0;
    return float3(n.xy * scale, n.z);
}
// Unsigned RGB to signed components (source: own, manual 21 "Graph arithmetic")
public float3 sg_unpack_normal_rgb_no_scale(float4 packedNormal) {
    return packedNormal.rgb * 2.0 - 1.0;
}
// source: own, manual 21 "Graph arithmetic"
public float3 sg_unpack_normal_ag(float4 packedNormal, float scale = 1.0) {
    return sg_normal_from_xy(packedNormal.ag, scale);
}
// x from alpha times red, so the RG and AG layouts both read
// source: own, manual 21 "Graph arithmetic"
public float3 sg_unpack_normal_rg_or_ag(float4 packedNormal, float scale = 1.0) {
    return sg_normal_from_xy(float2(packedNormal.a * packedNormal.r, packedNormal.g), scale);
}
// JAGE stores normal maps as RGB (manual 21): the platform default is the RGB unpack
// source: own, manual 21 "Graph arithmetic"
public float3 sg_unpack_normal(float4 packedNormal) {
    return sg_unpack_normal_rgb_no_scale(packedNormal);
}
// source: own, manual 21 "Graph arithmetic"
public float3 sg_unpack_normal_scale(float4 packedNormal, float bumpScale) {
    return sg_unpack_normal_rgb(packedNormal, bumpScale);
}

// ---- graph functions bound to the renderer --------------------------------------------

// a gradient: its mode (0 blend, 1 fixed, 2 perceptual), up to eight colour keys (rgb, time) and alpha keys (alpha, time)
public struct SGGradient {
    public int type;
    public int color_count;
    public int alpha_count;
    public float4 colors[8];
    public float2 alphas[8];
};
// a gradient value from its mode, its key counts and both key arrays (keys past a count are zero)
// source: own, manual 21 "Graph runtime inputs"
public SGGradient sg_gradient(int mode, int color_count, int alpha_count, float4 color_keys[8], float2 alpha_keys[8]) {
    SGGradient gradient;
    gradient.type = mode;
    gradient.color_count = color_count;
    gradient.alpha_count = alpha_count;
    gradient.colors = color_keys;
    gradient.alphas = alpha_keys;
    return gradient;
}

// Camera copies hold rows top down, screen positions run y up; returns linear eye depth as raw device depth.
// source: own, manual 21 "Graph materials"
public float sg_sample_scene_depth(float2 uv) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    sg_capture_flags |= 1u;
    return 1.0;
#else
    bool copy = gPush.depth != 0xFFFFFFFFu;
    float2 at = float2(uv.x, 1.0 - uv.y);
    float eye = copy ? sample_bindless_level(gPush.depth, gPush.scene_sampler, at, 0.0).r : sg_projection_params.z;
#ifndef JAGE_TERRAIN_DOMAIN
    if (copy && gPush.samples > 1u && eye < sg_fragment_depth && (material_at(sg_material).flags & kFlagTransparent) != 0u
        && all(abs(at * gCamera.viewport.xy - sg_fragment_pixel) < 0.5))
        eye = depth_behind(sg_fragment_pixel, sg_fragment_depth, eye);
#endif
    float device = sg_is_perspective() ? camera_graph_depth(eye, sg_depth_params)
                                     : (eye - sg_projection_params.y) / (sg_projection_params.z - sg_projection_params.y);
    return copy ? device : 1.0;
#endif
}
// source: own, manual 21 "Graph materials"
public float3 sg_sample_scene_color(float2 uv) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    sg_capture_flags |= 2u;
    return float3(0.0, 0.0, 0.0);
#else
    return gPush.opaque != 0xFFFFFFFFu ? sample_bindless_level(gPush.opaque, gPush.scene_sampler, float2(uv.x, 1.0 - uv.y), 0.0).rgb / gCamera.position.w : float3(0.0, 0.0, 0.0);  // the copy is exposed
#endif
}
// graph passes get no camera normals texture: zero, as Scene Color reads black without its copy
// source: own, manual 21 "Graph materials"
public float3 sg_sample_scene_normal(float2 uv) {
    return float3(0.0, 0.0, 0.0);
}
// source: own, manual 15 "Local ambient records"
float3 sg_scene_light(float3 positionWS, float3 normalWS, float2 pixel, out float3 bounce) {
    float4 sky;
    float visibility;
    float3 value = indirect_irradiance(positionWS, normalWS, normalWS, sample_sh(normalWS), float4(0.0), sky, visibility, bounce);
    if (!kBounceForm || gCamera.gather.x == 0xffffffffu || sg_contact == 0u) return value;
#ifndef JAGE_TERRAIN_DOMAIN
    Material m = material_at(sg_material);
    if ((m.flags & kFlagTransparent) != 0u || (m.features & kFeatureNoDepthNormals) != 0u) return value;
#endif
    jage_gathered(pixel, -mul(gCamera.view, float4(positionWS, 1)).z, value);
    return value;
}
// source: own, manual 21 "Read indirect light in a graph"
float3 sg_indirect_light(float3 positionWS, float3 normalWS, float2 pixel) {
    float3 bounce;
    float3 scene = sg_scene_light(positionWS, normalWS, pixel, bounce);
    return with_ambient(scene, local_ambient(sg_ambient, normalWS), bounce);
}
// source: own, manual 15 "Local ambient records"
float3 sg_ambient_at(float3 n) {
    return with_ambient(sample_sh(n), local_ambient(sg_ambient, n));
}
// JAGE's baked lighting is the ambient probe at the normal; lightmap coordinates are not read
// source: own, manual 21 "Read indirect light in a graph"
public float3 sg_baked_gi(float3 positionWS, float3 normalWS, uint2 positionSS, float2 uvStaticLightmap, float2 uvDynamicLightmap, bool applyScaling) {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return sg_capture_sky(normalWS);
#else
    return sg_indirect_light(positionWS, normalWS, float2(positionSS));
#endif
}
// source: guy2026, own, manual 15 "Probe roughness"
public float3 sg_reflection_probe_sample(float3 viewDir, float3 normalOS, float lod) {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return float3(0.0, 0.0, 0.0);
#else
    float roughness = saturate(lod / 6.0);
    return environment_reflection(reflect(-viewDir, normalOS), roughness);
#endif
}
// The fog modes at the view depth past the near plane, and mode 4 from the Weather medium; density 0 is no fog, 1 full fog
// source: own, manual 21 "Master stack"
public void sg_fog_color_density(float3 positionOS, out float4 color, out float density) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    color = float4(0.0, 0.0, 0.0, 0.0);
    density = 0.0;
#else
    float3 world_position = sg_transform_object_to_world(positionOS);
    if (gCamera.fog_mode == 4u) {
        float3 trans, inscatter, sky;
        weather_fog_terms(world_position, trans, inscatter, sky);
        float keep = saturate(dot(trans, float3(0.2126, 0.7152, 0.0722)));
        density = 1.0 - keep;
#if !JAGE_PROFILE_LOW
        inscatter += camera_fog_lights(world_position) / gCamera.position.w;
#endif
        color = float4(density > 1e-5 ? inscatter / density : sky, 1.0);
        return;
    }
    float view_depth = -sg_transform_world_to_view(world_position).z;
    float3 fog_col;
    float visible;
    environment_fog_terms(view_depth, world_position, fog_col, visible);
    color = float4(fog_col, gCamera.fog_color.a);
    density = 1.0 - visible;
#endif
}
// source: own, manual 21 "Read indirect light in a graph"
public float3 sg_ambient_sky() {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return sg_capture_sky(float3(0, 1, 0));
#else
    return sg_ambient_at(float3(0, 1, 0));
#endif
}
// source: own, manual 21 "Read indirect light in a graph"
public float3 sg_ambient_equator() {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return sg_capture_sky(float3(0, 0, 0));
#else
    return sg_ambient_at(float3(1, 0, 0));
#endif
}
// source: own, manual 21 "Read indirect light in a graph"
public float3 sg_ambient_ground() {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return sg_capture_sky(float3(0, -1, 0));
#else
    return sg_ambient_at(float3(0, -1, 0));
#endif
}
// the direction the main light travels (its forward axis); (0, 0, -1) without one
// source: own, manual 21 "Lighting in a Custom Function"
public float3 sg_main_light_forward() {
    float3 travel = float3(0.0, 0.0, -1.0);
    if (gCamera.main_light != 0u) travel = normalize(light_record(gCamera.main_light - 1u).direction_type.xyz);
    return travel;
}
// source: own, manual 21 "Lighting in a Custom Function"
uint sg_draw_layers() {
#ifdef JAGE_TERRAIN_DOMAIN
    return sg_terrain_draw_layers;
#else
    return sg_draw_instance(sg_instance).layers;
#endif
}
// source: own, manual 21 "Lighting in a Custom Function"
bool sg_draw_receives_shadows() {
#ifdef JAGE_TERRAIN_DOMAIN
    return (sg_terrain_draw_flags & kFlagReceiveShadowsOff) == 0u;
#else
    return (material_at(sg_material).flags & kFlagReceiveShadowsOff) == 0u && (sg_draw_instance(sg_instance).flags & kInstanceNoReceiveShadows) == 0u;
#endif
}
// the main light at a world position for hand-written lighting (manual 21): its colour and directional shadow, returns the direction to it; no light: (0, 1, 0), black
// source: own, manual 21 "Lighting in a Custom Function"
public float3 sg_main_light(float3 positionWS, float3 normalWS, out float3 color, out float shadow) {
    color = float3(0.0, 0.0, 0.0);
    shadow = 1.0;
#if JAGE_NO_LIGHT
    return gCamera.main_light != 0u ? -sg_main_light_forward() : float3(0.0, 1.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return float3(0.0, 1.0, 0.0);
#else
    if (gCamera.main_light == 0u) return float3(0.0, 1.0, 0.0);
    LightData light = light_record(gCamera.main_light - 1u);
    if ((asuint(light.spot.z) & sg_draw_layers()) == 0u) return -normalize(light.direction_type.xyz);
    color = light.color_intensity.rgb * light.color_intensity.w * main_light_through(positionWS);
    if (sg_draw_receives_shadows()) shadow = shadow_directional<-2>(light, positionWS, normalWS);
    return -normalize(light.direction_type.xyz);
#endif
}
// the count of additional directional lights of the fragment's cluster on the draw's layers
// source: own, manual 21 "Lighting in a Custom Function"
public uint sg_additional_directional_light_count(float3 positionWS) {
#if JAGE_NO_LIGHT
    return 0u;
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return 0u;
#else
    float view_depth = -mul(gCamera.view, float4(positionWS, 1.0)).z;
    uint layers = sg_draw_layers();
    uint base = cluster_index(sg_fragment_pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    uint n = 0u;
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        if (light.direction_type.w >= 0.5 || (asuint(light.spot.z) & layers) == 0u) continue;
        ++n;
    }
    return n;
#endif
}
// source: own, manual 21 "Lighting in a Custom Function"
float3 sg_additional_directional_light_impl(uint slot, float3 positionWS, float3 normalWS, bool have_main, float main_shadow, out float3 color, out float shadow) {
    color = float3(0.0, 0.0, 0.0);
    shadow = 1.0;
#if JAGE_NO_LIGHT
    return float3(0.0, 1.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return float3(0.0, 1.0, 0.0);
#else
    float view_depth = -mul(gCamera.view, float4(positionWS, 1.0)).z;
    uint layers = sg_draw_layers();
    uint base = cluster_index(sg_fragment_pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    uint found = 0u;
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        if (light.direction_type.w >= 0.5 || (asuint(light.spot.z) & layers) == 0u) continue;
        if (found++ != slot) continue;
        color = light.color_intensity.rgb * light.color_intensity.w;
        if (sg_draw_receives_shadows()) {
            LightData shadow_light = light;
            bool evaluate = light.spot.w >= 0.5;
            if (light_uses_main_shadow(light)) {
                evaluate = gCamera.main_light != 0u;
                if (evaluate) {
                    shadow_light = light_record(gCamera.main_light - 1u);
                    if (have_main && (asuint(shadow_light.spot.z) & layers) != 0u) { shadow = main_shadow; evaluate = false; }
                }
            }
            if (evaluate) shadow = shadow_directional<-2>(shadow_light, positionWS, normalWS);
        }
        return -normalize(light.direction_type.xyz);
    }
    return float3(0.0, 1.0, 0.0);
#endif
}
// additional directional light `slot` (0-based) with its shadow: main_shadow for a fill that takes the main light's, else its own cascades'
// source: own, manual 21 "Lighting in a Custom Function"
public float3 sg_additional_directional_light(uint slot, float3 positionWS, float3 normalWS, float main_shadow, out float3 color, out float shadow) {
    return sg_additional_directional_light_impl(slot, positionWS, normalWS, true, main_shadow, color, shadow);
}
// the same without the caller's main_shadow: the main light's shadow is evaluated when the fill takes it
// source: own, manual 21 "Lighting in a Custom Function"
public float3 sg_additional_directional_light(uint slot, float3 positionWS, float3 normalWS, out float3 color, out float shadow) {
    return sg_additional_directional_light_impl(slot, positionWS, normalWS, false, 1.0, color, shadow);
}
// the camera's fog mixed into a colour at a world position, over its view depth
// source: own, manual 21 "Fog helpers"
public float3 sg_mix_fog(float3 color, float3 positionWS) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    return color;
#else
    return mix_fog(color * gCamera.position.w, -mul(gCamera.view, float4(positionWS, 1.0)).z, positionWS) / gCamera.position.w;  // graph colours are exposed at the pass's output
#endif
}
// the fog amount (0 none, 1 full) of modes 0 to 3 at a world position, without the Weather medium's code (mode 4 gives 0)
// source: own, manual 21 "Fog helpers"
public float sg_fog_amount(float3 positionWS) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    return 0.0;
#else
    float3 fog_col;
    float visible;
    environment_fog_terms(-mul(gCamera.view, float4(positionWS, 1.0)).z, positionWS, fog_col, visible);
    return 1.0 - visible;
#endif
}
// the fog colour (linear, unexposed, the sun's in-scatter in it) of modes 0 to 3 at a world position, without the Weather medium's code
// source: own, manual 21 "Fog helpers"
public float3 sg_fog_color_at(float3 positionWS) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    return float3(0.0, 0.0, 0.0);
#else
    float3 fog_col;
    float visible;
    environment_fog_terms(-mul(gCamera.view, float4(positionWS, 1.0)).z, positionWS, fog_col, visible);
    return fog_col;
#endif
}
// a graph colour toward a fog colour by `amount`, mixed as mix_fog mixes (display encoding of the exposed colours under fog_display_mix)
// source: own, manual 21 "Fog helpers"
public float3 sg_fog_mix(float3 color, float3 fogColor, float amount) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    return color;
#else
    if (!fog_mixes_in_display()) return lerp(color, fogColor, amount);
    float w = gCamera.position.w;
    return fog_display_decode(lerp(fog_display_encode(color * w), fog_display_encode(fogColor * w), amount)) / w;
#endif
}
// the ambient probe at a world normal
// source: own, manual 21 "Read indirect light in a graph"
public float3 sg_sample_sh(float3 normalWS) {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    return sg_capture_sky(normalWS);
#else
    return sg_ambient_at(normalWS);
#endif
}
#ifndef JAGE_TERRAIN_DOMAIN
#ifdef JAGE_GRAPH_REDUCED
static const int kGraphShadowKernel = -1;
#else
static const int kGraphShadowKernel = -2;
#endif
// A leaf (`leaf`: subsurface "leaf") or a plant with a cut-out mask takes the plain filter of the sun's level (manual 15)
bool sg_plain_sun(bool leaf) {
    // source: own, manual 15 "Leaves in a soft sun"
#if JAGE_SHADOW_PENUMBRA
    return leaf || (sg_vegetation != 0u && (material_at(sg_material).flags & kFlagAlphaClip) != 0u);
#else
    return false;
#endif
}
// The main light's shadow at the fragment against the surface's plane, kept for the lit pass that shades the same point
// source: own, manual 15 "Sun visibility"
float sg_shared_main_shadow(LightData light, float3 positionWS, float3 plane, float view_depth) {
    float shadow;
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    // a helper lane takes its pixel's visibility whatever surface is there: a graph may read a texture by it
    if (gCamera.visibility.z == 0u || (!sun_visibility_at(positionWS, plane, sg_fragment_pixel, view_depth, shadow) && !(gCamera.sun_visibility.x != kNoSunVisibility && helper_lane())))
#endif
    shadow = sun_shadow_on<kGraphShadowKernel>(light, positionWS, plane, plane, sg_plain_sun(false));
    sg_kept_shadow = float4(shadow, light.spot.w, 0.0, 3.0);
    sg_kept_plane = plane;
    return shadow;
}
// The kept shadow as Surface.shadow_at where the lit pass filters against the same plane, else none; `plain`: sg_plain_sun
// source: own, manual 15 "Sun visibility"
float4 sg_shadow_of(float3 plane, bool plain) { return sg_kept_shadow.w > 0.0 && dot(sg_kept_plane, plane) > 0.9999 ? sg_kept_shadow : float4(0.0, 0.0, 0.0, plain ? -1.0 : 0.0); }
#endif
// the light through a thin surface, summed over the cluster's lights (manual 21); fragment stage only
// source: own, manual 21 "Lighting in a Custom Function"
public float3 sg_light_translucency(float3 positionWS, float3 normalWS, float distortion, float scattering, float direct, float ambient, float shadow_strength) {
#if JAGE_NO_LIGHT
    return float3(0.0, 0.0, 0.0);
#elif defined(JAGE_IMPOSTOR_CAPTURE)
    sg_capture_trans_args0 = float4(distortion, scattering, direct, ambient);
    sg_capture_trans_args1 = float2(shadow_strength, 1.0);
    return float3(sg_capture_trans_value, sg_capture_trans_value, sg_capture_trans_value);
#else
    float3 view = sg_world_view_dir_normalized(positionWS);
    float view_depth = -mul(gCamera.view, float4(positionWS, 1.0)).z;
    uint layers = sg_draw_layers();
    bool shadows = sg_draw_receives_shadows(), kept = false;
    float main_shadow = 1.0;
    float3 lookup = positionWS;
#ifndef JAGE_TERRAIN_DOMAIN
    IF_COVERED(if (all(positionWS == sg_fragment_position)) lookup = sg_fragment_covered;)
    if (shadows && gCamera.main_light != 0u && all(positionWS == sg_fragment_position)) {
        LightData sun = light_record(gCamera.main_light - 1u);
        kept = (asuint(sun.spot.z) & layers) != 0u;
        if (kept) main_shadow = sg_shared_main_shadow(sun, lookup, geometric_normal_of(sg_fragment_position, normalize(sg_fragment_normal)), view_depth);
    }
#endif
    return shade_translucency<true, false>(lookup, normalWS, view, sg_indirect_light(lookup, normalWS, sg_fragment_pixel), sg_fragment_pixel, view_depth, layers, shadows,
                              distortion, scattering, direct, ambient, shadow_strength, 1.0, kept, main_shadow);
#endif
}
// the renderer's world bounds (the instance's world AABB) and the object's position, in World space
// source: own, manual 21 "Graph runtime inputs"
public float3 sg_renderer_bounds_min() {
#ifdef JAGE_TERRAIN_DOMAIN
    return float3(0.0, 0.0, 0.0);
#else
    return sg_draw_instance(sg_instance).bounds_min.xyz;
#endif
}
// source: own, manual 21 "Graph runtime inputs"
public float3 sg_renderer_bounds_max() {
#ifdef JAGE_TERRAIN_DOMAIN
    return float3(0.0, 0.0, 0.0);
#else
    return sg_draw_instance(sg_instance).bounds_max.xyz;
#endif
}
// Translation column (source: own, manual 21 "Graph arithmetic")
public float3 sg_object_position() { return float3(sg_matrix_object_to_world[0][3], sg_matrix_object_to_world[1][3], sg_matrix_object_to_world[2][3]); }

// ---- helpers the node code calls ------------------------------------------------------

public static const float kSGFloatEpsilon = 5.960464478e-8;
public static const float kSGFloatMin = 1.175494351e-38;
public static const float kSGFloatMax = 3.402823466e+38;
// Binary32 constant (source: own, manual 21 "Graph arithmetic")
public float sg_float_epsilon() { return kSGFloatEpsilon; }
// Binary32 constant (source: own, manual 21 "Graph arithmetic")
public float sg_float_min() { return kSGFloatMin; }
// Binary32 constant (source: own, manual 21 "Graph arithmetic")
public float sg_float_max() { return kSGFloatMax; }
// a power defined for every base: |x| no smaller than 2^-23
// Magnitude to a power with a positive floor (source: own, manual 21 "Graph arithmetic")
public float sg_safe_positive_pow(float base, float power) {
    return pow(max(abs(base), 1.192092896e-07), power);
}
// Magnitude to a power with a positive floor (source: own, manual 21 "Graph arithmetic")
public float2 sg_safe_positive_pow(float2 base, float2 power) {
    return pow(max(abs(base), 1.192092896e-07), power);
}
// Magnitude to a power with a positive floor (source: own, manual 21 "Graph arithmetic")
public float3 sg_safe_positive_pow(float3 base, float3 power) {
    return pow(max(abs(base), 1.192092896e-07), power);
}
// Magnitude to a power with a positive floor (source: own, manual 21 "Graph arithmetic")
public float4 sg_safe_positive_pow(float4 base, float4 power) {
    return pow(max(abs(base), 1.192092896e-07), power);
}
// Square (source: own, manual 21 "Graph arithmetic")
public float sg_square(float x) {
    return x * x;
}
// the transmitted share of Schlick's Fresnel approximation at u = cos theta (Schlick 1994)
// source: khronos2017, own, manual 21 "Graph arithmetic"
public float sg_fresnel_transmission_schlick(float f0, float f90, float u) {
    float x = 1.0 - u;
    float x5 = x * x * x * x * x;
    return (1.0 - f90 * x5) - f0 * (1.0 - x5);
}
// source: khronos2017, own, manual 21 "Graph arithmetic"
public float sg_fresnel_transmission_schlick(float f0, float u) {
    return sg_fresnel_transmission_schlick(f0, 1.0, u);
}
// source: khronos2017, own, manual 21 "Graph arithmetic"
public float3 sg_fresnel_transmission_schlick(float3 f0, float f90, float u) {
    float x = 1.0 - u;
    float x5 = x * x * x * x * x;
    return (1.0 - f90 * x5) - f0 * (1.0 - x5);
}
// source: khronos2017, own, manual 21 "Graph arithmetic"
public float3 sg_fresnel_transmission_schlick(float3 f0, float u) {
    return sg_fresnel_transmission_schlick(f0, 1.0, u);
}
// exact Fresnel reflectance of a dielectric for unpolarised light (Walter et al. 2007, eq. 22), 1 past the critical angle
// source: walter2007
public float sg_fresnel_dielectric(float ior, float u) {
    float g2 = ior * ior - 1.0 + u * u;
    float g = sqrt(max(g2, 0.0));
    float a = (g - u) / (g + u);
    float b = (u * (g + u) - 1.0) / (u * (g - u) + 1.0);
    float f = 0.5 * a * a * (1.0 + b * b);
    return g2 < 0.0 ? 1.0 : f;
}
// source: walter2007
public float sg_ior_to_f0(float transmittedIor, float incidentIor) {
    return sg_square((transmittedIor - incidentIor) / (transmittedIor + incidentIor));
}
// source: walter2007
public float sg_ior_to_f0(float transmittedIor) {
    return sg_ior_to_f0(transmittedIor, 1.0);
}
// One-step parallax: the height centred on the amplitude, the bias added to the view's z (manual 15)
// source: kaneko2001, own, manual 15 "Parallax bias"
public float2 sg_parallax_offset_one_step(float height, float amplitude, float3 viewDirTS, float bias) {
    float3 d = normalize(viewDirTS) + float3(0.0, 0.0, bias);
    return (height * amplitude - amplitude / 2.0) * d.xy / d.z;
}
// source: kaneko2001, own, manual 15 "Parallax bias"
public float2 sg_parallax_mapping_channel(uint heightMap, uint sampler_heightMap, float3 viewDirTS, float scale, float2 uv, int channel, float bias) {
    float height = sg_sample_texture2d(heightMap, sampler_heightMap, uv)[channel];
    return sg_parallax_offset_one_step(height, scale, viewDirTS, bias);
}

// ---- the graph's inputs: what the nodes read in either stage, <space>_<value> ---------------------

public struct SGInputs {
    public float3 object_normal, view_normal, world_normal, tangent_normal;
    public float3 object_tangent, view_tangent, world_tangent, tangent_tangent;
    public float3 object_bitangent, view_bitangent, world_bitangent, tangent_bitangent;
    public float3 object_view_direction, view_view_direction, world_view_direction, tangent_view_direction;
    public float3 object_position, view_position, world_position, tangent_position, absolute_world_position;
    public float3 absolute_world_normal, absolute_world_tangent, absolute_world_bitangent, absolute_world_view_direction;  // directions: the world ones (no camera-relative rendering)
    public float3 object_position_predisplacement, view_position_predisplacement, world_position_predisplacement, tangent_position_predisplacement, absolute_world_position_predisplacement;
    public float4 screen_position;
    public float2 ndc_position;
    public float2 pixel_position;
    public float2 clip_position;
    public float4 uv0, uv1, uv2, uv3, uv4, uv5, uv6, uv7;
    public float4 vertex_color;
    public float3 time_parameters;
    public float face_sign;
    public uint instance_id;
    public uint vertex_id;
    public float4 custom0, custom1, custom2, custom3;  // the custom interpolator blocks, in stack order
};

// The mesh attributes of a graph draw (JAGE's GpuVertex plus optional UV2/UV3 stream under JAGE_GRAPH_UV23; UV4 to UV7 read zero)
public struct SGAttributes {
    public float3 position : POSITION;
    public float4 normal : NORMAL;  // w: a packed mesh's fourth normal component (sg_vertex_normal_w)
    public float4 tangent : TANGENT;
    public float2 uv0 : TEXCOORD0;
    public float2 uv1 : TEXCOORD1;
    public float4 color : COLOR0;
#ifdef JAGE_GRAPH_UV23
    public float2 uv2 : TEXCOORD2;
    public float2 uv3 : TEXCOORD3;
#endif
};

public struct SGVaryings {
    public float4 position : SV_Position;
#ifdef JAGE_COVERED_INPUTS
    public float4 world_position_depth : TEXCOORD0;      // the position and the view depth at the pixel's centre, one input: GLES 3.0 has fifteen
    public centroid float3 covered_position : TEXCOORD6;  // the position inside the covered part, for the lookups of light and shadow
#else
    public float3 world_position : TEXCOORD0;
#endif
    public COVERED_INPUT float3 world_normal : NORMAL;
    public COVERED_INPUT float4 world_tangent : TANGENT;
    public float4 uv0 : TEXCOORD1;
    public float4 uv1 : TEXCOORD2;
    public COVERED_INPUT float4 color : COLOR0;
    public nointerpolation uint instance : TEXCOORD3;
    public float4 clip_now : TEXCOORD4;
    public float4 clip_prev : TEXCOORD5;
#ifndef JAGE_COVERED_INPUTS
    public float view_depth : TEXCOORD6;
#endif
    public float3 world_position_predisplacement : TEXCOORD7;
    public float4 custom0 : TEXCOORD8;   // the graph's custom interpolators (up to four float4)
    public float4 custom1 : TEXCOORD9;
    public float4 custom2 : TEXCOORD10;
    public float4 custom3 : TEXCOORD11;
#ifdef JAGE_COVERED_INPUTS
    public property float3 world_position { get { return world_position_depth.xyz; } }  // source: own, manual 07 "Centroid inputs"
    public property float view_depth { get { return world_position_depth.w; } }  // source: own, manual 07 "Centroid inputs"
#endif
};

// inputs both stages derive alike from a world position and frame (tangent-space view and clip differ)
// source: own, manual 21 "Master stack"
void sg_world_inputs(inout SGInputs o, float3 positionWS, float3 normalWS, float3 tangentWS, float3 bitangentWS) {
    o.world_position = positionWS;
    o.absolute_world_position = sg_absolute_world_position(positionWS);
    o.view_position = sg_transform_world_to_view(positionWS);
    o.tangent_position = float3(0.0, 0.0, 0.0);
    o.world_normal = normalWS;
    o.view_normal = sg_transform_world_to_view_normal(normalWS);
    o.tangent_normal = float3(0.0, 0.0, 1.0);
    o.world_tangent = tangentWS;
    o.view_tangent = sg_transform_world_to_view_dir(tangentWS);
    o.tangent_tangent = float3(1.0, 0.0, 0.0);
    o.world_bitangent = bitangentWS;
    o.view_bitangent = sg_transform_world_to_view_dir(bitangentWS);
    o.tangent_bitangent = float3(0.0, 1.0, 0.0);
    float3 view = sg_world_view_dir_normalized(positionWS);
    o.world_view_direction = view;
    o.object_view_direction = sg_transform_world_to_object_dir(view);
    o.view_view_direction = sg_transform_world_to_view_dir(view);
    o.absolute_world_normal = normalWS;
    o.absolute_world_tangent = tangentWS;
    o.absolute_world_bitangent = bitangentWS;
    o.absolute_world_view_direction = view;
    float4 clip = sg_transform_world_to_clip(positionWS);
    o.screen_position = sg_screen_position(clip, sg_projection_params.x);
    o.time_parameters = sg_time_parameters.xyz;
}
// source: own, manual 21 "Master stack"
void sg_predisplacement_inputs(inout SGInputs o, float3 positionWS) {
    o.world_position_predisplacement = positionWS;
    o.absolute_world_position_predisplacement = sg_absolute_world_position(positionWS);
    o.object_position_predisplacement = sg_transform_world_to_object(positionWS);
    o.view_position_predisplacement = sg_transform_world_to_view(positionWS);
    o.tangent_position_predisplacement = float3(0.0, 0.0, 0.0);
}

// The vertex stage: mesh object-space values, the rest derived from them; uv channels read (u, v, 0, 1)
// source: own, manual 21 "Master stack"
public SGInputs sg_vertex_inputs(SGAttributes input, uint vertex_id, uint instance_id) {
    SGInputs o = (SGInputs)0;
    float handedness = input.tangent.w > 0.0 ? 1.0 : -1.0;
    sg_vertex_normal_w = input.normal.w;
    float3 bitangentOS = sg_safe_normalize(cross(input.normal.xyz, input.tangent.xyz)) * (handedness * sg_odd_negative_scale());
    float3 positionWS = sg_transform_object_to_world(input.position);
    float3 normalWS = sg_transform_object_to_world_normal(input.normal.xyz), tangentWS = sg_transform_object_to_world_dir(input.tangent.xyz), bitangentWS = sg_transform_object_to_world_dir(bitangentOS);
    sg_world_inputs(o, positionWS, normalWS, tangentWS, bitangentWS);
    o.tangent_view_direction = sg_transform_world_to_tangent(o.world_view_direction, float3x3(tangentWS, bitangentWS, normalWS), true);
    o.clip_position = sg_transform_world_to_clip(positionWS).xy;
    o.object_position = input.position;
    o.object_normal = input.normal.xyz;
    o.object_tangent = input.tangent.xyz;
    o.object_bitangent = bitangentOS;
    sg_predisplacement_inputs(o, positionWS);
    o.object_position_predisplacement = input.position;
    o.ndc_position = o.screen_position.xy / o.screen_position.w;
    o.pixel_position = o.ndc_position * sg_screen_params.xy;
    o.uv0 = float4(input.uv0, 0.0, 1.0);
    o.uv1 = float4(input.uv1, 0.0, 1.0);
#ifdef JAGE_GRAPH_UV23
    o.uv2 = float4(input.uv2, 0.0, 1.0);
    o.uv3 = float4(input.uv3, 0.0, 1.0);
#endif
#ifdef JAGE_TERRAIN_DOMAIN
    o.vertex_color = input.color;
#else
    o.vertex_color = instance_color(sg_draw_instance(sg_instance), input.color);
#endif
    o.face_sign = 1.0;
    o.instance_id = instance_id;
    o.vertex_id = vertex_id;
    return o;
}

// The fragment stage: frame divided by the interpolated normal's length, tangent-space view unnormalised
// source: own, manual 21 "Master stack"
public SGInputs sg_surface_inputs(SGVaryings input, bool front) {
    SGInputs o = (SGInputs)0;
    float rescale = 1.0 / length(input.world_normal);
    float handedness = input.world_tangent.w > 0.0 ? 1.0 : -1.0;
    float3 normalWS = input.world_normal * rescale;
    float3 tangentWS = input.world_tangent.xyz * rescale;
    float3 bitangentWS = cross(input.world_normal, input.world_tangent.xyz) * (handedness * rescale);
    sg_world_inputs(o, input.world_position, normalWS, tangentWS, bitangentWS);
    o.tangent_view_direction = sg_transform_world_to_tangent(o.world_view_direction, float3x3(tangentWS, bitangentWS, normalWS), false);
    sg_fragment_pixel = input.position.xy;
    sg_fragment_depth = input.view_depth;
    sg_fragment_position = input.world_position;
    IF_COVERED(sg_fragment_covered = input.covered_position;)
    sg_fragment_normal = input.world_normal;
    o.clip_position = input.position.xy;
    o.object_position = sg_transform_world_to_object(input.world_position);
    o.object_normal = sg_transform_world_to_object_normal(normalWS);
    o.object_tangent = sg_transform_world_to_object_dir(tangentWS);
    o.object_bitangent = sg_transform_world_to_object_dir(bitangentWS);
    sg_predisplacement_inputs(o, input.world_position_predisplacement);
    o.pixel_position = float2(input.position.x, sg_screen_params.y - input.position.y);
    o.ndc_position = o.pixel_position / sg_screen_params.xy;
#ifdef JAGE_GRAPH_UV23
    o.uv0 = float4(input.uv0.xy, 0.0, 1.0);
    o.uv1 = float4(input.uv1.xy, 0.0, 1.0);
    o.uv2 = float4(input.uv0.zw, 0.0, 1.0);
    o.uv3 = float4(input.uv1.zw, 0.0, 1.0);
#else
    o.uv0 = input.uv0;
    o.uv1 = input.uv1;
#endif
    o.vertex_color = input.color;
    o.face_sign = front ? 1.0 : 0.0;
    o.instance_id = input.instance - gPush.instance_base;
    o.vertex_id = 0u;
    o.custom0 = input.custom0;
    o.custom1 = input.custom1;
    o.custom2 = input.custom2;
    o.custom3 = input.custom3;
    sg_terrain.albedo = float3(0.5, 0.5, 0.5);
    sg_terrain.normal_ws = o.world_normal;
    sg_terrain.normal_ts = float3(0.0, 0.0, 1.0);
    sg_terrain.height_normal = o.world_normal;
    sg_terrain.specular = 0.0;
    sg_terrain.smoothness = 0.0;
    sg_terrain.metallic = 0.0;
    sg_terrain.planar_uv = float2(o.absolute_world_position.x, -o.absolute_world_position.z);
    sg_terrain.far_blend = 0.0;
    sg_terrain.specular_off = 0.0;
    sg_terrain.occlusion = 1.0;
    return o;
}

// The CDLOD terrain fragment stage: populates both SGInputs and sg_terrain for TerrainSurface nodes.
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
public SGInputs sg_terrain_surface_inputs(float4 clip_pos, float3 world_position, float2 grid_uv, float3 albedo, float3 normal_ws, float3 normal_ts, float3 height_normal, float specular, float smoothness, float metallic, float2 planar_uv, float far_blend, float specular_off = 0.0, float occlusion = 1.0) {
    SGInputs o = (SGInputs)0;
    float3 tangentWS = normalize(float3(1.0, 0.0, 0.0) - height_normal * height_normal.x);
    float3 bitangentWS = cross(height_normal, tangentWS);
    sg_world_inputs(o, world_position, height_normal, tangentWS, bitangentWS);
    o.tangent_view_direction = sg_transform_world_to_tangent(o.world_view_direction, float3x3(tangentWS, bitangentWS, height_normal), false);
    sg_fragment_pixel = clip_pos.xy;
    o.clip_position = clip_pos.xy;
    o.object_position = sg_transform_world_to_object(world_position);
    o.object_normal = height_normal;
    o.object_tangent = tangentWS;
    o.object_bitangent = bitangentWS;
    sg_predisplacement_inputs(o, world_position);
    o.pixel_position = float2(clip_pos.x, sg_screen_params.y - clip_pos.y);
    o.ndc_position = o.pixel_position / sg_screen_params.xy;
    o.uv0 = float4(planar_uv, grid_uv);
    o.uv1 = float4(grid_uv, 0.0, 1.0);
    o.vertex_color = float4(1.0, 1.0, 1.0, 1.0);
    o.face_sign = 1.0;
    o.instance_id = 0u;
    o.vertex_id = 0u;
    sg_terrain.albedo = albedo;
    sg_terrain.normal_ws = normal_ws;
    sg_terrain.normal_ts = normal_ts;
    sg_terrain.height_normal = height_normal;
    sg_terrain.specular = specular;
    sg_terrain.smoothness = smoothness;
    sg_terrain.metallic = metallic;
    sg_terrain.planar_uv = planar_uv;
    sg_terrain.far_blend = far_blend;
    sg_terrain.specular_off = specular_off;
    sg_terrain.occlusion = occlusion;
    return o;
}

// ---- the master stack ---------------------------------------------------------------------------

// The vertex blocks: the object space position, normal and tangent, the custom interpolators
public struct SGVertex {
    public float3 position;
    public float3 normal;
    public float3 tangent;
    public float4 custom0, custom1, custom2, custom3;
};
// The surface blocks with the defaults of the Shader Graph manual's master stack; the base colour's grey is sRGB
public struct SGSurface {
    public float3 base_color;
    public float3 normal_ts;
    public float3 normal_os;
    public float3 normal_ws;
    public float metallic;
    public float3 specular;
    public float smoothness;
    public float occlusion;
    public float3 emission;
    public float alpha;
    public float alpha_clip_threshold;
    public float alpha_footprint;
    public float coat_mask;
    public float coat_smoothness;
    public float thickness;
    public float3 translucency;
    public float puddle;  // how low the ground lies for the rain's puddles: 1 fills first, 0 never, below 0 the world's own relief
};
// source: unity2026-lit, own, manual 21 "Master stack"
public SGSurface sg_default_surface(SGInputs inputs) {
    SGSurface s;
    s.base_color = sg_srgb_to_linear(float3(0.5, 0.5, 0.5));
    s.normal_ts = inputs.tangent_normal;
    s.normal_os = inputs.object_normal;
    s.normal_ws = inputs.world_normal;
    s.metallic = 0.0;
    s.specular = sg_srgb_to_linear(float3(0.5, 0.5, 0.5));
    s.smoothness = 0.5;
    s.occlusion = 1.0;
    s.emission = float3(0, 0, 0);
    s.alpha = 1.0;
    s.alpha_clip_threshold = 0.5;
    s.alpha_footprint = 0.0;
    s.coat_mask = 0.0;
    s.coat_smoothness = 1.0;
    s.thickness = 1.0;
    s.translucency = float3(0.5, 0.5, 0.5);
    s.puddle = -1.0;
    return s;
}
// source: unity2026-lit, own, manual 21 "Master stack"
public SGVertex sg_default_vertex(SGInputs inputs) {
    SGVertex v = (SGVertex)0;
    v.position = inputs.object_position;
    v.normal = inputs.object_normal;
    v.tangent = inputs.object_tangent;
    return v;
}

// The blocks a graph's stack has (codegen.hpp BlockMask)
public static const uint kSGBlockPosition = 1u << 0, kSGBlockNormal = 1u << 1, kSGBlockTangent = 1u << 2;
public static const uint kSGBlockNormalTS = 1u << 4, kSGBlockNormalOS = 1u << 5, kSGBlockNormalWS = 1u << 6, kSGBlockCoatMask = 1u << 14, kSGBlockThickness = 1u << 16, kSGBlockMoves = 1u << 19;

#ifndef JAGE_TERRAIN_DOMAIN
// The varyings of a graph draw: the vertex description's position, and its normal and tangent where the stack has those blocks
// source: own, manual 21 "Master stack"
public SGVaryings sg_build_varyings(SGAttributes input, SGVertex d, uint blocks) {
    Instance inst = sg_draw_instance(sg_instance);
    float3 positionOS = d.position;
    float3 normalOS = (blocks & kSGBlockNormal) != 0u ? d.normal : input.normal.xyz;
    float3 tangentOS = (blocks & kSGBlockTangent) != 0u ? d.tangent : input.tangent.xyz;
    SGVaryings o;
    float4 world = mul(inst.world, float4(positionOS, 1.0));
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(positionOS, 1.0)));
#ifdef JAGE_COVERED_INPUTS
    o.world_position_depth = float4(world.xyz, -mul(gCamera.view, world).z);
    o.covered_position = world.xyz;
#else
    o.view_depth = -mul(gCamera.view, world).z;
    o.world_position = world.xyz;
#endif
    o.world_position_predisplacement = sg_transform_object_to_world(input.position);
    o.world_normal = sg_transform_object_to_world_normal(normalOS);
    o.world_tangent = float4(sg_transform_object_to_world_dir(tangentOS), input.tangent.w * sg_odd_negative_scale());
#ifdef JAGE_GRAPH_UV23
    o.uv0 = float4(input.uv0, input.uv2);
    o.uv1 = float4(input.uv1, input.uv3);
#else
    o.uv0 = float4(input.uv0, 0, 1);
    o.uv1 = float4(input.uv1, 0, 1);
#endif
    o.color = instance_color(inst, input.color);
    o.instance = sg_instance;
    o.custom0 = d.custom0; o.custom1 = d.custom1; o.custom2 = d.custom2; o.custom3 = d.custom3;
    return o;
}
// A surface driven by one colour carries the resolved slot and the lighting words flat.
public struct SGFlatVaryings {
    public float4 position : SV_Position;
#ifdef JAGE_COVERED_INPUTS
    public float4 world_position_depth : TEXCOORD0;
    public centroid float3 covered_position : TEXCOORD1;
#else
    public float3 world_position : TEXCOORD0;
    public float view_depth : TEXCOORD1;
#endif
    public COVERED_INPUT float3 world_normal : NORMAL;
    public float4 clip_now : TEXCOORD2;
    public float4 clip_prev : TEXCOORD3;
    public nointerpolation float4 tint : TEXCOORD4;
    public nointerpolation uint4 instance : TEXCOORD5;
};
public SGFlatVaryings sg_flat_varyings(SGVaryings v, float4 tint) {  // source: own, manual 15 "Lit property boxes"
    Instance inst = sg_draw_instance(v.instance);
    SGFlatVaryings o;
    o.position = v.position;
#ifdef JAGE_COVERED_INPUTS
    o.world_position_depth = v.world_position_depth;
    o.covered_position = v.covered_position;
#else
    o.world_position = v.world_position;
    o.view_depth = v.view_depth;
#endif
    o.world_normal = v.world_normal;
    o.clip_now = v.clip_now;
    o.clip_prev = v.clip_prev;
    o.tint = tint;
    o.instance = uint4(inst.flags, inst.layers, inst.ambient, asuint(inst.lod_fade));
    return o;
}
public SGVaryings sg_begin_flat(SGFlatVaryings v) {  // source: own, manual 15 "Lit property boxes"
    sg_flat_instance = v.instance;
    sg_material = gPush.material;
    sg_begin_camera();
    SGVaryings o = (SGVaryings)0;
    o.position = v.position;
#ifdef JAGE_COVERED_INPUTS
    o.world_position_depth = v.world_position_depth;
    o.covered_position = v.covered_position;
#else
    o.world_position = v.world_position;
    o.view_depth = v.view_depth;
#endif
    o.world_normal = v.world_normal;
    o.clip_now = v.clip_now;
    o.clip_prev = v.clip_prev;
    return o;
}
// the shadow caster's varyings: the same, projected by the shadow view in gPush.ssao
// source: own, manual 21 "Master stack"
public SGVaryings sg_build_shadow_varyings(SGAttributes input, SGVertex d, uint blocks) {
    SGVaryings o = sg_build_varyings(input, d, blocks);
    o.position = mul(caster_view(gPush.ssao).view_projection, float4(o.world_position - caster_view(gPush.ssao).sphere.xyz, 1.0));
    return o;
}
#endif

// A mesh's bucket that can clip names the samples it covers itself; the slot backends leave that to the hardware
#if !defined(JAGE_GRAPH_OPAQUE) && !defined(JAGE_TERRAIN_DOMAIN) && !JAGE_BINDLESS_SLOTS
#define JAGE_SG_SAMPLES 1
#endif

public struct SGForwardOut {
    public float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    public float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    public float depth : SV_Target2;
#ifdef JAGE_FORWARD_SKIN
    public float4 skin_diffuse : SV_Target3;
    public float4 skin_coverage : SV_Target4;
#endif
#elif defined(JAGE_FORWARD_DEPTH)
    public float depth : SV_Target1;
#ifdef JAGE_FORWARD_SKIN
    public float4 skin_diffuse : SV_Target2;
    public float4 skin_coverage : SV_Target3;
#endif
#elif defined(JAGE_FORWARD_SKIN)
    public float4 skin_diffuse : SV_Target1;
    public float4 skin_coverage : SV_Target2;
#endif
#ifdef JAGE_SG_SAMPLES
    public uint samples : SV_Coverage;
#endif
};
// The rendering layers only with JAGE_PREPASS_LAYERS, as Lit's DepthNormalsOut
public struct SGDepthNormalsOut {
    public float4 normal : SV_Target0;
    public float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    public float4 layers : SV_Target2;
#endif
    PUBLIC_PREPASS_PLANE_TARGET
};

// A bucket that neither clips nor fades compiles its forward and depth-normals stages without a discard
#ifdef JAGE_GRAPH_OPAQUE
static const bool kSGClips = false;
#else
static const bool kSGClips = true;
#endif
static uint sg_fade_kept = 0xFFFFFFFFu;  // the samples the level fade leaves the pixel
void sg_lod_fade_clip(float2 pixel, float fade) {  // source: own, manual 15 "LOD cross-fade"
#ifdef JAGE_SG_SAMPLES
    sg_fade_kept = lod_fade_samples(pixel, fade, gCamera.jitter.z, gPush.samples);
#else
    if (kSGClips) lod_fade_clip(pixel, fade, gCamera.jitter.z);
#endif
}

// the alpha block, the fragment discarded below the clip threshold when the material clips
// source: own, manual 21 "Master stack"
float sg_alpha(SGSurface sd, uint flags) {
    if ((flags & kFlagAlphaClip) != 0u && sd.alpha - sd.alpha_clip_threshold < 0.0) discard;
    return sd.alpha;
}
// source: own, manual 15 "Alpha to coverage"
bool sg_alpha_to_coverage(Material m) { return (m.features & kFeatureAlphaToCoverage) != 0u && gPush.samples > 1u; }
// The longest step across the sheet, in texels of its first level
public float sg_sheet_footprint(float2 uv, float2 size) {  // source: own, manual 15 "Alpha to coverage"
    float2 dx = ddx(uv) * size, dy = ddy(uv) * size;
    return sqrt(max(dot(dx, dx), dot(dy, dy)));
}
// The forward passes' alpha: under alpha to coverage the clip edge spans one pixel and the samples' coverage carries it
// source: own, manual 15 "Alpha to coverage"
float sg_forward_alpha(SGSurface sd, Material m) {
    if (!kSGClips) return sd.alpha;
    if (!sg_alpha_to_coverage(m)) return sg_alpha(sd, m.flags);
    float share = cutout_share(sd.alpha, sd.alpha_clip_threshold, 0.0);
    if (share <= 0.0) discard;
    return share;
}

// The alpha a forward stage writes, 1 where the surface is opaque or names its samples
float sg_cover(inout SGForwardOut o, Material m, float share, float3 position) {  // source: own, manual 15 "Alpha to coverage"
    bool shares = sg_alpha_to_coverage(m);
#ifdef JAGE_SG_SAMPLES
    o.samples = shares ? share_samples(share, gPush.samples, position + gCamera.world_origin.xyz) : 0xFFFFFFFFu;
    shares = false;
    o.samples &= sg_fade_kept;
#endif
    return (m.flags & kFlagTransparent) != 0u || shares ? share : 1.0;
}

#ifdef JAGE_FORWARD_COVERAGE
// The coverage draw's fragment: the forward pass's alpha and clips and nothing of its shading
// source: own, manual 15 "Alpha to coverage"
SGForwardOut sg_forward_coverage<let FLAT : bool>(SGVaryings input, SGSurface sd) {
    Material m = material_at(sg_material);
    SGForwardOut o;
    sg_lod_fade_clip(input.position.xy, sg_stage_instance<FLAT>(input.instance).lod_fade);
    o.color = float4(0.0, 0.0, 0.0, sg_cover(o, m, sg_forward_alpha(sd, m), input.world_position));
    return o;
}
#endif

// the world normal from the stack's normal block in world, object or tangent space
// source: own, manual 21 "Master stack"
float3 sg_normal_ws(SGVaryings input, SGSurface sd, uint blocks) {
    float handedness = input.world_tangent.w > 0.0 ? 1.0 : -1.0;
    float3 bitangent = cross(input.world_normal, input.world_tangent.xyz) * handedness;
    float3 n = sg_transform_tangent_to_world(sd.normal_ts, float3x3(input.world_tangent.xyz, bitangent, input.world_normal));
    if ((blocks & kSGBlockNormalOS) != 0u) n = sg_transform_object_to_world_normal(sd.normal_os, false);
    if ((blocks & kSGBlockNormalWS) != 0u) n = sd.normal_ws;
    return sg_normalize_per_pixel(n);
}

// source: own, manual 21 "Motion of a moving vertex"
float4 sg_velocity(SGVaryings i) {
    float4 velocity = motion_out(i.clip_now, i.clip_prev, 0.0);
    velocity.b = float(sg_vegetation);
    return velocity;
}

#ifdef JAGE_SNOW
// The lying snow (manual 38, "Lying snow") on a graph's surface: the normal it leaves, the graph's own terms under it
// source: own, manual 38 "Lying snow"
SnowCover sg_snow(float3 position, float3 vertex_normal, float3 normal, inout float3 albedo, inout float metallic, inout float3 specular, inout SGSurface sd, bool specular_setup, float takes, bool still) {
    SnowCover snow = snow_on(position, vertex_normal, normal, sd.occlusion, takes, still);
    float bare = 1.0 - snow.cover;
    albedo = snow_over(albedo, kSnowColour, snow.cover);
    if (specular_setup) specular = snow_over(specular, kSnowF0, snow.cover);
    else metallic *= bare;
    sd.smoothness = snow_over(sd.smoothness, kSnowSmoothness, snow.cover);
    sd.occlusion = snow_over(sd.occlusion, snow.occlusion, snow.cover);
    sd.emission *= bare;
    sd.translucency *= bare;
    sd.coat_mask *= bare;
    return snow;
}
#endif
#ifdef JAGE_WET
// The rain's film and puddles (manual 38) on a graph's surface
// source: own, manual 38 "Wetness"
WetSurface sg_wet(float3 position, float3 vertex_normal, inout float3 normal, inout float3 albedo, float metallic, inout float smoothness, SGSurface sd, bool specular_setup, float takes, bool ground) {
    smoothness = saturate(smoothness);
    return wet_surface(albedo, smoothness, normal, specular_setup ? 0.0 : saturate(metallic), saturate(sd.occlusion), position, vertex_normal, ddx(position.xz), ddy(position.xz), sd.puddle, takes, ground);
}
#endif

#ifndef JAGE_TERRAIN_DOMAIN
// The Lit graph's forward pass (manual 21); FLAT: a surface of one colour, after sg_begin_flat
// source: own, manual 21 "Master stack"
SGForwardOut sg_forward_lit_of<let V : uint, let LEAF : bool, let FLAT : bool>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false, float leaf_distance = 0.0) {
    Instance inst = sg_stage_instance<FLAT>(input.instance);
    Material m = material_at(sg_material);
    float alpha = sg_forward_alpha(sd, m);
    sg_lod_fade_clip(input.position.xy, inst.lod_fade);
    bool specular_setup = (m.flags & kFlagSpecularWorkflow) != 0u;
    float3 specular = specular_setup ? sd.specular : float3(0, 0, 0);
    float metallic = specular_setup ? 1.0 : sd.metallic;
    float3 albedo = sd.base_color;
    alpha = saturate(alpha);
    if ((m.flags & kFlagAlphaModulate) != 0u) albedo = lerp(float3(1, 1, 1), albedo, alpha);  // multiply blending
    Surface s;
    s.position = input.COVERED_POSITION;
    s.normal = sg_normal_ws(input, sd, blocks);
    const float3 plane = geometric_normal_of(input.world_position, normalize(input.world_normal));
    s.geometric_normal = use_shading_plane ? s.normal : plane;
    s.vertex_normal = on_side_of(normalize(input.world_normal), plane);
    s.view = sg_world_view_dir_normalized(input.world_position);
#ifdef JAGE_SNOW
    const SnowCover snow = sg_snow(input.world_position, s.vertex_normal, s.normal, albedo, metallic, specular, sd, specular_setup, snow_takes(inst.flags, m.features), sg_vegetation == 0u && (blocks & kSGBlockMoves) == 0u);
    s.normal = snow.normal;
#endif
#ifdef JAGE_WET
#ifdef JAGE_SNOW
    const float wet_share = wet_takes(m.features) * (1.0 - snow.cover);
#else
    const float wet_share = wet_takes(m.features);
#endif
    const WetSurface wet = sg_wet(input.world_position, s.vertex_normal, s.normal, albedo, metallic, sd.smoothness, sd, specular_setup, wet_share, sg_vegetation == 0u && (blocks & kSGBlockMoves) == 0u && wet_ground(inst.flags, m.features));
#endif
    init_brdf(s, albedo, saturate(metallic), specular, saturate(sd.smoothness), specular_setup);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    s.shadow_at = sg_shadow_of(s.geometric_normal, sg_plain_sun(LEAF));
    if ((m.flags & kFlagAlphaPremultiply) != 0u) s.diffuse *= alpha;  // premultiplied transparency: the diffuse term carries the alpha
    // the Lit target's Clear Coat: the coat blocks, their defaults when the stack lacks them
    if (!FLAT && (m.flags & kFlagClearCoat) != 0u) init_clear_coat(s, saturate(sd.coat_mask), saturate(sd.coat_smoothness));
    specular_aa(s, normalize(input.world_normal));
    s.occlusion = sd.occlusion;
    s.receive_shadows = (m.flags & kFlagReceiveShadowsOff) == 0u && (inst.flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.flags & kFlagTransparent) == 0u && (m.features & kFeatureNoDepthNormals) == 0u ? (sg_contact != 0u ? 1u : 2u) : 0u;
    float view_depth = -mul(gCamera.view, float4(input.world_position, 1.0)).z;
    take_sun_visibility(s, input.position.xy, view_depth);
    if (gPush.ssao != 0xFFFFFFFFu && (m.flags & kFlagTransparent) == 0u) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, input.position.xy, s, view_depth));
#ifdef JAGE_WET
    wet_over(s, wet);
#endif
    s.ambient = local_ambient(inst.ambient, s.normal);
    uint probe = (inst.flags >> 8u) & 0xFFu;
    SGForwardOut o;
    float out_alpha = sg_cover(o, m, alpha, input.world_position);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = sg_velocity(input);
    o.depth = input.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = input.view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(0.0, 0.0, 0.0, 0.0);
    o.skin_coverage = float4(0.0, 0.0, 0.0, 0.0);
#endif
    // V = 1: the debug views, compiled into the Debug entries only
    if (V != 0u) { o.color = debug_color(s, input.position.xy, view_depth, probe, debug_lod(gPush.pad1, inst.flags, input.position.xy), -1.0, inst.layers); return o; }
    float3 lit, gi;
    float3 leaf = float3(0.0, 0.0, 0.0);
    if (LEAF) leaf = saturate(sd.translucency) * (leaf_distance > 0.0 ? saturate(4.0 - 4.0 * view_depth / leaf_distance) : 1.0);
#ifdef JAGE_GRAPH_REDUCED
    bool shadows = s.receive_shadows != 0u;
    bool have_main_shadow;
    float main_shadow;
    lit = shade_main_light_through<true, true, -1>(s, input.position.xy, view_depth, inst.layers, shadows, LEAF && any(leaf > 0.0), have_main_shadow, main_shadow);
    lit += shade_additional_lights<true, -1>(s, input.position.xy, view_depth, inst.layers, shadows, have_main_shadow, main_shadow);
    if (LEAF && gCamera.main_light != 0u) {
        LightData sun = light_record(gCamera.main_light - 1u);
        if ((asuint(sun.spot.z) & inst.layers) != 0u) lit += leaf_light(s, leaf, -normalize(sun.direction_type.xyz), sun.color_intensity.rgb * sun.color_intensity.w * main_shadow * main_light_through(s.position));
    }
    if (LEAF) s.diffuse *= 1.0 + leaf;
    gi = global_illumination_reduced<true, true, true>(s, m.flags, input.position.xy, view_depth, probe, sample_sh(ambient_normal(s)));
#else
#if !JAGE_BINDLESS_SLOTS && !JAGE_PROFILE_LOW
    if (FLAT) {
        lit = shade_suns_apart(s, input.position.xy, view_depth, inst.layers);
#ifdef JAGE_GRAPH_SINGLE_PROBE
        gi = global_illumination_reduced<true, false, false>(s, m.flags, input.position.xy, view_depth, probe, sample_sh(ambient_normal(s)));
#else
        gi = global_illumination_reduced<true, false, true>(s, m.flags, input.position.xy, view_depth, probe, sample_sh(ambient_normal(s)));
#endif
    } else
#endif
    {
        if (LEAF) {
            lit = shade_clustered_leaf(s, leaf, input.position.xy, view_depth, inst.layers);
            s.diffuse *= 1.0 + leaf;  // the indirect light the surface has, let through as well
        } else {
            lit = shade_clustered_kept(s, input.position.xy, view_depth, inst.layers);
        }
        gi = global_illumination(s, m.flags, input.position.xy, view_depth, probe);
    }
#endif
    float3 color = (lit + gi + sd.emission) * gCamera.position.w;
#if defined(JAGE_BLENDED) || JAGE_PROFILE_LOW
    bool additive = (m.features & kFeatureAdditiveBlend) != 0u;
#else
    bool additive = false;
#endif
    float3 fogged = mix_medium(color, view_depth, input.world_position, m.fog_max, additive, m.flags);
    o.color = float4(blend_output(fogged, m.flags), out_alpha);
#ifdef JAGE_FORWARD_MOTION
    o.velocity.a = material_reactive(m, o.color);
#endif
    return o;
}

// the Lit graph's play entry, and its Debug entry of a frame with a debug view
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_lit(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_of<0, false, false>(input, front, sd, blocks, use_shading_plane);
#endif
}
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_lit_debug(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_of<1, false, false>(input, front, sd, blocks, use_shading_plane);
#endif
}
// the same of a surface of one colour, after sg_begin_flat
public SGForwardOut sg_forward_lit_flat<let V : uint>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {  // source: own, manual 21 "A Lit graph with one colour"
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<true>(input, sd);
#else
    return sg_forward_lit_of<V, false, true>(input, front, sd, blocks, use_shading_plane);
#endif
}
// the Lit graph with light through leaves, fading out over the last quarter of `distance` (0: everywhere)
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_leaf(SGVaryings input, bool front, SGSurface sd, uint blocks, float distance, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_of<0, true, false>(input, front, sd, blocks, use_shading_plane, distance);
#endif
}
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_leaf_debug(SGVaryings input, bool front, SGSurface sd, uint blocks, float distance, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_of<1, true, false>(input, front, sd, blocks, use_shading_plane, distance);
#endif
}

// Lit graph subsurface path (manual 15 & 21): IS_SKIN true = full skin shading (lookup or split), false = Lit + backlit transmission.
// source: own, manual 21 "Master stack"
SGForwardOut sg_forward_lit_skin_of<let V : uint, let IS_SKIN : bool>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {
    Instance inst = instance_at(input.instance);
    Material m = material_at(sg_material);
    float alpha = sg_forward_alpha(sd, m);
    sg_lod_fade_clip(input.position.xy, inst.lod_fade);
    bool specular_setup = (m.flags & kFlagSpecularWorkflow) != 0u;
    float3 specular = specular_setup ? sd.specular : float3(0, 0, 0);
    float metallic = specular_setup ? 1.0 : sd.metallic;
    float3 albedo = sd.base_color;
    alpha = saturate(alpha);
    if ((m.flags & kFlagAlphaModulate) != 0u) albedo = lerp(float3(1, 1, 1), albedo, alpha);
    Surface s;
    s.position = input.COVERED_POSITION;
    s.normal = sg_normal_ws(input, sd, blocks);
    const float3 plane = geometric_normal_of(input.world_position, normalize(input.world_normal));
    s.geometric_normal = use_shading_plane ? s.normal : plane;
    s.vertex_normal = on_side_of(normalize(input.world_normal), plane);
    s.view = sg_world_view_dir_normalized(input.world_position);
#ifdef JAGE_SNOW
    const SnowCover snow = sg_snow(input.world_position, s.vertex_normal, s.normal, albedo, metallic, specular, sd, specular_setup, IS_SKIN ? 0.0 : snow_takes(inst.flags, m.features), (blocks & kSGBlockMoves) == 0u);
    s.normal = snow.normal;
#endif
#ifdef JAGE_WET
    float wet_share = IS_SKIN ? 0.0 : wet_takes(m.features);
#ifdef JAGE_SNOW
    wet_share *= 1.0 - snow.cover;
#endif
    const WetSurface wet = sg_wet(input.world_position, s.vertex_normal, s.normal, albedo, metallic, sd.smoothness, sd, specular_setup, wet_share, (blocks & kSGBlockMoves) == 0u && wet_ground(inst.flags, m.features));
#endif
    init_brdf(s, albedo, saturate(metallic), specular, saturate(sd.smoothness), specular_setup);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    if ((m.flags & kFlagAlphaPremultiply) != 0u) s.diffuse *= alpha;
    if (!IS_SKIN && (m.flags & kFlagClearCoat) != 0u) init_clear_coat(s, saturate(sd.coat_mask), saturate(sd.coat_smoothness));
    specular_aa(s, normalize(input.world_normal));
    s.occlusion = sd.occlusion;
    s.receive_shadows = (m.flags & kFlagReceiveShadowsOff) == 0u && (inst.flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = (m.flags & kFlagTransparent) == 0u && (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    float view_depth = -mul(gCamera.view, float4(input.world_position, 1.0)).z;
    take_sun_visibility(s, input.position.xy, view_depth);
    Skin sk = init_skin_from_thickness(s, m, sd.thickness, input.COVERED_POSITION, input.world_normal, IS_SKIN);
    if (gPush.ssao != 0xFFFFFFFFu && (m.flags & kFlagTransparent) == 0u) {
        apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, input.position.xy, s, view_depth));
        if (IS_SKIN) apply_skin_screen_occlusion(s, sk);
    }
#ifdef JAGE_WET
    if (!IS_SKIN) wet_over(s, wet);
#endif
    s.ambient = local_ambient(inst.ambient, s.normal);
    uint probe = (inst.flags >> 8u) & 0xFFu;
    SGForwardOut o;
    float out_alpha = sg_cover(o, m, alpha, input.world_position);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = sg_velocity(input);
    o.depth = input.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = input.view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(0.0, 0.0, 0.0, 0.0);
    o.skin_coverage = float4(0.0, 0.0, 0.0, 0.0);
#endif
    if (V != 0u) { o.color = debug_color(s, input.position.xy, view_depth, probe, debug_lod(gPush.pad1, inst.flags, input.position.xy), -1.0, inst.layers); return o; }
    if (IS_SKIN) {
#ifdef JAGE_FORWARD_SKIN
        float3 skin_albedo = saturate(s.diffuse);
        s.diffuse = float3(1.0, 1.0, 1.0);
        float3 skin_diff, skin_spec, gi_diff, gi_spec;
        skin_shade_clustered<true>(s, sk, input.position.xy, view_depth, inst.layers, skin_diff, skin_spec);
        skin_global_illumination<true>(s, sk, m.flags, input.position.xy, view_depth, probe, gi_diff, gi_spec);
        float3 diff_col = (skin_diff + gi_diff) * gCamera.position.w;
        float3 spec_col = (skin_spec + gi_spec + sd.emission) * gCamera.position.w;
        o.skin_diffuse = float4(FINITE_SAMPLE(max(mix_fog_additive(diff_col, view_depth, input.world_position, m.fog_max), float3(0.0, 0.0, 0.0))), 0.0);
        o.skin_coverage = float4(sqrt(skin_albedo), 1.0);
        float3 fogged_spec = (m.features & kFeatureAdditiveBlend) != 0u ? mix_fog_additive(spec_col, view_depth, input.world_position, m.fog_max) : mix_fog(spec_col, view_depth, input.world_position, m.fog_max);
        o.color = float4(blend_output(fogged_spec, m.flags), out_alpha);
        return o;
#else
        float3 skin_diff, skin_spec, gi_diff, gi_spec;
        skin_shade_clustered<false>(s, sk, input.position.xy, view_depth, inst.layers, skin_diff, skin_spec);
        skin_global_illumination<false>(s, sk, m.flags, input.position.xy, view_depth, probe, gi_diff, gi_spec);
        float3 color = (skin_diff + skin_spec + gi_diff + gi_spec + sd.emission) * gCamera.position.w;
        float3 fogged = mix_medium(color, view_depth, input.world_position, m.fog_max, (m.features & kFeatureAdditiveBlend) != 0u, m.flags);
        o.color = float4(blend_output(fogged, m.flags), out_alpha);
        return o;
#endif
    }
    float3 lit = shade_clustered(s, input.position.xy, view_depth, inst.layers);
    float3 trans = skin_transmission_clustered(s, sk, input.position.xy, view_depth, inst.layers);
#ifdef JAGE_SNOW
    trans *= 1.0 - snow.cover;
#endif
    float3 color = (lit + trans + global_illumination(s, m.flags, input.position.xy, view_depth, probe) + sd.emission) * gCamera.position.w;
    float3 fogged = mix_medium(color, view_depth, input.world_position, m.fog_max, (m.features & kFeatureAdditiveBlend) != 0u, m.flags);
    o.color = float4(blend_output(fogged, m.flags), out_alpha);
    return o;
}

// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_lit_skin<let IS_SKIN : bool>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_skin_of<0, IS_SKIN>(input, front, sd, blocks, use_shading_plane);
#endif
}
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_lit_skin_debug<let IS_SKIN : bool>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool use_shading_plane = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    return sg_forward_lit_skin_of<1, IS_SKIN>(input, front, sd, blocks, use_shading_plane);
#endif
}

// The Unlit graph's pass: the base colour and alpha, no lighting; built-in fog when apply_fog is set
// source: own, manual 21 "Master stack"
public SGForwardOut sg_forward_unlit(SGVaryings input, bool front, SGSurface sd, uint blocks, bool apply_fog = false) {
#ifdef JAGE_FORWARD_COVERAGE
    return sg_forward_coverage<false>(input, sd);
#else
    Instance inst = sg_draw_instance(input.instance);
    Material m = material_at(sg_material);
    float alpha = sg_forward_alpha(sd, m);
    sg_lod_fade_clip(input.position.xy, inst.lod_fade);
    float3 base = sd.base_color;
    if ((m.flags & kFlagAlphaModulate) != 0u) base = lerp(float3(1, 1, 1), base, alpha);
    SGForwardOut o;
#ifdef JAGE_FORWARD_MOTION
    o.velocity = sg_velocity(input);
    o.depth = input.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = input.view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(0.0, 0.0, 0.0, 0.0);
    o.skin_coverage = float4(0.0, 0.0, 0.0, 0.0);
#endif
    float3 exposed = base * gCamera.position.w;
    if (apply_fog) exposed = mix_medium(exposed, input.view_depth, input.world_position, 1.0, (m.features & kFeatureAdditiveBlend) != 0u, m.flags);
    o.color = float4(blend_output(exposed, m.flags), sg_cover(o, m, alpha, input.world_position));
#ifdef JAGE_FORWARD_MOTION
    o.velocity.a = material_reactive(m, o.color);
#endif
    return o;
#endif
}
#endif

// Terrain-domain world normal from the master stack's normal block (world, object or tangent over height_normal).
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
float3 sg_terrain_normal_ws(float3 height_normal, SGSurface sd, uint blocks) {
    float3 tx = normalize(float3(1.0, 0.0, 0.0) - height_normal * height_normal.x);
    float3 b = cross(height_normal, tx);
    float3 n = height_normal;
    if ((blocks & kSGBlockNormalTS) != 0u) n = sg_transform_tangent_to_world(sd.normal_ts, float3x3(tx, b, height_normal));
    if ((blocks & kSGBlockNormalOS) != 0u) n = sg_transform_object_to_world_normal(sd.normal_os, false);
    if ((blocks & kSGBlockNormalWS) != 0u) n = sd.normal_ws;
    return sg_normalize_per_pixel(n);
}

// The Lit terrain graph's forward pass: built-in terrain lighting (shadows, contact shadows, GTAO, clipmap GI, probes, fog, specular_off).
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
SGForwardOut sg_terrain_forward_lit_of<let V : uint>(float4 clip_pos, float3 world_position, float4 clip_now, float4 clip_prev, float3 face, float3 height_normal, float specular_off, SGSurface sd, uint blocks, uint flags, uint features, uint layers) {
    float2 pixel = clip_pos.xy;
    bool specular_setup = (flags & kFlagSpecularWorkflow) != 0u;
    float3 specular = specular_setup ? sd.specular : float3(0.0, 0.0, 0.0);
    float metallic = specular_setup ? 1.0 : sd.metallic;
    Surface s;
    s.position = world_position;
    s.normal = sg_terrain_normal_ws(height_normal, sd, blocks);
#ifdef JAGE_TERRAIN_RELIEF
    s.geometric_normal = relief_plane(ddx(world_position), ddy(world_position), height_normal);
#else
    s.geometric_normal = dot(face, face) > 0.0 ? face : height_normal;
#endif
    s.vertex_normal = height_normal;
    s.view = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - world_position);
    float3 base_color = sd.base_color;
#ifdef JAGE_SNOW
    SnowCover snow = sg_snow(world_position, height_normal, s.normal, base_color, metallic, specular, sd, specular_setup, snow_takes(0u, features), true);
    s.normal = snow.normal;
    specular_off *= 1.0 - snow.cover;
#endif
    float smoothness = saturate(sd.smoothness);
    // the shore surf's swash on the graph's surface, as on the built-in one (manual 37, "Shore surf"): found by terrain_eval_surface
    ShoreWet shore = shore_kept();
    if (shore_touches(shore)) {
        base_color = shore_albedo(base_color, shore);
        smoothness = shore_smoothness(smoothness, shore);
        s.normal = shore_normal(s.normal, shore);
    }
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
    float wet_share = wet_takes(features) * (1.0 - saturate(max(shore.wet, shore.level)));
#ifdef JAGE_SNOW
    wet_share *= 1.0 - snow.cover;
#endif
#ifdef JAGE_RELIEF_FIELD
    const ReliefPoint low = relief_kept();
    const WetSurface wet = wet_relief_surface(base_color, smoothness, s.normal, specular_setup ? 0.0 : saturate(metallic), saturate(sd.occlusion), world_position, height_normal, ddx(world_position.xz), ddy(world_position.xz), low.low, low.water, low.puddles, low.soil, sd.puddle, wet_share, wet_ground(0u, features));
#else
    const WetSurface wet = sg_wet(world_position, height_normal, s.normal, base_color, metallic, smoothness, sd, specular_setup, wet_share, wet_ground(0u, features));
#endif
    specular_off *= 1.0 - wet.film;
#endif
    init_brdf(s, base_color, saturate(metallic), specular, smoothness, specular_setup);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    apply_specular_off(s, specular_off, specular_setup ? 0.0 : saturate(sd.metallic));
    if ((flags & kFlagClearCoat) != 0u) init_clear_coat(s, saturate(sd.coat_mask), saturate(sd.coat_smoothness));
    specular_aa(s, height_normal);
    s.occlusion = sd.occlusion;
    s.receive_shadows = (flags & kFlagReceiveShadowsOff) != 0u ? 0u : 1u;
    s.contact_shadow = (features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    float view_depth = -mul(gCamera.view, float4(world_position, 1.0)).z;
    take_sun_visibility(s, pixel, view_depth);
#ifdef JAGE_RELIEF_FIELD
    take_ground_shadow(relief_kept().sun);
#endif
    if (gPush.ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, pixel, s, view_depth));
    // the film lies over the sand's relief: the sand's own occlusion does not shut its mirror
    if (s.screen_ao != 0u && shore_touches(shore)) s.specular_ao = lerp(s.specular_ao, 1.0, shore.level);
#if defined(JAGE_WET) || defined(JAGE_RELIEF_FIELD)
    wet_over(s, wet);
#endif
    SGForwardOut o;
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(clip_now, clip_prev, 0.0);
    o.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(0.0, 0.0, 0.0, 0.0);
    o.skin_coverage = float4(0.0, 0.0, 0.0, 0.0);
#endif
    // V = 1: the debug views, compiled into the Debug entries only
    if (V != 0u) { o.color = debug_color(s, pixel, view_depth, 0u); return o; }
    float3 lit = shade_clustered(s, pixel, view_depth, layers);
    float3 gi = global_illumination(s, flags, pixel, view_depth, 0u);
    o.color = float4(ldr_display_transform(mix_fog((lit + gi + sd.emission) * gCamera.position.w, view_depth, world_position)), 1.0);
    return o;
}

// the Lit terrain graph's play entry, and its Debug entry of a frame with a debug view
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
public SGForwardOut sg_terrain_forward_lit(float4 clip_pos, float3 world_position, float4 clip_now, float4 clip_prev, float3 face, float3 height_normal, float specular_off, SGSurface sd, uint blocks, uint flags, uint features, uint layers) { return sg_terrain_forward_lit_of<0>(clip_pos, world_position, clip_now, clip_prev, face, height_normal, specular_off, sd, blocks, flags, features, layers); }
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
public SGForwardOut sg_terrain_forward_lit_debug(float4 clip_pos, float3 world_position, float4 clip_now, float4 clip_prev, float3 face, float3 height_normal, float specular_off, SGSurface sd, uint blocks, uint flags, uint features, uint layers) { return sg_terrain_forward_lit_of<1>(clip_pos, world_position, clip_now, clip_prev, face, height_normal, specular_off, sd, blocks, flags, features, layers); }

// The Unlit terrain graph's pass: base colour exposed by camera, optional built-in fog, no SSAO or debug view
// source: own, manual 21 "Terrain domain and `TerrainSurface`"
public SGForwardOut sg_terrain_forward_unlit(float4 clip_pos, float3 world_position, float4 clip_now, float4 clip_prev, SGSurface sd, bool apply_fog = false) {
    SGForwardOut o;
    float view_depth = -mul(gCamera.view, float4(world_position, 1.0)).z;
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(clip_now, clip_prev, 0.0);
    o.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = view_depth;
#endif
#ifdef JAGE_FORWARD_SKIN
    o.skin_diffuse = float4(0.0, 0.0, 0.0, 0.0);
    o.skin_coverage = float4(0.0, 0.0, 0.0, 0.0);
#endif
    float3 exposed = sd.base_color * gCamera.position.w;
    if (apply_fog) exposed = mix_fog(exposed, view_depth, world_position);
    o.color = float4(ldr_display_transform(exposed), 1.0);
    return o;
}

// the traced lobe's roughness of a graph's surface: the coat's where there is one, 1 where the material shows no reflection
// source: own, manual 15 "Shared shader records"
float sg_prepass_roughness(SGSurface sd, uint flags) {
    if ((flags & kFlagEnvironmentReflectionsOff) != 0u) return 1.0;
    bool coat = (flags & kFlagClearCoat) != 0u && sd.coat_mask > 0.0;
    return 1.0 - saturate(coat ? sd.coat_smoothness : sd.smoothness);
}
// a terrain graph's mark, its smoothness under the shore's film (terrain_eval_surface)
// source: own, manual 37 "Shore surf"
public float sg_terrain_prepass_mark(SGSurface sd, uint flags, bool lit, uint fog) {
    float rough = sg_prepass_roughness(sd, lit ? flags : kFlagEnvironmentReflectionsOff);
    ShoreWet shore = shore_kept();
    if (lit && shore_touches(shore)) rough = 1.0 - shore_smoothness(1.0 - rough, shore);
    return prepass_mark(rough, fog);
}

#ifndef JAGE_TERRAIN_DOMAIN
// The depth-normals prepass of a graph: the forward pass's alpha clip and fragment normal, linear eye depth
SGDepthNormalsOut sg_depth_normals_of<let FLAT : bool>(SGVaryings input, bool front, SGSurface sd, uint blocks, bool lit, uint fog, bool use_shading_plane) {  // source: own, manual 21 "A Lit graph with one colour"
    Instance inst = sg_stage_instance<FLAT>(input.instance);
    Material m = material_at(sg_material);
    if (kSGClips) sg_alpha(sd, m.flags);
    if (kSGClips) lod_fade_clip(input.position.xy, inst.lod_fade, gCamera.jitter.z);
    SGDepthNormalsOut o;
    const float3 normal = sg_normal_ws(input, sd, blocks);
#ifdef JAGE_FORWARD_SKIN
    o.normal = float4(normal, 2.0 + float(asuint(m.camera_fade.x) & 7u));
#else
    o.normal = float4(normal, 1.0);
#endif
#ifndef JAGE_FORWARD_SKIN
    if (prepass_marks()) o.normal.a = prepass_mark(sg_prepass_roughness(sd, lit ? m.flags : kFlagEnvironmentReflectionsOff), lit && m.fog_max < 1.0 ? kMarkOwnFog : fog);
#endif
    o.depth = input.view_depth;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(inst.layers);
#endif
#if defined(JAGE_PREPASS_PLANE) && !JAGE_PROFILE_LOW
    const float3 receiver = use_shading_plane ? normal : geometric_normal_of(input.world_position, normalize(input.world_normal));
    prepass_sky_out(o, receiver, on_side_of(normalize(input.world_normal), receiver));
#endif
    return o;
}
// source: own, manual 21 "Graph materials"
public SGDepthNormalsOut sg_depth_normals(SGVaryings input, bool front, SGSurface sd, uint blocks, bool lit = true, uint fog = kMarkFogged, bool use_shading_plane = false) { return sg_depth_normals_of<false>(input, front, sd, blocks, lit, fog, use_shading_plane); }
public SGDepthNormalsOut sg_depth_normals_flat(SGVaryings input, bool front, SGSurface sd, uint blocks, bool lit = true, uint fog = kMarkFogged, bool use_shading_plane = false) { return sg_depth_normals_of<true>(input, front, sd, blocks, lit, fog, use_shading_plane); }  // source: own, manual 21 "A Lit graph with one colour"

#if JAGE_SHADOW_PENUMBRA
// Only varyings used by the graph's mask survive in its shadow entry.
// source: own, manual 15 "Cutouts in a soft sun shadow"
public SGVaryings sg_shadow_sample(SGVaryings v, uint tap) {
    float2 d = sun_cutout_offset(tap);
    v.uv0 += d.x * ddx(v.uv0) + d.y * ddy(v.uv0);
    v.uv1 += d.x * ddx(v.uv1) + d.y * ddy(v.uv1);
#ifdef JAGE_COVERED_INPUTS
    v.world_position_depth += d.x * ddx(v.world_position_depth) + d.y * ddy(v.world_position_depth);
#else
    v.world_position += d.x * ddx(v.world_position) + d.y * ddy(v.world_position);
    v.view_depth += d.x * ddx(v.view_depth) + d.y * ddy(v.view_depth);
#endif
    v.world_position_predisplacement += d.x * ddx(v.world_position_predisplacement) + d.y * ddy(v.world_position_predisplacement);
    v.custom0 += d.x * ddx(v.custom0) + d.y * ddy(v.custom0);
    v.custom1 += d.x * ddx(v.custom1) + d.y * ddy(v.custom1);
    v.custom2 += d.x * ddx(v.custom2) + d.y * ddy(v.custom2);
    v.custom3 += d.x * ddx(v.custom3) + d.y * ddy(v.custom3);
    return v;
}

// source: own, manual 15 "Cutouts in a soft sun shadow"
public float4 sg_shadow(SGVaryings input, float2 bounds, bool half_mip) {
    if (!sun_cutout_kept(input.position.xy, gPush.ssao_sampler, bounds, half_mip)) discard;
    lod_fade_clip(input.position.xy, sg_draw_instance(input.instance).lod_fade, 0.0);
    return pack_shadow_depth(input.position.z);
}
#endif

// The shadow caster of a graph: the alpha clip; R32F atlas depth
// source: own, manual 21 "Master stack"
public float4 sg_shadow(SGVaryings input, SGSurface sd) {
    Instance inst = sg_draw_instance(input.instance);
    Material m = material_at(sg_material);
    float alpha = sg_alpha(sd, m.flags);
    lod_fade_clip(input.position.xy, inst.lod_fade, 0.0);
    return pack_shadow_depth(input.position.z);
}

#ifdef JAGE_IMPOSTOR_CAPTURE
public struct SGImpostorCaptureOut {
    public float4 albedo_cov : SV_Target0;
    public float4 normal_occ : SV_Target1;
    public float4 emission_smooth : SV_Target2;
    public float4 trans_metal : SV_Target3;
    public float4 depth_spec : SV_Target4;
    public float4 args0 : SV_Target5;
    public float4 args1 : SV_Target6;
    public float4 args2 : SV_Target7;
};
// source: own, manual 15 "Impostors"
public SGImpostorCaptureOut sg_impostor_capture_out(SGVaryings input, bool front, SGSurface sd, float3 trans_diff, float3 sky_share, uint blocks, bool lit, float leaf_distance = -1.0) {
    Material m = material_at(sg_material);
    float alpha = sg_alpha(sd, m.flags);
    float3 albedo = max(sd.base_color, float3(0.0, 0.0, 0.0));
    if ((m.flags & kFlagAlphaModulate) != 0u) albedo = lerp(float3(1.0, 1.0, 1.0), albedo, saturate(alpha));
    float metallic = lit ? saturate(sd.metallic) : 0.0;
    float smoothness = lit ? saturate(sd.smoothness) : 0.0;
    float3 spec_f0 = float3(0.04, 0.04, 0.04);
    if (lit && (m.flags & kFlagSpecularWorkflow) != 0u) {
        spec_f0 = saturate(sd.specular);
        metallic = -1.0;
    }
    float3 n = sg_normal_ws(input, sd, blocks);
    float occ = lit ? saturate(sd.occlusion) : 1.0;
    SGImpostorCaptureOut o;
    o.albedo_cov = float4(albedo, 1.0);
    o.normal_occ = float4(n, occ);
    o.emission_smooth = float4(max(sd.emission, float3(0.0, 0.0, 0.0)), smoothness);
    bool leaf = leaf_distance >= 0.0;
    o.trans_metal = float4(leaf ? albedo * saturate(sd.translucency) : max(trans_diff, float3(0.0, 0.0, 0.0)), metallic);
    o.depth_spec = float4(input.view_depth, spec_f0.r, spec_f0.g, spec_f0.b);
    // light through leaves: the exponent slot holds -1, the distortion slot the distance it fades out at
    o.args0 = leaf ? float4(leaf_distance, -1.0, 1.0, 1.0) : sg_capture_trans_args0;
    o.args1 = float4(leaf ? float2(1.0, 1.0) : sg_capture_trans_args1, sg_capture_terrain_args.x, sg_capture_terrain_args.y);
    o.args2 = float4(sg_capture_terrain_args.z, sg_capture_terrain_args.w, sg_capture_terrain_called + 2.0 * float(sg_capture_flags), sg_capture_sky_packed(sky_share, n));
    return o;
}
#endif
#endif
