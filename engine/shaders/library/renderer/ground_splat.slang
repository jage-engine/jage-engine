// Lit/GroundSplat: Lit with the ground painted from four global layers by splat weights (manual 15).
#define JAGE_SLOTS_2D_WGSL 9
#define JAGE_GROUND_SPLAT 1
// lit.slang's split of texture units (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 13
#define JAGE_SLOTS_ARRAY 1
#define JAGE_SLOTS_CUBE 0
#include "lit.slang"
#include "instance_id.slang"

// the renderer's global table read as words: a texture handle is a small integer whose float reading is a denormal,
// which Metal flushed to zero through a float load with a dynamic index
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<uint4> gGraphGlobals;
#define ground_word(i) record_load4(7u, (i) * 16u)
#else
StructuredBuffer<uint4> gGraphGlobals;
#define ground_word(i) gGraphGlobals[i]
#endif
// source: own, manual 15 "Options of the Lit material"
float4 ground_global(uint slot) { return asfloat(ground_word(slot)); }

// a layer texture at a coordinate in the game's (bottom-up) uv space; no texture reads white
// source: own, manual 15 "Options of the Lit material"
float3 ground_sample(uint first, float2 uv) {
    uint4 h = ground_word(first);
    if (h.x == 0u) return float3(1.0, 1.0, 1.0);
    return sample_material(h.x, h.y, float2(uv.x, -uv.y)).rgb;
}

// one layer from above at two scales, on steep flanks also from the sides; its brightness drives the height blend
// source: geiss2007, own, manual 15 "Options of the Lit material"
float3 ground_layer(uint first, float2 uv, float height, float3 blend, float tile, float4 colour, float4 mean, out float height01) {
#if JAGE_SLOT_SEPARATE
    // WGSL reads the two scales and the two sides in a loop: one slot ladder site for the four
    float3 r[4];
    r[2] = float3(0.0, 0.0, 0.0);
    r[3] = float3(0.0, 0.0, 0.0);
    for (uint k = 0u; k < 4u; ++k) {
        if (k == 2u ? blend.x <= 0.01 : (k == 3u && blend.z <= 0.01)) continue;
        r[k] = ground_sample(first, k == 0u ? uv / tile : (k == 1u ? uv / (tile * 3.7) + 0.37 : float2(k == 2u ? uv.y : uv.x, height) / tile));
    }
    float3 top = lerp(r[0], r[1], 0.4);
    float3 t = top * blend.y;
    if (blend.x > 0.01) t += r[2] * blend.x;
    if (blend.z > 0.01) t += r[3] * blend.z;
#else
    float3 top = lerp(ground_sample(first, uv / tile), ground_sample(first, uv / (tile * 3.7) + 0.37), 0.4);
    float3 t = top * blend.y;
    if (blend.x > 0.01) t += ground_sample(first, float2(uv.y, height) / tile) * blend.x;
    if (blend.z > 0.01) t += ground_sample(first, float2(uv.x, height) / tile) * blend.z;
#endif
    float3 detail = t / max(mean.rgb, 1e-3);
    height01 = dot(detail, float3(0.3, 0.5, 0.2));
    return colour.rgb * lerp(float3(1.0, 1.0, 1.0), detail, colour.a);
}

// sand, meadow, jungle and rock by sharpened weights, the vertex colour for the rest, the sand line and the jungle's shade
// source: geiss2007, own, manual 15 "Options of the Lit material"
float3 ground_albedo(LitFrag i, uint g) {
    float4 w = max(i.splat, float4(0.0, 0.0, 0.0, 0.0));
    float total = w.x + w.y + w.z + w.w;
    float rest = saturate(1.0 - total);
    if (total < 1e-3) return i.color.rgb;
    float3 n = abs(normalize(i.normal));
    float3 blend = pow(n, float3(6.0, 6.0, 6.0));
    blend /= max(blend.x + blend.y + blend.z, 1e-4);
    float4 tiles = ground_global(g + 20u), weights = ground_global(g + 21u), shade_params = ground_global(g + 22u);
    float height = i.world_position.y + gCamera.world_origin.y;
#if JAGE_SLOT_SEPARATE
    // WGSL draws the four layers in a loop: one read site for all of them
    float3 layer[4];
    float layer_height[4];
    for (uint k = 0u; k < 4u; ++k) layer[k] = ground_layer(g + 3u * k, i.ground_uv, height, blend, tiles[k], ground_global(g + 12u + k), ground_global(g + 16u + k), layer_height[k]);
    float3 sand = layer[0], grass = layer[1], jungle = layer[2], rock = layer[3];
    float hs = layer_height[0], hg = layer_height[1], hj = layer_height[2], hr = layer_height[3];
#else
    float hs, hg, hj, hr;
    float3 sand = ground_layer(g, i.ground_uv, height, blend, tiles.x, ground_global(g + 12u), ground_global(g + 16u), hs);
    float3 grass = ground_layer(g + 3u, i.ground_uv, height, blend, tiles.y, ground_global(g + 13u), ground_global(g + 17u), hg);
    float3 jungle = ground_layer(g + 6u, i.ground_uv, height, blend, tiles.z, ground_global(g + 14u), ground_global(g + 18u), hj);
    float3 rock = ground_layer(g + 9u, i.ground_uv, height, blend, tiles.w, ground_global(g + 15u), ground_global(g + 19u), hr);
#endif
    float4 b = w * saturate(1.0 + weights.x * (float4(hs, hg, hj, hr) - 1.0));
    b = pow(b, float4(1.6, 1.6, 1.6, 1.6));
    b *= total / max(b.x + b.y + b.z + b.w, 1e-4);
    float3 ground = sand * b.x + grass * b.y + jungle * b.z + rock * b.w;
    float shade = lerp(weights.y, weights.z, i.color.a);
    float sand_edge = saturate(4.0 * b.x * (b.y + b.z + b.w) / max(total * total, 1e-4));
    float shaded = b.z / max(total, 1e-4);
    shade *= 1.0 - weights.w * sand_edge;
    shade *= 1.0 - shade_params.x * saturate(0.55 * shaded + 1.8 * shaded * (1.0 - shaded));
    return ground * shade + i.color.rgb * rest;
}

// The stochastic variant (kLitStochastic): the plain functions above stay as they are, so the programs without it keep their code.
// A layer texture through the cells, k its repeats per ground unit, around the layer's mean
float4 ground_cell_read(uint4 h, StochasticCell c, float2 kk) {
    // source: own, manual 15 "Stochastic sampling"
    return sample_bindless_grad(h.x, h.y, stochastic_uv(c, kk), stochastic_grad(c, gLitCells.dx, kk), stochastic_grad(c, gLitCells.dy, kk));
}
// source: own, manual 15 "Stochastic sampling"
float3 ground_cells_sample(uint first, float k, float4 mean) {
    uint4 h = ground_word(first);
    if (h.x == 0u) return float3(1.0, 1.0, 1.0);
    float2 kk = float2(k, -k);
#if JAGE_SLOT_SEPARATE
    // WGSL reads the cells in a loop: one slot ladder site for the three
    float4 cell[3];
    for (uint k = 0u; k < min(max(gLitCells.count, 1u), 3u); ++k) cell[k] = ground_cell_read(h, k == 0u ? gLitCells.a : (k == 1u ? gLitCells.b : gLitCells.c), kk);
    float4 a = cell[0];
    float4 b = gLitCells.count > 1u ? cell[1] : a, c = gLitCells.count > 2u ? cell[2] : a;
#else
    float4 a = ground_cell_read(h, gLitCells.a, kk);
    float4 b = a, c = a;
    if (gLitCells.count > 1u) b = ground_cell_read(h, gLitCells.b, kk);
    if (gLitCells.count > 2u) c = ground_cell_read(h, gLitCells.c, kk);
#endif
    return saturate(stochastic_blend(a, b, c, gLitCells, float4(mean.rgb, 1.0)).rgb);
}
// ground_layer with the top read through the cells
// source: geiss2007, own, manual 15 "Stochastic sampling"
float3 ground_layer_cells(uint first, float2 uv, float height, float3 blend, float tile, float4 colour, float4 mean, out float height01) {
#if JAGE_SLOT_SEPARATE
    // WGSL: the two scales through the cells in one loop, the two sides in another, one slot ladder site each
    float3 scale_read[2], side_read[2];
    for (uint k = 0u; k < 2u; ++k) scale_read[k] = ground_cells_sample(first, 1.0 / (k == 0u ? tile : tile * 3.7), mean);
    side_read[0] = float3(0.0, 0.0, 0.0);
    side_read[1] = float3(0.0, 0.0, 0.0);
    for (uint k = 0u; k < 2u; ++k) {
        if ((k == 0u ? blend.x : blend.z) <= 0.01) continue;
        side_read[k] = ground_sample(first, float2(k == 0u ? uv.y : uv.x, height) / tile);
    }
    float3 top = lerp(scale_read[0], scale_read[1], 0.4);
    float3 t = top * blend.y;
    if (blend.x > 0.01) t += side_read[0] * blend.x;
    if (blend.z > 0.01) t += side_read[1] * blend.z;
#else
    float3 top = lerp(ground_cells_sample(first, 1.0 / tile, mean), ground_cells_sample(first, 1.0 / (tile * 3.7), mean), 0.4);
    float3 t = top * blend.y;
    if (blend.x > 0.01) t += ground_sample(first, float2(uv.y, height) / tile) * blend.x;
    if (blend.z > 0.01) t += ground_sample(first, float2(uv.x, height) / tile) * blend.z;
#endif
    float3 detail = t / max(mean.rgb, 1e-3);
    height01 = dot(detail, float3(0.3, 0.5, 0.2));
    return colour.rgb * lerp(float3(1.0, 1.0, 1.0), detail, colour.a);
}

// ground_albedo through the cells: a cell spans the material's scale in repeats of the sand layer
// source: geiss2007, own, manual 15 "Stochastic sampling"
float3 ground_albedo_cells(LitFrag i, uint g, StochasticParams p) {
    float4 tiles = ground_global(g + 20u), weights = ground_global(g + 21u), shade_params = ground_global(g + 22u);
    p.scale *= tiles.x;
    StochasticCells material_cells = gLitCells;
    gLitCells = stochastic_cells(i.ground_uv, material_gradient(fine_ddx(i.ground_uv)), material_gradient(fine_ddy(i.ground_uv)), p);
    float4 w = max(i.splat, float4(0.0, 0.0, 0.0, 0.0));
    float total = w.x + w.y + w.z + w.w;
    float rest = saturate(1.0 - total);
    if (total < 1e-3) { gLitCells = material_cells; return i.color.rgb; }
    float3 n = abs(normalize(i.normal));
    float3 blend = pow(n, float3(6.0, 6.0, 6.0));
    blend /= max(blend.x + blend.y + blend.z, 1e-4);
    float height = i.world_position.y + gCamera.world_origin.y;
#if JAGE_SLOT_SEPARATE
    // WGSL draws the four layers in a loop: one read site for all of them
    float3 layer[4];
    float layer_height[4];
    for (uint k = 0u; k < 4u; ++k) layer[k] = ground_layer_cells(g + 3u * k, i.ground_uv, height, blend, tiles[k], ground_global(g + 12u + k), ground_global(g + 16u + k), layer_height[k]);
    float3 sand = layer[0], grass = layer[1], jungle = layer[2], rock = layer[3];
    float hs = layer_height[0], hg = layer_height[1], hj = layer_height[2], hr = layer_height[3];
#else
    float hs, hg, hj, hr;
    float3 sand = ground_layer_cells(g, i.ground_uv, height, blend, tiles.x, ground_global(g + 12u), ground_global(g + 16u), hs);
    float3 grass = ground_layer_cells(g + 3u, i.ground_uv, height, blend, tiles.y, ground_global(g + 13u), ground_global(g + 17u), hg);
    float3 jungle = ground_layer_cells(g + 6u, i.ground_uv, height, blend, tiles.z, ground_global(g + 14u), ground_global(g + 18u), hj);
    float3 rock = ground_layer_cells(g + 9u, i.ground_uv, height, blend, tiles.w, ground_global(g + 15u), ground_global(g + 19u), hr);
#endif
    float4 b = w * saturate(1.0 + weights.x * (float4(hs, hg, hj, hr) - 1.0));
    b = pow(b, float4(1.6, 1.6, 1.6, 1.6));
    b *= total / max(b.x + b.y + b.z + b.w, 1e-4);
    float3 ground = sand * b.x + grass * b.y + jungle * b.z + rock * b.w;
    float shade = lerp(weights.y, weights.z, i.color.a);
    float sand_edge = saturate(4.0 * b.x * (b.y + b.z + b.w) / max(total * total, 1e-4));
    float shaded = b.z / max(total, 1e-4);
    shade *= 1.0 - weights.w * sand_edge;
    shade *= 1.0 - shade_params.x * saturate(0.55 * shaded + 1.8 * shaded * (1.0 - shaded));
    gLitCells = material_cells;
    return ground * shade + i.color.rgb * rest;
}

struct SplatVOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float2 uv : TEXCOORD1;
    float4 color : COLOR0;
    nointerpolation uint4 instance : TEXCOORD2;
    nointerpolation uint ambient : TEXCOORD9;
    float4 clip_now : TEXCOORD3;
    float4 clip_prev : TEXCOORD4;
    float view_depth : TEXCOORD5;
    float4 splat : TEXCOORD6;
    float2 ground_uv : TEXCOORD7;
};

// vsMain's transform, plus the weights and the game's uv
// source: own, manual 15 "Options of the Lit material"
SplatVOut splat_vertex(float3 position, float3 normal, float4 tangent, float2 uv0, float4 color, float4 splat, uint instance_id) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = lit_material();
    SplatVOut o;
    float3 world;
    o.position = lit_vertex(inst, m, false, position, normal, world, o.clip_prev);
    o.clip_now = o.position;
    o.view_depth = -mul(gCamera.view, float4(world, 1.0)).z;
    o.world_position = world;
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    float t_sign = (inst.flags & kInstanceNegativeDet) != 0u ? -tangent.w : tangent.w;
    o.tangent = float4(normalize(mul((float3x3)inst.world, tangent.xyz)), t_sign);
    o.uv = base_uv(uv0, m.tiling_offset);
    o.color = color;
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), asuint(inst.bounds_max.w));
    o.ambient = inst.ambient;
    o.splat = splat;
    o.ground_uv = uv0;
    return o;
}

// source: own, manual 15 "Options of the Lit material"
[shader("vertex")]
SplatVOut vsGroundSplat(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, float4 splat : TEXCOORD3, uint instance_id : SV_JageInstance) {
    return splat_vertex(position, normal, tangent, uv0, color, splat, instance_id);
}

// source: own, manual 15 "Options of the Lit material"
LitFrag splat_frag(SplatVOut i) {
    VSOut v;
    v.position = i.position; v.world_position = i.world_position; IF_COVERED(v.world_centre = i.world_position;) v.normal = i.normal; v.tangent = i.tangent; v.uv = i.uv; v.color = i.color;
    v.ambient = i.ambient;
    v.instance = i.instance; v.clip_now = i.clip_now; v.clip_prev = i.clip_prev; v.view_depth = i.view_depth;
    LitFrag f = frag_of(v);
    f.splat = i.splat;
    f.ground_uv = i.ground_uv;
    return f;
}

// source: own, manual 15 "Options of the Lit material"
[shader("fragment")]
FSOut fsGroundSplat(SplatVOut i, bool front : SV_IsFrontFace) {
    FSOut o;
    float share;
    o.color = shade_lit<kLitEveryPath>(splat_frag(i), front, share);
#ifdef JAGE_LIT_CUTOUT
    lit_cover(o, share, i.world_position);
#endif
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(i.clip_now, i.clip_prev, material_reactive(lit_material(), o.color));
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    return o;
}

// source: own, manual 15 "Options of the Lit material"
[shader("fragment")]
DepthNormalsOut fsGroundSplatDepthNormals(SplatVOut i, bool front : SV_IsFrontFace) {
    DepthNormalsOut o = depth_normals<kLitEveryPath>(splat_frag(i), front);
    o.depth = i.view_depth;
    return o;
}

// The specialised entries, drawn on every platform: the uber body with the painted ground spilled registers on the M1
// source: own, manual 15 "Options of the Lit material"
[shader("vertex")]
SplatVOut vsGroundSplatLit<let V : uint>(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, float4 splat : TEXCOORD3, uint instance_id : SV_JageInstance) {
    return splat_vertex(position, normal, tangent, uv0, color, splat, instance_id);
}
// source: own, manual 15 "Options of the Lit material"
[shader("fragment")]
FSOut fsGroundSplatLit<let V : uint>(SplatVOut i, bool front : SV_IsFrontFace) {
    FSOut o;
    float share;
    o.color = shade_lit<V>(splat_frag(i), front, share);
#ifdef JAGE_LIT_CUTOUT
    lit_cover(o, share, i.world_position);
#endif
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(i.clip_now, i.clip_prev, material_reactive(lit_material(), o.color));
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    return o;
}
// source: own, manual 15 "Options of the Lit material"
[shader("fragment")]
DepthNormalsOut fsGroundSplatLitDepthNormals<let V : uint>(SplatVOut i, bool front : SV_IsFrontFace) {
    DepthNormalsOut o = depth_normals<V>(splat_frag(i), front);
    o.depth = i.view_depth;
    return o;
}
