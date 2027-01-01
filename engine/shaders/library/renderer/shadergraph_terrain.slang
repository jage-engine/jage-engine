// source: own, manual 21 "Terrain Surface At Position"
// ShaderGraph TerrainSurfaceAtPosition world-space terrain sampling (manual 42).
module shadergraph_terrain;
__exported import shadergraph;
import terrain_sample;
#include "records_ops.slang"

#if JAGE_BINDLESS_SLOTS && defined(JAGE_TERRAIN_DOMAIN)
import terrain_cdlod_common;
#endif

public static const float kSGNoTerrainHeight = -1.0e9;

// The slots profile's units of the sampled terrain's textures: the terrain's own record, or the fields a mesh material takes (manual 42)
void sg_terrain_sample_units() {
#if JAGE_BINDLESS_SLOTS
#ifdef JAGE_TERRAIN_DOMAIN
    Material m = terrain_material(sg_material);
    bool layered = m.terrain_layer_count != 0u;
    terrain_sample_textures(m.splat_array, layered ? m.base_map : 0u, layered ? 0u : m.base_map);
#else
    Material m = material_at(sg_material);
    terrain_sample_textures(m.splat_array, m.control_array, m.holes_map);
#endif
#endif
}

public struct SGTerrainAt {
    public float height;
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
    public float valid;
    public float terrain;
};

SGTerrainAt sg_terrain_empty(float3 position_ws) {
    float3 abs_pos = position_ws + sg_render_origin;
    SGTerrainAt o;
    o.height = kSGNoTerrainHeight;
    o.albedo = float3(0.5, 0.5, 0.5);
    o.normal_ws = float3(0.0, 1.0, 0.0);
    o.normal_ts = float3(0.0, 0.0, 1.0);
    o.height_normal = float3(0.0, 1.0, 0.0);
    o.specular = 0.0;
    o.smoothness = 0.0;
    o.metallic = 0.0;
    o.planar_uv = float2(abs_pos.x, -abs_pos.z);
    o.far_blend = 0.0;
    o.specular_off = 0.0;
    o.occlusion = 1.0;
    o.valid = 0.0;
    o.terrain = 0.0;
    return o;
}

SGTerrainAt sg_terrain_reach_skip(TerrainSampleSite site, float3 abs_pos, float valid) {
    SGTerrainAt o;
    o.height = site.height;
    o.albedo = float3(0.0, 0.0, 0.0);
    o.normal_ws = site.face;
    o.normal_ts = float3(0.0, 0.0, 1.0);
    o.height_normal = site.face;
    o.specular = 0.0;
    o.smoothness = 0.0;
    o.metallic = 0.0;
    o.planar_uv = float2(abs_pos.x, -abs_pos.z);
    o.far_blend = 0.0;
    o.specular_off = 0.0;
    o.occlusion = 1.0;
    o.valid = valid;
    o.terrain = 1.0;
    return o;
}

SGTerrainAt sg_terrain_finish(uint block, TerrainSampleSite site, float3 position_ws, float2 dpdx, float2 dpdy, float valid) {
    float3 abs_pos = position_ws + sg_render_origin;
    float3 t_pos = float3(position_ws.x, site.height, position_ws.z);
    float distance = length(t_pos - sg_camera_position);
    sg_terrain_sample_units();
    TerrainSurfaceOut s = terrain_sample_surface(block, site, position_ws.xz, sg_gradient(dpdx), sg_gradient(dpdy), distance);
    SGTerrainAt o;
    o.height = site.height;
    o.albedo = s.albedo;
    o.normal_ws = s.normal;
    o.normal_ts = s.normal_ts;
    o.height_normal = s.height_normal;
    o.specular = s.specular;
    o.smoothness = s.smoothness;
    o.metallic = s.metallic;
    o.planar_uv = float2(abs_pos.x, -abs_pos.z);
    o.far_blend = s.far_blend;
    o.specular_off = s.specular_off;
#ifdef JAGE_TERRAIN_NO_MASKS
    o.occlusion = 1.0;
#else
    o.occlusion = s.occlusion;
#endif
    o.valid = valid;
    o.terrain = 1.0;
    return o;
}

float3 sg_terrain_cut_perspective(float3 c, float3 v, float3 d, float3 face, float v_dot_n) {
    float3 ray = v + d;
    float denom = dot(ray, face);
    float min_d = 1e-6 * max(length(ray), 1e-6);
    float safe_d = (abs(denom) >= min_d) ? denom : ((denom < 0.0) ? -min_d : min_d);
    return c + ray * (v_dot_n / safe_d);
}

void sg_terrain_pixel_footprint(float3 t_pos, float3 face, out float2 dpdx, out float2 dpdy) {
    float3 cam_r = sg_matrix_world_to_view[0].xyz;
    float3 cam_u = sg_matrix_world_to_view[1].xyz;
    float w = max(sg_screen_params.x, 1.0);
    float h = max(sg_screen_params.y, 1.0);
    if (!sg_is_perspective()) {
        // sg_ortho_params.xy stores half-width and half-height (1/P00, 1/P11); full span is 2x.
        float step_x = 2.0 * abs(sg_ortho_params.x) / w;
        float step_y = 2.0 * abs(sg_ortho_params.y) / h;
        float3 cam_f = -sg_matrix_world_to_view[2].xyz;
        float denom = dot(cam_f, face);
        float safe_d = (abs(denom) >= 1e-6) ? denom : ((denom < 0.0) ? -1e-6 : 1e-6);
        float3 rx = cam_r * step_x;
        float3 ry = cam_u * step_y;
        float3 dx_w = rx - cam_f * (dot(rx, face) / safe_d);
        float3 dy_w = ry - cam_f * (dot(ry, face) / safe_d);
        dpdx = dx_w.xz;
        dpdy = dy_w.xz;
        return;
    }
    float vz = max(-mul(sg_matrix_world_to_view, float4(t_pos, 1.0)).z, 1e-4);
    float step_x = 2.0 * vz / (w * max(abs(sg_matrix_view_to_clip[0][0]), 1e-6));
    float step_y = 2.0 * vz / (h * max(abs(sg_matrix_view_to_clip[1][1]), 1e-6));
    float3 c = sg_camera_position;
    float3 v = t_pos - c;
    float v_dot_n = dot(v, face);
    float3 tx = sg_terrain_cut_perspective(c, v, cam_r * step_x, face, v_dot_n);
    float3 ty = sg_terrain_cut_perspective(c, v, cam_u * step_y, face, v_dot_n);
    dpdx = (tx - t_pos).xz;
    dpdy = (ty - t_pos).xz;
}

public SGTerrainAt sg_terrain_surface_at_position(float3 position_ws, float reach) {
    uint block = gCamera.terrain_sample.x;
    uint mode = terrain_sample_mode(block);
    if (mode == 0u) return sg_terrain_empty(position_ws);
    TerrainSampleSite site = terrain_sample_locate(block, position_ws);
    if (site.source == 0u) return sg_terrain_empty(position_ws);
    float valid = (site.source == 2u && mode == 2u) ? 1.0 : 0.0;
    if (reach > 0.0 && abs(position_ws.y - site.height) > reach) {
        return sg_terrain_reach_skip(site, position_ws + sg_render_origin, valid);
    }
    float3 t_pos = float3(position_ws.x, site.height, position_ws.z);
    float2 dpdx, dpdy;
    sg_terrain_pixel_footprint(t_pos, site.face, dpdx, dpdy);
    return sg_terrain_finish(block, site, position_ws, dpdx, dpdy, valid);
}

public SGTerrainAt sg_terrain_surface_at_position_gradient(float3 position_ws, float reach, float2 dpdx, float2 dpdy) {
    uint block = gCamera.terrain_sample.x;
    uint mode = terrain_sample_mode(block);
    if (mode == 0u) return sg_terrain_empty(position_ws);
    TerrainSampleSite site = terrain_sample_locate(block, position_ws);
    if (site.source == 0u) return sg_terrain_empty(position_ws);
    float valid = (site.source == 2u && mode == 2u) ? 1.0 : 0.0;
    if (reach > 0.0 && abs(position_ws.y - site.height) > reach) {
        return sg_terrain_reach_skip(site, position_ws + sg_render_origin, valid);
    }
    return sg_terrain_finish(block, site, position_ws, dpdx, dpdy, valid);
}

// Prop-to-terrain base blend weight; returns 0 and records its four arguments during impostor capture.
public float sg_terrain_base_blend(float3 positionWS, float3 normalWS, float height, float falloff, float up, float noise, float height_tex) {
#ifdef JAGE_IMPOSTOR_CAPTURE
    sg_capture_terrain_args = float4(height, falloff, up, noise);
    sg_capture_terrain_called = 1.0;
    return 0.0;
#else
    if (height <= 0.0) return 0.0;
    uint block = gCamera.terrain_sample.x;
    if (terrain_sample_mode(block) == 0u) return 0.0;
    TerrainSampleSite site = terrain_sample_locate(block, positionWS);
    if (site.source == 0u) return 0.0;
    return terrain_base_blend_weight(positionWS.y - site.height, normalWS, height, falloff, up, noise, height_tex);
#endif
}

public float sg_terrain_base_blend(float3 positionWS, float3 normalWS, float height, float falloff, float up, float noise) {
    return sg_terrain_base_blend(positionWS, normalWS, height, falloff, up, noise, terrain_base_blend_noise((positionWS + sg_render_origin).xz));
}
