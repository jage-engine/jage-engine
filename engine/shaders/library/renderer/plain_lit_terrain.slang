// source: own, manual 15 "Stand-in surfaces"
// The plain lit surface that stands for the world terrain while its program is still made: the ground's own height, its cut quads left out.
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_ARRAY 5
#define JAGE_SLOTS_CUBE 1
import terrain_cdlod_common;
import records;
#include "records_ops.slang"
#include "plain_lit_surface.slang"

// TerrainPush of terrain_cdlod.slang
struct PlainPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint view_or_sampler; uint draw_base; uint draw_stride; uint pad2; uint pad3; };
ConstantBuffer<PlainPush> gPush;
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordDrawBuffer, 2)] StructuredBuffer<uint> gDrawBuffer;
#else
StructuredBuffer<uint> gDrawBuffer;
#endif

[shader("vertex")]
TerrainVOut vsPlainTerrain(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    return terrain_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, position, instance_id);
}

[shader("fragment")]
PlainOut fsPlainTerrain(TerrainVOut i) {
    TerrainFrame f = terrain_frame(gDrawBuffer);
    bool cut = terrain_cut(f, i.slot_level.x, i.local_grid.xy);
    PlainOut r = plain_lit(i.world_position, terrain_pixel_normal(f, i), i.position.xy, f.layers, 0u, true, gPush.ssao, gPush.ssao_sampler, i.clip_now, i.clip_prev);
    if (cut) discard;
    return r;
}

[shader("fragment")]
PlainDepthNormalsOut fsPlainTerrainDepthNormals(TerrainVOut i) {
    TerrainFrame f = terrain_frame(gDrawBuffer);
    bool cut = terrain_cut(f, i.slot_level.x, i.local_grid.xy);
    PlainDepthNormalsOut o = plain_depth_normals(i.world_position, terrain_pixel_normal(f, i), f.layers);
    if (cut) discard;
    return o;
}

[shader("vertex")]
TerrainShadowVOut vsPlainTerrainShadow(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    return terrain_shadow_vs(gDrawBuffer, gPush.draw_base, gPush.draw_stride, gPush.view_or_sampler, position, instance_id);
}

[shader("fragment")]
float4 fsPlainTerrainShadow(TerrainShadowVOut i) : SV_Target0 {
    bool cut = terrain_cut(terrain_frame(gDrawBuffer), i.slot_level.x, i.local_grid.xy);
    float4 r = pack_shadow_depth(i.position.z);
    if (cut) discard;
    return r;
}
