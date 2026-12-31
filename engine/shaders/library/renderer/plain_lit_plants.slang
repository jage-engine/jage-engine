// source: own, manual 15 "Stand-in surfaces"
// The plain lit surface that stands for a plant whose material's program is still made: placed, leaned and blown as the plant's own stages do.
#define JAGE_SLOTS_2D 8
#define JAGE_SLOTS_ARRAY 5
#define JAGE_SLOTS_CUBE 1
import shadergraph;
import shadergraph_vegetation;
import records;
#include "instance_id.slang"
#include "records_ops.slang"
#include "plain_lit_surface.slang"

[shader("vertex")]
VegVaryings vsPlainPlants(SGAttributes input, uint instance_id : SV_JageInstance) { return veg_vertex(input, instance_id, false); }

[shader("fragment")]
PlainOut fsPlainPlants(VegVaryings i, bool front : SV_IsFrontFace) {
    bool cut = plain_cut(material_at(gPush.material), i.uv0.xy, gCamera.texture_lod.x);
    PlainOut r = plain_lit(i.world_position, plain_normal(i.world_normal, front), i.position.xy, 1u, 0u, true, gPush.ssao, gPush.ssao_sampler, i.clip_now, i.clip_prev);
    if (cut) discard;
    return r;
}

[shader("fragment")]
PlainDepthNormalsOut fsPlainPlantsDepthNormals(VegVaryings i, bool front : SV_IsFrontFace) {
    bool cut = plain_cut(material_at(gPush.material), i.uv0.xy, gCamera.texture_lod.x);
    PlainDepthNormalsOut o = plain_depth_normals(i.world_position, plain_normal(i.world_normal, front), 1u);
    if (cut) discard;
    return o;
}

[shader("vertex")]
VegVaryings vsPlainPlantsShadow(SGAttributes input, uint instance_id : SV_JageInstance) { return veg_vertex(input, instance_id, true); }

[shader("fragment")]
float4 fsPlainPlantsShadow(VegVaryings i) : SV_Target0 {
    bool cut = plain_cut(material_at(gPush.material), i.uv0.xy, 0.0);
    float4 r = pack_shadow_depth(i.position.z);
    if (cut) discard;
    return r;
}
