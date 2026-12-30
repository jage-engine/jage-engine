// Skin shading: Burley diffusion lookup, backlit transmission, two-lobe specular and split lighting (manual 15, "Skin shading").
module skin;
import bindless;
import common;
import derivatives;
import lighting;
import scene_clipmap_lookup;
#include "bindless_ops.slang"
#include "records_ops.slang"

static const float kSkinMaxCurvature = 200.0;
static const float kSkinLookupWidth = 64.0;
static const float kSkinLookupBandHeight = 32.0;
static const float kSkinLookupHeight = 256.0;

public struct Skin {
    public uint lookup_texture;
    public uint lookup_sampler;
    public uint slot;
    public uint delta_mask;
    public uint zero_distance;
    public float lobe_sharp;
    public float lobe_broad;
    public float lobe_mix;
    public float3 d;
    public float3 transmission_tint;
    public float2 thickness_remap;
    public float thickness;
    public float curvature;
    public float sharp_perceptual;
    public float sharp_roughness;
    public float sharp_roughness2;
    public float broad_perceptual;
    public float broad_roughness;
    public float broad_roughness2;
    public float specular_ao_sharp;
    public float specular_ao_broad;
    public bool two_lobes;
    public bool single_lit_lobe;
};

// Lit and graph materials share the profile, curvature and specular response.
// source: simon2015, epic2026, own, manual 15 "Skin shading"
public Skin init_skin_from_thickness(inout Surface s, Material m, float thickness, float3 world_position, float3 vertex_normal, bool apply_lobes) {
    Skin sk;
    uint slot_flags = asuint(m.camera_fade.x);
    sk.lookup_texture = asuint(m.soft_particle_fade.z);
    sk.lookup_sampler = asuint(m.soft_particle_fade.w);
    sk.slot = slot_flags & 7u;
    sk.delta_mask = (slot_flags >> 8u) & 7u;
    sk.zero_distance = (slot_flags & 65536u) != 0u ? 1u : 0u;
    sk.lobe_sharp = m.camera_fade.y;
    sk.lobe_broad = m.camera_fade.z;
    sk.lobe_mix = saturate(m.camera_fade.w);
    sk.d = m.color_add_sub_diff.xyz;
    sk.transmission_tint = float3(m.color_add_sub_diff.w, m.distortion_strength_scaled, m.distortion_blend);
    sk.thickness_remap = float2(m.height_transition, m.basemap_distance);
    sk.thickness = saturate(thickness);
    sk.curvature = 0.0;
    if (apply_lobes) {
        float3 vn = normalize(vertex_normal);
        float3 dnx = fine_ddx(vn);
        float3 dny = fine_ddy(vn);
        float3 dpx = fine_ddx(world_position);
        float3 dpy = fine_ddy(world_position);
        float dp2 = dot(dpx, dpx) + dot(dpy, dpy);
        sk.curvature = dp2 > 1e-12 ? sqrt((dot(dnx, dnx) + dot(dny, dny)) / dp2) : 0.0;
    }
    float base_perceptual = s.perceptual_roughness;
    bool skin_lobes = apply_lobes && sk.zero_distance == 0u;
    sk.single_lit_lobe = !skin_lobes || (sk.lobe_mix >= 1.0 && abs(sk.lobe_sharp - 1.0) <= 1e-6);
    sk.two_lobes = skin_lobes && (sk.lobe_mix < 0.999999);
    if (sk.single_lit_lobe) {
        sk.sharp_perceptual = s.perceptual_roughness;
        sk.sharp_roughness = s.roughness;
        sk.sharp_roughness2 = s.roughness2;
    } else {
        float p0 = saturate(base_perceptual * sk.lobe_sharp);
        float a0 = max(p0 * p0, HALF_MIN_SQRT);
        sk.sharp_perceptual = p0;
        sk.sharp_roughness = a0;
        sk.sharp_roughness2 = max(a0 * a0, HALF_MIN);
        s.perceptual_roughness = sk.sharp_perceptual;
        s.roughness = sk.sharp_roughness;
        s.roughness2 = sk.sharp_roughness2;
    }
    float p1 = sk.two_lobes ? saturate(base_perceptual * sk.lobe_broad) : sk.sharp_perceptual;
    float a1 = max(p1 * p1, HALF_MIN_SQRT);
    sk.broad_perceptual = p1;
    sk.broad_roughness = a1;
    sk.broad_roughness2 = max(a1 * a1, HALF_MIN);
    if (sk.two_lobes) s.coat_perceptual_roughness = sk.broad_perceptual;
    sk.specular_ao_sharp = 1.0;
    sk.specular_ao_broad = 1.0;
    return sk;
}

// source: own, manual 15 "Skin shading"
public Skin init_skin(inout Surface s, Material m, float2 uv, float3 world_position, float3 vertex_normal) {
    float thickness = sample_or(asuint(m.soft_particle_fade.x), asuint(m.soft_particle_fade.y), uv, float4(1.0, 1.0, 1.0, 1.0)).r;
    return init_skin_from_thickness(s, m, thickness, world_position, vertex_normal, true);
}

// The lobe's overlap with the visible cone over its overlap with the open hemisphere: 1 where nothing occludes
// source: jimenez2016, own, manual 15 "Skin shading"
float skin_lobe_occlusion(Surface s, float roughness2) {
    float3 r = reflect(-s.view, s.normal);
    float cos_visible = sqrt(saturate(1.0 - s.ao));
    float cos_lobe = exp2(-3.32193 * roughness2);
    float open = cap_overlap(0.0, cos_lobe, dot(s.normal, r));
    return open > 1e-6 ? saturate(cap_overlap(cos_visible, cos_lobe, dot(s.bent_normal, r)) / open) : 1.0;
}

// Evaluates GTAO specular occlusion for both lobes and updates Surface::specular_ao to the mixed weight.
// source: jimenez2016, own, manual 15 "Skin shading"
public void apply_skin_screen_occlusion(inout Surface s, inout Skin sk) {
    if (sk.zero_distance == 0u) s.specular_ao = skin_lobe_occlusion(s, s.roughness2);
    sk.specular_ao_sharp = s.specular_ao;
    sk.specular_ao_broad = s.specular_ao;
    if (sk.two_lobes) {
        sk.specular_ao_broad = skin_lobe_occlusion(s, sk.broad_roughness2);
        s.specular_ao = lerp(sk.specular_ao_broad, sk.specular_ao_sharp, sk.lobe_mix);
    }
}

// Pre-integrated Burley diffuse response for one light; distance-0 profiles and delta channels bypass the lookup.
// source: simon2015, own, manual 15 "Skin shading"
public float3 skin_lookup_diffuse(Skin sk, float nl_raw) {
    float nl = saturate(nl_raw);
    if (sk.zero_distance != 0u || sk.lookup_texture == 0u) return float3(nl, nl, nl);
    float u_norm = saturate(nl_raw * 0.5 + 0.5);
    float v_norm = sqrt(saturate(sk.curvature / kSkinMaxCurvature));
    float u = (0.5 + u_norm * (kSkinLookupWidth - 1.0)) / kSkinLookupWidth;
    float v = (float(sk.slot) * kSkinLookupBandHeight + 0.5 + v_norm * (kSkinLookupBandHeight - 1.0)) / kSkinLookupHeight;
    float3 lut = sample_bindless_level(sk.lookup_texture, sk.lookup_sampler, float2(u, v), 0.0).rgb;
    if ((sk.delta_mask & 1u) != 0u) lut.r = nl;
    if ((sk.delta_mask & 2u) != 0u) lut.g = nl;
    if ((sk.delta_mask & 4u) != 0u) lut.b = nl;
    return lut;
}

// source: burley2015, own, manual 15 "Skin shading"
float burley_channel_transmittance(float t, float dc, float remap_max) {
    if (!(dc > 0.0)) return 0.0;
    float e_t = 0.25 * exp(-t / dc) + 0.75 * exp(-t / (3.0 * dc));
    float e_max = 0.25 * exp(-remap_max / dc) + 0.75 * exp(-remap_max / (3.0 * dc));
    float denom = 1.0 - e_max;
    return denom > 1e-7 ? saturate((e_t - e_max) / denom) : 0.0;
}

// Burley transmittance beyond thickness t, shifted and scaled to exactly 0 at remap_max; delta channels return 0.
// source: burley2015, own, manual 15 "Skin shading"
public float3 skin_burley_transmittance(float thickness_m, float3 d, uint delta_mask, float remap_max) {
    if (!(remap_max > 0.0) || thickness_m >= remap_max) return float3(0.0, 0.0, 0.0);
    float t = max(thickness_m, 0.0);
    float r = (delta_mask & 1u) != 0u ? 0.0 : burley_channel_transmittance(t, d.x, remap_max);
    float g = (delta_mask & 2u) != 0u ? 0.0 : burley_channel_transmittance(t, d.y, remap_max);
    float b = (delta_mask & 4u) != 0u ? 0.0 : burley_channel_transmittance(t, d.z, remap_max);
    return float3(r, g, b);
}

// Reads shadow-map thickness in metres and view texel size from static and moving tiles; slots builds skip shadow reads.
// source: jimenez2010, own, manual 15 "Skin shading"
public bool skin_shadow_thickness(LightData light, float3 position, out float t_shadow, out float texel_m) {
    t_shadow = 0.0;
    texel_m = 0.0;
#if JAGE_BINDLESS_SLOTS
    return false;
#else
    if (gCamera.shadow_params.w < 0.5 || light.spot.w < 0.5) return false;
    uint entry = (uint)light.spot.w - 1u;
    float kind = light.direction_type.w;
    if (kind < 0.5) {
        ShadowLevel at = shadow_level_at(entry, position);
        if (at.index >= at.count) return false;
        ShadowData sd = at.view;
        float3 rel = position - sd.sphere.xyz;
        float4 clip = mul(sd.view_projection, float4(rel, 1.0));
        if (clip.w <= 0.0) return false;
        float3 ndc = clip.xyz / clip.w;
        float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return false;
        float side = gCamera.shadow_params.x;
        if (side < 1.0) return false;
        float half_texel = 0.5 / side;
        float2 tile_uv = clamp(sd.rect.xy + uv * sd.rect.z, sd.rect.xy + half_texel, sd.rect.xy + sd.rect.z - half_texel);
        float stored = shadow_load(gCamera.shadow_atlas, gCamera.shadow_sampler, tile_uv);
        if (sd.params.z < -0.5) stored = min(stored, shadow_load(gCamera.shadow_atlas, gCamera.shadow_sampler, tile_uv + float2(0.0, 0.5)));
        float depth_scale = max(length(sd.view_projection[2].xyz), 1e-6);
        t_shadow = max(0.0, (ndc.z - stored) / depth_scale);
        texel_m = sd.params.x;
        return true;
    }
    float3 to_light = light.position_range.xyz - position;
    float dist = max(length(to_light), 1e-4);
    if (kind < 1.5) {
        float3 d = -to_light;
        float3 a = abs(d);
        uint face = (a.x >= a.y && a.x >= a.z) ? (d.x > 0.0 ? 0u : 1u) : (a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u));
        entry += face;
    }
    ShadowData sd = shadow_record(entry);
    float3 rel = position - sd.sphere.xyz;
    float4 clip = mul(sd.view_projection, float4(rel, 1.0));
    if (clip.w <= 0.0) return false;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return false;
    float side = float(gCamera.local_shadows.y);
    if (side < 1.0) return false;
    float half_texel = 0.5 / side;
    float2 tile_uv = clamp(sd.rect.xy + uv * sd.rect.z, sd.rect.xy + half_texel, sd.rect.xy + sd.rect.z - half_texel);
    float stored = shadow_load(gCamera.local_shadows.x, gCamera.shadow_sampler, tile_uv);
    if (sd.sphere.w > 0.5) {
        uint code = uint(sd.sphere.w + 0.5) - 1u;
        float2 mov = float2(float(code % 1024u), float(code / 1024u)) * 16.0 / side - sd.rect.xy;
        stored = min(stored, shadow_load(gCamera.local_shadows.x, gCamera.shadow_sampler, tile_uv + mov));
    }
    float z_f = clip.w;
    float denom = stored - dot(sd.view_projection[2].xyz, sd.forward.xyz);
    if (denom < -1e-7) {
        float z_s = sd.view_projection[2].w / denom;
        t_shadow = max(0.0, (z_f - z_s) * dist / max(z_f, 1e-6));
    }
    texel_m = sd.params.x * max(dot(rel, sd.forward.xyz), 0.05);
    return true;
#endif
}

// Backlit transmission for one light; shared by skin materials and subsurface shader graphs.
// source: jimenez2010, own, manual 15 "Skin shading"
public float3 skin_transmission(float3 position, float3 normal, float3 diffuse, Skin sk, LightData light, float3 l, float3 unshadowed_light_color) {
    float back_nl = saturate(-dot(normal, l));
    if (back_nl <= 0.0 || sk.zero_distance != 0u || sk.thickness >= 1.0 || all(sk.transmission_tint <= 0.0)) return float3(0.0, 0.0, 0.0);
    float t = lerp(sk.thickness_remap.x, sk.thickness_remap.y, saturate(sk.thickness));
    float t_shadow, texel_m;
    if (skin_shadow_thickness(light, position, t_shadow, texel_m)) t = max(t, t_shadow - texel_m);
    float3 trans = skin_burley_transmittance(t, sk.d, sk.delta_mask, sk.thickness_remap.y);
    return diffuse * sk.transmission_tint * trans * (unshadowed_light_color * back_nl);
}

// Direct light contribution for skin; zero-distance single-lobe lookup matches Lit expression order bit for bit.
// source: epic2026, own, manual 15 "Skin shading"
void skin_shade_light<let SPLIT : bool>(Surface s, Skin sk, LightData light, float3 l, float3 unshadowed_color, float shadow, inout float3 out_diffuse, inout float3 out_specular) {
    if (!(shadow <= 0.0)) {
        float3 shadowed_color = unshadowed_color * shadow;
        float nl_raw = dot(s.normal, l);
        float nl = saturate(nl_raw);
        if (!SPLIT && sk.zero_distance != 0u && sk.single_lit_lobe) {
            float3 radiance = shadowed_color * nl;
            float3 response = s.diffuse;
            if (s.specular_highlights != 0u) response += s.specular * direct_brdf_specular_of(s.normal, s.view, s.roughness, s.roughness2, l);
            out_diffuse += response * radiance;
        } else {
            float3 diff_factor = SPLIT ? float3(nl, nl, nl) : skin_lookup_diffuse(sk, nl_raw);
            out_diffuse += s.diffuse * shadowed_color * diff_factor;
            if (s.specular_highlights != 0u) {
                float spec = direct_brdf_specular_of(s.normal, s.view, sk.sharp_roughness, sk.sharp_roughness2, l);
                if (sk.two_lobes) spec = lerp(direct_brdf_specular_of(s.normal, s.view, sk.broad_roughness, sk.broad_roughness2, l), spec, sk.lobe_mix);
                out_specular += s.specular * (spec * nl) * shadowed_color;
            }
        }
    }
    out_diffuse += skin_transmission(s.position, s.normal, s.diffuse, sk, light, l, unshadowed_color);
}

// Clustered light loop for desktop skin variants; transmission runs even when the direct shadow factor is zero.
// source: own, manual 15 "Skin shading"
public void skin_shade_clustered<let SPLIT : bool>(Surface s, Skin sk, float2 pixel, float depth, uint layers, out float3 out_diffuse, out float3 out_specular) {
    out_diffuse = float3(0.0, 0.0, 0.0);
    out_specular = float3(0.0, 0.0, 0.0);
    uint base = cluster_index(pixel, depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, depth);
    ContactShadowSample cs = (s.receive_shadows != 0u && count > 0u) ? load_contact_shadows(s, pixel, depth, true) : empty_contact_shadows();
    bool have_main_shadow = false;
    float main_shadow = 1.0;
    uint ordinal = 0u;
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        LightData light = light_record(index);
        const uint slot = local_shadow_slot(light, ordinal);
        if ((asuint(light.spot.z) & layers) == 0u) continue;
        bool directional = light.direction_type.w < 0.5;
        bool is_main = index + 1u == gCamera.main_light;
        float attenuation;
        float3 l = light_direction(light, s.position, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        float shadow = 1.0;
        if (s.receive_shadows != 0u) {
            if (directional) {
                bool reuse_main = !is_main && light_uses_main_shadow(light);
                if ((is_main || reuse_main) && have_main_shadow) {
                    shadow = main_shadow;
                } else if (!reuse_main || gCamera.main_light != 0u) {
                    LightData shadow_light = reuse_main ? light_record(gCamera.main_light - 1u) : light;
                    shadow = directional_shadow<-2>(shadow_light, s);
                    if (is_main || reuse_main) { main_shadow = shadow; have_main_shadow = true; }
                }
            } else {
                shadow = surface_local_shadow<-2>(light, s, pixel, depth, slot);
            }
            shadow *= contact_shadow_from_sample(cs, light, index);
        }
        float3 unshadowed = light.color_intensity.rgb * light.color_intensity.w * attenuation;
        if (is_main) unshadowed *= main_light_through(s.position);
        skin_shade_light<SPLIT>(s, sk, light, l, unshadowed, shadow, out_diffuse, out_specular);
    }
    out_diffuse += s.diffuse * blend.rgb;
}

// Clustered backlit transmission for transmission-mode shader graphs (foliage, cloth, wax); no skin lookup or split pass.
// source: own, manual 15 "Skin shading"
public float3 skin_transmission_clustered(Surface s, Skin sk, float2 pixel, float depth, uint layers) {
    float3 trans = float3(0.0, 0.0, 0.0);
    uint base = cluster_index(pixel, depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, depth);
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        LightData light = light_record(index);
        if ((asuint(light.spot.z) & layers) == 0u) continue;
        float attenuation;
        float3 l = light_direction(light, s.position, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        float3 unshadowed = light.color_intensity.rgb * light.color_intensity.w * attenuation;
        if (index + 1u == gCamera.main_light) unshadowed *= main_light_through(s.position);
        trans += skin_transmission(s.position, s.normal, s.diffuse, sk, light, l, unshadowed);
    }
    return trans;
}

// Reduced main light for low/GL skin variants; keeps exact shadow reader count of shade_main_light.
// source: own, manual 15 "Skin shading"
public void skin_shade_main_light<let SPLIT : bool, let Shadowed : bool, let Kernel : int>(Surface s, Skin sk, float2 pixel, float view_depth, uint layers, bool shadows, out bool have_main_shadow, out float main_shadow, out float3 out_diffuse, out float3 out_specular) {
    have_main_shadow = false;
    main_shadow = 1.0;
    out_diffuse = float3(0.0, 0.0, 0.0);
    out_specular = float3(0.0, 0.0, 0.0);
    if (gCamera.main_light != 0u) {
        uint main_index = gCamera.main_light - 1u;
        LightData light = light_record(main_index);
        bool lit = (asuint(light.spot.z) & layers) != 0u;
        if (Shadowed && shadows && (lit || gCamera.shadow_last.w != 0u)) {
            main_shadow = directional_shadow<Kernel>(light, s);
            have_main_shadow = true;
        }
        if (lit) {
            float shadow = 1.0;
            if (Shadowed && shadows) {
                ContactShadowSample cs = load_contact_shadows(s, pixel, view_depth, false);
                shadow = main_shadow * contact_shadow_from_sample(cs, light, main_index);
            }
            float3 l = -normalize(light.direction_type.xyz);
            float3 unshadowed = light.color_intensity.rgb * light.color_intensity.w * main_light_through(s.position);
            skin_shade_light<SPLIT>(s, sk, light, l, unshadowed, shadow, out_diffuse, out_specular);
        }
    }
}

// Reduced additional lights for low/GL skin variants; keeps exact shadow reader count of shade_additional_lights.
// source: own, manual 15 "Skin shading"
public void skin_shade_additional_lights<let SPLIT : bool, let Shadowed : bool, let Kernel : int>(Surface s, Skin sk, float2 pixel, float view_depth, uint layers, bool shadows, bool have_main_shadow, float main_shadow, inout float3 out_diffuse, inout float3 out_specular) {
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, view_depth);
    bool load_local = Shadowed && shadows && count > 0u && gCamera.contact_shadows.y != kNoContactShadow && gCamera.contact_shadows.w > 0u;
    ContactShadowSample cs = load_local ? load_contact_shadows(s, pixel, view_depth, true) : empty_contact_shadows();
    uint ordinal = 0u;
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        const uint slot = local_shadow_slot(light, ordinal);
        if ((asuint(light.spot.z) & layers) == 0u) continue;
        float attenuation;
        float3 l = light_direction(light, s.position, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        float shadow = 1.0;
        if (Shadowed && shadows) {
            if (light.direction_type.w > 0.5) shadow = surface_local_shadow<Kernel>(light, s, pixel, view_depth, slot);
            else if (light_uses_main_shadow(light)) shadow = have_main_shadow ? main_shadow : 1.0;
            shadow *= contact_shadow_from_sample(cs, light, index);
        }
        float3 unshadowed = light.color_intensity.rgb * light.color_intensity.w * attenuation;
        skin_shade_light<SPLIT>(s, sk, light, l, unshadowed, shadow, out_diffuse, out_specular);
    }
    out_diffuse += s.diffuse * blend.rgb;
}

// source: guy2026, own, manual 15 "Lighting model"
void skin_indirect_lit<let SPLIT : bool>(Surface s, Skin sk, float3 irradiance, float3 sharp_reflection, float3 broad_reflection, out float3 out_diffuse, out float3 out_specular) {
    float nv = saturate(abs(dot(s.normal, s.view)));
    float3 diffuse_term = irradiance * indirect_colour(s.diffuse);
    float2 sharp = environment_dfg(nv, s.roughness);
    float3 sharp_spec = sharp_reflection * (s.specular * sharp.x + s.grazing * sharp.y);
    if (s.screen_ao != 0u) {
        diffuse_term *= screen_diffuse_occlusion(s);
        if (sk.zero_distance == 0u) sharp_spec *= min(s.occlusion, sk.specular_ao_sharp);
    }
    float3 specular_term = sharp_spec;
    if (sk.two_lobes) {
        float2 broad = environment_dfg(nv, sk.broad_roughness);
        float3 broad_spec = broad_reflection * (s.specular * broad.x + s.grazing * broad.y);
        if (s.screen_ao != 0u) broad_spec *= min(s.occlusion, sk.specular_ao_broad);
        specular_term = lerp(broad_spec, sharp_spec, sk.lobe_mix);
    }
    if (SPLIT) {
        out_diffuse = s.screen_ao != 0u ? diffuse_term : diffuse_term * s.occlusion;
        out_specular = s.screen_ao != 0u ? specular_term : specular_term * s.occlusion;
    } else {
        float3 sum = diffuse_term + specular_term;
        out_diffuse = s.screen_ao != 0u ? sum : sum * s.occlusion;
        out_specular = float3(0.0, 0.0, 0.0);
    }
}

// Desktop skin global illumination: single glossy_reflections pass shared by both lobes.
// source: epic2026, own, manual 15 "Skin shading"
public void skin_global_illumination<let SPLIT : bool>(Surface s, Skin sk, uint flags, float2 pixel, float view_depth, uint probe, out float3 out_diffuse, out float3 out_specular) {
    float4 sky;
    float sky_diffuse;
    float3 cell_light;
    float3 irradiance = indirect_irradiance(s.position, s.vertex_normal, s.normal, sample_sh(ambient_normal(s)), float4(0.0), sky, sky_diffuse, cell_light, pixel, s.visibility_match);
    jage_surface_gi(s, pixel, view_depth, irradiance);
    irradiance = with_ambient(irradiance, s.ambient, cell_light);
    bool reflections = (flags & kFlagEnvironmentReflectionsOff) == 0u;
    float3 r = reflect(-s.view, s.normal);
    float3 ambient = glossy_environment_color() * sky_diffuse;
    float3 sharp_glossy, broad_glossy;
    const bool as_lit = s.screen_ao != 0u && sk.zero_distance != 0u;  // else each lobe takes its own share in skin_indirect_lit
    if (as_lit) ambient = occluded_reflection(s, ambient, irradiance * kBlockerReflectance);
    glossy_reflections<true, true>(s, irradiance, r, sky, pixel, view_depth, probe, sk.two_lobes, as_lit, sharp_glossy, broad_glossy);
    skin_indirect_lit<SPLIT>(s, sk, irradiance, reflections ? sharp_glossy : ambient, reflections ? broad_glossy : ambient, out_diffuse, out_specular);
}

// Reduced skin global illumination for low/GL variants: single glossy_environment_reflection_selected call.
// source: epic2026, own, manual 15 "Skin shading"
public void skin_global_illumination_reduced<let SPLIT : bool, let Reflections : bool, let Blending : bool>(Surface s, Skin sk, uint flags, float2 pixel, float view_depth, uint probe, float3 baked, float4 from_vertex, out float3 out_diffuse, out float3 out_specular) {
    float4 sky;
    float sky_diffuse;
    float3 cell_light;
    baked = indirect_irradiance(s.position, s.vertex_normal, s.normal, baked, from_vertex, sky, sky_diffuse, cell_light, pixel, s.visibility_match);
    jage_surface_gi(s, pixel, view_depth, baked);
    baked = with_ambient(baked, s.ambient, cell_light);
    float3 sharp_refl, broad_refl;
    const bool as_lit = s.screen_ao != 0u && sk.zero_distance != 0u;
    if (Reflections && (flags & kFlagEnvironmentReflectionsOff) == 0u) {
        float3 r = reflect(-s.view, s.normal);
        glossy_reflections<Blending, true>(s, baked, r, sky, pixel, view_depth, probe, sk.two_lobes, as_lit, sharp_refl, broad_refl);
    } else {
        sharp_refl = glossy_environment_color() * sky_diffuse;
        if (as_lit) sharp_refl = occluded_reflection(s, sharp_refl, baked * kBlockerReflectance);
        broad_refl = sharp_refl;
    }
    skin_indirect_lit<SPLIT>(s, sk, baked, sharp_refl, broad_refl, out_diffuse, out_specular);
}
