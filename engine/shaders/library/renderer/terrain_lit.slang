// Terrain Lit (manual 15).
// the GL device's texture units by type (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_2D_WGSL 5
#define JAGE_SLOTS_ARRAY 5
#define JAGE_SLOTS_CUBE 1
import bindless;
import bindless_array;
import terrain_surface_core;
import derivatives;
import common;
import lighting;
import post_common;
#ifdef JAGE_TERRAIN_CELLS
import stochastic;
#endif
#ifdef JAGE_SNOW
import snow;
#endif
#ifdef JAGE_WET
import wet;
#endif
#include "bindless_ops.slang"
#include "instance_id.slang"
#include "records_ops.slang"

// The uniforms of one layer (GpuTerrainLayer in gpu.hpp)
struct LitTerrainLayer {
    float4 splat_st;             // _Splat_ST
    float4 diffuse_remap_scale;  // _DiffuseRemapScale (w: 1 opacity as density off)
    float4 mask_remap_offset;    // _MaskMapRemapOffset
    float4 mask_remap_scale;     // _MaskMapRemapScale
    float metallic;              // _Metallic
    float smoothness;            // _Smoothness
    float normal_scale;          // _NormalScale
    float smoothness_source;     // _SmoothnessSource: 0 constant times diffuse alpha, 1 diffuse alpha, 2 constant
    float has_mask;              // _LayerHasMask
    uint splat_sampler;          // the layer's samplers: its own textures' states
    uint normal_sampler;
    uint mask_sampler;
    float specular_off;          // 1: suppress direct F0 and environment specular
    float pad0;
    float pad1;
    float pad2;
};
#if JAGE_RECORD_TEXTURES
[vk::binding(9, 2)] StructuredBuffer<LitTerrainLayer> gTerrainLayers;
#else
StructuredBuffer<LitTerrainLayer> gTerrainLayers;
#endif

// lit.slang's push block; the base map passes use `material` only
struct DrawPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint scene_sampler; };
ConstantBuffer<DrawPush> gPush;

struct VSOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;    // xyz: the tangent (cross((0, 0, 1), normal)), w: the bitangent sign
    float2 uv : TEXCOORD1;       // the terrain uv
    nointerpolation uint instance : TEXCOORD2;
    float4 clip_now : TEXCOORD3;
    float4 clip_prev : TEXCOORD4;
    float view_depth : TEXCOORD5;
};
struct FSOut {
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
};

// source: own, manual 15 "Terrain Lit"
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    VSOut o;
    float4 world = mul(inst.world, float4(position, 1.0));
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(position, 1.0)));
    o.view_depth = -mul(gCamera.view, world).z;
    o.world_position = world.xyz;
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    // The terrain grid takes its tangent from the object-space z axis.
    float3 t_os = cross(float3(0.0, 0.0, 1.0), normal);
    float t_sign = (inst.flags & kInstanceNegativeDet) != 0u ? -1.0 : 1.0;
    o.tangent = float4(normalize(mul((float3x3)inst.world, t_os)), t_sign);
    o.uv = uv0;
    o.instance = gPush.instance_base + instance_id;
    return o;
}

#if JAGE_RECORD_TEXTURES
// source: own, manual 15 "Terrain Lit"
LitTerrainLayer layer_data(Material m, uint i) { return record_at<LitTerrainLayer, 7>(9u, m.terrain_layer_first + i); }
#else
// source: own, manual 15 "Terrain Lit"
LitTerrainLayer layer_data(Material m, uint i) { return gTerrainLayers[m.terrain_layer_first + i]; }
#endif

// texture slots read no sampler word: a layer's names the index of its array with its own sampler, 0 the record's (manual 07, "Texture slots")
// source: own, manual 15 "Terrain Lit"
uint layer_array(uint array, uint word) {
#if JAGE_BINDLESS_SLOTS
    return word != 0u ? word : array;
#else
    return array;
#endif
}

// Component sum (source: own, manual 15 "Terrain Lit")
float sum4(float4 v) { return v.x + v.y + v.z + v.w; }

// The control map's texel centres lie on the uv grid.
// source: unity2026-terrain, own, manual 15 "Terrain Lit"
float4 control(Material m, uint group, float2 uv) {
    float texels = float(m.control_size);
    float2 at = (uv * (texels - 1.0) + 0.5) / texels;
    return sample_bindless_array_level(m.control_array, m.control_sampler, at, float(group), 0.0);
}

// The low profile treats every layer as one without a mask.
// source: own, manual 15 "Terrain Lit"
float layer_has_mask(LitTerrainLayer d) {
#if JAGE_PROFILE_LOW
    return 0.0;
#else
    return min(d.has_mask, 1.0);
#endif
}
// 1 for a layer whose mask map gives it no heights of its own
// source: own, manual 15 "Terrain Lit"
float layer_is_plain(LitTerrainLayer d) {
#if JAGE_PROFILE_LOW
    return 1.0;
#else
    return d.has_mask == 1.0 ? 0.0 : 1.0;
#endif
}

#ifdef JAGE_TERRAIN_CELLS
// JAGE/TerrainLitCells: the layers read through the Voronoi cells in the repeats of layer 0 (manual 15, "Stochastic sampling")
static StochasticCells gTerrainCells;
static float2 gTerrainBase;
// source: own, manual 15 "Stochastic sampling"
void terrain_cells(Material m, float2 uv, float2 dx, float2 dy) {
    gTerrainBase = max(abs(layer_data(m, 0u).splat_st.xy), float2(1e-6, 1e-6));
    gTerrainCells = stochastic_cells(uv * gTerrainBase, dx * gTerrainBase, dy * gTerrainBase, stochastic_params(m.fog_pad0));
}
// source: own, manual 15 "Stochastic sampling"
float4 terrain_cell_read(uint t, uint s, float slice, StochasticCell c, float2 k) {
    return sample_bindless_array_grad(t, s, stochastic_uv(c, k), slice, stochastic_grad(c, gTerrainCells.dx, k), stochastic_grad(c, gTerrainCells.dy, k));
}
// source: own, manual 15 "Stochastic sampling"
float4 terrain_cells_map(uint t, uint s, float slice, float2 k, float4 mean) {
    float4 a = terrain_cell_read(t, s, slice, gTerrainCells.a, k);
    float4 b = a, c = a;
    if (gTerrainCells.count > 1u) b = terrain_cell_read(t, s, slice, gTerrainCells.b, k);
    if (gTerrainCells.count > 2u) c = terrain_cell_read(t, s, slice, gTerrainCells.c, k);
    return saturate(stochastic_blend(a, b, c, gTerrainCells, mean));
}
// source: own, manual 15 "Stochastic sampling"
float3 terrain_cell_normal(uint t, uint s, float slice, StochasticCell c, float2 k, float scale, float2 lean) {
    float2 xy = (terrain_cell_read(t, s, slice, c, k).xy * 2.0 - 1.0) * scale;
    return stochastic_upright(float3(xy, sqrt(1.0 - saturate(dot(xy, xy)))), lean);
}
// source: own, manual 15 "Stochastic sampling"
float3 terrain_cells_normal(uint t, uint s, float slice, float2 k, float scale, float2 lean) {
    float3 a = terrain_cell_normal(t, s, slice, gTerrainCells.a, k, scale, lean);
    float3 b = a, c = a;
    if (gTerrainCells.count > 1u) b = terrain_cell_normal(t, s, slice, gTerrainCells.b, k, scale, lean);
    if (gTerrainCells.count > 2u) c = terrain_cell_normal(t, s, slice, gTerrainCells.c, k, scale, lean);
    return stochastic_normals(a, b, c, gTerrainCells);
}
#endif

// Each layer samples its own slice at the terrain uv.
// source: unity2026-layers, own, manual 15 "Terrain Lit"
float4 layer_map(Material m, uint t, uint s, LitTerrainLayer d, uint layer, float2 uv, float2 dx, float2 dy) {
    return sample_bindless_array_grad(layer_array(t, s), s, uv * d.splat_st.xy + d.splat_st.zw, float(layer), dx * d.splat_st.xy, dy * d.splat_st.xy);
}
// the remapped colour, the raw alpha
// source: unity2026-layers, own, manual 15 "Terrain Lit"
float4 layer_diffuse(Material m, LitTerrainLayer d, uint layer, float2 uv, float2 dx, float2 dy) {
    float4 diffuse = float4(0.5, 0.5, 0.5, 1.0);
    if (m.splat_array != 0u) {
#ifdef JAGE_TERRAIN_CELLS
        if (d.pad0 != 0.0) diffuse = terrain_cells_map(layer_array(m.splat_array, d.splat_sampler), d.splat_sampler, float(layer), d.splat_st.xy / gTerrainBase, stochastic_mean_rgb(d.pad1));
        else
#endif
        diffuse = layer_map(m, m.splat_array, d.splat_sampler, d, layer, uv, dx, dy);
    }
    return float4(diffuse.rgb * d.diffuse_remap_scale.rgb, diffuse.a);
}
// The layer remap applies even without a mask map.
// source: unity2026-layers, own, manual 15 "Terrain Lit"
float4 layer_mask(Material m, LitTerrainLayer d, uint layer, float2 uv, float2 dx, float2 dy) {
    float4 mask = float4(0.5, 0.5, 0.5, 0.5);
#if !JAGE_PROFILE_LOW
    if ((m.flags & kFlagMaskMap) != 0u && d.has_mask != 0.0) {
#ifdef JAGE_TERRAIN_CELLS
        if (d.pad0 != 0.0) mask = terrain_cells_map(layer_array(m.mask_array, d.mask_sampler), d.mask_sampler, float(layer), d.splat_st.xy / gTerrainBase, stochastic_mean_rgba(d.pad2));
        else
#endif
        mask = layer_map(m, m.mask_array, d.mask_sampler, d, layer, uv, dx, dy);
    }
#endif
    return lerp(float4(0.5, 0.5, 0.5, 0.5), mask, layer_has_mask(d)) * d.mask_remap_scale + d.mask_remap_offset;
}
// source: unity2026-layers, own, manual 15 "Terrain Lit"
float3 layer_normal(Material m, LitTerrainLayer d, uint layer, float2 uv, float2 dx, float2 dy) {
    if (m.normal_array == 0u) return float3(0.0, 0.0, 1.0);
#ifdef JAGE_TERRAIN_CELLS
    if (d.pad0 != 0.0) return terrain_cells_normal(layer_array(m.normal_array, d.normal_sampler), d.normal_sampler, float(layer), d.splat_st.xy / gTerrainBase, d.normal_scale, stochastic_lean(d.pad0));
#endif
    float2 xy = (layer_map(m, m.normal_array, d.normal_sampler, d, layer, uv, dx, dy).xy * 2.0 - 1.0) * d.normal_scale;
    return float3(xy, sqrt(1.0 - saturate(dot(xy, xy))));
}

// Alpha is the group's total paint before the layers split it.
struct GroupSurface { float3 albedo; float metallic; float smoothness; float occlusion; float specular_off; float3 normal_ts; float alpha; };
// Only the maps that decide the weights are needed before the blend.
// source: unity2026-terrain, unity2026-layers, own, manual 15 "Terrain Lit"
GroupSurface splat_group(Material m, uint group, float2 uv, float2 dx, float2 dy) {
    float4 w = control(m, group, uv);
    bool few = m.terrain_layer_count <= 4u, heights = few && (m.flags & kFlagHeightBlend) != 0u, opacities = few && !heights;
    float4 first[4];  // the masks of a height blend, the diffuse texels of opacities as density
    float4 deciding = float4(0.0, 0.0, 0.0, 0.0), density_off = deciding, plain = deciding;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        first[k] = float4(0.0, 0.0, 0.0, 0.0);
        uint layer = group * 4u + k;
        if (layer >= m.terrain_layer_count) w[k] = 0.0;
        if (few && w[k] > 0.0) {
            LitTerrainLayer d = layer_data(m, layer);
            if (heights) first[k] = layer_mask(m, d, layer, uv, dx, dy);
            else first[k] = layer_diffuse(m, d, layer, uv, dx, dy);
            deciding[k] = heights ? first[k].b : first[k].a;
            density_off[k] = d.diffuse_remap_scale.w;
            plain[k] = layer_is_plain(d);
        }
    }
    GroupSurface gs;
    gs.alpha = sum4(w);
    if (heights) {
        w = terrain_blend_band(w, deciding, plain, m.height_transition);
    } else if (opacities) {
        w *= lerp(w + deciding, 1.0, saturate(density_off));
    }
    float total = sum4(w);
    float4 share = w / (total > 0.0 ? total : 1.0);
    gs.albedo = float3(0.0, 0.0, 0.0);
    float3 n = float3(0.0, 0.0, 0.0);
    gs.smoothness = 0.0;
    gs.metallic = 0.0;
    gs.occlusion = 0.0;
    float spec_off = 0.0;
    [unroll] for (uint j = 0u; j < 4u; ++j) {
        if (share[j] > 0.0) {
            uint layer = group * 4u + j;
            LitTerrainLayer d = layer_data(m, layer);
            float4 diffuse = first[j], mask = first[j];
            if (!opacities) diffuse = layer_diffuse(m, d, layer, uv, dx, dy);
            if (!heights) mask = layer_mask(m, d, layer, uv, dx, dy);
            float own = d.smoothness_source < 0.5 ? d.smoothness * diffuse.a : (d.smoothness_source < 1.5 ? diffuse.a : d.smoothness);
            float masked = layer_has_mask(d);
            gs.albedo += diffuse.rgb * share[j];
            n += layer_normal(m, d, layer, uv, dx, dy) * share[j];
            gs.smoothness += share[j] * lerp(own, mask.a, masked);
            gs.metallic += share[j] * lerp(d.metallic, mask.r, masked);
            gs.occlusion += share[j] * lerp(d.mask_remap_scale.g + d.mask_remap_offset.g, mask.g, masked);
            spec_off += share[j] * d.specular_off;
        }
    }
    gs.specular_off = saturate(spec_off);
    gs.normal_ts = dot(n, n) > 0.0 ? normalize(n) : float3(0.0, 0.0, 1.0);
    return gs;
}

// The terrain's normal uses the rows (-tangent, bitangent, normal)
// source: own, manual 15 "Terrain Lit"
float3 terrain_normal(VSOut i, float3 n_ts) {
    float3 n = normalize(i.normal);
    float3 t = normalize(i.tangent.xyz);
    float3 b = cross(n, t) * i.tangent.w;
    return normalize(-t * n_ts.x + b * n_ts.y + n * n_ts.z);
}

// Entry points discard as their last statement: on Apple M1 GPUs an earlier discard leaves undefined colour targets
// source: own, manual 15 "Terrain Lit"
bool in_hole(Material m, float2 uv) {
    float hole = (m.flags & kFlagTerrainHoles) != 0u ? sample_bindless_level(m.holes_map, m.holes_sampler, uv, 0.0).r : 1.0;
    return hole < 0.5;
}

// source: own, manual 15 "Terrain Lit"
void build_surface<let D : uint>(VSOut i, Material m, Instance inst, float3 albedo, float metallic, float smoothness, float occlusion, float specular_off, float3 normal, inout Surface s) {
#ifdef JAGE_SNOW
    // the lying snow (manual 38, "Lying snow"), under the decals
    SnowCover snow = snow_on(i.world_position, normalize(i.normal), normal, occlusion, snow_takes(inst.flags, m.features));
    albedo = snow_over(albedo, kSnowColour, snow.cover);
    metallic *= 1.0 - snow.cover;
    specular_off *= 1.0 - snow.cover;
    smoothness = snow_over(smoothness, kSnowSmoothness, snow.cover);
    occlusion = snow_over(occlusion, snow.occlusion, snow.cover);
    normal = snow.normal;
#endif
    if (D != 0u) {
        DecalBuffers dec = decal_buffers(i.position.xy);
        if (dec.active) {
            albedo = under_decals(albedo, dec.albedo);
            if (dec.normal.a < 1.0) normal = normalize(under_decals(normal, dec.normal));
            metallic = under_decals(metallic, dec.maos.a, dec.maos.r);
            occlusion = under_decals(occlusion, dec.maos.a, dec.maos.g);
            smoothness = under_decals(smoothness, dec.maos.a, dec.maos.b);
        }
    }
#ifdef JAGE_WET
    // the rain's film and puddles (manual 38) over the decals, not on the snow; a terrain's _PuddleMap has the detail mask's slot
#ifdef JAGE_SNOW
    const float wet_share = wet_takes(m.features) * (1.0 - snow.cover);
#else
    const float wet_share = wet_takes(m.features);
#endif
    WetSurface wet = wet_surface(albedo, smoothness, normal, metallic, occlusion, i.world_position, normalize(i.normal), ddx(i.world_position.xz), ddy(i.world_position.xz), wet_authored(m.detail_mask, m.detail_mask_sampler, i.uv), wet_share, wet_ground(inst.flags, m.features));
    specular_off *= 1.0 - wet.film;
#endif
    s.position = i.world_position;
    s.normal = normal;
    s.view = normalize(gCamera.position.xyz - i.world_position);
    init_brdf(s, albedo, metallic, float3(0.0, 0.0, 0.0), smoothness, false);
#ifdef JAGE_SNOW
    s.snow_turn = snow.turn;
#endif
    apply_specular_off(s, specular_off, metallic);
    specular_aa(s, normalize(i.normal));
    s.occlusion = occlusion;
    s.receive_shadows = (m.flags & kFlagReceiveShadowsOff) == 0u && (inst.flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = 1u;
    take_sun_visibility(s, i.position.xy, i.view_depth);
    if (gPush.ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, i.position.xy, s, i.view_depth));
#ifdef JAGE_WET
    wet_over(s, wet);
#endif
}

// The lighting of one blended surface, without fog
// source: own, manual 15 "Terrain Lit"
float3 shade_surface<let D : uint>(VSOut i, Material m, Instance inst, float3 albedo, float metallic, float smoothness, float occlusion, float specular_off, float3 normal, inout Surface s) {
    build_surface<D>(i, m, inst, albedo, metallic, smoothness, occlusion, specular_off, normal, s);
    uint probe = (inst.flags >> 8u) & 0xFFu;
    float3 lit = shade_clustered(s, i.position.xy, i.view_depth, inst.layers);
    return (lit + global_illumination(s, m.flags, i.position.xy, i.view_depth, probe)) * gCamera.position.w;
}

// The base map and a group of layers share the lighting call.
// source: own, manual 15 "Terrain Lit"
float3 group_light<let D : uint>(VSOut i, Material m, Instance inst, Surface s, bool basemap, uint g, float2 dx, float2 dy) {
    GroupSurface gs;
    float3 normal = normalize(i.normal);
    if (basemap) {
        float4 base = bindless_sample_grad(m.base_map, m.sampler, i.uv, dx, dy);
        gs.albedo = base.rgb;
        gs.metallic = bindless_sample_grad(m.metallic_gloss_map, m.sampler, i.uv, dx, dy).r;
        gs.smoothness = base.a;
        gs.occlusion = 1.0;
        gs.specular_off = (m.features & kFeatureSpecularOff) != 0u ? 1.0 : 0.0;
        gs.alpha = 1.0;
        gs.normal_ts = float3(0.0, 0.0, 1.0);
    } else {
        gs = splat_group(m, g, i.uv, dx, dy);
        normal = terrain_normal(i, gs.normal_ts);
    }
    float3 lit = float3(0.0, 0.0, 0.0);
    if (gs.alpha > 0.0) lit = shade_surface<D>(i, m, inst, gs.albedo, gs.metallic, gs.smoothness, gs.occlusion, gs.specular_off, normal, s) * gs.alpha;
    return lit;
}

// source: own, manual 15 "Terrain Lit"
float4 shade<let D : uint, let V : uint>(VSOut i) {
    Instance inst = instance_at(i.instance);
    Material m = material_at(gPush.material);
    lod_fade_clip(i.position.xy, inst.lod_fade, gCamera.jitter.z);
    float2 dx = material_gradient(fine_ddx(i.uv)), dy = material_gradient(fine_ddy(i.uv));
#ifdef JAGE_TERRAIN_CELLS
    terrain_cells(m, i.uv, dx, dy);
#endif
    Surface s;
    init_brdf(s, float3(0, 0, 0), 0.0, float3(0, 0, 0), 0.0, false);
    s.vertex_normal = normalize(i.normal);
    s.geometric_normal = geometric_normal_of(i.world_position, s.vertex_normal);
    float camera_distance = length(gCamera.position.xyz - i.world_position);
    if (V != 0u) {
        if (camera_distance > m.basemap_distance && m.base_map != 0) {
            float4 base = bindless_sample_grad(m.base_map, m.sampler, i.uv, dx, dy);
            float metallic = bindless_sample_grad(m.metallic_gloss_map, m.sampler, i.uv, dx, dy).r;
            float base_spec_off = (m.features & kFeatureSpecularOff) != 0u ? 1.0 : 0.0;
            build_surface<D>(i, m, inst, base.rgb, metallic, base.a, 1.0, base_spec_off, normalize(i.normal), s);
        } else {
            GroupSurface gs = splat_group(m, 0u, i.uv, dx, dy);
            build_surface<D>(i, m, inst, gs.albedo, gs.metallic, gs.smoothness, gs.occlusion, gs.specular_off, terrain_normal(i, gs.normal_ts), s);
        }
#ifdef JAGE_TERRAIN_CELLS
        if (gCamera.debug_view == 27u) return float4(stochastic_cell_colour(gTerrainCells), 1.0);
#endif
        return debug_color(s, i.position.xy, i.view_depth, (inst.flags >> 8u) & 0xFFu);
    }
    float3 color = float3(0, 0, 0);
    const bool basemap = camera_distance > m.basemap_distance && m.base_map != 0;
#ifdef JAGE_TERRAIN_ONE_GROUP
    color = group_light<D>(i, m, inst, s, basemap, 0u, dx, dy);
#else
    // the bound is the draw's own: a bound of the pixel's would make every layer's sampler index a pixel's too (manual 07)
    uint groups = max(1u, (min(m.terrain_layer_count, 65536u) + 3u) / 4u);
    for (uint g = 0; g < groups; ++g) {
        if (g == 0u || !basemap) color += group_light<D>(i, m, inst, s, basemap, g, dx, dy);
    }
#endif
    return float4(ldr_display_transform(mix_fog(color, i.view_depth, i.world_position)), 1.0);
}

// source: own, manual 15 "Terrain Lit"
FSOut forward<let D : uint, let V : uint>(VSOut i) {
    bool hole = in_hole(material_at(gPush.material), i.uv);
    FSOut o;
    o.color = shade<D, V>(i);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(i.clip_now, i.clip_prev, 0.0);
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    if (hole) discard;
    return o;
}
// the forward entries: without the decal buffers, and with them in a frame with DBuffer decals; the Debug pair in a frame with a debug view
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
FSOut fsMain(VSOut i) { return forward<0, 0>(i); }
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
FSOut fsMainDBuffer(VSOut i) { return forward<1, 0>(i); }
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
FSOut fsMainDebug(VSOut i) { return forward<0, 1>(i); }
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
FSOut fsMainDBufferDebug(VSOut i) { return forward<1, 1>(i); }

// The depth-normals prepass clips holes and uses the first group's mixed normal map.
struct DepthNormalsOut {
    float4 normal : SV_Target0; float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;  // the rendering layers, when a feature asks for them (lit.slang)
#endif
    PREPASS_PLANE_TARGET
};
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
DepthNormalsOut fsDepthNormals(VSOut i) {
    Instance inst = instance_at(i.instance);
    Material m = material_at(gPush.material);
    lod_fade_clip(i.position.xy, inst.lod_fade, gCamera.jitter.z);
    bool hole = in_hole(m, i.uv);
    float2 dx = material_gradient(fine_ddx(i.uv)), dy = material_gradient(fine_ddy(i.uv));
#ifdef JAGE_TERRAIN_CELLS
    terrain_cells(m, i.uv, dx, dy);
#endif
    float3 n = normalize(i.normal);
    if (m.normal_array != 0 && length(gCamera.position.xyz - i.world_position) <= m.basemap_distance) n = terrain_normal(i, splat_group(m, 0u, i.uv, dx, dy).normal_ts);
    DepthNormalsOut o;
    o.normal = float4(n, 1.0);
    if (prepass_marks()) {
        bool base = length(gCamera.position.xyz - i.world_position) > m.basemap_distance && m.base_map != 0;
        o.normal.a = prepass_mark(1.0 - (base ? bindless_sample_grad(m.base_map, m.sampler, i.uv, dx, dy).a : splat_group(m, 0u, i.uv, dx, dy).smoothness), kMarkFogged);
    }
    o.depth = i.view_depth;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(inst.layers);
#endif
#if defined(JAGE_PREPASS_PLANE) && !JAGE_PROFILE_LOW
    const float3 receiver = geometric_normal_of(i.world_position, normalize(i.normal));
    prepass_sky_out(o, receiver, normalize(i.normal));
#endif
    if (hole) discard;
    return o;
}

// ---- The base map: _MainTex (albedo, smoothness) and _MetallicTex -----------------------------------
// source: own, manual 15 "Terrain Lit"
[shader("vertex")]
FullscreenOut vsBasemap(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
float4 fsBasemapAlbedo(FullscreenOut i) : SV_Target0 {
    Material m = material_at(gPush.material);
    float2 dx = fine_ddx(i.uv), dy = fine_ddy(i.uv);
    float4 sum = float4(0, 0, 0, 0);
    uint groups = max(1u, (min(m.terrain_layer_count, 65536u) + 3u) / 4u);
    for (uint g = 0; g < groups; ++g) {
        GroupSurface gs = splat_group(m, g, i.uv, dx, dy);
        sum += float4(gs.albedo, gs.smoothness) * gs.alpha;
    }
    return sum;
}
// source: own, manual 15 "Terrain Lit"
[shader("fragment")]
float4 fsBasemapMetallic(FullscreenOut i) : SV_Target0 {
    Material m = material_at(gPush.material);
    float2 dx = fine_ddx(i.uv), dy = fine_ddy(i.uv);
    float sum = 0.0;
    uint groups = max(1u, (min(m.terrain_layer_count, 65536u) + 3u) / 4u);
    for (uint g = 0; g < groups; ++g) {
        GroupSurface gs = splat_group(m, g, i.uv, dx, dy);
        sum += gs.metallic * gs.alpha;
    }
    return float4(sum, 0.0, 0.0, 1.0);
}
