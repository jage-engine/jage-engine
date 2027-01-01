// source: own, manual 13 "World text"
#define JAGE_SLOTS_2D_WGSL 10
import bindless;
import derivatives;
import common;
import lighting;
#include "instance_id.slang"
#include "records_ops.slang"
#include "../ui/sdf_text.slang"

struct TextPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint scene_sampler; };
ConstantBuffer<TextPush> gPush;

struct TextVertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float3 world : TEXCOORD1;
    nointerpolation float3 normal : TEXCOORD2;
    nointerpolation float2 units : TEXCOORD3;
    nointerpolation float4 face : TEXCOORD4;
    nointerpolation float4 rim : TEXCOORD5;
    nointerpolation float4 field : TEXCOORD6;
    nointerpolation uint layers : TEXCOORD7;
    float4 now : TEXCOORD8;
    float4 previous : TEXCOORD9;
};

[shader("vertex")]
TextVertex vsText(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    float4x4 words = transpose(inst.world_inverse_transpose);
    float4 world = mul(inst.world, float4(position, 1.0));
    TextVertex o;
    o.world = world.xyz;
    o.position = mul(gCamera.view_projection, world);
    o.now = o.position;
    o.previous = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(position, 1.0)));
    o.normal = normalize(cross(mul((float3x3)inst.world, float3(1,0,0)), mul((float3x3)inst.world, float3(0,1,0))));
    o.uv = uv0;
    o.units = uv1;
    o.face = float4(words[0].rgb, words[0].a * words[2].x);
    o.rim = float4(words[1].rgb, 1.0) * (words[1].a * words[2].x);
    o.field = float4(tangent.xy, tangent.z > 0.5 ? -1.0 : (words[2].y > 0.0 ? 2.0 : 0.0), words[2].y);
    o.layers = inst.layers;
    return o;
}

struct TextOut {
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
};

#if JAGE_PROFILE_LOW
ConstantBuffer<Material> gMaterial;
#endif

[shader("fragment")]
TextOut fsText(TextVertex i, bool front : SV_IsFrontFace) {
#if JAGE_PROFILE_LOW
    Material m = gMaterial;
#else
    Material m = material_at(gPush.material);
#endif
    float4 texel = sample_bindless_grad(m.base_map, m.sampler, i.uv, ddx(i.uv), ddy(i.uv));
    SdfCover cover = sdf_text_coverage(texel.r, i.uv, i.units, i.field);
    float4 ink = sdf_text_ink(i.face, i.rim, cover);
    if (i.field.z < 0.0) {
        float3 rgb = select(texel.rgb <= 0.04045, texel.rgb / 12.92, pow((texel.rgb + 0.055) / 1.055, 2.4));
        ink = float4(rgb, 1.0) * (texel.a * i.face.a);
    }
    if (ink.a <= 0.0) discard;
    float depth = -mul(gCamera.view, float4(i.world, 1.0)).z;
    float3 rgb = ink.rgb / max(ink.a, 0.00001);
    if ((m.flags & kFlagUnlit) == 0u) {
        Surface s;
        s.position = i.world;
        s.normal = front ? i.normal : -i.normal;
        s.geometric_normal = s.vertex_normal = s.normal;
        s.view = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - i.world);
        init_brdf(s, rgb, 0.0, float3(0.0), 0.0, false);
        s.occlusion = 1.0;
        s.receive_shadows = 1u;
        s.contact_shadow = 1u;
        s.ambient = local_ambient(0u, s.normal);
        rgb = shade_clustered(s, i.position.xy, depth, i.layers) + global_illumination(s, 0u, i.position.xy, depth, 0u);
    }
    TextOut o;
    o.color = float4(unlit_output(rgb, depth, i.world, m.flags) * ink.a, ink.a);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(i.now, i.previous, ink.a);
    o.depth = depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = depth;
#endif
    return o;
}
