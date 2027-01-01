// Particles Lit, Simple Lit and Unlit (manual 15).
// WGSL's units hold the material's textures and the passes' reads not bound by name (manual 07, "Pass textures")
#define JAGE_SLOTS_2D_WGSL 10
import bindless;
import common;
import lighting;
import water_under;
#include "bindless_ops.slang"
#include "instance_id.slang"
#include "records_ops.slang"

// lit.slang's push block; depth (linear view depth, R32F) and opaque: camera textures, 0xFFFFFFFF when absent.
// A transparent draw has no occlusion: its ssao and ssao_sampler are the water's front depth (linear view depth, R32F) and its sampler.
struct DrawPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint scene_sampler; };
ConstantBuffer<DrawPush> gPush;
#include "depth_behind.slang"

struct VSOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float2 uv : TEXCOORD1;          // the maps' uv
    float3 blend_uv : TEXCOORD2;    // the next flipbook frame's uv and the blend
    float4 color : COLOR0;
    nointerpolation uint3 instance : TEXCOORD3;  // flags, layers and signed LOD fade
    float4 clip_now : TEXCOORD4;
    float4 clip_prev : TEXCOORD5;
    float view_depth : TEXCOORD6;
    nointerpolation uint graph_motion : TEXCOORD7;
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

// The stream contains only finite binary16 values. Subnormals have no implicit leading one.
// source: khronos-data-format
float3 unpack_motion(uint3 packed) {
    uint3 magnitude = packed & 0x7fffu;
    uint3 sign_bits = (packed & 0x8000u) << 16u;
    float3 normal = asfloat((magnitude << 13u) + 0x38000000u);
    float3 small = float3(magnitude) * (1.0 / 16777216.0);
    return asfloat(sign_bits | asuint(select(magnitude < 0x400u, small, normal)));
}

// The particle vertex streams: UV (TEXCOORD0), UV2 (TEXCOORD1, flipbook blend's next frame), AnimBlend (TEXCOORD2)
// source: own, manual 15 "Particles"
[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, float anim_blend : TEXCOORD2, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    Material m = material_at(gPush.material);
    VSOut o;
    float4 world = mul(inst.world, float4(position, 1.0));
    o.position = mul(gCamera.view_projection, world);
    o.clip_now = o.position;
    float3 previous = position;
    float sign_t = tangent.w;
    float weight = anim_blend;
    // Graph quads tag motion with a handedness outside the ordinary range of -1 to 1.
    o.graph_motion = ((asuint(tangent.w) >> 28u) == 12u && (asuint(anim_blend) >> 28u) == 3u) ? 1u : 0u;
    if (o.graph_motion != 0u) {
        uint a = asuint(tangent.w), b = asuint(anim_blend);
        previous -= unpack_motion(uint3(a & 65535u, ((a >> 16u) & 4095u) | ((b & 15u) << 12u), (b >> 4u) & 65535u));
        weight = float((b >> 20u) & 255u) / 255.0;
        sign_t = 1.0;
    }
    o.clip_prev = mul(gCamera.prev_view_projection, mul(inst.prev_world, float4(previous, 1.0)));
    o.view_depth = -mul(gCamera.view, world).z;
    o.world_position = world.xyz;
    o.normal = normalize(mul((float3x3)inst.world_inverse_transpose, normal));
    o.tangent = float4(normalize(mul((float3x3)inst.world, tangent.xyz)), sign_t);
    // Flipbook frames use the mesh coordinates directly.
    o.uv = uv0;
    o.blend_uv = (m.flags & kFlagFlipbookBlending) != 0u ? float3(uv1, weight) : float3(uv0, 0.0);
    o.color = instance_color(inst, color);
    o.instance = uint3(inst.flags, inst.layers, asuint(inst.lod_fade));
    return o;
}

// AnimBlend is the next frame's share.
// source: unity2026-particles, own, manual 15 "Particles"
float4 blend_texture(uint texture, uint sampler, Material m, VSOut i, float4 fallback) {
    float4 texel = fallback;
    if (texture != 0u) {
#if JAGE_SLOT_SEPARATE
        // WGSL reads both flipbook frames in a loop: one slot ladder site for the two
        float4 frames[2];
        frames[1] = float4(0.0, 0.0, 0.0, 0.0);
        const uint count = (m.flags & kFlagFlipbookBlending) != 0u ? 2u : 1u;
        for (uint k = 0u; k < count; ++k) frames[k] = sample_material(texture, sampler, k == 0u ? i.uv : i.blend_uv.xy);
        texel = count == 2u ? lerp(frames[0], frames[1], i.blend_uv.z) : frames[0];
#else
        texel = sample_material(texture, sampler, i.uv);
        if ((m.flags & kFlagFlipbookBlending) != 0u) texel = lerp(texel, sample_material(texture, sampler, i.blend_uv.xy), i.blend_uv.z);
#endif
    }
    return texel;
}

// source: w3c2024, own, manual 15 "Particles"
float4 mix_particle_color(float4 base, float4 particle, Material m) {
    float3 b = base.rgb, p = particle.rgb;
    float3 rgb = b * p;
    uint mode = m.features & 7u;
    if (mode == 1u) rgb = b + p;
    else if (mode == 2u) rgb = max(b - p, 0.0);
    else if (mode == 3u) rgb = select(b <= 0.5, 2.0 * b * p, 1.0 - 2.0 * (1.0 - b) * (1.0 - p));
    else if (mode == 4u) rgb = p * ((b.r + b.g + b.b) / 3.0);
    else if (mode == 5u) rgb = abs(b - p);
    return float4(rgb, base.a * particle.a);
}

// Pixel to texture coordinates. source: own, manual 07 "Shader arithmetic"
float2 screen_uv(VSOut i) { return i.position.xy / gCamera.viewport.xy; }

// source: own, manual 15 "Particles"
float particle_fade(VSOut i, Material m) {
    float fade = 1.0;
#if !JAGE_PROFILE_LOW
    if ((m.flags & kFlagSoftParticles) != 0u && gPush.depth != 0xFFFFFFFFu) {
        float2 uv = screen_uv(i);
        float scene = sample_bindless_level(gPush.depth, gPush.scene_sampler, uv, 0.0).r;
        scene = depth_behind(i.position.xy, i.view_depth, scene);
        if (gPush.ssao != 0xFFFFFFFFu) scene = min(scene, abs(sample_bindless_level(gPush.ssao, gPush.ssao_sampler, uv, 0.0).r));
        float gap = scene - i.view_depth;
        fade = saturate((gap - m.soft_particle_fade.x) * m.soft_particle_fade.y);
    }
#endif
    if ((m.flags & kFlagCameraFading) != 0u) fade *= saturate((i.view_depth - m.camera_fade.x) * m.camera_fade.y);
    return fade;
}

// source: own, manual 15 "Particles"
float3 distortion(VSOut i, Material m, float3 base, float3 normal_ts) {
#if !JAGE_PROFILE_LOW
    if ((m.flags & kFlagDistortion) != 0u && gPush.opaque != 0xFFFFFFFFu) {
        float2 pixel = i.position.xy + normal_ts.xy * m.distortion_strength_scaled;
        float3 behind = sample_bindless_level(gPush.opaque, gPush.scene_sampler, pixel / gCamera.viewport.xy, 0.0).rgb;
        return lerp(base, behind / gCamera.position.w, m.distortion_blend);
    }
#endif
    return base;
}

// source: own, manual 15 "Particles"
float3 normal_ts(VSOut i, Material m) {
    if (m.bump_map == 0) return float3(0.0, 0.0, 1.0);
    float4 packed = blend_texture(m.bump_map, m.bump_sampler, m, i, float4(0.5, 0.5, 1.0, 1.0));
    float scale = (m.flags & (kFlagSimpleLit | kFlagUnlit)) != 0u ? 1.0 : m.normal_scale;  // Simple Lit and Unlit: _BumpScale 1
    // Restore the forward component of the unit normal after scaling x and y.
    float2 xy = (packed.xy * 2.0 - 1.0) * scale;
    return float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
}
// Tangent frame change of basis. source: own, manual 07 "Shader arithmetic"
float3 world_normal(VSOut i, bool front, Material m, float3 n_ts) {
    float3 n = normalize(i.normal);
    if (m.bump_map != 0) {
        float3 t = normalize(i.tangent.xyz);
        float3 b = cross(n, t) * i.tangent.w;
        n = normalize(t * n_ts.x + b * n_ts.y + n * n_ts.z);
    }
    if (!front && (m.flags & kFlagDoubleSided) != 0u) n = -n;
    return n;
}

// source: own, manual 15 "Particles"
float4 particle_output(VSOut i, Material m, float3 color, float alpha, float fade) {
    bool additive = (m.features & kFeatureAdditiveBlend) != 0u;
    float3 shown = mix_medium(color * gCamera.position.w, i.view_depth, i.world_position, 1.0, additive, m.flags);
    if (!additive) shown = blend_output(shown, m.flags);
    if ((m.flags & kFlagTransparent) == 0u) return float4(shown, 1.0);
    float coverage = alpha * fade;
    if ((m.flags & kFlagAlphaModulate) != 0u) shown = lerp(float3(1.0), shown, coverage);
    else if ((m.render_state & 15u) == 1u) shown *= fade;  // BlendFactor::One takes the source at full weight.
    return float4(additive ? light_within(shown, kMostLight) : shown, coverage);
}

// source: own, manual 15 "Particles"
float4 sample_base_map(VSOut i, Material m) {
    if (m.base_map != 0u) return straight_base(blend_texture(m.base_map, m.sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)), m);
    if ((m.features & kFeatureSixWaySmoke) != 0u && m.detail_albedo_map != 0u) {
        return float4(1.0, 1.0, 1.0, blend_texture(m.detail_albedo_map, m.detail_albedo_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)).a);
    }
    return float4(1.0, 1.0, 1.0, 1.0);
}

// source: own, manual 15 "Particles"
float4 sample_base_map(VSOut i, Material m, out float3 cached_pos_lm, out bool has_pos_lm) {
    cached_pos_lm = float3(1.0, 1.0, 1.0);
    has_pos_lm = false;
    if (m.base_map != 0u) return straight_base(blend_texture(m.base_map, m.sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)), m);
    if ((m.features & kFeatureSixWaySmoke) != 0u && m.detail_albedo_map != 0u) {
        float4 pos = blend_texture(m.detail_albedo_map, m.detail_albedo_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0));
        cached_pos_lm = pos.rgb;
        has_pos_lm = true;
        return float4(1.0, 1.0, 1.0, pos.a);
    }
    return float4(1.0, 1.0, 1.0, 1.0);
}

// source: own, manual 15 "Particles"
float4 shade<let V : uint>(VSOut i, bool front) {
    Material m = material_at(gPush.material);
    if (asfloat(i.instance.z) != 0.0) lod_fade_clip(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z);
    float3 cached_pos_lm;
    bool has_pos_lm;
    float4 base_map = sample_base_map(i, m, cached_pos_lm, has_pos_lm);
    float4 albedo = mix_particle_color(base_map * m.base_color, i.color, m);
    if ((m.flags & kFlagAlphaClip) != 0u && albedo.a < m.alpha_cutoff) discard;
    float3 n_ts = normal_ts(i, m);
    albedo.rgb = distortion(i, m, albedo.rgb, n_ts);
    float3 emission = blend_texture(m.emission_map, m.emission_sampler, m, i, float4(1, 1, 1, 1)).rgb * m.emission_color.rgb * m.emission_color.a;
    bool transparent = (m.flags & kFlagTransparent) != 0u;
    float view_depth = i.view_depth;
    float fade = particle_fade(i, m);
    if ((m.flags & kFlagUnlit) != 0u) return particle_output(i, m, albedo.rgb + emission, albedo.a, fade);
    bool six_way = (m.flags & kFlagSimpleLit) == 0u && (m.features & kFeatureSixWaySmoke) != 0u;
    float3 sw_tx = float3(1.0, 0.0, 0.0), sw_ty = float3(0.0, 1.0, 0.0), sw_tz = float3(0.0, 0.0, 1.0);
    Surface s;
    s.position = i.world_position;
    if (six_way) {
        sw_tx = normalize(i.tangent.xyz);
        float3 sw_tz_raw = normalize(i.normal);
        sw_ty = normalize(cross(sw_tz_raw, sw_tx) * i.tangent.w);
        sw_tz = (!front && (m.flags & kFlagDoubleSided) != 0u) ? -sw_tz_raw : sw_tz_raw;
        s.normal = sw_tz;
    } else {
        s.normal = world_normal(i, front, m, n_ts);
    }
    s.geometric_normal = s.vertex_normal = s.normal;
    s.view = normalize(gCamera.position.xyz - i.world_position);
    if ((m.flags & kFlagSimpleLit) != 0u) {
        float3 diffuse = albedo.rgb;
        float4 spec = float4(0.0, 0.0, 0.0, 1.0);
        if (m.metallic_gloss_map != 0) spec = blend_texture(m.metallic_gloss_map, m.metallic_gloss_sampler, m, i, float4(1, 1, 1, 1));  // The map supplies both colour and gloss.
        else if ((m.flags & kFlagSpecularColor) != 0u) spec = m.specular_color;                                                     // _SPECULAR_COLOR
        if ((m.flags & kFlagSmoothnessAlbedoAlpha) != 0u) spec.a = albedo.a;                                                        // _GLOSSINESS_FROM_BASE_ALPHA
        init_brdf(s, diffuse, 0.0, spec.rgb, saturate(spec.a), true);
        s.model = 1;
        s.albedo = diffuse;
        s.diffuse = (m.flags & kFlagAlphaPremultiply) != 0u ? diffuse * albedo.a : diffuse;
        // source: walter2007, own, manual 15 "Particles"
        s.shininess = 2.0 / s.roughness2 - 2.0;
        s.specular = spec.rgb;
        s.specular_highlights = (m.flags & kFlagSpecularHighlightsOff) != 0u ? 0u : 1u;
        s.occlusion = 1.0;
    } else if (six_way) {
        // Particles Lit six-way smoke: matte diffuse tinted by base/particle colour, lit from six baked directions
        float3 base = albedo.rgb;
        init_brdf(s, base, 0.0, float3(0.0, 0.0, 0.0), 0.0, false);
        s.albedo = base;
        s.diffuse = (m.flags & kFlagAlphaPremultiply) != 0u ? base * albedo.a : base;
        s.occlusion = 1.0;
    } else {
        // The map supplies metallic in red and scales smoothness by alpha.
        float2 metal_gloss = m.metallic_gloss_map != 0 ? blend_texture(m.metallic_gloss_map, m.metallic_gloss_sampler, m, i, float4(1, 1, 1, 1)).ra * float2(1.0, m.smoothness) : float2(m.metallic, m.smoothness);
        float3 base = albedo.rgb;
        init_brdf(s, base, metal_gloss.x, float3(0.0, 0.0, 0.0), metal_gloss.y, false);
        if ((m.flags & kFlagAlphaPremultiply) != 0u) s.diffuse *= albedo.a;
        s.occlusion = 1.0;
    }
    specular_aa(s, s.vertex_normal);
    s.receive_shadows = (m.flags & kFlagReceiveShadowsOff) == 0u && (i.instance.x & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    s.contact_shadow = !transparent && (m.features & kFeatureNoDepthNormals) == 0u ? 1u : 0u;
    if (!six_way) take_sun_visibility(s, i.position.xy, view_depth);
    if (gPush.ssao != 0xFFFFFFFFu && !transparent) apply_screen_occlusion(s, screen_occlusion_texel(gPush.ssao, gPush.ssao_sampler, i.position.xy, s, view_depth));
    uint probe = (i.instance.x >> 8u) & 0xFFu;
    // V = 1: the debug views, compiled into the Debug entry only
    if (V != 0u) return debug_color(s, i.position.xy, view_depth, probe);
    float3 lit, gi;
#if JAGE_SLOT_SEPARATE
    // WGSL draws both kinds through one light loop: half the code its pipeline compiles
    float3 pos_lm = float3(0.0, 0.0, 0.0), neg_lm = float3(0.0, 0.0, 0.0);
    if (six_way) {
        pos_lm = has_pos_lm ? cached_pos_lm : blend_texture(m.detail_albedo_map, m.detail_albedo_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)).rgb;
        neg_lm = blend_texture(m.detail_normal_map, m.detail_normal_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)).rgb;
    }
    lit = shade_clustered_loop(six_way, false, false, false, float3(0, 0, 0), s, i.position.xy, view_depth, i.instance.y, six_way ? sw_tx : float3(0, 0, 0), six_way ? sw_ty : float3(0, 0, 0), six_way ? sw_tz : float3(0, 0, 0), pos_lm, neg_lm, six_way ? m.detail_albedo_scale : 0.0);
    if (six_way) gi = global_illumination_six_way(s, sw_tx, sw_ty, sw_tz, pos_lm, neg_lm, m.detail_albedo_scale, m.detail_normal_scale);
    else gi = global_illumination(s, m.flags, i.position.xy, view_depth, probe);
#else
    if (six_way) {
        float3 pos_lm = has_pos_lm ? cached_pos_lm : blend_texture(m.detail_albedo_map, m.detail_albedo_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)).rgb;
        float3 neg_lm = blend_texture(m.detail_normal_map, m.detail_normal_sampler, m, i, float4(1.0, 1.0, 1.0, 1.0)).rgb;
        lit = shade_clustered_six_way(s, i.position.xy, view_depth, i.instance.y, sw_tx, sw_ty, sw_tz, pos_lm, neg_lm, m.detail_albedo_scale);
        gi = global_illumination_six_way(s, sw_tx, sw_ty, sw_tz, pos_lm, neg_lm, m.detail_albedo_scale, m.detail_normal_scale);
    } else {
        lit = shade_clustered(s, i.position.xy, view_depth, i.instance.y);
        gi = global_illumination(s, m.flags, i.position.xy, view_depth, probe);
    }
#endif
    return particle_output(i, m, lit + gi + emission, albedo.a, fade);
}

// source: own, manual 15 "Particles"
FSOut forward<let V : uint>(VSOut i, bool front) {
    FSOut o;
    o.color = shade<V>(i, front);
#ifdef JAGE_FORWARD_MOTION
    Material m = material_at(gPush.material);
    float reactive = material_reactive(m, o.color);
    if (i.graph_motion != 0u && (m.flags & kFlagTransparent) != 0u) {
        if (o.color.a < 1.0 / 255.0) discard;
        reactive *= saturate(o.color.a);
    }
    o.velocity = motion_out(i.clip_now, i.clip_prev, reactive);
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    return o;
}
// the forward entry, and the Debug entry of a frame with a debug view
// source: own, manual 15 "Particles"
[shader("fragment")]
FSOut fsMain(VSOut i, bool front : SV_IsFrontFace) { return forward<0>(i, front); }
// source: own, manual 15 "Particles"
[shader("fragment")]
FSOut fsMainDebug(VSOut i, bool front : SV_IsFrontFace) { return forward<1>(i, front); }

// Depth and normals: alpha clip with the particle colour, the normal map with flipbook blending
struct DepthNormalsOut {
    float4 normal : SV_Target0; float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;  // the rendering layers, when a feature asks for them (lit.slang)
#endif
    PREPASS_PLANE_TARGET
};
// source: own, manual 15 "Particles"
[shader("fragment")]
DepthNormalsOut fsDepthNormals(VSOut i, bool front : SV_IsFrontFace) {
    Material m = material_at(gPush.material);
    if (asfloat(i.instance.z) != 0.0) lod_fade_clip(i.position.xy, asfloat(i.instance.z), gCamera.jitter.z);
    if ((m.flags & kFlagAlphaClip) != 0u) {
        float4 albedo = mix_particle_color(sample_base_map(i, m) * m.base_color, i.color, m);
        if (albedo.a < m.alpha_cutoff) discard;
    }
    DepthNormalsOut o;
    const float3 n = world_normal(i, front, m, normal_ts(i, m));
    o.normal = float4(n, prepass_marks() ? prepass_mark(1.0, kMarkFogged) : 1.0);
    o.depth = i.view_depth;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(i.instance.y);
#endif
    prepass_plane_out(o, n);
    return o;
}
