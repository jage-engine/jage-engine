// source: own, manual 15 "Skinned meshes"
// The velocity pass of skinned meshes (skinning.slang writes their vertices).
import bindless;
import common;
#include "bindless_ops.slang"
#include "instance_id.slang"

// The velocity of skinned surfaces: last frame's skinned position through last frame's transform, where this surface is the
// visible one (its view depth matches the forward pass's linear depth).
#if !JAGE_RECORD_TEXTURES
// the records profile reads last frame's vertices as a second stream: a buffer vertex capture wrote is no record a draw reads
StructuredBuffer<uint> gSkinPrevious;
#define skin_previous_at(i) gSkinPrevious[i]
#endif
struct VelocityDraw { float4x4 world; float4x4 prev_world; };
#if JAGE_RECORD_TEXTURES
[vk::binding(8, 2)] StructuredBuffer<VelocityDraw> gVelocityDraws;
#define velocity_draw_at(i) record_at<VelocityDraw, 8>(8u, i)
#else
StructuredBuffer<VelocityDraw> gVelocityDraws;
#define velocity_draw_at(i) gVelocityDraws[i]
#endif
struct VelocityPush { uint draw; uint linear_depth; float tolerance; uint has_previous; };
ConstantBuffer<VelocityPush> gPush;

struct VelocityOut {
    float4 position : SV_Position;
    float4 clip_prev : TEXCOORD0;
    float view_depth : TEXCOORD1;
    float4 clip_now : TEXCOORD2;
};

[shader("vertex")]
#if JAGE_RECORD_TEXTURES
VelocityOut vsVelocity(float3 position : POSITION, float3 previous : TEXCOORD5, uint instance : SV_JageInstance) {
    VelocityDraw d = velocity_draw_at(gPush.draw + instance);
    float3 prev = gPush.has_previous != 0u ? previous : position;
#else
VelocityOut vsVelocity(float3 position : POSITION, uint vertex : SV_VertexID, uint instance : SV_JageInstance) {
    VelocityDraw d = velocity_draw_at(gPush.draw + instance);
    float3 prev = position;
    if (gPush.has_previous != 0u) {
        uint s = vertex * 16u;
        prev = float3(asfloat(skin_previous_at(s)), asfloat(skin_previous_at(s + 1u)), asfloat(skin_previous_at(s + 2u)));
    }
#endif
    float4 world = mul(d.world, float4(position, 1.0));
    VelocityOut o;
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, mul(d.prev_world, float4(prev, 1.0)));
    o.view_depth = -mul(gCamera.view, world).z;
    return o;
}

[shader("fragment")]
float2 fsVelocity(VelocityOut i) : SV_Target0 {
    float scene = bindless_load(gPush.linear_depth, int3(int2(i.position.xy), 0)).r;
    if (abs(scene - i.view_depth) > gPush.tolerance * max(1.0, i.view_depth)) discard;
    return motion_out(i.clip_now, i.clip_prev, 0.0).xy;
}

// The same into the four-channel motion target of a one-sample frame: the pipeline's mask keeps b and a.
[shader("fragment")]
float4 fsVelocityWide(VelocityOut i) : SV_Target0 {
    float scene = bindless_load(gPush.linear_depth, int3(int2(i.position.xy), 0)).r;
    if (abs(scene - i.view_depth) > gPush.tolerance * max(1.0, i.view_depth)) discard;
    return float4(motion_out(i.clip_now, i.clip_prev, 0.0).xy, 0.0, 0.0);
}
