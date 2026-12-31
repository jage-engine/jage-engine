// Shadow caster pass: each shadow view renders its casters into an R32F atlas tile, writing the ndc depth.
import bindless;
import common;
#include "instance_id.slang"
#include "records_ops.slang"

struct ShadowPush { uint instance_base; uint view; uint material; uint coverage; };  // coverage: bit 1 enables the soft sun's cutout, bit 0 its grid phase
ConstantBuffer<ShadowPush> gPush;

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint instance : TEXCOORD1;
    float3 blend_uv : TEXCOORD2;  // particles: the next flipbook frame and its blend
    float alpha : TEXCOORD3;      // particles: the particle colour's alpha
};

// source: own, manual 15 "Shadow casters"
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, float anim_blend : TEXCOORD2, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = material_at(gPush.material);
    VSOut o;
    float3 world = mul(inst.world, float4(position, 1.0)).xyz;
    if (m.wind.x > 0.0) {
        float3 pivot = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz;
        world += wind_sway(m.wind, gCamera.wind, gCamera.clock, pivot + gCamera.world_origin.xyz, position.y, wind_sway_gust(m.wind, pivot).x);
    }
    o.position = mul(caster_view(gPush.view).view_projection, float4(world - caster_view(gPush.view).sphere.xyz, 1.0));
    bool particle = (m.flags & kFlagParticle) != 0u;
    o.uv = particle || (m.flags & kFlagTerrain) != 0u ? uv0 : uv0 * m.tiling_offset.xy + m.tiling_offset.zw;
    o.blend_uv = particle && (m.flags & kFlagFlipbookBlending) != 0u ? float3(uv1, anim_blend) : float3(uv0, 0.0);
    o.alpha = particle ? color.a : 1.0;
    o.instance = gPush.instance_base + instance_id;
    return o;
}

// The same caster from the packed shadow stream (position, the normal as unorm8, uv0): runtime meshes, the particles excepted
// source: own, manual 15 "Shadow casters"
[shader("vertex")]
VSOut vsPacked(float3 position : POSITION, float4 normal : NORMAL, float2 uv0 : TEXCOORD0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = material_at(gPush.material);
    VSOut o;
    float3 world = mul(inst.world, float4(position, 1.0)).xyz;
    if (m.wind.x > 0.0) {
        float3 pivot = mul(inst.world, float4(0.0, 0.0, 0.0, 1.0)).xyz;
        world += wind_sway(m.wind, gCamera.wind, gCamera.clock, pivot + gCamera.world_origin.xyz, position.y, wind_sway_gust(m.wind, pivot).x);
    }
    o.position = mul(caster_view(gPush.view).view_projection, float4(world - caster_view(gPush.view).sphere.xyz, 1.0));
    o.uv = (m.flags & kFlagTerrain) != 0u ? uv0 : uv0 * m.tiling_offset.xy + m.tiling_offset.zw;
    o.blend_uv = float3(uv0, 0.0);
    o.alpha = 1.0;
    o.instance = gPush.instance_base + instance_id;
    return o;
}

// A caster that never clips (no alpha clip, LOD fade, user value dissolve or terrain hole): no discard, so the GPU keeps
// its early depth test and hidden surface removal; fsMain's dynamic clips cost the coast game's dense props that.
[shader("fragment")]  // source: own, manual 15 "Shadow casters"
float4 fsDepth(VSOut i) : SV_Target0 { return pack_shadow_depth(i.position.z); }

#if JAGE_SHADOW_PENUMBRA
// Four rotated samples over two texels. Mixed footprints keep depth on alternate world texels.
// source: own, manual 15 "Cutouts in a soft sun shadow"
bool sun_cutout(uint tex, uint smp, float2 uv, float2 pixel, float opacity, float cutoff) {
    float2 dx = ddx(uv), dy = ddy(uv);
    float2 bounds = float2(1.0, -1.0);
    bool half_mip = true;
    [unroll] for (uint tap = 0u; tap < 4u; ++tap) {
        float2 delta = sun_cutout_offset(tap);
        float mask = sample_bindless_grad(tex, smp, uv + delta.x * dx + delta.y * dy, dx, dy).a;
        float d = mask * opacity - cutoff;
        bounds = float2(min(bounds.x, d), max(bounds.y, d));
        half_mip = half_mip && sun_half_mip(mask, cutoff / max(opacity, 1e-6));
    }
    return sun_cutout_kept(pixel, gPush.coverage, bounds, half_mip);
}
#endif

// source: unity2026-lit-inspector, own, manual 15 "Shadow casters"
[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target0 {
    Instance inst = instance_at(i.instance);
    Material m = material_at(gPush.material);
    lod_fade_clip(i.position.xy, inst.lod_fade, 0.0);
    if ((m.flags & kFlagUserValueFade) != 0u) user_value_fade_clip(i.position.xy, asuint(inst.bounds_max.w), 0.0);
    if ((m.flags & 1) != 0) {
        uint alpha_tex = (m.base_map == 0u && (m.flags & kFlagParticle) != 0u && (m.features & kFeatureSixWaySmoke) != 0u && m.detail_albedo_map != 0u) ? m.detail_albedo_map : m.base_map;
        uint alpha_smp = (alpha_tex == m.base_map) ? m.sampler : m.detail_albedo_sampler;
        // the forward pass's alpha: smoothness in the base alpha clips Lit and Complex Lit on _BaseColor's alpha alone
        bool smoothness_alpha = (m.flags & kFlagSmoothnessAlbedoAlpha) != 0u && (m.flags & kFlagParticle) == 0u && (m.flags & kFlagSimpleLit) == 0u;
#if JAGE_SHADOW_PENUMBRA
        if (gPush.coverage != 0u && alpha_tex != 0u && !smoothness_alpha && (m.flags & (kFlagParticle | kFlagFlipbookBlending)) == 0u) {
            if (!sun_cutout(alpha_tex, alpha_smp, i.uv, i.position.xy, m.base_color.a * alpha_gradient(m, i.blend_uv.y), m.alpha_cutoff)) discard;
        } else
#endif
        {
            float base_alpha = sample_bindless(alpha_tex, alpha_smp, i.uv).a;
            if ((m.flags & kFlagFlipbookBlending) != 0u) base_alpha = lerp(base_alpha, sample_bindless(alpha_tex, alpha_smp, i.blend_uv.xy).a, i.blend_uv.z);
            float alpha = m.base_color.a * (smoothness_alpha ? 1.0 : base_alpha) * i.alpha;
            if ((m.flags & kFlagParticle) == 0u) alpha *= alpha_gradient(m, i.blend_uv.y);
            if (alpha < m.alpha_cutoff) discard;
        }
    }
    float hole = (m.flags & kFlagTerrainHoles) != 0u ? sample_bindless_level(m.holes_map, m.holes_sampler, i.uv, 0.0).r : 1.0;
    if (hole < 0.5) discard;
    return pack_shadow_depth(i.position.z);
}
