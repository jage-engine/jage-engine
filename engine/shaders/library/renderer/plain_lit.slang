// source: own, manual 15 "Stand-in surfaces"
// The plain lit surface that stands for a mesh whose material's program is still made: its own shape, static, instanced or skinned.
import bindless;
import derivatives;
import common;
import lighting;
#include "instance_id.slang"
#include "records_ops.slang"
#if !JAGE_BINDLESS_SLOTS
#define PLAIN_FADES 1
#endif
#include "plain_lit_surface.slang"

// DrawPush of lit.slang
struct PlainPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint pad2; };
ConstantBuffer<PlainPush> gPush;

#if JAGE_PROFILE_LOW
ConstantBuffer<Material> gMaterial;
Material plain_material() { return gMaterial; }
#else
Material plain_material() { return material_at(gPush.material); }
#endif

struct PlainVOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD1;
    nointerpolation uint4 instance : TEXCOORD2;  // flags, layers, signed fade and ambient
    float4 clip_prev : TEXCOORD3;
    float4 clip_now : TEXCOORD4;
};

[shader("vertex")]
PlainVOut vsPlain(float3 position : POSITION, float3 normal : NORMAL, float2 uv0 : TEXCOORD0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    PlainVOut o;
    float4 world = mul(inst.world, float4(position, 1.0));
    o.world_position = world.xyz;
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(position, 1.0)));
    o.normal = mul((float3x3)inst.world_inverse_transpose, normal);
    o.uv = uv0;
    o.instance = uint4(inst.flags, inst.layers, asuint(inst.lod_fade), inst.ambient);
    return o;
}

[shader("fragment")]
PlainOut fsPlain(PlainVOut i, bool front : SV_IsFrontFace) {
    bool cut = plain_cut(plain_material(), i.uv, gCamera.texture_lod.x);
#ifdef PLAIN_FADES
    const uint kept = lod_fade_samples(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z, gCamera.sun_visibility.w);
#else
    lod_fade_clip(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z);
#endif
    PlainOut r = plain_lit(i.world_position, plain_normal(i.normal, front), i.position.xy, i.instance.y, (i.instance.x >> 8u) & 0xFFu, (i.instance.x & kInstanceNoReceiveShadows) == 0u, gPush.ssao, gPush.ssao_sampler, i.clip_now, i.clip_prev, i.instance.w);
#ifdef PLAIN_FADES
    r.samples = kept;
#endif
    if (cut) discard;
    return r;
}

[shader("fragment")]
PlainDepthNormalsOut fsPlainDepthNormals(PlainVOut i, bool front : SV_IsFrontFace) {
    bool cut = plain_cut(plain_material(), i.uv, gCamera.texture_lod.x);
    lod_fade_clip(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z);
    PlainDepthNormalsOut o = plain_depth_normals(i.world_position, plain_normal(i.normal, front), i.instance.y);
    if (cut) discard;
    return o;
}
