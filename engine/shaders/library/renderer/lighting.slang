// The BRDF and light loop of the forward renderer: GGX with a joint visibility and Fresnel fit, Lambert diffuse, clustered light lists.
module lighting;
import bindless;
import common;
import octahedral;
import derivatives;
import scene_clipmap_lookup;
#include "bindless_ops.slang"
#include "records_ops.slang"

#ifndef JAGE_DEBUG_GROUP
#define JAGE_DEBUG_GROUP 0
#endif

// The seven ambient vectors occupy the mip rows of records after the reflection probes.
// source: own, manual 15 "Local ambient records"
public float4 local_ambient(uint word, float3 n) {
    if (word == 0u) return float4(0.0);
    uint index = gCamera.probe_count + (word >> 8u) - 1u;
    ProbeRef p = probe_ref(probe_inside(index));
    float4 a = float4(n, 1.0);
    float4 b = float4(n.x * n.y, n.y * n.z, n.z * n.z, n.z * n.x);
    float3 affine = float3(dot(probe_of(p).mip_scale_offset[0], a), dot(probe_of(p).mip_scale_offset[1], a), dot(probe_of(p).mip_scale_offset[2], a));
    float3 mixed = float3(dot(probe_of(p).mip_scale_offset[3], b), dot(probe_of(p).mip_scale_offset[4], b), dot(probe_of(p).mip_scale_offset[5], b));
    float3 quadratic = mixed + probe_of(p).mip_scale_offset[6].rgb * (n.x * n.x - n.y * n.y);
    return float4(max(affine + quadratic, float3(0.0)), float(word & 255u) / 255.0);
}

// source: own, manual 15 "Local ambient records"
public float3 with_ambient(float3 sky, float4 local, float3 bounce = float3(0.0)) {
    if (local.w == 0.0) return sky;
    local.rgb += bounce;
    return local.w == 1.0 ? local.rgb : lerp(sky, local.rgb, local.w);
}

// The shading surface: the Lit BRDF inputs of init_brdf plus what the lighting models need.
public struct Surface {
    public float4 ambient;
    public float3 position;
    public float3 normal;
    public float3 view;        // towards the camera
    public float3 albedo;      // the surface colour (Blinn-Phong diffuse, toon ramps)
    public float3 diffuse;     // albedo times one minus the reflectivity
    public float3 specular;    // F0 (Blinn-Phong: _SpecColor)
    public float perceptual_roughness;
    public float roughness;
    public float roughness2;
    public float grazing;      // F90, scaled with F0 by apply_specular_off
    public float metallic;
    public float occlusion;
    public uint model;         // 0 Lit (physically based), 1 Simple Lit (Blinn-Phong)
    public float shininess;    // Simple Lit: peak-matched Blinn-Phong exponent
    public uint specular_highlights;  // Simple Lit: _SPECULAR_COLOR or _SPECGLOSSMAP
    public uint receive_shadows;      // 0: _RECEIVE_SHADOWS_OFF
    public uint contact_shadow;       // 1 for opaque surfaces that draw into the depth-normals prepass, 2 for those of them that take no contact shadow
    public float contact_missed;      // the share of the contact shadow that does not reach the surface
    public bool visibility_match;
    public float4 shadow_at;          // where directional lights sample their shadow: w 0 the surface, -1 the surface with its level's plain filter, 1 xyz, 2 unshadowed, 3 x is the value already read for the shadow entry y
    public float3 vertex_normal;      // the interpolated normal on the lit side without normal maps: the scene clipmap's cells
    public float3 geometric_normal;   // the surface's own plane without normal maps or decals: the shadow filter's receiver plane
    // The clear coat: 0 mask without the keyword
    public float clear_coat_mask;
    public float coat_perceptual_roughness;
    public float coat_roughness;
    public float coat_roughness2;
    // the AmbientOcclusion feature's screen occlusion (manual 15, "Ambient occlusion"): visibility, bent normal, specular occlusion
    public uint screen_ao;
    public float ao;
    public float3 bent_normal;
#ifdef JAGE_SNOW
    public float3 snow_turn;  // how far the lying snow turned the normal the prepass wrote (snow.slang)
#endif
    public float specular_ao;
    public float over_surface;  // of a reflection, what a normal map does not turn under the surface itself
};

static const float PI = 3.14159265;
public static const float HALF_MIN = 6.103515625e-5;
public static const float HALF_MIN_SQRT = 0.0078125;

// a dielectric's reflectance at normal incidence (Filament, "Parameterization": 0.16 * 0.5^2)
static const float kDielectricF0 = 0.04;

// perceptual roughness to the GGX alpha and alpha squared, held above the binary16 limits (Filament)
// source: guy2026, own, manual 15 "Lighting model"
void set_roughness(inout Surface s, float perceptual) {
    float a = max(perceptual * perceptual, HALF_MIN_SQRT);
    s.perceptual_roughness = perceptual;
    s.roughness = a;
    s.roughness2 = a * a;
}

// the Lit surface from its inputs, metallic or specular workflow; Simple Lit sets its fields after
// source: guy2026, walter2007, unity2026-lit-inspector, own, manual 15 "Lighting model"
public void init_brdf(inout Surface s, float3 albedo, float metallic, float3 specular, float smoothness, bool specular_setup) {
    float kept = 0.0, reflected = 0.0;
    float3 f0 = specular;
    if (specular_setup) {
        reflected = max(max(specular.r, specular.g), specular.b);
        kept = 1.0 - reflected;
    } else {
        kept = 0.96 * (1.0 - metallic);
        reflected = 1.0 - kept;
        f0 = lerp(float3(kDielectricF0, kDielectricF0, kDielectricF0), albedo, metallic);
    }
    s.ambient = float4(0.0);
    s.albedo = albedo;
    s.diffuse = albedo * kept;
    s.specular = f0;
    set_roughness(s, 1.0 - smoothness);
    s.grazing = 1.0;
    s.metallic = specular_setup ? reflected : metallic;
    s.occlusion = 1.0;
    s.model = 0u;
    s.shininess = max(2.0 / s.roughness2 - 2.0, 0.0);
    s.specular_highlights = 1u;
    s.receive_shadows = 1u;
    s.contact_shadow = 0u;
    s.contact_missed = 0.0;
    s.visibility_match = false;
    s.shadow_at = float4(0.0, 0.0, 0.0, 0.0);
    s.clear_coat_mask = 0.0;
    s.coat_perceptual_roughness = 1.0;
    s.coat_roughness = 1.0;
    s.coat_roughness2 = 1.0;
    s.screen_ao = 0u;
    s.ao = 1.0;
    s.bent_normal = float3(0.0, 1.0, 0.0);
    s.specular_ao = 1.0;
    s.over_surface = 1.0;
#ifdef JAGE_SNOW
    s.snow_turn = float3(0.0, 0.0, 0.0);
#endif
}

// Widens the lobes by the interpolated normal's change over the pixel (Tokuyoshi and Kaplanyan 2019, equation 4; manual 15)
// source: tokuyoshi2019, own, manual 15 "Specular anti-aliasing"
public void specular_aa(inout Surface s, float3 geometric_normal) {
    float3 dx = ddx(geometric_normal), dy = ddy(geometric_normal);
    float kernel = min(gCamera.surf_place.z * (dot(dx, dx) + dot(dy, dy)), gCamera.surf_place.w);
    if (kernel > 1e-9) {
        s.roughness2 += kernel;
        s.roughness = sqrt(s.roughness2);
        s.perceptual_roughness = sqrt(s.roughness);
        if (s.clear_coat_mask > 0.0) {
            s.coat_roughness2 += kernel;
            s.coat_roughness = sqrt(s.coat_roughness2);
            s.coat_perceptual_roughness = sqrt(s.coat_roughness);
        }
    }
}

// Suppresses direct F0 and environment specular by weight `specular_off` in [0, 1] (no-op at 0).
// source: own, manual 15 "Lighting model"
public void apply_specular_off(inout Surface s, float specular_off, float metallic = 0.0) {
    float off = saturate(specular_off);
    if (off <= 0.0) return;
    float keep = 1.0 - off;
    s.specular *= keep;
    s.grazing *= keep;
    s.diffuse = lerp(s.diffuse, s.albedo * (1.0 - saturate(metallic)), off);
}

// The visible cone around the bent normal against the reflection's cone (Jimenez et al. 2016, section 5); the overlap of two caps after
// Oat and Sander, "Ambient Aperture Lighting", 2007.

// source: oat2007, jimenez2016, own, manual 15 "Skin shading"
public float cap_overlap(float cos_a, float cos_b, float cos_d) {
    float ra = acos(clamp(cos_a, -1.0, 1.0)), rb = acos(clamp(cos_b, -1.0, 1.0)), d = acos(clamp(cos_d, -1.0, 1.0));
    float smaller = 2.0 * PI * (1.0 - max(cos_a, cos_b));
    if (d <= abs(ra - rb)) return smaller;
    if (d >= ra + rb) return 0.0;
    float x = 1.0 - saturate((d - abs(ra - rb)) / max(ra + rb - abs(ra - rb), 1e-4));
    return smaller * smoothstep(0.0, 1.0, x);
}
// the direction the ambient light is sampled along: the bent normal where the ambient occlusion ran
// source: own, manual 15 "Ambient occlusion"
public float3 ambient_normal(Surface s) { return s.screen_ao != 0u ? s.bent_normal : s.normal; }

#if JAGE_PROFILE_LOW
// The screen occlusion texel of the pixel: the low tier draws no occlusion, so its fragments hold no search for the fragment's own surface
// source: own, manual 15 "Ambient occlusion"
[ForceInline]
public float4 screen_occlusion_texel(uint map, uint sampler, float2 pixel, Surface s, float view_depth) { return sample_bindless_level(map, sampler, pixel / gCamera.viewport.xy, 0.0); }
#else
// The view-space xy under a raster position, jitter included: at eye depth 1 for a perspective camera, at every depth for an orthographic one
// source: own, manual 15 "Camera math"
public float2 raster_ray(float2 pixel) {
    const float4x4 p = gCamera.projection;
    const float2 ndc = float2(pixel.x / gCamera.viewport.x * 2.0 - 1.0, 1.0 - pixel.y / gCamera.viewport.y * 2.0), scale = float2(p[0][0], p[1][1]);
    return p[3][3] > 0.5 ? (ndc - float2(p[0][3], p[1][3])) / scale : (ndc + float2(p[0][2], p[1][2])) / scale;
}
// The eye depth under the raster ray `there` of the plane with view-space normal `n` that lies at `view_depth` under the ray `here`
// source: own, manual 15 "Ambient occlusion"
float plane_eye_depth(float3 n, float2 here, float view_depth, float2 there) {
    return gCamera.projection[3][3] > 0.5 ? view_depth + dot(n.xy, there - here) / (abs(n.z) > 1e-4 ? n.z : 1e-4) : view_depth * dot(n, float3(here, -1.0)) / dot(n, float3(there, -1.0));
}
// The screen occlusion texel of the fragment's own surface. The map knows the surface at a pixel's centre; where a multisampled
// fragment lies beside that centre, the texel around it closest to the fragment's plane is taken.
public float4 screen_occlusion_texel(uint map, uint sampler, float2 pixel, Surface s, float view_depth) {
    // source: own, manual 15 "Ambient occlusion"
    float4 best = sample_bindless_level(map, sampler, pixel / gCamera.viewport.xy, 0.0);
    if (gCamera.sun_visibility.w < 2u) return best;
    float off = abs(best.w * gCamera.viewport.w - view_depth);
    if (off <= 6e-4 * view_depth) return best;  // the map holds half floats
    const float3 n = mul((float3x3)gCamera.view, s.geometric_normal);
    const float2 here = raster_ray(pixel);
    [loop] for (int k = 0; k < 4; ++k) {
        const float2 at = clamp(pixel + (k < 2 ? float2(float(2 * k - 1), 0.0) : float2(0.0, float(2 * k - 5))), float2(0.5, 0.5), gCamera.viewport.xy - 0.5);
        const float4 t = sample_bindless_level(map, sampler, at / gCamera.viewport.xy, 0.0);
        const float beside = abs(t.w * gCamera.viewport.w - plane_eye_depth(n, here, view_depth, raster_ray(at)));
        if (beside < off) { off = beside; best = t; }
    }
    return best;
}
#endif
// The share of the reflection the screen occlusion leaves a lobe of `roughness`, the squared perceptual one: 1 where nothing occludes
// source: lagarde2014, own, manual 15 "Ambient occlusion"
public float reflection_occlusion(Surface s, float roughness) {
    return saturate(pow(saturate(dot(s.normal, s.view)) + s.ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + s.ao);
}
// What is left of a reflection that a normal map turns under the surface itself: exactly 1 where the map is flat, on silhouettes too
// source: russell2014, own, manual 15 "Ambient occlusion"
public float reflection_above_surface(Surface s) {
    const float over = dot(reflect(-s.view, s.normal), s.vertex_normal) - min(dot(s.view, s.vertex_normal), 0.0);
    const float left = saturate(1.00001 + 1.3 * over);  // the form is the article's, the factor 1.3 our own fit; the last digit takes up the rounding of a flat map
    return left * left;
}
// the screen occlusion texel (octahedral bent normal, visibility, eye depth) on an opaque surface whose normal and roughness are set
// source: jimenez2016, own, manual 15 "Ambient occlusion"
public void apply_screen_occlusion(inout Surface s, float4 texel) {
    s.screen_ao = 1u;
    s.ao = saturate(texel.z);
    float3 bent = octahedral_decode(texel.xy);
#ifdef JAGE_SNOW
    if (dot(s.snow_turn, s.snow_turn) > 0.0) bent = normalize(bent + s.snow_turn);
#endif
    s.bent_normal = dot(bent, s.normal) > 0.0 ? bent : s.normal;  // a bent normal of another surface (an edge texel) never turns the lighting
    s.over_surface = reflection_above_surface(s);
    s.specular_ao = reflection_occlusion(s, s.roughness) * s.over_surface;
}
// Jimenez et al. 2016, eq. 10: the visibility a surface of `albedo` shows with its interreflections
// source: jimenez2016, own, manual 15 "Ambient occlusion"
public float3 multi_bounce(float visibility, float3 albedo) {
    float3 a = 2.0404 * albedo - 0.3324, b = -4.7951 * albedo + 0.6417, c = 2.7552 * albedo + 0.6903;
    float x = visibility;
    return max(float3(x, x, x), ((x * a + b) * x + c) * x);
}
// source: own, manual 15 "Ambient occlusion"
public float3 screen_diffuse_occlusion(Surface s) { return s.screen_ao == 2u ? float3(s.occlusion) : min(float3(s.occlusion, s.occlusion, s.occlusion), multi_bounce(s.ao, s.albedo)); }
public static const float kBlockerReflectance = 0.5;

// A reflection `g` under the screen's occlusion: the open share stays, the blocked one shows `beside`, the light of what blocks it
// source: lagarde2014, own, manual 15 "Ambient occlusion"
public float3 occluded_reflection(Surface s, float3 g, float3 beside) {
    const float blocked = max(s.over_surface - s.specular_ao, 0.0) * (0.5 + 0.5 * s.ao);
    return g * min(s.occlusion, s.specular_ao) + beside * (blocked * s.occlusion);
}

// a coat of index 1.5: its own lobe, the base lobe widened through it, the base F0 against it
// source: walter2007, guy2026, own, manual 15 "Clear coat F0"
public void init_clear_coat(inout Surface s, float mask, float coat_smoothness) {
    float coat_perceptual = 1.0 - coat_smoothness;
    float coat_alpha = max(coat_perceptual * coat_perceptual, HALF_MIN_SQRT);
    s.clear_coat_mask = mask;
    s.coat_perceptual_roughness = coat_perceptual;
    s.coat_roughness = coat_alpha;
    s.coat_roughness2 = coat_alpha * coat_alpha;

    // Scale the base's Phong exponent by the squared relative index.
    float relative_ior = lerp(1.0, 1.0 / 1.5, mask);
    float base2 = s.roughness2;
    float widened2 = base2 / lerp(base2, 1.0, relative_ior * relative_ior);
    set_roughness(s, sqrt(sqrt(widened2)));

    // Fresnel of the base's index against the coat's 1.5, in s = sqrt(F0) (manual 15)
    float3 f0 = s.specular;
    float3 root = sqrt(saturate(f0));  // a metallic above 1 drives F0 below 0
    float3 against_coat = (5.0 * root - 1.0) / (5.0 - root);
    s.specular = lerp(f0, against_coat * against_coat, mask);
}

// Limit the angular gain to four, keeping the white peak below 2^15.
// source: zioma2015, own, manual 15 "Lighting model"
float specular_denominator(float lh2, float alpha) {
    return max(0.25, lh2) * (4.0 * alpha + 2.0);
}

// source: walter2007, zioma2015, own, manual 15 "Lighting model"
public float direct_brdf_specular_of(float3 normal, float3 view, float roughness, float roughness2, float3 l) {
    float3 sum = l + view;
    float length2 = dot(sum, sum);
    float nh = saturate(dot(normal, sum) * rsqrt(max(length2, HALF_MIN)));
    float lobe = 1.0 + nh * nh * (roughness2 - 1.0);
    return roughness2 / (lobe * lobe * specular_denominator(0.25 * length2, roughness));
}
// source: zioma2015, own, manual 15 "Lighting model"
float direct_brdf_specular(Surface s, float3 l) { return direct_brdf_specular_of(s.normal, s.view, s.roughness, s.roughness2, l); }

// source: guy2026, own, manual 15 "Normals that point away from the camera"
public float grazing_edge(float3 normal, float3 view) {
    float rim = 1.0 - saturate(abs(dot(normal, view)));
    float square = rim * rim;
    return square * square * rim;
}

// one light's response: Lambert plus the GGX lobe under the clear coat, or Simple Lit's Blinn-Phong
// source: marschner2014, walter2007, guy2026, zioma2015, own, manual 15 "Lighting model"
public float3 shade_light(Surface s, float3 l, float3 light_color) {
    float nl = saturate(dot(s.normal, l));
    float3 radiance = light_color * nl;
    bool highlights = s.specular_highlights != 0u;
    float3 result = float3(0.0, 0.0, 0.0);
    if (s.model == 1u) {
        result = radiance * s.diffuse;
        if (highlights) {
            float3 sum = l + s.view;
            float nh = saturate(dot(s.normal, sum) * rsqrt(max(dot(sum, sum), HALF_MIN)));
            float highlight = pow(max(nh, HALF_MIN_SQRT), s.shininess) * saturate(nh / HALF_MIN_SQRT);
            result += radiance * s.specular * highlight;
        }
    } else {
        float3 response = s.diffuse;
        if (highlights) {
            response += s.specular * direct_brdf_specular(s, l);
            if (s.clear_coat_mask > 0.0) {
                float coat_lobe = kDielectricF0 * direct_brdf_specular_of(s.normal, s.view, s.coat_roughness, s.coat_roughness2, l);
                float coat_fresnel = kDielectricF0 + 0.96 * grazing_edge(s.normal, s.view);
                response = response * (1.0 - s.clear_coat_mask * coat_fresnel) + coat_lobe * s.clear_coat_mask;
            }
        }
        result = response * radiance;
    }
    return result;
}

// Lights of the fragment's cluster. `pixel` is the fragment position in pixels, `depth` the view-space depth.

// A directional light's levels at a point: their count, the first whose sphere holds the point (the count when none does), that level's record and the light's strength.
public struct ShadowLevel { public uint count; public uint index; public float strength; public ShadowData view; };
// source: own, manual 15 "Shadow levels"
public ShadowLevel shadow_level_at(uint entry, float3 position) {
    ShadowLevel at;
    at.view = shadow_record(entry);
    at.count = min((uint)at.view.params.w, kShadowLevels);
    at.strength = at.view.forward.w;
    at.index = at.count;
    for (uint k = 0; k < at.count; ++k) {
        if (k > 0u) at.view = shadow_record(entry + k);
        float3 d = position - at.view.sphere.xyz;
        if (dot(d, d) < at.view.sphere.w) { at.index = k; break; }
    }
    return at;
}
// A directional light's first level (records from `entry`) whose sphere holds the point; the level count when none does.
// source: own, manual 15 "Shadow levels"
public uint shadow_level_of(uint entry, float3 position) { return shadow_level_at(entry, position).index; }

// source: own, manual 15 "Floor forms and float target fallbacks"
float unpack_shadow_depth(float4 c) {
#ifdef JAGE_SHADOW_PACKED
    return dot(c.rgb, float3(16711680.0, 65280.0, 255.0)) / 16777215.0;
#else
    return c.r;
#endif
}

// source: own, manual 15 "Floor forms and float target fallbacks"
public float shadow_load(uint atlas_index, uint sampler_index, float2 uv) {
#if JAGE_SLOT_SEPARATE
    // WGSL reads both atlases and keeps the one the index names, a select instead of a read in each arm
    const float4 sun = gPassShadowAtlas.SampleLevel(gPassShadowAtlasS, uv, 0.0), local = gPassLocalShadows.SampleLevel(gPassLocalShadowsS, uv, 0.0);
    return unpack_shadow_depth(atlas_index == gCamera.shadow_atlas ? sun : local);
#else
    return unpack_shadow_depth(sample_bindless_level(atlas_index, sampler_index, uv, 0.0));
#endif
}

// The 2x2 texels around a texel corner: four level-0 reads on Metal's table form (manual 15), else one gather.
// source: own, manual 15 "Shadow filter reads"
float4 shadow_block4(uint atlas_index, uint sampler_index, float2 at_tap, float texel) {
#if defined(JAGE_SHADOW_PACKED) || JAGE_BINDLESS_NATIVE_HANDLES
    float h = 0.5 * texel;
    float d01 = shadow_load(atlas_index, sampler_index, at_tap + float2(-h,  h));
    float d11 = shadow_load(atlas_index, sampler_index, at_tap + float2( h,  h));
    float d10 = shadow_load(atlas_index, sampler_index, at_tap + float2( h, -h));
    float d00 = shadow_load(atlas_index, sampler_index, at_tap + float2(-h, -h));
    return float4(d01, d11, d10, d00);
#elif JAGE_SLOT_SEPARATE
    const float4 sun = gPassShadowAtlas.GatherRed(gPassShadowAtlasS, at_tap), local = gPassLocalShadows.GatherRed(gPassLocalShadowsS, at_tap);
    return atlas_index == gCamera.shadow_atlas ? sun : local;
#else
    return bindless_gather_red(atlas_index, sampler_index, at_tap);
#endif
}

// Receiver in a light's shadow tile: x receiver depth, y stored depth at the centre tap, zw tile uv.
// source: own, manual 15 "Receiver bias"
public float4 shadow_probe(LightData light, float3 position, float3 normal, float view_depth) {
    uint entry = light.spot.w < 0.5 ? 0u : (uint)light.spot.w;
    if (entry == 0) return float4(-1, -1, 0, 0);
    entry -= 1;
    float kind = light.direction_type.w;
    float dist = 1.0;
    if (kind < 0.5) {
        uint level = shadow_level_of(entry, position);
        if (level >= (uint)shadow_record(entry).params.w) return float4(-1, -1, 0, 0);
        entry += level;
    } else {
        float3 to_light = light.position_range.xyz - position;
        dist = max(length(to_light), 1e-4);
        if (kind < 1.5) {
            float3 d = -to_light;
            float3 a = abs(d);
            uint face = (a.x >= a.y && a.x >= a.z) ? (d.x > 0.0 ? 0u : 1u) : (a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u));
            entry += face;
        }
    }
    ShadowData sd = shadow_record(entry);
    float4 clip = mul(sd.view_projection, float4(position - sd.sphere.xyz, 1.0));
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float2 t = sd.rect.xy + uv * sd.rect.z;
    // spot and point views are in the local lights' atlas; each branch reads its atlas by the camera's index
    float stored = kind < 0.5 ? shadow_load(gCamera.shadow_atlas, gCamera.shadow_sampler, t) : shadow_load(gCamera.local_shadows.x, gCamera.shadow_sampler, t);
    ShadowData own;
    if (kind < 0.5 && shadow_moving_tile(sd, position, own)) stored = min(stored, shadow_load(gCamera.shadow_atlas, gCamera.shadow_sampler, shadow_tile_uv(own, position)));
    return float4(ndc.z, stored, uv);
}

// Percentage closer filtering (Reeves et al. 1987) with the area of a tent over one texel.
// source: unity2026-shadows, own, manual 15 "Shadow filter weights"
float shadow_tent_weight(float d, int quality) {
    float h = quality == 2 ? 2.5 : 3.5;  // the tent's half width
    float a = saturate(1.0 - abs(d - 0.5) / h), b = saturate(1.0 - abs(d + 0.5) / h);
    float lo = d - 0.5 < 0.0 ? 0.5 * a * a : 1.0 - 0.5 * a * a, hi = d + 0.5 < 0.0 ? 0.5 * b * b : 1.0 - 0.5 * b * b;
    return hi - lo;
}

// The filter's weight of a texel `d` texels from the sample, per axis: 0 hard (one bilinear compare), 1 low (four taps half a texel out), 2 and 3 the 5x5 and 7x7 tents.
// source: unity2026-shadows, own, manual 15 "Shadow filter weights"
float shadow_texel_weight(float d, int quality) {
    if (quality <= 0) return max(0.0, 1.0 - abs(d));
    if (quality == 1) return 0.5 * (max(0.0, 1.0 - abs(d - 0.5)) + max(0.0, 1.0 - abs(d + 0.5)));
    return shadow_tent_weight(d, quality);
}

#ifndef JAGE_DEBUG_GROUP
#define JAGE_DEBUG_GROUP 0
#endif
// How much of its slope the receiver's plane keeps, 1 all: where an occluder covers the receiver, the plane stays below half way to it within the filter's `reach`,
// or it passes through a thin roof on a wall and reads the light above it.

// source: own, manual 15 "Receiver bias"
float shadow_plane_hold(uint atlas_index, float2 origin, float2 local, float texel, float depth, float2 held, float reach, float3 moving) {
#if JAGE_DEBUG_GROUP == 6
    return 1.0;  // view 31's stage is D3D12's largest and goes without (manual 15)
#else
    float2 k = floor(local - 0.5), f = local - 0.5 - k, t0 = (origin + k + 0.5) * texel;
    float share = 0.0, nearest = 0.0;
    // one read in a loop: a texture-slot device inlines a ladder for each (manual 07, "Texture slots")
    [loop] for (uint i = 0u; i < 8u; ++i) {
        if (i == 4u) {
            if (moving.z < 0.5) break;
            t0 += moving.xy;
        }
        float2 corner = float2(float(i & 1u), float((i >> 1u) & 1u)), d = corner - f;
        float g = shadow_load(atlas_index, gCamera.shadow_sampler, t0 + corner * texel);
        if (depth + min(0.0, dot(d, held)) < g + 1e-7) continue;
        share += (1.0 - abs(d.x)) * (1.0 - abs(d.y));
        nearest = max(nearest, g);
    }
    float far = min(1.0, 0.5 * (depth - nearest) / max(dot(abs(held), reach), 1e-9));
    return lerp(1.0, far, saturate(4.0 * share));
#endif
}

// The four texels of a block whose first texel lies `o` texels from the one under the sample: 1 where lit against the receiver's planes; (0, 1), (1, 1), (1, 0), (0, 0).
// source: own, manual 15 "Straight shadow edges"
float4 shadow_window_gather(uint atlas_index, float2 t0, float2 f, float texel, float depth, float2 slope, float2 held, float2 o, float3 moving) {
    float2 at_tap = t0 + (o + 0.5) * texel;
    float4 g = shadow_block4(atlas_index, gCamera.shadow_sampler, at_tap, texel);
    if (moving.z > 0.5) g = min(g, shadow_block4(atlas_index, gCamera.shadow_sampler, at_tap + moving.xy, texel));
    float d0 = depth + dot(held, o - f);
    float4 at = float4(d0 + held.y, d0 + held.x + held.y, d0 + held.x, d0);
    float e0 = depth + dot(slope, o - f);
    at = min(at, float4(e0 + slope.y, e0 + slope.x + slope.y, e0 + slope.x, e0));
    return float4(at.x <= g.x ? 1.0 : 0.0, at.y <= g.y ? 1.0 : 0.0, at.z <= g.z ? 1.0 : 0.0, at.w <= g.w ? 1.0 : 0.0);
}

// Where the window lies in the atlas and how it compares: its first texel's centre, the sample's fraction, the receiver's planes, the tile's bounds.
struct ShadowWindow {
    uint atlas;
    float2 t0, f;
    float texel, depth;
    float2 slope, held;
    int pairs;
    float4 bounds;
    float3 moving;
};

// The block `cell` texels from the window's first.
// source: own, manual 15 "Straight shadow edges"
float4 shadow_window_cell(ShadowWindow w, int2 cell) {
    return shadow_window_gather(w.atlas, w.t0, w.f, w.texel, w.depth, w.slope, w.held, float2(cell) - float(w.pairs - 1), w.moving);
}

// The columns, or rows, of `bits` (a byte a row, rows 0 to 3 in x), packed because D3D12 keeps no array indexed by a variable: x the lit texels, 4 bits a
// line; then a bit a line: y one change between lit and shadowed, z more than one, w the first texel lit.
#if JAGE_SHADOW_PENUMBRA && defined(JAGE_STRAIGHT_EDGES)
// source: own, manual 15 "Straight shadow edges"
uint4 shadow_window_lines(uint2 bits, int n, bool rows) {
    uint4 lines = uint4(0u, 0u, 0u, 0u);
    uint pairs_mask = (1u << uint(n - 1)) - 1u;
    [loop] for (int line = 0; line < n; ++line) {
        uint2 four = (((bits >> uint(line)) & 0x01010101u) * 0x01020408u) >> 24u;  // a column's texels moved together
        uint b = rows ? ((line < 4 ? bits.x : bits.y) >> uint(8 * (line & 3))) & 255u : (four.x & 15u) | ((four.y & 15u) << 4u);
        uint changes = countbits((b ^ (b >> 1u)) & pairs_mask), bit = 1u << uint(line);
        lines |= uint4(countbits(b) << uint(4 * line), changes == 1u ? bit : 0u, changes > 1u ? bit : 0u, (b & 1u) != 0u ? bit : 0u);
    }
    return lines;
}

// source: own, manual 15 "Straight shadow edges"
int shadow_line_count(uint4 lines, int line) { return int((lines.x >> uint(4 * line)) & 15u); }
// source: own, manual 15 "Straight shadow edges"
bool shadow_line_bit(uint mask, int line) { return ((mask >> uint(line)) & 1u) != 0u; }
// The row of the edge on a line, from its lit texels.
// source: own, manual 15 "Straight shadow edges"
int shadow_line_edge(uint4 lines, int line, int n, bool up) { return up ? n - shadow_line_count(lines, line) : shadow_line_count(lines, line); }

// A line's texels below and above the edge: 0 the same edge, 1 or -1 the edge a texel higher or lower, 2 neither.
// source: own, manual 15 "Straight shadow edges"
int shadow_edge_class(float2 pair, bool up) {
    bool below = pair.x > 0.5, above = pair.y > 0.5;
    if (below == above) return below == up ? -1 : 1;
    return above == up ? 0 : 2;
}

// Whether a cell's block lies inside the tile with a texel to spare.
// source: own, manual 15 "Straight shadow edges"
bool shadow_window_inside(ShadowWindow w, int2 cell) {
    float2 uv = w.t0 + (float2(cell) - float(w.pairs - 1) + 0.5) * w.texel;
    return all(uv >= w.bounds.xy + w.texel) && all(uv <= w.bounds.zw - w.texel);
}

// The staircase's next step beside the window (`side` 1 or -1 along the edge): x where, in lines from the window's first, y its direction across; y 0: none in reach.
// One read a pass, from one place: every other pair of lines, then the pair skipped before a step, then the row beyond the step.

// source: macedo2016, own, manual 15 "Straight shadow edges"
float2 shadow_edge_step(ShadowWindow w, bool rows, bool up, int edge, int side) {
    int lo = side > 0 ? 2 * w.pairs : -2, line = 0, step = 0, phase = 0;
    [loop] for (int k = 0; k < 10; ++k) {
        int across = phase < 2 ? edge - 1 : step > 0 ? edge + 1 : edge - 2, along = phase < 2 ? lo : line;
        int2 cell = rows ? int2(across, along) : int2(along, across);
        bool inside = shadow_window_inside(w, cell);
        float4 lit = inside ? shadow_window_cell(w, cell) : float4(0.0, 0.0, 0.0, 0.0);
        if (phase == 2) {
            // a step of one texel only: the row beyond it holds the other side, else it is a corner or a second edge
            if (!inside || (lit.w > 0.5) != (step > 0 ? up : !up)) break;
            return float2(float(side > 0 ? line : line + 1), float(step));
        }
        int first = inside ? shadow_edge_class(rows ? lit.wz : lit.wx, up) : 2, second = inside ? shadow_edge_class(rows ? lit.xy : lit.zy, up) : 2;
        int near = side > 0 ? first : second, far = side > 0 ? second : first;
        if (phase == 0) {
            if (near == 0 && far == 0) {
                if (k == 7) break;
                lo += 4 * side;
                continue;
            }
            line = side > 0 ? lo : lo + 1;
            step = near != 0 ? near : far;
            if (near == 0) line += side;
            phase = near != 0 && k > 0 ? 1 : 2;
            lo -= 2 * side;
        } else {
            if (near != 0 || far != 0) { line -= near != 0 ? 2 * side : side; step = near != 0 ? near : far; }
            phase = 2;
        }
        if (phase == 2 && step == 2) break;
    }
    return float2(0.0, 0.0);
}

// The window's term with its texel staircase read as the straight edge through the staircase's steps (revectorised), where the window holds one such edge.
// source: macedo2016, own, manual 15 "Straight shadow edges"
float shadow_straight_edge(ShadowWindow w, uint2 bits, int quality, float rise, float term) {
    int pairs = w.pairs, n = 2 * pairs;  // the window's lines: 6 or 8
    // the edge runs along the axis it steps across least: its lines are the window's columns, or its rows
    uint2 inner = ((bits ^ (bits >> 1u)) & (n == 8 ? 0x7F7F7F7Fu : 0x1F1F1F1Fu));
    uint across_columns = countbits(inner.x) + countbits(inner.y);
    uint across_rows = countbits((bits.x ^ (bits.x >> 8u)) & 0xFFFFFFu) + countbits(((bits.x >> 24u) ^ bits.y) & 0xFFu) + countbits((bits.y ^ (bits.y >> 8u)) & (n == 8 ? 0xFFFFFFu : 0xFFu));
    bool rows = across_rows < across_columns;
    // the receiver's plane holds as far as it rises by `rise` along the edge: farther steps, or none in reach, fade to the plain filter
    float fall = abs(rows ? w.held.y : w.held.x) / max(rise, 1e-9);
    if (fall >= 2.0) return term;
    uint4 lines = shadow_window_lines(bits, n, rows);
    float along = rows ? w.f.y : w.f.x, across = rows ? w.f.x : w.f.y;
    float x = float(pairs) - 0.5 + along;
    int centre = int(floor(x));
    // which side is lit: from the line nearest the receiver that crosses the edge
    int crossing = -1;
    for (int d = 0; d < n && crossing < 0; ++d) {
        if (centre - d >= 0 && shadow_line_bit(lines.y, centre - d)) crossing = centre - d;
        else if (shadow_line_bit(lines.y, centre + d)) crossing = centre + d;
    }
    if (crossing < 0) return term;
    bool up = !shadow_line_bit(lines.w, crossing);
    int edge = shadow_line_edge(lines, centre, n, up);
    float trust = saturate(32.0 * min(term, 1.0 - term));
    float2 before = float2(0.0, 0.0), after = float2(float(n), 0.0);  // the window's ends until a step is found
    bool open_before = true, open_after = true;
    int here = shadow_line_edge(lines, 0, n, up), before_here = here;
    for (int i = 0; i < n; ++i) {
        // two crossings, the other side lit, or a step of more than a texel to a neighbour: a corner or a second edge
        int next = i + 1 < n ? shadow_line_edge(lines, i + 1, n, up) : here;
        bool other = shadow_line_bit(lines.z, i) || (shadow_line_bit(lines.y, i) && shadow_line_bit(lines.w, i) == up) || abs(here - before_here) > 1 || abs(next - here) > 1;
        if (other) trust *= saturate(1.0 - 8.0 * shadow_tent_weight(float(i - pairs + 1) - along, quality));
        if (other || here != edge) {
            float2 found = float2(float(i), other ? 0.0 : here > edge ? 1.0 : -1.0);
            if (i < centre) { before = float2(found.x + 1.0, found.y); open_before = false; }
            if (i > centre && open_after) { after = found; open_after = false; }
        }
        before_here = here;
        here = next;
    }
    if (min(trust, 2.0 - fall * max(x - before.x, after.x - x)) <= 0.0) return term;  // nothing a search finds would count
    [loop] for (int side = -1; side <= 1; side += 2) {
        if (side < 0 ? !open_before : !open_after) continue;
        float2 step = shadow_edge_step(w, rows, up, edge, side);
        if (side < 0) before = step; else after = step;
    }
    // a step farther than every receiver of the texel can see counts as none: the edge stays continuous along itself
    float reach = float(pairs) + 28.5;
    float da = before.y != 0.0 && x - before.x <= reach ? x - before.x : reach, db = after.y != 0.0 && after.x - x <= reach ? after.x - x : reach;
    bool has_a = da < reach, has_b = db < reach;
    // without a step in reach on either side the sample lies in the middle: no shift
    float middle = da / (da + db) - 0.5;
    if (has_a && has_b && before.y == after.y) middle = abs(middle);
    float shift = has_b ? after.y * middle : -before.y * middle;
    trust *= saturate(0.5 * (da + db) - 1.0);
    trust *= saturate(2.0 - fall * max(da, db));
    // the kernel over one straight edge `shift` texels off the staircase's
    float y = float(pairs) - 0.5 + across - shift, lit = 0.0, all_weight = 0.0;
    for (int j = -1; j <= n; ++j) {
        float wt = shadow_tent_weight(float(j) + 0.5 - y, quality);
        all_weight += wt;
        if ((j >= edge) == up) lit += wt;
    }
    return lerp(term, lit / max(all_weight, 1e-4), trust);
}
#endif

// The soft shadow filter of `quality`, every atlas texel compared once against the nearer of the planes `slope` and `held`; `moving`: a layered view's second tile.
// Under JAGE_STRAIGHT_EDGES a penumbra's texel staircase reads as a straight edge from the 5x5 tent up (shadow_straight_edge) where `straight`; `size`: the tile's side in texels, `rise`: the plane limit.

// source: own, manual 15 "Straight shadow edges"
float shadow_filtered(uint atlas_index, float2 origin, float2 local, float texel, float depth, float2 slope, float2 held, int quality, float3 moving, float size, float rise, bool straight) {
    int pairs = max(quality, 0) + 1;  // texel pairs per axis
    float2 tex = local - 0.5;  // in the tile's texels, `origin` its corner in whole atlas texels: its place changes no bit
    float2 k = floor(tex);
    float2 f = tex - k;
    float2 t0 = (origin + k + 0.5) * texel;  // the centre of the texel under the sample
    ShadowWindow w;
    w.atlas = atlas_index; w.t0 = t0; w.f = f; w.texel = texel; w.depth = depth; w.slope = slope; w.held = held; w.pairs = pairs; w.moving = moving;
    w.bounds = float4(origin * texel, (origin + size) * texel);
    float sum = 0.0;
#if JAGE_SHADOW_PENUMBRA && defined(JAGE_STRAIGHT_EDGES)
    uint2 bits = uint2(0u, 0u);
#endif
    for (int j = 0; j < pairs; ++j) {
        float oy = float(2 * j - pairs + 1);
        float wy0 = shadow_texel_weight(oy - f.y, quality), wy1 = shadow_texel_weight(oy + 1.0 - f.y, quality);
        for (int i = 0; i < pairs; ++i) {
            float ox = float(2 * i - pairs + 1);
            float wx0 = shadow_texel_weight(ox - f.x, quality), wx1 = shadow_texel_weight(ox + 1.0 - f.x, quality);
            float4 lit = shadow_window_gather(atlas_index, t0, f, texel, depth, slope, held, float2(ox, oy), moving);  // the block's texels: (0, 1), (1, 1), (1, 0), (0, 0)
            sum += (lit.w * wx0 + lit.z * wx1) * wy0 + (lit.x * wx0 + lit.y * wx1) * wy1;
#if JAGE_SHADOW_PENUMBRA && defined(JAGE_STRAIGHT_EDGES)
            uint four = (lit.w > 0.5 ? 1u : 0u) | (lit.z > 0.5 ? 2u : 0u) | (lit.x > 0.5 ? 256u : 0u) | (lit.y > 0.5 ? 512u : 0u);
            if (j < 2) bits.x |= four << uint(16 * j + 2 * i);
            else bits.y |= four << uint(16 * (j - 2) + 2 * i);
#endif
        }
    }
#if JAGE_SHADOW_PENUMBRA && defined(JAGE_STRAIGHT_EDGES)
    if (straight && quality >= 2 && min(sum, 1.0 - sum) >= 0.001) return shadow_straight_edge(w, bits, quality, rise, sum);
#endif
    return sum;
}

// A step `d` from a point relative to the view's anchor, in its tile: x, y in texels of the atlas `side` texels wide, z the depth; the projection's derivative, not a difference of two tile points.
// source: own, manual 15 "Shadow penumbra"
float3 shadow_tile_step(ShadowData sd, float3 p, float3 d, float side) {
    float4 clip = mul(sd.view_projection, float4(p, 1.0));
    float4 dc = mul(sd.view_projection, float4(d, 0.0));
    float w = max(clip.w, 1e-6);
    float3 dn = (dc.xyz - clip.xyz * (dc.w / w)) / w;
    return float3(float2(dn.x * 0.5, -dn.y * 0.5) * sd.rect.z * side, dn.z);
}

// The triangle's plane from the position's derivatives (uniform control flow only), the vertex normal where they degenerate.
// Cross product of position derivatives. source: own, manual 07 "Shader arithmetic"
public float3 geometric_normal_of(float3 position, float3 vertex_normal) {
    float3 face = cross(fine_ddy(position), fine_ddx(position));
    float len2 = dot(face, face);
    float3 n = len2 > 1e-24 ? face * rsqrt(len2) : vertex_normal;
    return abs(dot(n, vertex_normal)) > 0.5 ? n : vertex_normal;
}

// a normal turned to the plane's side
// Orient a normal by the dot product. source: own, manual 07 "Shader arithmetic"
public float3 on_side_of(float3 normal, float3 plane) { return dot(normal, plane) < 0.0 ? -normal : normal; }

#if !JAGE_BINDLESS_SLOTS && (defined(JAGE_GRAPH_REDUCED) || defined(JAGE_TERRAIN_REDUCED))
// The two extra depths in column o.x and the two in row o.y, next to the central block.
// source: own, manual 15 "Narrow sun filter in the reduced lighting"
float4 shadow_sun_sides(uint atlas, float2 t, float2 o, float texel) {
    uint smp = gCamera.shadow_sampler;
#if defined(JAGE_SHADOW_PACKED) || JAGE_BINDLESS_NATIVE_HANDLES
    return float4(shadow_load(atlas, smp, t + float2(o.x, 0) * texel), shadow_load(atlas, smp, t + float2(o.x, 1) * texel),
                  shadow_load(atlas, smp, t + float2(0, o.y) * texel), shadow_load(atlas, smp, t + float2(1, o.y) * texel));
#else
    return float4(shadow_block4(atlas, smp, t + (float2(o.x, 0) + 0.5) * texel, texel).wx,
                  shadow_block4(atlas, smp, t + (float2(0, o.y) + 0.5) * texel, texel).wz);
#endif
}

// The covered share and nearest blocker of one tile, in the same order as shadow_plane_hold.
// source: own, manual 15 "Narrow sun filter in the reduced lighting"
float2 shadow_sun_cover(float4 g, float4 plane, float4 weights) {
    float4 covered = step(g + 1e-7, plane);
    g *= covered;
    return float2(dot(covered, weights), max(max(g.x, g.y), max(g.z, g.w)));
}

// The narrow filter has three nonzero weights per axis. The middle two also test for a roof over a wall.
// source: own, manual 15 "Narrow sun filter in the reduced lighting"
float shadow_sun_narrow(ShadowData sd, float3 normal, float3 l, uint atlas, float2 origin, float2 local, float size, float texel, float depth, float3 moving, int quality) {
    float3 x = sd.view_projection[0].xyz, y = sd.view_projection[1].xyz, z = sd.view_projection[2].xyz;
    float nz = dot(z, normal);
    float2 slope = abs(nz) > 1e-12 ? float2(-dot(x, normal), dot(y, normal)) * (2.0 * dot(z, z) / (size * dot(x, x) * nz)) : float2(0.0);
    float ndl = abs(dot(normal, l));
    slope *= min(1.0, 8.0 * ndl / max(sqrt(saturate(1.0 - ndl * ndl)), 1e-4));

    float2 k = floor(local - 0.5), f = local - 0.5 - k;
    float2 t = (origin + k + 0.5) * texel, at = t + 0.5 * texel;
    float4 g = shadow_block4(atlas, gCamera.shadow_sampler, at, texel).wzxy;
    float4 other = float4(1.0);
    if (moving.z > 0.5) other = shadow_block4(atlas, gCamera.shadow_sampler, at + moving.xy, texel).wzxy;
    float4 w = float4(1.0 - f, f);
    float4 weights = w.xzxz * w.yyww;
    float4 delta = (float4(0, 1, 0, 1) - f.x) * slope.x + (float4(0, 0, 1, 1) - f.y) * slope.y;
    if (ndl < 0.55) {
        float4 plane = depth + min(0.0, delta);
        float2 cover = shadow_sun_cover(g, plane, weights);
        if (moving.z > 0.5) {
            float2 second = shadow_sun_cover(other, plane, weights);
            cover = float2(cover.x + second.x, max(cover.y, second.y));
        }
        float far = min(1.0, 0.5 * (depth - cover.y) / max(dot(abs(slope), float(quality + 1)), 1e-9));
        float hold = lerp(1.0, far, saturate(4.0 * cover.x));
        slope *= hold;
        delta *= hold;
    }
    float4 lit = step(depth + delta, min(g, other));
    if (quality == 0) return dot(lit, weights);

    float2 o = step(0.5, f) * 3.0 - 1.0;
    float4 sides = shadow_sun_sides(atlas, t, o, texel);
    float corner = shadow_load(atlas, gCamera.shadow_sampler, t + o * texel);
    if (moving.z > 0.5) {
        sides = min(sides, shadow_sun_sides(atlas, t + moving.xy, o, texel));
        corner = min(corner, shadow_load(atlas, gCamera.shadow_sampler, t + moving.xy + o * texel));
    }
    float2 d = (o - f) * slope;
    float4 edge = step(depth + d.xxyy + (float4(0, 1, 0, 1) - f.yyxx) * slope.yyxx, sides);
    float2 outer = 0.5 * abs(f - 0.5);
    w = min(0.5, 0.25 + 0.5 * w);
    return dot(lit, w.xzxz * w.yyww) + dot(edge, outer.xxyy * w.ywxz) + step(depth + d.x + d.y, corner) * outer.x * outer.y;
}
#endif

// A shadow view's filtered term at the light's quality (the record's); `Kernel` 0 and up: a quality fixed at compile time, used when it is the light's.
// The receiver moves toward the light by one texel of the view at its depth, relative to the view's anchor; `atlas`, `side`: the levels' or the local atlas; `straight`: a sun level.

// source: own, manual 15 "Receiver bias"
float shadow_view<let Kernel : int>(ShadowData sd, float3 position, float3 normal, float3 l, uint atlas, float side, float3 moving, bool straight) {
    float3 rel = position - sd.sphere.xyz;
    float bias = sd.params.z < 0.5 ? sd.params.x : sd.params.x * max(dot(rel, sd.forward.xyz), 0.05);
    float3 p = rel + (sd.params.z < 0.5 ? -sd.forward.xyz : l) * bias;  // a sun level's along the direction it was drawn with, not the turning sun's
    float4 clip = mul(sd.view_projection, float4(p, 1.0));
    if (clip.w <= 0.0) return 1.0;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return 1.0;
    float depth = ndc.z;
    float texel = 1.0 / side;
    int quality = min((int)sd.rect.w, 3);
    float margin = float(quality + 1) + 0.5;
    float size = sd.rect.z * side;
    float2 local = clamp(uv * size, margin, size - margin);
    float2 origin = round(sd.rect.xy * side);
#if !JAGE_BINDLESS_SLOTS && (defined(JAGE_GRAPH_REDUCED) || defined(JAGE_TERRAIN_REDUCED))
    if (sd.params.z < 0.5 && quality <= 1) return shadow_sun_narrow(sd, normal, l, atlas, origin, local, size, texel, depth, moving, quality);
#endif
    // the receiver's plane across the tile from two steps along it through the projection's derivative: each filter texel compares against the plane's depth there
    float3 t1 = normalize(cross(normal, abs(normal.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    float3 t2 = cross(normal, t1);
    float reach = max(bias, 1e-4);
    float3 c1 = shadow_tile_step(sd, p, t1 * reach, side), c2 = shadow_tile_step(sd, p, t2 * reach, side);
    float det = c1.x * c2.y - c1.y * c2.x;
    float2 slope = abs(det) > 1e-12 ? float2(c1.z * c2.y - c2.z * c1.y, c2.z * c1.x - c1.z * c2.x) / det : float2(0.0, 0.0);
    float ndl = abs(dot(normal, l));
    float keep = min(1.0, 8.0 * ndl / max(sqrt(saturate(1.0 - ndl * ndl)), 1e-4));  // a receiver within 7 degrees of the light's direction keeps the slope of 7 degrees
    float2 held = slope * keep;
    if (sd.params.z < 0.5) slope = held;  // a level holds the slope on both sides, a local view only on the filter's far side
    float rise = abs(dot(sd.view_projection[2].xyz, l)) * 0.05;  // a sun level's depth of 5 cm along the light: the receiver's plane holds that far
    if (ndl < 0.55) {  // 57 degrees or more from the light: the plane climbs past a thin occluder within the filter
        float hold = shadow_plane_hold(atlas, origin, local, texel, depth, held, float(quality + 1), moving);
        slope *= hold;
        held *= hold;
    }
    // a variant of a fixed hard or narrow pipeline filter carries no straight edge, a light of a wider quality there included
#if JAGE_TARGET_WGSL
    // one inlined filter: a software adapter compiles each call's copy (manual 07, "Texture slots")
    return shadow_filtered(atlas, origin, local, texel, depth, slope, held, quality, moving, size, rise, straight && Kernel < 0);
#else
    if (Kernel >= 0 && Kernel == quality) return shadow_filtered(atlas, origin, local, texel, depth, slope, held, Kernel, moving, size, rise, false);
    return shadow_filtered(atlas, origin, local, texel, depth, slope, held, quality, moving, size, rise, straight && Kernel < 0);
#endif
}

#if JAGE_SHADOW_PENUMBRA
// Deterministic golden-angle Vogel disk tap (world-stable under camera motion, zero noise).
// source: sterna2018
float2 vogel_disk(int index, int count) {
    float r = sqrt((float(index) + 0.5) / float(count));
    float theta = float(index) * 2.39996323;
    return float2(cos(theta), sin(theta)) * r;
}

// source: own, manual 15 "Shadow penumbra"
float shadow_tile_depth(uint atlas_index, float2 origin, float size, float2 pos_tile, float texel, float3 moving) {
    float2 uv = (origin + clamp(pos_tile, 0.5, size - 0.5)) * texel;
    float d = shadow_load(atlas_index, gCamera.shadow_sampler, uv);
    if (moving.z > 0.5) d = min(d, shadow_load(atlas_index, gCamera.shadow_sampler, uv + moving.xy));
    return d;
}

// Bilinear visibility, mean and diagonal contrast of the same four comparisons.
// source: own, manual 15 "Shadow penumbra"
float3 shadow_tile_pcf_bilinear(uint atlas_index, float2 origin, float size, float2 local, float2 pos_tile, float texel, float depth, float2 slope, float2 held, float3 moving) {
    float2 clamped = clamp(pos_tile, 1.0, size - 1.0);
    float2 tex = clamped - 0.5;
    float2 k = floor(tex);
    float2 f = tex - k;
    float2 at_tap = (origin + k + 1.0) * texel;
    float4 g = shadow_block4(atlas_index, gCamera.shadow_sampler, at_tap, texel);
    if (moving.z > 0.5) g = min(g, shadow_block4(atlas_index, gCamera.shadow_sampler, at_tap + moving.xy, texel));
    float2 delta = (k + 0.5) - local;
    float d0 = depth + dot(held, delta);
    float4 at = float4(d0 + held.y, d0 + held.x + held.y, d0 + held.x, d0);
    float e0 = depth + dot(slope, delta);
    at = min(at, float4(e0 + slope.y, e0 + slope.x + slope.y, e0 + slope.x, e0));
    float4 lit = float4(at.x <= g.x ? 1.0 : 0.0, at.y <= g.y ? 1.0 : 0.0, at.z <= g.z ? 1.0 : 0.0, at.w <= g.w ? 1.0 : 0.0);
    float wx1 = f.x, wx0 = 1.0 - f.x, wy1 = f.y, wy0 = 1.0 - f.y;
    float vis = (lit.w * wx0 + lit.z * wx1) * wy0 + (lit.x * wx0 + lit.y * wx1) * wy1;
    float2 diagonal = lit.xy + lit.zw;
    return float3(vis, (diagonal.x + diagonal.y) * 0.25, abs(diagonal.x - diagonal.y));
}

// source: own, manual 15 "Shadow penumbra"
float shadow_linear_depth(float ndc_z, float z_near, float z_far) {
    return (z_near * z_far) / max(z_far - ndc_z * (z_far - z_near), 1e-6);
}

// source: own, manual 15 "Shadow penumbra"
bool shadow_tile_frame(ShadowData sd, float3 position, float3 normal, float3 l, float side, out float2 origin, out float size, out float2 uv, out float depth, out float2 slope, out float2 held) {
    float3 rel = position - sd.sphere.xyz;
    float bias = sd.params.z < 0.5 ? sd.params.x : sd.params.x * max(dot(rel, sd.forward.xyz), 0.05);
    float3 p = rel + l * bias;
    float4 clip = mul(sd.view_projection, float4(p, 1.0));
    if (clip.w <= 0.0) { origin = float2(0.0, 0.0); size = 1.0; uv = float2(0.0, 0.0); depth = 0.0; slope = float2(0.0, 0.0); held = float2(0.0, 0.0); return false; }
    float3 ndc = clip.xyz / clip.w;
    uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) { origin = float2(0.0, 0.0); size = 1.0; depth = 0.0; slope = float2(0.0, 0.0); held = float2(0.0, 0.0); return false; }
    depth = ndc.z;
    size = sd.rect.z * side;
    origin = round(sd.rect.xy * side);
    float3 t1 = normalize(cross(normal, abs(normal.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    float3 t2 = cross(normal, t1);
    float reach = max(bias, 1e-4);
    float3 c1 = shadow_tile_step(sd, p, t1 * reach, side), c2 = shadow_tile_step(sd, p, t2 * reach, side);
    float det = c1.x * c2.y - c1.y * c2.x;
    slope = abs(det) > 1e-12 ? float2(c1.z * c2.y - c2.z * c1.y, c2.z * c1.x - c1.z * c2.x) / det : float2(0.0, 0.0);
    float ndl = abs(dot(normal, l));
    float keep = min(1.0, 8.0 * ndl / max(sqrt(saturate(1.0 - ndl * ndl)), 1e-4));
    held = slope * keep;
    return true;
}

// The first two offsets test the other checker phase even when the search disk is wide.
// source: fernando2005, own, manual 15 "Shadow penumbra"
float2 shadow_dir_search_level(ShadowData sd, float3 position, float3 normal, float3 l, float half_tan, int search_taps, float search_reach_m, float max_search_tex, uint atlas, float side) {
    float2 origin, uv, slope, held;
    float size, depth;
    if (!shadow_tile_frame(sd, position, normal, l, side, origin, size, uv, depth, slope, held)) return float2(0.0, 0.0);
    float texel = 1.0 / side;
    float2 local = clamp(uv * size, 0.5, size - 0.5);
    float z_span = 1.0 / max(length(sd.view_projection[2].xyz), 1e-6);
    float texel_world = 2.0 / max(length(sd.view_projection[0].xyz) * size, 1e-6);
    float tile_cap = min(max_search_tex, max(1.0, size * 0.08));
    float search_radius = clamp(search_reach_m * half_tan / texel_world, 2.0, tile_cap);
    float sum_ndc = 0.0;
    int blockers = 0;
    {
        float2 c_off = floor(local) + 0.5 - local;
        float d_rec = min(depth + dot(held, c_off), depth + dot(slope, c_off));
        float d_blk = shadow_tile_depth(atlas, origin, size, local, texel, float3(0.0, 0.0, 0.0));
        if (d_blk < d_rec) { sum_ndc += (d_rec - d_blk); ++blockers; }
    }
    for (int i = 0; i < search_taps; ++i) {
        float2 off = vogel_disk(i, search_taps) * search_radius;
        if (sd.rect.w > 0.0 && i < 2) {
            off = i == 0 ? float2(frac(local.x) < 0.5 ? -1.0 : 1.0, 0.0) : float2(0.0, frac(local.y) < 0.5 ? -1.0 : 1.0);
        }
        float2 pos_tile = clamp(local + off, 0.5, size - 0.5);
        float2 c_off = floor(pos_tile) + 0.5 - local;
        float d_rec = min(depth + dot(held, c_off), depth + dot(slope, c_off));
        float d_blk = shadow_tile_depth(atlas, origin, size, pos_tile, texel, float3(0.0, 0.0, 0.0));
        if (d_blk < d_rec) { sum_ndc += (d_rec - d_blk); ++blockers; }
    }
    if (blockers == 0) return float2(0.0, 0.0);
    return float2((sum_ndc / float(blockers)) * z_span, 1.0);
}

// Uniform-disc Vogel bilinear PCF in one directional level at world-space radius `r_world`.
// source: fernando2005, own, manual 15 "Shadow penumbra"
float shadow_dir_filter_level(ShadowData sd, float3 position, float3 normal, float3 l, float r_world, uint level_idx, int pcf_taps, uint atlas, float side) {
    float2 origin, uv, slope, held;
    float size, depth;
    if (!shadow_tile_frame(sd, position, normal, l, side, origin, size, uv, depth, slope, held)) return 1.0;
    float texel = 1.0 / side;
    float2 local = clamp(uv * size, 1.0, size - 1.0);
    float texel_world = 2.0 / max(length(sd.view_projection[0].xyz) * size, 1e-6);
    float max_r = min(14.0, max(1.0, size * 0.08));
    float min_r = 0.2 + 0.35 * float(level_idx) * saturate(sd.rect.w / 3.0);
    float r_tex = clamp(r_world / texel_world, min_r, max_r);
    if (abs(dot(normal, l)) < 0.55) {
        float hold = shadow_plane_hold(atlas, origin, local, texel, depth, held, r_tex + 1.0, float3(0.0, 0.0, 0.0));
        slope *= hold;
        held *= hold;
    }
    float3 vis = float3(0.0);
    for (int i = 0; i < pcf_taps; ++i) {
        float2 off = vogel_disk(i, pcf_taps) * r_tex;
        vis += shadow_tile_pcf_bilinear(atlas, origin, size, local, local + off, texel, depth, slope, held, float3(0.0, 0.0, 0.0));
    }
    vis /= float(pcf_taps);
    // Contrast is zero on a straight split, one at a corner and two on a checker. Keep isolated contact corners sharp.
    float limit = 1.75 - saturate(r_tex - 1.0);
    return sd.rect.w > 0.0 ? lerp(vis.x, vis.y, saturate((vis.z - limit) * 4.0)) : vis.x;
}

// The light a moving tile leaves and its penumbra's radius: the near map says what lies in reach; no filter is narrower than 0.6 of the pixel.
// source: fernando2005, own, manual 15 "The moving tile"
float2 shadow_moving_penumbra(ShadowData tile, float3 position, float3 plane, float3 l, float half_tan, uint atlas, float side) {
    float2 origin, uv, slope, held;
    float size, depth;
    if (!shadow_tile_frame(tile, position, plane, l, side, origin, size, uv, depth, slope, held)) return float2(1.0, 0.0);
    float texel = 1.0 / side;
    float2 local = clamp(uv * size, 1.0, size - 1.0);
    float texel_world = 2.0 / max(length(tile.view_projection[0].xyz) * size, 1e-6);
    float pixel = max(0.6 * (tile.params.y < 0.0 ? -tile.params.y : tile.params.y * length(position - gCamera.position.xyz)) / texel_world, 1.25);
    // the receiver's depth at a place p of the tile is the smaller of (near_side + held * p) and (far_side + slope * p)
    float near_side = depth - dot(held, local), far_side = depth - dot(slope, local);
    float r_world = 0.0;
    if (half_tan > 0.0 && gCamera.shadow_params.y > 0.5) {
        uint map = uint(gCamera.shadow_params.y - 0.5);
        float spread = half_tan / max(length(tile.view_projection[2].xyz) * texel_world, 1e-9);  // the penumbra's radius in texels a unit of depth
        float2 half_rise = 4.0 * float2(abs(held.x) + abs(held.y), abs(slope.x) + abs(slope.y));  // what the receiver's planes rise over half a block
        // the blocks within reach: two a side reach 4 texels, three reach 8
        bool near_two = max(tile.forward.w / texel_world, pixel) <= 3.0;
        int count = near_two ? 2 : 3;
        float reach = near_two ? 4.0 : 8.0;
        float2 low = floor(origin * 0.125), high = low + floor(size * 0.125) - 1.0;
        float2 first = near_two ? floor((origin + local) * 0.125 - 0.5) : floor((origin + local) * 0.125) - 1.0, sum = float2(0.0, 0.0);
        float open = 1e9;
        bool near_one = false;
        for (int i = 0; i < clamp(count * count, 1, 9); ++i) {
            float2 at = clamp(first + float2(float(i % count), float(i / count)), low, high), middle = at * 8.0 + 4.0 - origin;
            float2 depths = bindless_load(map, int3(int2(at) - int2(0, int(side) / 16), 0)).rg;
            float away = length(max(abs(local - middle) - 4.0, 0.0));
            float2 planes = float2(near_side + dot(held, middle), far_side + dot(slope, middle));
            float least = min(planes.x - half_rise.x, planes.y - half_rise.y), most = min(planes.x + half_rise.x, planes.y + half_rise.y);
            if (depths.y >= least) open = min(open, away);
            if (depths.x < most && away < min(max((most - depths.x) * spread, pixel) + 1.0, reach)) near_one = true;
            float wide = (least - depths.x) * spread;
            if (wide > 0.0) sum += float2(wide, 1.0) * saturate(1.0 - away / min(max(wide, pixel), reach));
        }
        if (!near_one) return float2(1.0, 0.0);
        float r_tex = sum.y > 0.0 ? sum.x / sum.y : 0.0;
        r_world = r_tex * texel_world;
        // everything the filter reads is in shadow
        if (open > max(r_tex, pixel) + 1.0 && max(r_tex, pixel) + 1.0 <= reach) return float2(0.0, saturate(max(r_world, 0.005) / 0.25));
    }
    float radius = min(max(r_world / texel_world, pixel), 12.0);
    if (abs(dot(plane, l)) < 0.55) {
        float hold = shadow_plane_hold(atlas, origin, local, texel, depth, held, radius + 1.0, float3(0.0, 0.0, 0.0));
        slope *= hold;
        held *= hold;
        near_side = depth - dot(held, local);
        far_side = depth - dot(slope, local);
    }
    float lit = 0.0;
    if (radius <= 3.5) {
        // every texel of the disk by its share: no more reads than the taps, and none stepped over
        float edge = radius + 0.5, all = 0.0;
        int row = int(ceil(local.y - edge - 0.5)), rows = clamp(int(floor(local.y + edge - 0.5)) - row + 1, 1, 9);
        for (int j = 0; j < rows; ++j) {
            float y = float(row + j) + 0.5, across = sqrt(max(edge * edge - (y - local.y) * (y - local.y), 0.0));
            int column = int(ceil(local.x - across - 0.5)), columns = clamp(int(floor(local.x + across - 0.5)) - column + 1, 0, 9);
            for (int i = 0; i < columns; ++i) {
                float2 p = float2(float(column + i) + 0.5, y);
                float share = saturate(edge - length(p - local));
                float g = shadow_load(atlas, gCamera.shadow_sampler, (origin + clamp(p, 0.5, size - 0.5)) * texel);
                all += share;
                if (min(near_side + dot(held, p), far_side + dot(slope, p)) <= g) lit += share;
            }
        }
        return float2(lit / max(all, 1e-4), saturate(max(r_world, 0.005) / 0.25));
    }
    int blocks = clamp(int(ceil(radius * radius)), 12, 24);
    float stride = radius / sqrt(float(blocks));
    float2 turn = float2(1.0, 0.0);  // vogel_disk's directions, each the one before turned by the golden angle
    for (int i = 0; i < blocks; ++i) {
        float2 p = clamp(local + turn * (stride * sqrt(float(i) + 0.5)), 1.0, size - 1.0) - 0.5;
        turn = float2(turn.x * -0.7373689 - turn.y * 0.6754903, turn.x * 0.6754903 + turn.y * -0.7373689);
        float2 k = floor(p), f = p - k;
        float4 g = shadow_block4(atlas, gCamera.shadow_sampler, (origin + k + 1.0) * texel, texel);
        float a = near_side + dot(held, k + 0.5), b = far_side + dot(slope, k + 0.5);
        float4 at = min(float4(a + held.y, a + held.x + held.y, a + held.x, a), float4(b + slope.y, b + slope.x + slope.y, b + slope.x, b));
        float4 open = float4(at.x <= g.x ? 1.0 : 0.0, at.y <= g.y ? 1.0 : 0.0, at.z <= g.z ? 1.0 : 0.0, at.w <= g.w ? 1.0 : 0.0);
        float2 column = lerp(open.wx, open.zy, f.x);
        lit += lerp(column.x, column.y, f.y);
    }
    return float2(lit / float(blocks), saturate(max(r_world, 0.005) / 0.25));
}

// The light the level's moving casters leave, blended into the next level's as the level is; half_tan is 0 for a hard sun.
// source: own, manual 15 "The moving tile"
float2 shadow_moving_light(uint entry, uint count, ShadowLevel at, float3 position, float3 plane, float3 l, float half_tan, uint atlas, float side) {
    float start = 0.87 * sqrt(at.view.sphere.w), t = 0.0, outer = 0.0;
    if (at.index + 1u < count) t = saturate((length(position - gCamera.position.xyz) - start) / max(at.view.params.y - start, 1e-4));
    if (t > 0.0) {
        ShadowData next = shadow_record(entry + at.index + 1u);
        float3 e = position - next.sphere.xyz;
        outer = next.params.z;
        // two levels may share one tile
        if (dot(e, e) >= next.sphere.w || outer == at.view.params.z) t = 0.0;
    }
    float2 lit = float2(1.0, 0.0);
    [loop] for (uint k = 0u; k < 2u; ++k) {
        float share = k == 0u ? 1.0 - t : t;
        if (share <= 0.0) continue;
        uint i = shadow_moving_record(k == 0u ? at.view.params.z : outer, position);
        if (i != 0u) lit += (shadow_moving_penumbra(shadow_record(i), position, plane, l, half_tan, atlas, side) - float2(1.0, 0.0)) * share;
    }
    return lit;
}

// Directional variable penumbra: blocker search in receiver level (with coarse fallback for wide penumbras) + level selection and blend.
// source: fernando2005, own, manual 15 "Shadow penumbra"
float2 shadow_levels_penumbra(uint entry, uint count, ShadowLevel at, float3 position, float3 plane, float3 l, float half_tan, float tier_f, uint atlas, float side) {
    bool high = tier_f > 1.5;
    int search_taps = high ? 16 : 12;
    int pcf_taps = high ? 24 : 16;
    float search_reach_m = high ? 25.0 : 14.0;
    float max_search_tex = high ? 10.0 : 8.0;
    uint c = at.index;
    ShadowData view = at.view;
    float size_c = view.rect.z * side;
    float texel_c = 2.0 / max(length(view.view_projection[0].xyz) * size_c, 1e-6);
    float2 blk = shadow_dir_search_level(view, position, plane, l, half_tan, search_taps, search_reach_m, max_search_tex, atlas, side);
    float search_world_want = min(search_reach_m * half_tan, 0.32);
    float search_world_c = min(max_search_tex, max(1.0, size_c * 0.08)) * texel_c;
    if (blk.y < 0.5 && search_world_want > search_world_c && c + 1u < count) {
        uint jump = min(uint(ceil(log2(max(search_world_want / max(search_world_c, 1e-6), 1.0)))), 2u);
        uint s_lvl = min(c + jump, count - 1u);
        ShadowData sv = shadow_record(entry + s_lvl);
        blk = shadow_dir_search_level(sv, position, plane, l, half_tan, 8, search_reach_m, max_search_tex, atlas, side);
    }
    if (blk.y < 0.5) return float2(1.0, 0.0);
    float r_world = blk.x * half_tan;
    float r_tex_c = r_world / texel_c;
    float level_off = r_tex_c > 4.0 ? log2(r_tex_c / 4.0) : 0.0;
    float f_cont = clamp(float(c) + level_off, float(c), float(count - 1u));
    uint f0 = min(uint(floor(f_cont)), count - 1u);
    uint f1 = min(f0 + 1u, count - 1u);
    float blend = (f1 > f0) ? saturate(f_cont - float(f0)) : 0.0;
    if (f0 == c && c + 1u < count) {
        ShadowData next = shadow_record(entry + c + 1u);
        float start = 0.87 * sqrt(view.sphere.w);
        float3 e = position - next.sphere.xyz;
        float t_cam = saturate((length(position - gCamera.position.xyz) - start) / max(view.params.y - start, 1e-4));
        if (t_cam > blend && dot(e, e) < next.sphere.w) { f1 = c + 1u; blend = t_cam; }
    }
    ShadowData sd0 = f0 == c ? view : shadow_record(entry + f0);
    float vis = shadow_dir_filter_level(sd0, position, plane, l, r_world, f0, pcf_taps, atlas, side);
    if (blend > 0.005 && f1 != f0) {
        ShadowData sd1 = shadow_record(entry + f1);
        float vis1 = shadow_dir_filter_level(sd1, position, plane, l, r_world, f1, pcf_taps, atlas, side);
        vis = lerp(vis, vis1, blend);
    }
    return float2(vis, saturate(max(r_world, 0.005) / 0.25));
}

// The same with the moving casters' own tiles: the light both leave.
// source: own, manual 15 "The moving tile"
float2 shadow_directional_penumbra(uint entry, uint count, ShadowLevel at, float3 position, float3 plane, float3 l, float half_tan, float tier_f, uint atlas, float side) {
    float2 lit = shadow_levels_penumbra(entry, count, at, position, plane, l, half_tan, tier_f, atlas, side);
    if (lit.x <= 0.0) return lit;
    float2 moving = shadow_moving_light(entry, count, at, position, plane, l, half_tan, atlas, side);
    return float2(lit.x * moving.x, max(lit.y, moving.y));
}

// Local (spot and point cube face) variable penumbra: centre tap + texel-centre plane + cube-face guard clamp + uniform Vogel PCF.
// source: fernando2005, own, manual 15 "Shadow penumbra"
float2 shadow_punctual_penumbra(ShadowData sd, LightData light, float3 position, float3 plane, float3 l, uint atlas, float side, float3 moving) {
    float2 origin, uv, slope, held;
    float size, depth;
    if (!shadow_tile_frame(sd, position, plane, l, side, origin, size, uv, depth, slope, held)) return float2(1.0, 0.0);
    bool high = sd.params.w > 1.5;
    int search_taps = high ? 16 : 12;
    int pcf_taps = high ? 24 : 16;
    float max_tex = high ? 12.0 : 8.0;
    bool is_point = sd.params.z < 1.5;
    float tile_cap = is_point ? min(max_tex, max(1.0, floor(size * 0.125) - 2.0)) : min(max_tex, max(1.0, size * 0.08));
    float texel = 1.0 / side;
    float2 local = clamp(uv * size, 1.0, size - 1.0);
    float z_near = 0.05;
    float z_far = max(light.position_range.w, 0.1);
    float scale = sd.params.y;
    float z_rec = shadow_linear_depth(depth, z_near, z_far);
    float search_radius = clamp(2.0 * scale / max(z_rec, z_near), 2.0, tile_cap);
    float sum_metric = 0.0;
    int blockers = 0;
    {
        float2 c_off = floor(local) + 0.5 - local;
        float d_rec = min(depth + dot(held, c_off), depth + dot(slope, c_off));
        float d_blk = shadow_tile_depth(atlas, origin, size, local, texel, moving);
        if (d_blk < d_rec) {
            float z_r = shadow_linear_depth(saturate(d_rec), z_near, z_far);
            float z_b = shadow_linear_depth(saturate(d_blk), z_near, z_far);
            sum_metric += max(0.0, z_r - z_b) / max(z_b * z_r, 1e-4);
            ++blockers;
        }
    }
    for (int i = 0; i < search_taps; ++i) {
        float2 off = vogel_disk(i, search_taps) * search_radius;
        float2 pos_tile = clamp(local + off, 0.5, size - 0.5);
        float2 c_off = floor(pos_tile) + 0.5 - local;
        float d_rec = min(depth + dot(held, c_off), depth + dot(slope, c_off));
        float d_blk = shadow_tile_depth(atlas, origin, size, pos_tile, texel, moving);
        if (d_blk < d_rec) {
            float z_r = shadow_linear_depth(saturate(d_rec), z_near, z_far);
            float z_b = shadow_linear_depth(saturate(d_blk), z_near, z_far);
            sum_metric += max(0.0, z_r - z_b) / max(z_b * z_r, 1e-4);
            ++blockers;
        }
    }
    if (blockers == 0) return float2(1.0, 0.0);
    float avg_metric = sum_metric / float(blockers);
    float r_pen = clamp(avg_metric * scale, 0.2, tile_cap);
    if (abs(dot(plane, l)) < 0.55) {
        float hold = shadow_plane_hold(atlas, origin, local, texel, depth, held, r_pen + 1.0, moving);
        slope *= hold;
        held *= hold;
    }
    float vis = 0.0;
    for (int i = 0; i < pcf_taps; ++i) {
        float2 off = vogel_disk(i, pcf_taps) * r_pen;
        vis += shadow_tile_pcf_bilinear(atlas, origin, size, local, local + off, texel, depth, slope, held, moving).x;
    }
    vis /= float(pcf_taps);
    return float2(vis, saturate(r_pen / max_tex));
}
#endif

// The first level sphere holding the point, blended into the next near its edge.
// source: own, manual 15 "Blend between levels"
public float shadow_directional<let Kernel : int>(LightData light, float3 position, float3 normal) { return shadow_directional_on<Kernel>(light, position, normal, normal); }

// The air pass shares the two endpoints in squared distance units.
// source: own, manual 15 "Blend between levels"
float sun_shadow_fade(float3 position) {
    float3 delta = position - gCamera.position.xyz;
    if (gCamera.shadow_fade_scale == 0.0) return 1.0;
    float first = -gCamera.shadow_fade_bias;
    return smoothstep(sqrt(first), sqrt(1.0 + first), sqrt(dot(delta, delta) * gCamera.shadow_fade_scale));
}

// source: own, manual 15 "Blend between levels"
public float shadow_directional_on<let Kernel : int>(LightData light, float3 position, float3 normal, float3 plane) {
#if defined(JAGE_NO_SUN_SHADOW)
    return 1.0;
#else
    if (gCamera.shadow_params.w < 0.5) return 1.0;
    uint entry = light.spot.w < 0.5 ? 0u : (uint)light.spot.w;
    if (entry == 0) return 1.0;
    entry -= 1;
    ShadowLevel at = shadow_level_at(entry, position);
    uint count = at.count, c = at.index;
    if (c >= count) return 1.0;
    float3 l = -normalize(light.direction_type.xyz);
#if JAGE_RECORD_TEXTURES || JAGE_PROFILE_LOW
    ShadowData view = at.view, next = at.view;
    uint passes = 1u;
    float t = 0.0;
    if (c + 1 < count) {
        // continuous in the camera's position, so the blend slides with it and does not step with the snapped centre
        next = shadow_record(entry + c + 1);
        float start = 0.87 * sqrt(view.sphere.w);
        float3 e = position - next.sphere.xyz;
        t = saturate((length(position - gCamera.position.xyz) - start) / max(view.params.y - start, 1e-4));
        if (t > 0.0 && dot(e, e) < next.sphere.w) passes = 2u;
    }
    // these compilers inline every call: one filter body for the level, its moving tile and, inside the blend, the next level's two
    float2 terms = float2(1.0, 1.0);
    [loop] for (uint k = 0u; k < 2u * passes; ++k) {
        ShadowData own = k < 2u ? view : next;
        if ((k & 1u) != 0u) {
            ShadowData tile;
            if (!shadow_moving_tile(own, position, tile)) continue;
            own = tile;
        }
        float term = shadow_view<Kernel>(own, position, plane, l, gCamera.shadow_atlas, gCamera.shadow_params.x, float3(0.0, 0.0, 0.0), false);
        terms *= k < 2u ? float2(term, 1.0) : float2(1.0, term);
    }
    float shadow = passes == 2u ? lerp(terms.x, terms.y, t) : terms.x;
#else
#if defined(JAGE_NO_PENUMBRA)
    float moving = shadow_moving_light(entry, count, at, position, plane, l, 0.0, gCamera.shadow_atlas, gCamera.shadow_params.x).x;
#else
    // the moving casters' own tiles, for a soft and a hard sun alike
    bool soft = light.position_range.w > 0.5;
    float moving = shadow_moving_light(entry, count, at, position, plane, l, soft ? light.spot.y : 0.0, gCamera.shadow_atlas, gCamera.shadow_params.x).x;
    if (soft) {
        float shadow = 0.0;
        if (moving > 0.0) shadow = moving * shadow_levels_penumbra(entry, count, at, position, plane, l, light.spot.y, light.position_range.w, gCamera.shadow_atlas, gCamera.shadow_params.x).x;
        shadow = lerp(1.0, shadow, at.strength);
        return lerp(shadow, 1.0, sun_shadow_fade(position));
    }
#endif
    // the passes are counted before the loop: a loop that ends itself, or carries a record, costs Metal time in every pixel; one call site, so the filter is inlined once
    float shadow = 1.0, t = 0.0;
    uint passes = 1u;
    if (c + 1 < count) {
        // continuous in the camera's position, so the blend slides with it and does not step with the snapped centre
        float start = 0.87 * sqrt(at.view.sphere.w);
        t = saturate((length(position - gCamera.position.xyz) - start) / max(at.view.params.y - start, 1e-4));
        if (t > 0.0) {
            float4 next = shadow_record(entry + c + 1).sphere;
            float3 e = position - next.xyz;
            passes = dot(e, e) < next.w ? 2u : 1u;
        }
    }
    [loop] for (uint k = 0u; k < passes; ++k) {
        ShadowData view = shadow_record(entry + c + k);
        float term = shadow_view<Kernel>(view, position, plane, l, gCamera.shadow_atlas, gCamera.shadow_params.x, float3(0.0, 0.0, 0.0), true);
        shadow = k == 0u ? term : lerp(shadow, term, t);
    }
    shadow *= moving;
#endif
    // the light's shadow strength: the share of the shadow that is kept
    shadow = lerp(1.0, shadow, at.strength);
    return lerp(shadow, 1.0, sun_shadow_fade(position));
#endif
}

// A point light's shadow (the cube face by the major axis) or a spot light's.
// source: vulkan-spec, own, manual 15 "Local light shadows"
public float shadow_punctual<let Kernel : int>(LightData light, float3 position, float3 normal) { return shadow_punctual_on<Kernel>(light, position, normal, normal); }

// source: vulkan-spec, own, manual 15 "Local light shadows"
public float shadow_punctual_on<let Kernel : int>(LightData light, float3 position, float3 normal, float3 plane) {
    if (gCamera.shadow_params.w < 0.5) return 1.0;
    uint entry = light.spot.w < 0.5 ? 0u : (uint)light.spot.w;
    if (entry == 0) return 1.0;
    entry -= 1;
    float3 to_light = light.position_range.xyz - position;
    float dist = max(length(to_light), 1e-4);
    if (light.direction_type.w < 1.5) {
        float3 d = -to_light;
        float3 a = abs(d);
        uint face = (a.x >= a.y && a.x >= a.z) ? (d.x > 0.0 ? 0u : 1u) : (a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u));
        entry += face;
    }
    // a layered view's moving tile: in 16-texel steps plus one in sphere.w, its offset from the static tile in atlas units
    ShadowData sd = shadow_record(entry);
    float side = float(gCamera.local_shadows.y);
    float3 moving = float3(0.0, 0.0, 0.0);
    if (sd.sphere.w > 0.5) {
        uint code = uint(sd.sphere.w + 0.5) - 1u;
        moving = float3(float2(float(code % 1024u), float(code / 1024u)) * 16.0 / side - sd.rect.xy, 1.0);
    }
#if JAGE_SHADOW_PENUMBRA && !defined(JAGE_NO_PENUMBRA)
    if (sd.params.w > 0.5) return lerp(1.0, shadow_punctual_penumbra(sd, light, position, plane, to_light / dist, gCamera.local_shadows.x, side, moving).x, sd.forward.w);
#endif
    return lerp(1.0, shadow_view<Kernel>(sd, position, plane, to_light / dist, gCamera.local_shadows.x, side, moving, false), sd.forward.w);
}

// Shadow term from the atlas tile, 1 lit and 0 shadowed
// source: own, manual 15 "Frame"
public float shadow_factor(LightData light, float3 position, float3 normal, float view_depth) {
    if (light.direction_type.w < 0.5) return shadow_directional<-2>(light, position, normal);
    return shadow_punctual<-2>(light, position, normal);
}

// A light's shadow on the surface against its own plane
// source: own, manual 15 "Frame"
float surface_shadow(LightData light, Surface s) {
    if (s.receive_shadows == 0u) return 1.0;
#if JAGE_SHADOW_PENUMBRA
    if (light.direction_type.w < 0.5 && s.shadow_at.w < -0.5) light.position_range.w = 0.0;
#endif
    if (light.direction_type.w < 0.5) return shadow_directional_on<-2>(light, s.position, s.normal, s.geometric_normal);
    return shadow_punctual_on<-2>(light, s.position, s.normal, s.geometric_normal);
}

// Depth tolerance matching a few prepass world texels to reject transparents, forward-only surfaces and silhouette sub-samples.
// source: own, manual 15 "Contact shadows"
public float contact_shadow_depth_tolerance(float view_depth) {
    bool ortho = gCamera.projection[3][3] != 0.0;
    float proj_y = max(abs(gCamera.projection[1][1]), 1e-4);
    float texel_world = (ortho ? 2.0 : 2.0 * view_depth) / max(gCamera.viewport.y * proj_y, 1.0);
    return max(0.01, max(0.005 * view_depth, 2.5 * texel_world));
}

public struct ContactShadowSample {
    public float main_vis;
    public float4 local_vis;
    public bool valid;
    public bool has_local;
};

// source: own, manual 15 "Contact shadows"
public ContactShadowSample empty_contact_shadows() {
    ContactShadowSample cs;
    cs.main_vis = 1.0;
    cs.local_vis = float4(1.0, 1.0, 1.0, 1.0);
    cs.valid = false;
    cs.has_local = false;
    return cs;
}

// Loads main and local contact shadow buffers once per fragment before the light loop.
// source: own, manual 15 "Contact shadows"
public ContactShadowSample load_contact_shadows(Surface s, float2 pixel, float view_depth, bool need_local) {
    ContactShadowSample cs = empty_contact_shadows();
    if (s.contact_shadow != 1u || gCamera.contact_shadows.x == kNoContactShadow) return cs;
    int2 coord = clamp(int2(pixel), int2(0, 0), max(int2(gCamera.viewport.xy) - 1, int2(0, 0)));
    float2 main_cs = bindless_load(gCamera.contact_shadows.x, int3(coord, 0)).rg;
    float cs_eye = main_cs.g * gCamera.viewport.w;
    if (abs(cs_eye - view_depth) > contact_shadow_depth_tolerance(view_depth)) return cs;
    cs.valid = true;
    cs.main_vis = lerp(saturate(main_cs.r), 1.0, s.contact_missed);
    if (need_local && gCamera.contact_shadows.y != kNoContactShadow && gCamera.contact_shadows.w > 0u) {
        cs.local_vis = lerp(saturate(bindless_load(gCamera.contact_shadows.y, int3(coord, 0))), float4(1.0, 1.0, 1.0, 1.0), s.contact_missed);
        cs.has_local = true;
    }
    return cs;
}

// source: own, manual 15 "Contact shadows"
public float contact_shadow_from_sample(ContactShadowSample cs, LightData light, uint light_index) {
    if (!cs.valid || light.spot.w <= 0.0) return 1.0;
    if (gCamera.main_light != 0u && light_index + 1u == gCamera.main_light) return cs.main_vis;
    if (!cs.has_local) return 1.0;
    uint count = min(gCamera.contact_shadows.w, 4u);
    uint4 ids = gCamera.contact_shadow_lights;
    if (count > 0u && ids.x == light_index) return cs.local_vis.r;
    if (count > 1u && ids.y == light_index) return cs.local_vis.g;
    if (count > 2u && ids.z == light_index) return cs.local_vis.b;
    if (count > 3u && ids.w == light_index) return cs.local_vis.a;
    return 1.0;
}

// Debug view 21: main directional contact shadow (greyscale when no local lights, else rgb = main, min(local0..1), min(local2..3)).
// source: own, manual 15 "Contact shadows"
float4 contact_shadow_debug(Surface s, float2 pixel, float view_depth) {
    ContactShadowSample cs = load_contact_shadows(s, pixel, view_depth, true);
    if (!cs.valid) return float4(1.0, 1.0, 1.0, 1.0);
    if (!cs.has_local) return float4(cs.main_vis, cs.main_vis, cs.main_vis, 1.0);
    return float4(cs.main_vis, min(cs.local_vis.r, cs.local_vis.g), min(cs.local_vis.b, cs.local_vis.a), 1.0);
}

#if !JAGE_PROFILE_LOW
// Whether the lane shades no pixel and lends its values to a neighbour's derivatives alone; Vulkan's own flag needs no demote feature.
// source: vulkan-spec, microsoft2021
public bool helper_lane() {
    __target_switch {
    case spirv: return spirv_asm { result:$$bool = OpLoad builtin(HelperInvocation:bool) };
    default: return IsHelperLane();
    }
}
#endif
// A directional light's shadow on the surface, at its shadow_at point or none. In a frame that resolved the main light's, a helper lane is dark and searches nothing: one search holds its whole SIMD group.
// source: own, manual 15 "Sun visibility"
public float directional_shadow<let Kernel : int>(LightData light, Surface s) {
#if defined(JAGE_NO_SUN_SHADOW)
    return 1.0;
#elif defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    const bool read = s.shadow_at.w > 2.5;
    if (read && light.spot.w == s.shadow_at.y) return s.shadow_at.x;
    if (!read && s.shadow_at.w > 1.5) return 1.0;
    if (helper_lane()) return 0.0;
    return shadow_directional_on<Kernel>(light, !read && s.shadow_at.w > 0.5 ? s.shadow_at.xyz : s.position, s.normal, s.geometric_normal);
#else
    if (s.shadow_at.w > 1.5) return 1.0;
    return shadow_directional_on<Kernel>(light, s.shadow_at.w > 0.5 ? s.shadow_at.xyz : s.position, s.normal, s.geometric_normal);
#endif
}
#if !JAGE_PROFILE_LOW
// Rotate the upper octahedron's diamond to a square. Opposite normals name the same receiver plane.
// source: cigolle2014, own, manual 15 "Sun visibility"
public float4 pack_sun_visibility(float visibility, float3 plane, float eye) {
    const float2 xy = (plane.z < 0.0 ? -plane.xy : plane.xy) / max(abs(plane.x) + abs(plane.y) + abs(plane.z), 1e-8);
    const uint2 cell = uint2(clamp((float2(xy.x + xy.y, xy.x - xy.y) + 1.0) * 4.0, 0.0, 7.0));
    const uint v = uint(saturate(visibility) * 1023.0 + 0.5);
    const uint d = max(1u, uint(saturate(log2(1.0 + 10.0 * max(eye, 0.0)) * asfloat(gCamera.sun_visibility.z)) * 65535.0 + 0.5));
    return float4(float(v >> 2u), float(((v & 3u) << 6u) | (cell.x << 3u) | cell.y), float(d >> 8u), float(d & 255u)) / 255.0;
}
// A zero weight leaves the search to this fragment, including where a decal changed the shading normal.
// source: cigolle2014, own, manual 15 "Sun visibility"
public bool sun_visibility_at(float3 position, float3 plane, float2 pixel, float view_depth, out float visibility) {
    visibility = 1.0;
    if (gCamera.sun_visibility.x == kNoSunVisibility) return false;
    const uint4 b = uint4(bindless_load(gCamera.sun_visibility.x, int3(int2(pixel), 0)) * 255.0 + 0.5);
    visibility = float((b.x << 2u) | (b.y >> 6u)) / 1023.0;
    const uint d = (b.z << 8u) | b.w;
    const float depth = log2(1.0 + 10.0 * max(view_depth, 0.0)) * asfloat(gCamera.sun_visibility.z) * 65535.0;
    if (d == 0u || abs(depth - float(d)) > 0.55) return false;
    const float2 uv = (float2((b.y >> 3u) & 7u, b.y & 7u) + 0.5) * 0.25 - 1.0;
    const float2 xy = float2(uv.x + uv.y, uv.x - uv.y) * 0.5;
    const float3 receiver = float3(xy, 1.0 - abs(xy.x) - abs(xy.y));
    if (abs(dot(plane, normalize(receiver))) < 0.95) return false;
    // At several samples a covered corner may even have the same plane but a different shadow.
    if (gCamera.sun_visibility.w < 2u) return true;
    const float3 centre = mul(gCamera.view, float4(position, 1.0)).xyz;
    const float2 ray = raster_ray(pixel);
    const float2 delta = gCamera.projection[3][3] > 0.5 ? centre.xy - ray : centre.xy / max(-centre.z, 1e-6) - ray;
    return all(abs(delta * float2(gCamera.projection[0][0], gCamera.projection[1][1]) * gCamera.viewport.xy) < 0.0625);
}
#endif
// A surface the prepass drew takes the resolved visibility as the main light's shadow; every other searches the atlas
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
// source: own, manual 15 "Sun visibility"
public void take_sun_visibility(inout Surface s, float2 pixel, float view_depth) {
    if ((s.receive_shadows == 0u && gCamera.visibility.x == 0u) || (s.shadow_at.w > 0.5 && s.shadow_at.w < 2.5)) return;
    float visibility;
    s.visibility_match = sun_visibility_at(s.position, s.geometric_normal, pixel, view_depth, visibility);
    if (s.visibility_match && s.receive_shadows != 0u && gCamera.visibility.z != 0u && s.shadow_at.w < 0.5) s.shadow_at = float4(visibility, asfloat(gCamera.sun_visibility.y), 0.0, 3.0);
}
#else
// source: own, manual 15 "Sun visibility"
[ForceInline]
public void take_sun_visibility(inout Surface s, float2 pixel, float view_depth) {}
#endif
public bool local_shadow_candidate(LightData light) {  // source: own, manual 15 "Shared visibility"
    return light.direction_type.w > 0.5 && light.spot.w >= 0.5;
}

// Count slots in cluster order, before a material can discard any lamp.
public uint local_shadow_slot(LightData light, inout uint ordinal) {  // source: own, manual 15 "Shared visibility"
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    if (gCamera.visibility.y != 0u && ordinal < 4u && local_shadow_candidate(light)) return ordinal++;
#endif
    return 4u;
}

public float surface_local_shadow<let Kernel : int>(LightData light, Surface s, float2 pixel, float depth, uint slot) {  // source: own, manual 15 "Shared visibility"
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    if (slot < 4u && s.visibility_match) {
        // Either side of a slice boundary can name a different lamp at the same slot.
        const float slice = log(max(depth, gCamera.viewport.z) / gCamera.viewport.z) / log(gCamera.viewport.w / gCamera.viewport.z) * gCamera.cluster.z;
        if (abs(slice - round(slice)) > 0.001) return bindless_load(gCamera.visibility.y - 1u, int3(int2(pixel), 0))[slot];
    }
#endif
    return shadow_punctual_on<Kernel>(light, s.position, s.normal, s.geometric_normal);
}

// shadow_directional_on, for a leaf (`plain`) with the level's plain filter and no search for what shades it (manual 15)
public float sun_shadow_on<let Kernel : int>(LightData light, float3 position, float3 normal, float3 plane, bool plain) {
    // source: own, manual 15 "Leaves in a soft sun"
#if JAGE_SHADOW_PENUMBRA
    if (plain) light.position_range.w = 0.0;
#if defined(JAGE_STRAIGHT_EDGES)
    if (plain && light.spot.y > 0.0) return shadow_directional_on<4>(light, position, normal, plane);  // no level's quality: its own filter, no straight edge, for which a sun with a size keeps no texels
#endif
#endif
    return shadow_directional_on<Kernel>(light, position, normal, plane);
}
// The same for a graph's surface, whose shadow_at may hold the value the graph has read; `leaf`: known at compile time to take the plain filter
// source: own, manual 15 "Sun visibility"
float directional_shadow_kept<let Kernel : int>(LightData light, Surface s, bool leaf) {
#if defined(JAGE_NO_SUN_SHADOW)
    return 1.0;
#else
    if (s.shadow_at.w > 2.5 && light.spot.w == s.shadow_at.y) return s.shadow_at.x;
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    if (helper_lane()) return 0.0;
#endif
    return sun_shadow_on<Kernel>(light, s.position, s.normal, s.geometric_normal, leaf || s.shadow_at.w < -0.5);
#endif
}

// Debug views (CameraData.debug_view): numbered in manual 15
// Debug view 12: a colour per far-field cell (shadow_params.z its size), the proxies at full and the sources at 0.45 of it

// source: eitz2007, own, manual 15 "Debug views"
public float3 hlod_cell_color(float3 p) {
    float size = max(gCamera.shadow_params.z, 1.0);
    int cx = int(floor((p.x + gCamera.world_origin.x) / size)), cz = int(floor((p.z + gCamera.world_origin.z) / size));  // the world's cells
    uint h = (uint(cx) * 73856093u) ^ (uint(cz) * 19349663u);
    h = (h ^ (h >> 13u)) * 1274126177u;
    return float3(float(h & 255u), float((h >> 8u) & 255u), float((h >> 16u) & 255u)) / 255.0 * 0.7 + 0.3;
}

// Debug view 20: local_shadow_face_colour's colour of the face (local_shadows.cpp), at 40 percent where the tile kept its depths, a moving layer in magenta stripes
// source: own, manual 15 "Debug views"
float3 local_face_colour(float face) {
    float3 colours[9] = {float3(0.55, 0.10, 0.10), float3(0.90, 0.20, 0.15), float3(0.95, 0.55, 0.15), float3(0.95, 0.90, 0.20), float3(0.35, 0.85, 0.25),
                         float3(0.20, 0.75, 0.90), float3(0.45, 0.40, 1.00), float3(0.85, 0.45, 1.00), float3(1.00, 1.00, 1.00)};
    uint i = 0u;
    for (float f = 32.0; f <= face + 0.5 && i < 8u; f *= 2.0) ++i;
    return colours[i];
}
// source: own, manual 15 "Debug views"
float4 local_shadow_debug(Surface s, float2 pixel, float view_depth) {
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    for (uint n = 0u; n < count; ++n) {
        LightData light = light_record(cluster_light_at(base + 1u + n));
        if (light.direction_type.w < 0.5 || light.spot.w < 0.5) continue;
        float3 to_light = light.position_range.xyz - s.position;
        float d2 = dot(to_light, to_light);
        if (punctual_attenuation(light, to_light / max(sqrt(d2), 1e-4), d2) <= 0.0) continue;
        uint entry = (uint)light.spot.w - 1u;
        if (light.direction_type.w < 1.5) {
            float3 a = abs(to_light);
            entry += (a.x >= a.y && a.x >= a.z) ? (to_light.x < 0.0 ? 0u : 1u) : (a.y >= a.z ? (to_light.y < 0.0 ? 2u : 3u) : (to_light.z < 0.0 ? 4u : 5u));
        }
        ShadowData sd = shadow_record(entry);
        uint code = uint(sd.params.z + 0.5);
        float3 c = local_face_colour(sd.rect.z * float(gCamera.local_shadows.y)) * ((code & 16u) != 0u ? 1.0 : 0.4);
        if (sd.sphere.w > 0.5 && fmod(floor((pixel.x + pixel.y) / 6.0), 2.0) > 0.5) c = float3(1.0, 0.2, 0.8) * ((code & 32u) != 0u ? 1.0 : 0.4);
        return float4(c, 1.0);
    }
    return float4(0.08, 0.08, 0.08, 1.0);
}

// Debug view 22: the first shadowed sun's level as its tile did this frame (sun_cache_level_colour, shadows.cpp), magenta stripes over a moving tile
// source: own, manual 15 "Debug views"
float4 sun_cache_debug(Surface s, float2 pixel) {
    for (uint i = 0u; i < gCamera.light_count; ++i) {
        LightData light = light_record(i);
        if (light.direction_type.w > 0.5 || light.spot.w < 0.5) continue;
        uint level = shadow_level_of((uint)light.spot.w - 1u, s.position);
        if (level >= min((uint)shadow_record((uint)light.spot.w - 1u).params.w, 4u)) break;
        uint code = (gCamera.shadow_last.y >> (8u * level)) & 0xFFu;
        float3 c = (code & 1u) != 0u ? float3(0.95, 0.25, 0.15) : ((code & 2u) != 0u ? float3(0.95, 0.85, 0.20) : float3(0.20, 0.55, 0.95));
        c *= 1.0 - 0.15 * float(level);
        if ((code & 4u) != 0u && fmod(floor((pixel.x + pixel.y) / 6.0), 2.0) > 0.5) c = float3(1.0, 0.2, 0.8) * ((code & 8u) != 0u ? 1.0 : 0.4);
        return float4(c, 1.0);
    }
    return float4(0.08, 0.08, 0.08, 1.0);
}

// Multi-scatter absorption for six-way smoke: deeper tint on coloured smoke (darkens grey smoke) where transmittance falls, safe for HDR.
// source: own, manual 15 "Particles"
public float3 six_way_absorb(float3 diffuse, float3 albedo, float lm, float absorption) {
    float peak = max(albedo.r, max(albedo.g, albedo.b));
    float3 tint = saturate(albedo / max(peak, 1.0));
    return diffuse * lerp(float3(1.0, 1.0, 1.0), tint, saturate(absorption) * (1.0 - saturate(lm)));
}

// Directional six-way lightmap lookup along unit light vector l in the particle's orthonormal (Right, Up, Front) frame.
// source: muller2023, own, manual 15 "Particles"
public float six_way_sample(float3 l, float3 tx, float3 ty, float3 tz, float3 pos_lm, float3 neg_lm) {
    float3 lt = float3(dot(l, tx), dot(l, ty), dot(l, tz));
    float3 w = lt * lt;
    float3 sides = float3(lt.x >= 0.0 ? pos_lm.x : neg_lm.x, lt.y >= 0.0 ? pos_lm.y : neg_lm.y, lt.z >= 0.0 ? pos_lm.z : neg_lm.z);
    return dot(sides, w);
}

// The light a leaf passes to the side the camera sees: the lamp behind the surface, or behind it as seen from the camera (grass whose normals point up); at most `leaf` of the diffuse colour.
// source: own, manual 15 "Stochastic sampling"
public float3 leaf_light(Surface s, float3 leaf, float3 l, float3 light_color) {
    float n = dot(s.normal, l) * (dot(s.normal, s.view) < 0.0 ? -1.0 : 1.0);
    float glow = saturate(-dot(s.view, l));
    glow *= glow;
    return s.diffuse * leaf * light_color * max(saturate(-n), glow * glow);
}

// The normals behind a filtered one by the length of their mean, 1 one normal, 1/2 a half sphere of them, 0 a whole one (manual 15):
// the share with one normal, then the mean cosine to a light of the others, its constant and its factor of the filtered normal's cosine.
public float3 normal_scatter(float coherence) {  // source: own, manual 15 "Impostors"
    float one = saturate(2.0 * coherence - 1.0);
    return float3(one, 0.25 * (1.0 - one), 0.5 * min(coherence, 1.0 - coherence));
}
// The mean of |n.l| over a lobe of normals: `coherence` the length of their mean, `c` its cosine to the light.
float lobe_spread(float coherence, float c) {  // source: own, manual 15 "Impostors"
    return coherence <= 0.5 ? 0.5 : sqrt(coherence * coherence * c * c + (1.0 - coherence) * (0.365 + 0.27 * coherence) * pow(saturate(1.0 - c * c), 0.5 / max(1.0 - coherence, 1e-3)));
}
// The mean of max(n.l, 0) over a lobe whose normals all face the viewer (manual 15).
float lobe_light(float coherence, float3 normal, float3 view, float3 l) {  // source: own, manual 15 "Impostors"
    float mean = coherence * dot(normal, l), h = dot(normal, view), q = dot(view, l);
    float turned = max(lobe_spread(coherence, h) - coherence * abs(h), 0.0);
    return 0.5 * (mean + max(lobe_spread(coherence, dot(normal, l)) + turned * (0.5 - 1.5 * q * q), abs(mean)));
}
// The diffuse light of the normals that scatter, and what leaves pass on; the share with one normal, scatter.x of the diffuse colour, is shade_light's.
public float3 scattered_light(Surface s, float3 diffuse, float3 specular, float3 scatter, float3 leaf, float3 l, float3 light_color) {  // source: own, manual 15 "Impostors"
    float c = dot(s.normal, l);
    float glow = saturate(-dot(s.view, l));
    glow *= glow;
    glow *= glow;
    float coherence = scatter.x > 0.0 ? 0.5 + 0.5 * scatter.x : 2.0 * scatter.z;
    // what shade_light leaves of the lobe; behind it each normal passes at least the glow
    float front = max(lobe_light(coherence, s.normal, s.view, l) - scatter.x * max(c, 0.0), 0.0), behind = max(front - (coherence - scatter.x) * c, 0.0);
    float back = scatter.x * max(saturate(-c), glow) + (1.0 - scatter.x) * glow + behind * (1.0 - glow) * (1.0 - glow);
    float3 sum = l + s.view;
    float3 between = sum * rsqrt(max(dot(sum, sum), HALF_MIN));
    float lh = saturate(dot(l, between));
    float gloss = s.specular_highlights != 0u ? max(scatter.y + 1.5 * scatter.z * dot(s.normal, between), 0.0) * lh / specular_denominator(lh * lh, s.roughness) : 0.0;
    return light_color * (diffuse * (front + leaf * back) + specular * gloss);
}

// One shared cluster lighting loop for standard lit surfaces, leaves and six-way smoke (manual 38). SCATTER: `tx` is normal_scatter's, `ty` the whole diffuse colour.
#if JAGE_SLOT_SEPARATE
// WGSL's loop takes the six-way choice at run time: particles draw both kinds through one light loop (manual 07, "Pass textures")
// source: own, manual 15 "Lighting model"
public float3 shade_clustered_loop(bool SIX_WAY, bool LEAF, bool KEPT, bool SCATTER, float3 leaf, Surface s, float2 pixel, float depth, uint layers, float3 tx, float3 ty, float3 tz, float3 pos_lm, float3 neg_lm, float absorption) {
#else
float3 shade_clustered_loop<let SIX_WAY : bool, let LEAF : bool, let KEPT : bool, let SCATTER : bool>(float3 leaf, Surface s, float2 pixel, float depth, uint layers, float3 tx, float3 ty, float3 tz, float3 pos_lm, float3 neg_lm, float absorption) {
#endif
    float3 color = float3(0.0, 0.0, 0.0);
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
        // smoke, normals that scatter and a leaf that lets light through take it from behind
        float3 l = light_direction_on(light, s.position, s.normal, SIX_WAY || (SCATTER && tx.x < 1.0) || (LEAF && any(leaf > 0.0)), attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        float shadow = 1.0;
        if (s.receive_shadows != 0u) {
            if (directional) {
                bool reuse_main = !is_main && light_uses_main_shadow(light);
                if ((is_main || reuse_main) && have_main_shadow) {
                    shadow = main_shadow;
                } else if (!reuse_main || gCamera.main_light != 0u) {
                    LightData shadow_light = reuse_main ? light_record(gCamera.main_light - 1u) : light;
                    if (KEPT) shadow = directional_shadow_kept<-2>(shadow_light, s, LEAF);
                    else shadow = directional_shadow<-2>(shadow_light, s);
                    if (is_main || reuse_main) { main_shadow = shadow; have_main_shadow = true; }
                }
            } else {
                shadow = surface_local_shadow<-2>(light, s, pixel, depth, slot);
            }
            shadow *= contact_shadow_from_sample(cs, light, index);
#ifdef JAGE_TERRAIN_RELIEF
            if (is_main) shadow *= ground_shadow;
#endif
        }
        if (shadow <= 0.0) continue;
        float3 light_color = light.color_intensity.rgb * light.color_intensity.w * attenuation * shadow;
        if (is_main) light_color *= main_light_through(s.position);
        if (SIX_WAY) {
            float lm = six_way_sample(l, tx, ty, tz, pos_lm, neg_lm);
            color += light_color * lm * six_way_absorb(s.diffuse, s.albedo, lm, absorption);
        } else {
            color += shade_light(s, l, light_color);
            if (SCATTER) color += scattered_light(s, ty, tz, tx, leaf, l, light_color);
            else if (LEAF) color += leaf_light(s, leaf, l, light_color);
        }
    }
    if (SIX_WAY) {
        float avg_lm = (pos_lm.x + pos_lm.y + pos_lm.z + neg_lm.x + neg_lm.y + neg_lm.z) * (1.0 / 6.0);
        return color + six_way_absorb(s.diffuse, s.albedo, avg_lm, absorption) * (avg_lm * 4.0) * blend.rgb;
    }
    return color + (SCATTER ? ty : s.diffuse) * blend.rgb;
}

// the cluster's lights on the layers, shadowed; the main light through the fog layer (manual 38)
// source: own, manual 15 "Lighting model"
public float3 shade_clustered(Surface s, float2 pixel, float depth, uint layers) {
#if JAGE_SLOT_SEPARATE
    return shade_clustered_loop(false, false, false, false, float3(0, 0, 0), s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#else
    return shade_clustered_loop<false, false, false, false>(float3(0, 0, 0), s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#endif
}

// The same for a graph's surface, whose shadow_at may hold the main light's shadow (manual 21)
// source: own, manual 15 "Lighting model"
public float3 shade_clustered_kept(Surface s, float2 pixel, float depth, uint layers) {
#if JAGE_SLOT_SEPARATE
    return shade_clustered_loop(false, false, true, false, float3(0, 0, 0), s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#else
    return shade_clustered_loop<false, false, true, false>(float3(0, 0, 0), s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#endif
}

// The same lights through a thin surface as well, with the shadow each has already read (manual 21)
// source: own, manual 15 "Stochastic sampling"
public float3 shade_clustered_leaf(Surface s, float3 leaf, float2 pixel, float depth, uint layers) {
#if JAGE_SLOT_SEPARATE
    return shade_clustered_loop(false, true, true, false, leaf, s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#else
    return shade_clustered_loop<false, true, true, false>(leaf, s, pixel, depth, layers, float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), 0.0);
#endif
}

// The same for a surface whose normals scatter round its own, an impostor's texel (manual 15)
public float3 shade_clustered_scattered(Surface s, float3 diffuse, float3 specular, float3 scatter, float3 leaf, float2 pixel, float depth, uint layers) {  // source: own, manual 15 "Impostors"
#if JAGE_SLOT_SEPARATE
    return shade_clustered_loop(false, false, false, true, leaf, s, pixel, depth, layers, scatter, diffuse, specular, float3(0, 0, 0), float3(0, 0, 0), 0.0);
#else
    return shade_clustered_loop<false, false, false, true>(leaf, s, pixel, depth, layers, scatter, diffuse, specular, float3(0, 0, 0), float3(0, 0, 0), 0.0);
#endif
}

// Clustered direct lighting for six-way smoke: projects each light into the particle frame and blends the six baked lightmap channels.
// source: own, manual 15 "Particles"
public float3 shade_clustered_six_way(Surface s, float2 pixel, float depth, uint layers, float3 tx, float3 ty, float3 tz, float3 pos_lm, float3 neg_lm, float absorption) {
#if JAGE_SLOT_SEPARATE
    return shade_clustered_loop(true, false, false, false, float3(0, 0, 0), s, pixel, depth, layers, tx, ty, tz, pos_lm, neg_lm, absorption);
#else
    return shade_clustered_loop<true, false, false, false>(float3(0, 0, 0), s, pixel, depth, layers, tx, ty, tz, pos_lm, neg_lm, absorption);
#endif
}

// source: own, manual 15 "Scene clipmap"
public float3 indirect_colour(float3 diffuse) {
    return clipmap_bounce_on() ? min(diffuse, float3(0.9, 0.9, 0.9)) : diffuse;
}

// Six-direction SH ambient (each squared-cosine lobe integrates to 2/3 over its hemisphere) with per-lobe clipmap sky visibility.
// source: own, manual 15 "Particles"
public float3 global_illumination_six_way(Surface s, float3 tx, float3 ty, float3 tz, float3 pos_lm, float3 neg_lm, float absorption, float ambient_scale) {
    float3 bounce;
    float4 sky = clipmap_indirect<kBounceForm>(s.position, s.vertex_normal, s.normal, clipmap_bounce_on(), bounce);
    float3 sh = (sample_sh(tx) * clipmap_diffuse_visibility(sky, tx) * pos_lm.x
                 + sample_sh(-tx) * clipmap_diffuse_visibility(sky, -tx) * neg_lm.x
                 + sample_sh(ty) * clipmap_diffuse_visibility(sky, ty) * pos_lm.y
                 + sample_sh(-ty) * clipmap_diffuse_visibility(sky, -ty) * neg_lm.y
                 + sample_sh(tz) * clipmap_diffuse_visibility(sky, tz) * pos_lm.z
                 + sample_sh(-tz) * clipmap_diffuse_visibility(sky, -tz) * neg_lm.z) * (2.0 / 3.0);
    float avg_lm = (pos_lm.x + pos_lm.y + pos_lm.z + neg_lm.x + neg_lm.y + neg_lm.z) * (1.0 / 6.0);
    float3 diffuse = six_way_absorb(s.diffuse, s.albedo, avg_lm, absorption);
    float3 ao = s.screen_ao != 0u ? screen_diffuse_occlusion(s) : float3(s.occlusion, s.occlusion, s.occlusion);
    return (sh + bounce * (4.0 * avg_lm)) * ambient_scale * indirect_colour(diffuse) * ao;
}

// directional lights apply everywhere: they are stored in every cluster, so the loop above covers them

public static const float kProbeCoverage = 255.0 / 256.0;

// source: guy2026, own, manual 15 "Probe roughness"
public float roughness_to_mip(float perceptual_roughness) {
    return 6.0 * saturate(perceptual_roughness);
}

// The sine of the lowest height at which water reads the sky map at a roughness: its lobe, nine tenths of it, and one texel of the mip
// stand over the horizon, under which the map holds the planet's ground. source: own, manual 37 "The sky in the water"
public float lowest_mirrored_sky(float perceptual_roughness) {
    float mip = min(roughness_to_mip(perceptual_roughness), float(gCamera.env_mips - 1u));
    float texel = 3.545 * exp2(mip) * gCamera.env_mip[0].z / gCamera.env_mip[0].x;  // the root of the sphere's solid angle over the texels across
    return min(2.7 * perceptual_roughness * perceptual_roughness + texel, 0.25);
}

// The environment reflection: the padded octahedral chain, trilinear between mips
// source: own, manual 15 "Environment"
public float3 environment_reflection(float3 r, float perceptual_roughness) {
    float mip = min(roughness_to_mip(perceptual_roughness), float(gCamera.env_mips - 1u));
    float2 uv = octahedral_encode(r);
    float m0 = floor(mip);
    uint i0 = uint(m0), i1 = min(i0 + 1u, gCamera.env_mips - 1u);
    float4 so0 = gCamera.env_mip[i0], so1 = gCamera.env_mip[i1];
#if JAGE_SLOT_SEPARATE
    float3 c0 = gPassEnvReflection.SampleLevel(gPassEnvReflectionS, uv * so0.xy + so0.zw, 0.0).rgb;
    float3 c1 = gPassEnvReflection.SampleLevel(gPassEnvReflectionS, uv * so1.xy + so1.zw, 0.0).rgb;
    return lerp(c0, c1, mip - m0) * (gCamera.env_intensity * gPassEnvSH.Load(int3(7, 0, 0)).w);
#else
    float3 c0 = sample_bindless_level(gCamera.env_reflection, gCamera.env_sampler, uv * so0.xy + so0.zw, 0.0).rgb;
    float3 c1 = sample_bindless_level(gCamera.env_reflection, gCamera.env_sampler, uv * so1.xy + so1.zw, 0.0).rgb;
    return lerp(c0, c1, mip - m0) * (gCamera.env_intensity * bindless_load(gCamera.env_sh, int3(7, 0, 0)).w);  // the atlas holds the reflection raster's scale
#endif
}

// CameraData.probe_flags
static const uint kProbeBlending = 1u, kProbeBoxProjection = 2u, kProbeRotation = 4u, kProbePlanar = 8u;

// how far inside its box a point is, in blend distances, at most 1
// source: unity2026-probes, own, manual 15 "Reflection probes"
float box_weight(float3 x, float3 lo, float3 hi, float blend) {
    float nearest_face = min(x.x - lo.x, hi.x - x.x);
    nearest_face = min(nearest_face, min(x.y - lo.y, hi.y - x.y));
    nearest_face = min(nearest_face, min(x.z - lo.z, hi.z - x.z));
    return saturate(nearest_face / blend);
}
// a point in a rotated box's frame: turned by the inverse rotation q about the box centre
// source: own, manual 15 "Reflection probes"
float3 into_box_frame(float3 x, float3 lo, float3 hi, float4 q) {
    float3 centre = lo + (hi - lo) / 2.0;
    return rotate_by_quat(q, x - centre) + centre;
}
// the parallax-corrected lookup: from the capture point to where the ray leaves the box (Lagarde and Zanuttini 2012)
// source: lagarde2012, own, manual 15 "Reflection probes"
float3 project_on_box(float3 r, float3 x, float3 lo, float3 hi, float4 origin) {
    float3 lookup = r;
    if (origin.w > 0.0) {
        float first_exit = 3.402823466e38;
        [unroll] for (int axis = 0; axis < 3; ++axis) {
            float leaving = r[axis] > 0.0 ? hi[axis] : lo[axis];
            first_exit = min(first_exit, (leaving - x[axis]) / r[axis]);
        }
        float3 from_capture = x - origin.xyz;
        lookup = from_capture + r * first_exit;
    }
    return lookup;
}
// the same in a rotated box: r turned into its frame, projected, turned back by the conjugate
// source: lagarde2012, own, manual 15 "Reflection probes"
float3 project_on_rotated_box(float3 r, float3 x, float3 lo, float3 hi, float4 origin, float4 q) {
    float3 hit = project_on_box(rotate_by_quat(q, r), x, lo, hi, origin);
    float4 undo = float4(-q.xyz, q.w);
    return rotate_by_quat(undo, hit);
}
// the atlas colour between two chain levels at octahedral uv, bilinear and clamped at level 0
// source: own, manual 15 "Reflection probes"
float3 probe_texels(float2 uv, float4 level0, float4 level1, float t) {
#if JAGE_SLOT_SEPARATE
    float3 a = gPassProbeAtlas.SampleLevel(gPassProbeAtlasS, uv * level0.xy + level0.zw, 0.0).rgb;
    float3 b = gPassProbeAtlas.SampleLevel(gPassProbeAtlasS, uv * level1.xy + level1.zw, 0.0).rgb;
#else
    float3 a = sample_bindless_level(gCamera.probe_atlas, gCamera.env_sampler, uv * level0.xy + level0.zw, 0.0).rgb;
    float3 b = sample_bindless_level(gCamera.probe_atlas, gCamera.env_sampler, uv * level1.xy + level1.zw, 0.0).rgb;
#endif
    return lerp(a, b, t);
}
// a probe's share of what it covers: below 1 while its first content takes over from the sky (half the rest is the fraction of origin.w)
// source: unity2026-probes, own, manual 15 "Reflection probes"
float probe_share(float4 origin) { return 1.0 - 2.0 * frac(abs(origin.w)); }
// the level `mip` within the record's |origin.w| levels, its floor and the next level (at most 6)
// source: own, manual 15 "Reflection probes"
float probe_level(float mip, float4 origin, out uint lower, out uint upper) {
    float level = min(mip, floor(abs(origin.w)) - 1.0);
    float whole = floor(level);
    lower = uint(whole);
    upper = min(lower + 1u, 6u);
    return level - whole;
}

// source: unity2026-probes, own, manual 15 "Reflection probes"
float probe_weight(float3 position, ProbeData p) {
    return box_weight(position, p.box_min.xyz, p.box_max.xyz, p.box_max.w);
}
// source: own, manual 15 "Reflection probes"
float3 probe_rotated_point(float3 position, ProbeData p) {
    return into_box_frame(position, p.box_min.xyz, p.box_max.xyz, p.rotation);
}
// source: lagarde2012, own, manual 15 "Reflection probes"
float3 box_projected(float3 r, float3 position, ProbeData p) {
    return project_on_box(r, position, p.box_min.xyz, p.box_max.xyz, p.position);
}
// source: lagarde2012, own, manual 15 "Reflection probes"
float3 box_projected_rotated(float3 r, float3 position, ProbeData p) {
    return project_on_rotated_box(r, position, p.box_min.xyz, p.box_max.xyz, p.position, p.rotation);
}
// source: own, manual 15 "Reflection probes"
float3 sample_probe(ProbeData p, float3 dir, float mip) {
    uint lower, upper;
    float t = probe_level(mip, p.position, lower, upper);
    return p.box_min.w * probe_texels(octahedral_encode(dir), p.mip_scale_offset[lower], p.mip_scale_offset[upper], t);
}

// The pixel cluster's probe of the largest blend weight over `environment` (the water's reflection, manual 37), box projected as the frame
// source: own, manual 15 "Reflection probes"
public float3 nearest_probe_reflection(float3 environment, float3 r, float3 position, float perceptual_roughness, float2 pixel, float view_depth) {
    uint base = cluster_index(pixel, view_depth) * (kMaxProbesPerCluster + 1u);
    uint count = min(cluster_probe_at(base), kMaxProbesPerCluster);
    bool rotation = (gCamera.probe_flags & 4u) != 0u, box = (gCamera.probe_flags & 2u) != 0u;
    float best = 0.0;
    uint nearest = 0u;
    for (uint k = 0u; k < count; ++k) {
        uint index = cluster_probe_at(base + 1u + k);
        ProbeData q = probe_at(index);
        float weight = q.box_min.w < 0.0 ? 0.0 : probe_weight(rotation ? probe_rotated_point(position, q) : position, q);
        nearest = weight > best ? index : nearest;
        best = max(best, weight);
    }
    ProbeData p = probe_at(nearest);
    float3 local = rotation ? probe_rotated_point(position, p) : position;
    float3 dir = box ? (rotation ? box_projected_rotated(r, local, p) : box_projected(r, position, p)) : r;
    float3 probe = sample_probe(p, dir, roughness_to_mip(perceptual_roughness));
    return select(best > 0.0, lerp(environment, probe, best), environment);
}

// Reflections off: the ambient probe's constant band times the intensity, SHA.w = L0 - L6 and SHB.z = 3 L6
// source: own, manual 15 "Reflection probes"
public float3 glossy_environment_color() {
    float4 shar = gCamera.ambient_sh[0], shag = gCamera.ambient_sh[1], shab = gCamera.ambient_sh[2];
    float4 shbr = gCamera.ambient_sh[3], shbg = gCamera.ambient_sh[4], shbb = gCamera.ambient_sh[5];
    return float3(shar.w + shbr.z / 3.0, shag.w + shbg.z / 3.0, shab.w + shbb.z / 3.0) * gCamera.env_intensity;
}

#if JAGE_PROFILE_LOW || !defined(JAGE_GI_BOUNCE)
// the low and the slots profile run no gather, and it needs the cells' light
// source: own, manual 15 "Final gather"
public bool jage_gathered(float2 pixel, float view_depth, inout float3 value) { return false; }
// source: own, manual 15 "Final gather"
public void jage_surface_gi(inout Surface s, float2 pixel, float view_depth, inout float3 value) {}
#else
// source: own, manual 15 "Final gather"
public bool jage_gathered(float2 pixel, float view_depth, inout float3 value) {
    if (gCamera.gather.x == 0xffffffffu) return false;
    int2 at = clamp(int2(pixel), int2(0), int2(gCamera.viewport.xy) - 1);
    float4 gi = bindless_load(gCamera.gather.x, int3(at, 0));
    if (gi.a <= 0.0 || abs(gi.a * gCamera.viewport.w - view_depth) > contact_shadow_depth_tolerance(view_depth)) return false;
    value = gi.rgb;
    return true;
}

// source: khronos-data-format, own, manual 38 "The law of the lying snow"
public void jage_surface_gi(inout Surface s, float2 pixel, float view_depth, inout float3 value) {
    const bool gathered = s.contact_shadow != 0u && jage_gathered(pixel, view_depth, value);
#ifdef JAGE_SNOW
    // gathered along the prepass's normal: the snow's takes the share the sky's light gives it
    if (gathered && dot(s.snow_turn, s.snow_turn) > 0.0) {
        const float3 luma = float3(0.2126, 0.7152, 0.0722);
        value *= clamp(dot(sample_sh(s.normal), luma) / max(dot(sample_sh(normalize(s.normal - s.snow_turn)), luma), 1e-5), 0.5, 2.0);
    }
#endif
    if (gathered && s.screen_ao != 0u) s.screen_ao = 2u;
}
#endif

// source: own, manual 15 "Local ambient records"
public float3 indirect_irradiance(float3 p, float3 plane, float3 n, float3 sh, float4 vertex, out float4 sky, out float visibility, out float3 bounce, float2 pixel = float2(0.0), bool matched = false) {
#if defined(JAGE_SUN_READ) && !JAGE_PROFILE_LOW
    sky = float4(-1.0);
    if (gCamera.visibility.x != 0u && (matched || helper_lane())) sky = bindless_load(gCamera.visibility.x - 1u, int3(int2(pixel), 0));
    if (sky.x >= 0.0) bounce = float3(0.0);
    else
#endif
    sky = clipmap_indirect<kBounceForm>(p, plane, n, vertex.w == 0.0 && clipmap_bounce_on(), bounce);
    visibility = clipmap_diffuse_visibility(sky, n);
    sh *= visibility;
    if (kBounceForm) {
        if (vertex.w > 0.0) bounce = vertex.rgb;
        sh += bounce;
    }
    return sh;
}
// source: own, manual 15 "Local ambient records"
public float3 indirect_irradiance(float3 p, float3 plane, float3 n, float3 sh, float4 vertex, out float4 sky, out float visibility) {
    float3 bounce;
    return indirect_irradiance(p, plane, n, sh, vertex, sky, visibility, bounce);
}
// source: own, manual 15 "Local ambient records"
public float3 indirect_irradiance(float3 p, float3 n, float3 sh) {
    float4 sky;
    float visibility;
    return indirect_irradiance(p, n, n, sh, float4(0.0), sky, visibility);
}

// Single-scatter GGX integral, weights of F0 and F90.
// source: guy2026, own, manual 15 "Lighting model"
public float2 environment_dfg(float nv, float alpha) {
    float a = min(alpha, 1.0);
    float x = a / (nv + a);
    float y = 1.0 - x;
    float x2 = x * x;
    float loss = x2 * (1.585606 - 1.450458 * x) + a * a * (1.091105 + a * (1.211530 - 1.283386 * a) + 1.814859 * x2 * x2);
    float total = 1.0 - y * loss;
    float m = 1.0 - nv;
    float m2 = m * m;
    float spread = a * y * y;
    float edge = 1.017607 + x * (0.458973 * x - 0.521048) + 3.269095 * spread;
    float bias = m2 * (m2 * m * edge + 0.855115 * spread) / (1.0 + a * (2.833658 + 9.282711 * a + 10.384910 * x));
    return float2(total - bias, bias);
}

// `reflection` and `coat_reflection` under the screen's occlusion already (occluded_reflection)
// source: guy2026, own, manual 15 "Lighting model"
float3 indirect_lit<let Coat : bool>(Surface s, float3 irradiance, float3 reflection, float3 coat_reflection, bool coat) {
    float nv = saturate(abs(dot(s.normal, s.view)));
    float2 dfg = environment_dfg(nv, s.roughness);
    float3 diffuse_term = irradiance * indirect_colour(s.diffuse);
    float3 specular_term = reflection * (s.specular * dfg.x + s.grazing * dfg.y);
    if (s.screen_ao != 0u) diffuse_term *= screen_diffuse_occlusion(s);
    float3 sum = diffuse_term + specular_term;
    if (Coat && coat) {
        float w = s.clear_coat_mask;
        float2 coat_dfg = environment_dfg(nv, s.coat_roughness);
        float coat_weight = kDielectricF0 * coat_dfg.x + coat_dfg.y;
        float through_coat = 1.0 - (kDielectricF0 + 0.96 * grazing_edge(s.normal, s.view)) * w;
        sum = sum * through_coat + coat_reflection * coat_weight * w;
    }
    return s.screen_ao != 0u ? sum : sum * s.occlusion;
}

// the same with the probe loop whenever the frame blends probes
// source: unity2026-probes, own, manual 15 "Reflection probes"
public float3 glossy_environment_reflection(float3 r, float3 position, float perceptual_roughness, float2 pixel, float view_depth, uint probe, float sky_visibility) {
    float3 beside = float3(0.0);
    return glossy_environment_reflection_selected<true>(r, position, perceptual_roughness, pixel, view_depth, probe, float2(sky_visibility, 0.0), beside);
}

// Debug view 31 lights a neutral dielectric, which neither the trace nor a mirror answers for
#if JAGE_DEBUG_GROUP == 6
#define JAGE_TRACED_REFLECTIONS 0
#define JAGE_PLANAR_PROBES 0
#else
#define JAGE_TRACED_REFLECTIONS (!JAGE_BINDLESS_SLOTS && !JAGE_PROFILE_LOW && !defined(JAGE_PLAIN_LIGHTS))
#define JAGE_PLANAR_PROBES 1
#endif
#if JAGE_TRACED_REFLECTIONS
// The traced reflections at a surface (manual 15, "Traced reflections"), a transparent one from its own trace: their light and the share of the lobe it fills,
// from the texels around the pixel that hold this surface's depth and a trace; 0 where none does

// source: own, manual 15 "Traced reflections"
float4 traced_reflection(Surface s, float2 pixel, float view_depth) {
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    uint2 from = s.contact_shadow != 0u ? gCamera.reflections.xz : gCamera.reflections_glass.xy;
    if (gCamera.reflections.x == kNoReflections || from.x == kNoReflections) return sum;
    float2 q = floor(pixel) / float(gCamera.reflections.w);
    int2 last = (int2(gCamera.viewport.xy) - 1) / int(gCamera.reflections.w);
    // a full trace reads its own texel; at a silhouette that is another surface's, and a neighbour answers
    bool full = gCamera.reflections.w == 1u;
    uint taps = full ? 5u : 4u;
    float weight = 1e-7;
    for (uint k = 0u; k < taps; ++k) {
        int2 cross_at = k == 0u ? int2(0, 0) : k < 3u ? int2(int(k) * 2 - 3, 0) : int2(0, int(k) * 2 - 7);
        int3 at = int3(clamp(int2(q) + (full ? cross_at : int2(k & 1u, k >> 1u)), int2(0, 0), last), 0);
        float expected = view_depth;
        if (!full) {
            const float3 n = mul((float3x3)gCamera.view, s.geometric_normal);
            expected = plane_eye_depth(n, raster_ray(pixel), view_depth, raster_ray(float2(at.xy) * 2.0 + 0.5));
        }
        if (!(expected > 0.0) || abs(bindless_load(from.y, at).r * gCamera.viewport.w - expected) > contact_shadow_depth_tolerance(view_depth)) continue;
        float4 texel = bindless_load(from.x, at);
        if (texel.a <= 0.0) continue;
        float2 f = saturate(1.0 - abs(q - float2(at.xy))) + 1e-3;
        sum += texel * (f.x * f.y);
        weight += f.x * f.y;
        if (full && k == 0u) break;
    }
    return sum / weight;
}
#endif

// the base lobe's glossy reflection and the coat's from one body: the second pass runs only with a coat, without one `over` is the base's; `Coat` false compiles it out.
// The traced light fills the top lobe's share and has met what the screen's occlusion darkens, so only the rest stays under it.

// source: unity2026-probes, own, manual 15 "Reflection probes"
public void glossy_reflections<let Blending : bool, let Coat : bool>(Surface s, float3 irradiance, float3 r, float4 sky, float2 pixel, float view_depth, uint probe, bool coat, bool occluded, out float3 base, out float3 over) {
    base = float3(0.0, 0.0, 0.0);
#if JAGE_TRACED_REFLECTIONS
    float4 traced = traced_reflection(s, pixel, view_depth);
    if (occluded) traced.rgb *= s.occlusion;
#endif
    const uint lobes = Coat ? 1u + uint(coat) : 1u;
    uint k = 0u;
    do {
        float rough = Coat ? select(k == 0u, s.perceptual_roughness, s.coat_perceptual_roughness) : s.perceptual_roughness;
        float3 beside = irradiance * kBlockerReflectance;
        const float2 share = clipmap_reflection_visibility(sky, r, s.normal, rough);
        float3 g = glossy_environment_reflection_selected<Blending>(r, s.position, rough, pixel, view_depth, probe, share, beside);
        if (occluded) g = occluded_reflection(s, g, beside);
#if JAGE_TRACED_REFLECTIONS
        if (traced.a > 0.0 && (!Coat || k + 1u == lobes)) g = g * (1.0 - traced.a) + traced.rgb;
#endif
        if (k == 0u) base = g;
        over = g;
    } while (Coat && ++k < lobes);
}

// the uber path's indirect light: every term evaluated, then selected (manual 15, Metal's shader validation)
// source: own, manual 15 "Lighting model"
public float3 global_illumination(Surface s, uint flags, float2 pixel, float view_depth, uint probe) {
    // the sky's light through the scene clipmap: what the surface sees of the sky over its hemisphere and along its reflection
    float4 sky;
    float sky_diffuse;
    float3 cell_light;
    float3 irradiance = indirect_irradiance(s.position, s.vertex_normal, s.normal, sample_sh(ambient_normal(s)), float4(0.0), sky, sky_diffuse, cell_light, pixel, s.visibility_match);
    jage_surface_gi(s, pixel, view_depth, irradiance);
    irradiance = with_ambient(irradiance, s.ambient, cell_light);
    bool reflections = (flags & kFlagEnvironmentReflectionsOff) == 0u;
    bool coat = s.clear_coat_mask > 0.0;
    float3 r = reflect(-s.view, s.normal);
    float3 ambient = glossy_environment_color() * sky_diffuse;
    if (s.screen_ao != 0u) ambient = occluded_reflection(s, ambient, irradiance * kBlockerReflectance);
    float3 glossy, coat_glossy;
    glossy_reflections<true, true>(s, irradiance, r, sky, pixel, view_depth, probe, coat, s.screen_ao != 0u, glossy, coat_glossy);
    float3 physical = indirect_lit<true>(s, irradiance, reflections ? glossy : ambient, reflections ? coat_glossy : ambient, coat);
    float3 simple = s.screen_ao != 0u ? irradiance * indirect_colour(s.albedo) * screen_diffuse_occlusion(s) : irradiance * indirect_colour(s.albedo) * s.occlusion;
    return s.model == 1u ? simple : physical;
}

// Texture mip level from UV screen-space derivatives; negative when no texture is bound.
// source: vulkan-spec, own, manual 15 "Debug views"
public float texture_mip_level(uint tex, float2 uv_dx, float2 uv_dy) {
    if (tex == 0u) return -1.0;
    uint tw = 1u, th = 1u;
    bindless_size(tex, tw, th);
    float2 dx = uv_dx * float2(float(tw), float(th));
    float2 dy = uv_dy * float2(float(tw), float(th));
    return max(0.0, log2(max(max(length(dx), length(dy)), 1e-4)));
}

// source: own, manual 15 "Choosing a resident level"
public uint debug_lod(uint level, uint flags, float2 pixel) {
    if ((flags & 0x80000000u) == 0u) return max(level, (flags >> 16u) & 0xFu);
    return (flags >> ((uint(pixel.x + pixel.y) & 15u) < 4u ? 26u : 21u)) & 31u;
}

// source: own, manual 15 "Debug views"
public float3 lod_level_color(uint lod) {
    if (lod == 0u) return float3(0.08, 0.56, 0.16);
    if (lod == 1u) return float3(0.62, 0.56, 0.05);
    if (lod == 2u) return float3(0.84, 0.28, 0.04);
    if (lod == 3u) return float3(0.76, 0.06, 0.09);
    return float3(0.56, 0.09, 0.72);
}

// source: own, manual 15 "Debug views"
public float3 mip_level_color(float mip) {
    if (mip < 0.0) return float3(0.14, 0.16, 0.19);
    float t = clamp(mip, 0.0, 4.0);
    float3 c0 = float3(0.06, 0.34, 0.82);
    float3 c1 = float3(0.05, 0.62, 0.36);
    float3 c2 = float3(0.50, 0.68, 0.06);
    float3 c3 = float3(0.86, 0.36, 0.04);
    float3 c4 = float3(0.84, 0.06, 0.18);
    if (t < 1.0) return lerp(c0, c1, t);
    if (t < 2.0) return lerp(c1, c2, t - 1.0);
    if (t < 3.0) return lerp(c2, c3, t - 2.0);
    return lerp(c3, c4, t - 3.0);
}

// World-space texels per metre (x) and 16-texel UV checker modulation (y) for Texel Density view (39).
// source: own, manual 15 "Debug views"
public float2 texture_texel_density(uint tex, float2 uv, float2 uv_dx, float2 uv_dy, float3 pos_dx, float3 pos_dy) {
    if (tex == 0u) return float2(-1.0, 1.0);
    uint tw = 1u, th = 1u;
    bindless_size(tex, tw, th);
    float2 sz = float2(float(tw), float(th));
    float2 tdx = uv_dx * sz;
    float2 tdy = uv_dy * sz;
    float texel_area = abs(tdx.x * tdy.y - tdx.y * tdy.x);
    float world_area = length(cross(pos_dx, pos_dy));
    if (world_area <= 1e-12) return float2(-1.0, 1.0);
    float2 cell = floor(uv * sz / 16.0);
    float parity = frac((cell.x + cell.y) * 0.5);
    float checker = parity < 0.25 ? 1.0 : 0.84;
    return float2(sqrt(texel_area / world_area), checker);
}

// source: own, manual 15 "Debug views"
public float3 texel_density_color(float tpm) {
    if (tpm < 0.0) return float3(0.14, 0.16, 0.19);
    float t = clamp(log2(max(tpm, 1.0) / 64.0), 0.0, 4.0);
    float3 c0 = float3(0.84, 0.10, 0.14);
    float3 c1 = float3(0.88, 0.50, 0.06);
    float3 c2 = float3(0.08, 0.66, 0.24);
    float3 c3 = float3(0.06, 0.64, 0.78);
    float3 c4 = float3(0.14, 0.28, 0.88);
    if (t < 1.0) return lerp(c0, c1, t);
    if (t < 2.0) return lerp(c1, c2, t - 1.0);
    if (t < 3.0) return lerp(c2, c3, t - 2.0);
    return lerp(c3, c4, t - 3.0);
}

// source: own, manual 15 "Debug views"
static float3 shadow_cascade_color(uint level) {
    if (level == 0u) return float3(1.0, 0.3, 0.3);
    if (level == 1u) return float3(0.3, 1.0, 0.3);
    if (level == 2u) return float3(0.3, 0.3, 1.0);
    if (level == 3u) return float3(1.0, 1.0, 0.3);
    return float3(0.2, 0.2, 0.2);
}

// The first directional light's shadow level at a point, grey outside every level.
// source: own, manual 15 "Debug views"
public float3 shadow_level_color(float3 position) {
    for (uint i = 0; i < gCamera.light_count; ++i) {
        LightData light = light_record(i);
        if (light.direction_type.w > 0.5 || light.spot.w < 0.5) continue;
        return shadow_cascade_color(min(shadow_level_of((uint)light.spot.w - 1u, position), 4u));
    }
    return shadow_cascade_color(4u);
}

// Debug views split into compile-time groups (JAGE_DEBUG_GROUP 0..6, manual 15).
// source: own, manual 15 "Debug views"
public float4 debug_color(Surface s, float2 pixel, float view_depth, uint probe, uint lod_level = 0u, float mip_level = -1.0, uint layers = 0xFFFFFFFFu, float2 texel_density = float2(-1.0, 1.0)) {
    uint mode = gCamera.debug_view;
#if JAGE_DEBUG_GROUP == 0
    if (mode == 30u) return float4(s.albedo, 1.0);  // 30: unlit surface albedo
    if (mode == 32u) { float r = saturate(s.perceptual_roughness); return float4(r, r, r, 1.0); }  // 32: perceptual roughness
    if (mode == 33u) { float mt = saturate(s.metallic); return float4(mt, mt, mt, 1.0); }  // 33: metallic
    if (mode == 34u) {  // 34: LOD level
        float shade = 0.58 + 0.42 * saturate(dot(s.normal, normalize(float3(0.4, 0.85, 0.35))));
        return float4(lod_level_color(lod_level) * shade, 1.0);
    }
    if (mode == 35u) {  // 35: texture mip level
        float shade = 0.65 + 0.35 * saturate(dot(s.normal, normalize(float3(0.4, 0.85, 0.35))));
        return float4(mip_level_color(mip_level) * shade, 1.0);
    }
    if (mode == 39u) {  // 39: texel density
        float shade = 0.65 + 0.35 * saturate(dot(s.normal, normalize(float3(0.4, 0.85, 0.35))));
        return float4(texel_density_color(texel_density.x) * texel_density.y * shade, 1.0);
    }
    if (mode == 12u) return float4(hlod_cell_color(s.position) * 0.45, 1.0);  // 12: far-field cells, a source
    if (mode == 11u) {  // 11: the cluster's reflection probe count
        float n = (float)min(cluster_probe_at(cluster_index(pixel, view_depth) * (kMaxProbesPerCluster + 1)), 8u) / 8.0;
        return float4(n, n, 1.0 - n, 1.0);
    }
    if (mode == 9u) { float ao = s.screen_ao != 0u ? s.ao * s.occlusion : s.occlusion; return float4(ao, ao, ao, 1.0); }  // 9: ambient occlusion visibility
    if (mode == 13u) return float4((s.screen_ao != 0u ? s.bent_normal : s.normal) * 0.5 + 0.5, 1.0);  // 13: the bent normal
    if (mode == 14u) return float4(s.specular_ao, s.specular_ao, s.specular_ao, 1.0);  // 14: the specular occlusion
    if (mode == 2u) return float4(s.normal * 0.5 + 0.5, 1.0);  // 2: world normal
    if (mode == 4u) {  // 4: cluster light count
        uint cluster = cluster_index(pixel, view_depth);
        float n = (float)min(cluster_light_count(cluster * kClusterStride), 16u) / 16.0;
        return float4(n, 1.0 - n, 0.0, 1.0);
    }
#elif JAGE_DEBUG_GROUP == 1
    if (mode == 10u) return float4(glossy_environment_reflection(reflect(-s.view, s.normal), s.position, s.perceptual_roughness, pixel, view_depth, probe, 1.0), 1.0);  // 10: the glossy environment reflection
    if (mode == 15u || mode == 16u || mode == 45u) return clipmap_debug(mode, s.position, s.vertex_normal, s.normal);  // 15 and 16: the scene clipmap; 17 is an overlay pass
#elif JAGE_DEBUG_GROUP == 2
    if (mode == 22u) return sun_cache_debug(s, pixel);  // 22: the sun's levels, drawn, scrolled or kept, and their moving tiles
    if (mode == 20u) return local_shadow_debug(s, pixel, view_depth);  // 20: the local shadows' faces and what drew
    if (mode == 3u) {  // 3: the first directional light's shadow level, grey outside every level
        float shade = 0.68 + 0.32 * saturate(dot(s.normal, normalize(float3(0.4, 0.85, 0.35))));
        return float4(shadow_level_color(s.position) * shade, 1.0);
    }
#elif JAGE_DEBUG_GROUP == 3
    // 1: first shadowed light; 5..7: shadow probe; 8: the shadow terms of the first three lights as rgb
    float3 f = float3(1.0, 1.0, 1.0);
    uint limit = mode == 8u ? min(gCamera.light_count, 3u) : gCamera.light_count;
    [loop] for (uint i = 0u; i < limit; ++i) {
        LightData light = light_record(i);
        if (light.spot.w <= 0.0) continue;
        if (mode >= 5u && mode <= 7u) {
            float4 pr = shadow_probe(light, s.position, s.normal, view_depth);
            if (mode == 5u) return float4(pr.x, pr.x, pr.x, 1.0);
            if (mode == 6u) return float4(pr.y, pr.y, pr.y, 1.0);
            return float4(pr.z, pr.w, 0.0, 1.0);
        }
        float sh = surface_shadow(light, s);
        if (mode == 1u) return float4(sh, sh, sh, 1.0);
        if (i == 0u) f.x = sh;
        else if (i == 1u) f.y = sh;
        else f.z = sh;
    }
    if (mode == 8u) return float4(f, 1.0);
#elif JAGE_DEBUG_GROUP == 4
    if (mode == 21u) return contact_shadow_debug(s, pixel, view_depth);  // 21: screen-space contact shadows
    if (mode == 49u) {  // 49: who searches the sun's shadow in the forward pass: green takes the resolved value, red searches, blue neither
        const bool own = s.receive_shadows == 0u || (s.shadow_at.w > 1.5 && s.shadow_at.w < 2.5) || gCamera.main_light == 0u;
        return own ? float4(0.0, 0.0, 0.6, 1.0) : s.shadow_at.w > 2.5 ? float4(0.0, 0.6, 0.0, 1.0) : float4(1.0, 0.0, 0.0, 1.0);
    }
#elif JAGE_DEBUG_GROUP == 5
#if JAGE_SHADOW_PENUMBRA
    if (mode == 28u) {  // 28: variable shadow penumbra width (blue tight contact to red wide penumbra, black inactive)
        if (s.receive_shadows == 0u || gCamera.shadow_params.w < 0.5) return float4(0.0, 0.0, 0.0, 1.0);
        float max_radius = 0.0;
        for (uint i = 0; i < gCamera.light_count; ++i) {
            LightData light = light_record(i);
            if (light.spot.w < 0.5) continue;
            uint entry = (uint)light.spot.w - 1u;
            if (light.direction_type.w < 0.5) {
                if (light.position_range.w <= 0.5 || s.shadow_at.w < -0.5) continue;
                ShadowLevel at = shadow_level_at(entry, s.position);
                if (at.index >= at.count) continue;
                float3 l = -normalize(light.direction_type.xyz);
                float2 res = shadow_directional_penumbra(entry, at.count, at, s.position, s.geometric_normal, l, light.spot.y, light.position_range.w, gCamera.shadow_atlas, gCamera.shadow_params.x);
                max_radius = max(max_radius, res.y);
            } else {
                float3 to_light = light.position_range.xyz - s.position;
                float dist = max(length(to_light), 1e-4);
                if (dist > light.position_range.w) continue;
                if (light.direction_type.w < 1.5) {
                    float3 d = -to_light;
                    float3 a = abs(d);
                    uint face = (a.x >= a.y && a.x >= a.z) ? (d.x > 0.0 ? 0u : 1u) : (a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u));
                    entry += face;
                }
                ShadowData sd = shadow_record(entry);
                if (sd.params.w <= 0.5) continue;
                float side = float(gCamera.local_shadows.y);
                float3 moving = float3(0.0, 0.0, 0.0);
                if (sd.sphere.w > 0.5) {
                    uint code = uint(sd.sphere.w + 0.5) - 1u;
                    moving = float3(float2(float(code % 1024u), float(code / 1024u)) * 16.0 / side - sd.rect.xy, 1.0);
                }
                float2 res = shadow_punctual_penumbra(sd, light, s.position, s.geometric_normal, to_light / dist, gCamera.local_shadows.x, side, moving);
                max_radius = max(max_radius, res.y);
            }
        }
        if (max_radius <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);
        float r = saturate(max_radius);
        float3 heat = float3(saturate(r * 1.8 - 0.2), 1.0 - abs(r * 2.0 - 1.0), saturate(1.0 - r * 1.4));
        return float4(heat, 1.0);
    }
#endif
#elif JAGE_DEBUG_GROUP == 6
    if (mode == 31u) {  // 31: lighting only (neutral dielectric)
        Surface ls = s;
        init_brdf(ls, float3(0.5, 0.5, 0.5), 0.0, float3(0.04, 0.04, 0.04), 1.0 - s.perceptual_roughness, false);
        ls.occlusion = s.occlusion;
        ls.receive_shadows = s.receive_shadows;
        ls.contact_shadow = s.contact_shadow;
        ls.shadow_at = s.shadow_at;
        ls.screen_ao = s.screen_ao;
        ls.ao = s.ao;
        ls.bent_normal = s.bent_normal;
        ls.specular_ao = s.specular_ao;
        ls.over_surface = s.over_surface;
        float3 lit = shade_clustered(ls, pixel, view_depth, layers) + global_illumination(ls, 0u, pixel, view_depth, probe);
        return float4(lit * gCamera.position.w, 1.0);
    }
#endif
    return float4(1, 0, 1, 1);  // non-applicable surface/profile or unknown mode
}


// ---- The reduced lighting of the specialised Lit variants (manual 15) ----

// a light's direction from `position` and its distance and cone attenuation, 1 for a directional light
// source: guy2026, own, manual 15 "Local light shadows"
public float3 light_direction(LightData light, float3 position, out float attenuation, float cutoff = 0.0) { return light_direction_on(light, position, float3(0.0, 0.0, 0.0), true, attenuation, cutoff); }
// The same on a surface: unless light from `behind` counts there, 0 where it turns away, known before the cookie and the profile are read
// source: own, manual 15 "Local light shadows"
public float3 light_direction_on(LightData light, float3 position, float3 normal, bool behind, out float attenuation, float cutoff = 0.0) {
    float3 l;
    attenuation = 1.0;
    if (light.direction_type.w < 0.5) {
        l = -normalize(light.direction_type.xyz);
    } else {
        float3 to_light = light.position_range.xyz - position;
        l = to_light / max(length(to_light), 1e-4);
        float d2 = dot(to_light, to_light);
        attenuation = punctual_attenuation(light, l, d2);
        attenuation *= lamp_share(lamp_distance2(light.position_range.xyz), lamp_reach(d2, light.position_range.w), cutoff);
    }
    if (!behind && dot(normal, l) <= 0.0) attenuation = 0.0;
    if (attenuation > 0.0) attenuation *= light_function(light, l, position);  // 1 for a sun
    return l;
}

#ifdef JAGE_TERRAIN_RELIEF
// What the ground's own small heights leave of the main light at the pixel (manual 42)
static float ground_shadow = 1.0;
// source: own, manual 42 "Relief"
public void take_ground_shadow(float share) { ground_shadow = share; }
#endif
// The main light once per pixel, its shadow read where the surface faces it or a fill takes it; `Shadowed` false compiles the shadows out
// source: own, manual 15 "Lighting model"
public float3 shade_main_light<let KEPT : bool, let Shadowed : bool, let Kernel : int>(Surface s, float2 pixel, float view_depth, uint layers, bool shadows, out bool have_main_shadow, out float main_shadow) {
    return shade_main_light_through<KEPT, Shadowed, Kernel>(s, pixel, view_depth, layers, shadows, false, have_main_shadow, main_shadow);
}
// The same with `through`: the caller takes main_shadow for light from behind as well
// source: own, manual 15 "Frame"
public float3 shade_main_light_through<let KEPT : bool, let Shadowed : bool, let Kernel : int>(Surface s, float2 pixel, float view_depth, uint layers, bool shadows, bool through, out bool have_main_shadow, out float main_shadow) {
    have_main_shadow = false;
    main_shadow = 1.0;
    float3 color = float3(0.0, 0.0, 0.0);
    if (gCamera.main_light != 0u) {
        uint main_index = gCamera.main_light - 1u;
        LightData light = light_record(main_index);
        float3 l = -normalize(light.direction_type.xyz);
        bool on_layers = (asuint(light.spot.z) & layers) != 0u;
        bool lit = on_layers && dot(s.normal, l) > 0.0;
        if (Shadowed && shadows && (lit || (through && on_layers) || gCamera.shadow_last.w != 0u)) {
            if (KEPT) main_shadow = directional_shadow_kept<Kernel>(light, s, false);
            else main_shadow = directional_shadow<Kernel>(light, s);
            have_main_shadow = true;
        }
        if (lit) {
            float shadow = 1.0;
            if (Shadowed && shadows) {
                ContactShadowSample cs = load_contact_shadows(s, pixel, view_depth, false);
                shadow = main_shadow * contact_shadow_from_sample(cs, light, main_index);
#ifdef JAGE_TERRAIN_RELIEF
                shadow *= ground_shadow;
#endif
            }
            color = shade_light(s, l, light.color_intensity.rgb * light.color_intensity.w * shadow * main_light_through(s.position));
        }
    }
    return color;
}

// A directional light beside the main one that casts a shadow of its own
// source: own, manual 15 "Frame"
bool casts_as_second_sun(LightData light) { return light.direction_type.w < 0.5 && light.spot.w > 0.5 && !light_uses_main_shadow(light); }

// The cluster's other lights: directional fills with use_main_light_shadow reuse the main light's directional shadow.
// SECOND_SUNS leaves the suns with a shadow of their own out and says in w whether there is one; without it they shine unshadowed.

// source: own, manual 15 "Frame"
float4 shade_lights_beside_main<let SECOND_SUNS : bool, let Shadowed : bool, let Kernel : int>(Surface s, float2 pixel, float view_depth, uint layers, bool shadows, bool have_main_shadow, float main_shadow) {
    float3 color = float3(0.0, 0.0, 0.0);
    float second_sun = 0.0;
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
        float3 l = light_direction_on(light, s.position, s.normal, false, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        if (SECOND_SUNS && shadows && casts_as_second_sun(light)) { second_sun = 1.0; continue; }
        float shadow = 1.0;
        if (Shadowed && shadows) {
            if (light.direction_type.w > 0.5) shadow = surface_local_shadow<Kernel>(light, s, pixel, view_depth, slot);
            else if (light_uses_main_shadow(light)) shadow = have_main_shadow ? main_shadow : 1.0;
            shadow *= contact_shadow_from_sample(cs, light, index);
        }
        if (shadow <= 0.0) continue;
        color += shade_light(s, l, light.color_intensity.rgb * light.color_intensity.w * attenuation * shadow);
    }
    return float4(color + s.diffuse * blend.rgb, second_sun);
}
// source: own, manual 15 "Lighting model"
[ForceInline]
public float3 shade_additional_lights<let Shadowed : bool, let Kernel : int>(Surface s, float2 pixel, float view_depth, uint layers, bool shadows, bool have_main_shadow, float main_shadow) {
    return shade_lights_beside_main<false, Shadowed, Kernel>(s, pixel, view_depth, layers, shadows, have_main_shadow, main_shadow).rgb;
}

// The cluster's suns with a shadow of their own
// source: own, manual 15 "Frame"
float3 shade_second_suns(Surface s, float2 pixel, float view_depth, uint layers) {
    float3 color = float3(0.0, 0.0, 0.0);
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    ContactShadowSample cs = load_contact_shadows(s, pixel, view_depth, true);
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        if ((asuint(light.spot.z) & layers) == 0u || !casts_as_second_sun(light)) continue;
        float attenuation;
        float3 l = light_direction_on(light, s.position, s.normal, false, attenuation);
        if (attenuation <= 0.0) continue;
        float shadow = directional_shadow<-2>(light, s) * contact_shadow_from_sample(cs, light, index);
        if (shadow <= 0.0) continue;
        color += shade_light(s, l, light.color_intensity.rgb * light.color_intensity.w * attenuation * shadow);
    }
    return color;
}

// The light of shade_clustered with every sun's shadow searched outside the cluster's loop: the main light, the other lights, then the second suns where the list holds one (manual 15).
// source: own, manual 15 "Frame"
public float3 shade_suns_apart(Surface s, float2 pixel, float view_depth, uint layers) {
    bool shadows = s.receive_shadows != 0u;
    bool have_main_shadow;
    float main_shadow;
    float3 color = shade_main_light<false, true, -2>(s, pixel, view_depth, layers, shadows, have_main_shadow, main_shadow);
    float4 others = shade_lights_beside_main<true, true, -2>(s, pixel, view_depth, layers, shadows, have_main_shadow, main_shadow);
    color += others.rgb;
    if (others.w > 0.5) color += shade_second_suns(s, pixel, view_depth, layers);
    return color;
}

// JAGE's per-vertex additional lights: Lambert sum, unshadowed, from the cluster under the vertex's screen position
// source: own, manual 15 "Low-profile lit path"
public float3 vertex_lighting(float3 position, float3 normal, float4 clip, uint layers) {
    float2 ndc = clip.xy / max(abs(clip.w), 1e-5);
    float2 pixel = float2((ndc.x * 0.5 + 0.5) * gCamera.viewport.x, (0.5 - ndc.y * 0.5) * gCamera.viewport.y);
    float view_depth = -mul(gCamera.view, float4(position, 1.0)).z;
    float3 color = float3(0.0, 0.0, 0.0);
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, view_depth);
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        if ((asuint(light.spot.z) & layers) == 0u) continue;
        float attenuation;
        float3 l = light_direction(light, position, attenuation, blend.w);
        color += light.color_intensity.rgb * light.color_intensity.w * attenuation * saturate(dot(normal, l));
    }
    return color + blend.rgb;
}

// a planar probe's picture along a direction leaving its surface: where it is read, how much of it holds
// source: own, manual 15 "Planar reflection probes"
public float planar_lookup(float3 r, float4 row_u, float4 row_v, float4 row_w, float mip, out float2 uv) {
    float w = dot(r, row_w.xyz);
    uv = float2(dot(r, row_u.xyz), dot(r, row_v.xyz)) / max(w, 1e-4);
    float2 edge = min(uv, 1.0 - uv);
    return saturate(min(edge.x, edge.y) * 32.0) * saturate(4.0 - mip) * saturate(w * 1e4) * float((gCamera.probe_flags / kProbePlanar) & 1u);
}
// sample_probe on a record read in place by its index, its level table indexed without a copy
// source: own, manual 15 "Reflection probes"
float3 sample_probe_at(ProbeRef index, float3 dir, float mip) {
    uint lower, upper;
    float t = probe_level(mip, probe_of(index).position, lower, upper);
    return probe_of(index).box_min.w * probe_texels(octahedral_encode(dir), probe_of(index).mip_scale_offset[lower], probe_of(index).mip_scale_offset[upper], t);
}
// the frame's rules for one record read in place: the point its box is evaluated at, the lookup direction there
// source: own, manual 15 "Reflection probes"
float3 probe_eval_point_at(ProbeRef index, float3 position) {
    float3 x = position;
    if (((gCamera.probe_flags & kProbeRotation) | (asuint(probe_of(index).box_min.w) >> 31u)) != 0u) x = into_box_frame(position, probe_of(index).box_min.xyz, probe_of(index).box_max.xyz, probe_of(index).rotation);
    return x;
}
// source: own, manual 15 "Reflection probes"
float3 probe_lookup_at(ProbeRef index, float3 r, float3 x) {
    float3 dir = r;
    if ((gCamera.probe_flags & kProbeBoxProjection) != 0u) {
        if ((gCamera.probe_flags & kProbeRotation) != 0u) dir = project_on_rotated_box(r, x, probe_of(index).box_min.xyz, probe_of(index).box_max.xyz, probe_of(index).position, probe_of(index).rotation);
        else dir = project_on_box(r, x, probe_of(index).box_min.xyz, probe_of(index).box_max.xyz, probe_of(index).position);
    }
    return dir;
}

// source: own, manual 37 "Reflection per tier"
public float3 water_probe_reflection(float3 sky, float3 r, float3 position, float roughness, float2 pixel, float view_depth) {
    if ((gCamera.probe_flags & kProbeBlending) == 0u || gCamera.probe_count < 2u)
        return nearest_probe_reflection(sky, r, position, roughness, pixel, view_depth);
    float mip = roughness_to_mip(roughness);
    uint list = cluster_index(pixel, view_depth) * (kMaxProbesPerCluster + 1u);
    uint count = min(cluster_probe_at(list), kMaxProbesPerCluster);
    float3 reflection = float3(0.0);
    float covered = 0.0;
    uint boxes = 0u, lone_index = 0u;
    float4 lone = float4(0.0);
    for (uint k = 0u; k < count && (covered < kProbeCoverage || (boxes == 1u && covered < 1.0)); ++k) {
        uint id = cluster_probe_at(list + 1u + k);
        ProbeRef index = probe_ref(id);
        float3 x = probe_eval_point_at(index, position);
        float depth = box_weight(x, probe_of(index).box_min.xyz, probe_of(index).box_max.xyz, probe_of(index).box_max.w);
        float w = min(depth * probe_share(probe_of(index).position), 1.0 - covered);
        if (probe_of(index).box_min.w < 0.0 || !(depth > 0.0)) continue;
        ++boxes;
        // Above the cutoff only the presence of a second box matters for the outer fade.
        if (covered >= kProbeCoverage) break;
        lone_index = id;
        lone.a = depth;
        if (w > 0.0) {
            lone.rgb = sample_probe_at(index, probe_lookup_at(index, r, x), mip);
            reflection += lone.rgb * w;
        }
        covered += w;
    }
    if (boxes == 1u) {
        // A lone box keeps its depth even on the first frame of a capture fade.
        if (covered == 0.0) {
            ProbeRef index = probe_ref(lone_index);
            lone.rgb = sample_probe_at(index, probe_lookup_at(index, r, probe_eval_point_at(index, position)), mip);
        }
        return lerp(sky, lone.rgb, lone.a);
    }
    if (covered < kProbeCoverage) reflection += sky * (1.0 - covered);
    return reflection;
}

// the glossy reflection along r: the cluster's probes up to kProbeCoverage, else the renderer's probe (index plus one) unweighted; the rest from the environment
// through `share.x` and from `beside`, the light round the point, through `share.y`; `Blending` false compiles the probe loop out

// source: unity2026-probes, own, manual 15 "Reflection probes"
public float3 glossy_environment_reflection_selected<let Blending : bool>(float3 r, float3 position, float perceptual_roughness, float2 pixel, float view_depth, uint probe, float2 share, inout float3 beside) {
    float mip = roughness_to_mip(perceptual_roughness);
    float3 reflection = float3(0.0, 0.0, 0.0);
    float covered = 0.0;
    if (Blending && (gCamera.probe_flags & kProbeBlending) != 0u) {
        uint list = cluster_index(pixel, view_depth) * (kMaxProbesPerCluster + 1u);
        uint count = min(cluster_probe_at(list), kMaxProbesPerCluster);
        for (uint k = 0u; k < count && covered < kProbeCoverage; ++k) {
            ProbeRef index = probe_ref(cluster_probe_at(list + 1u + k));
            float3 x = probe_eval_point_at(index, position);
            float w = min(box_weight(x, probe_of(index).box_min.xyz, probe_of(index).box_max.xyz, probe_of(index).box_max.w) * probe_share(probe_of(index).position), 1.0 - covered);
#if JAGE_PLANAR_PROBES
            float2 uv;
#if defined(JAGE_PLAIN_LIGHTS)
            if (probe_of(index).box_min.w < 0.0) w = 0.0;  // the frames until the form with planar probes is made
#else
            if (probe_of(index).box_min.w < 0.0) w *= planar_lookup(r, probe_of(index).mip_scale_offset[4], probe_of(index).mip_scale_offset[5], probe_of(index).mip_scale_offset[6], mip, uv);
            else
#endif
            uv = octahedral_encode(probe_lookup_at(index, r, x));
            if (w > 0.0) {
                uint lower, upper;
                float t = probe_level(mip, probe_of(index).position, lower, upper);
                reflection += probe_texels(uv, probe_of(index).mip_scale_offset[lower], probe_of(index).mip_scale_offset[upper], t) * (w * abs(probe_of(index).box_min.w));
            }
#else
            if (probe_of(index).box_min.w < 0.0) w = 0.0;
            if (w > 0.0) reflection += sample_probe_at(index, probe_lookup_at(index, r, x), mip) * w;
#endif
            covered += w;
        }
    } else if (probe != 0u && probe <= gCamera.probe_count) {
        ProbeRef index = probe_ref(probe_inside(probe - 1u));
        covered = probe_share(probe_of(index).position);
        reflection = sample_probe_at(index, probe_lookup_at(index, r, probe_eval_point_at(index, position)), mip) * covered;
    }
    const float rest = 1.0 - covered;
    const float3 around = beside * rest;
    beside = reflection + around;  // the light of what stands near: the probes' where they cover the point
    if (covered < kProbeCoverage) reflection += environment_reflection(r, perceptual_roughness) * (share.x * rest);
    return reflection + around * share.y;
}

// the specialised variants' indirect light: `baked` the SH term they chose, the reflection only where they carry it
// source: own, manual 15 "Low-profile lit path"
public float3 global_illumination_reduced<let Reflections : bool, let ClearCoat : bool, let Blending : bool>(Surface s, uint flags, float2 pixel, float view_depth, uint probe, float3 baked, float4 from_vertex = float4(0.0)) {
    float4 sky;
    float sky_diffuse;
    float3 cell_light;
    baked = indirect_irradiance(s.position, s.vertex_normal, s.normal, baked, from_vertex, sky, sky_diffuse, cell_light, pixel, s.visibility_match);
    jage_surface_gi(s, pixel, view_depth, baked);
    baked = with_ambient(baked, s.ambient, cell_light);
    float3 result = s.screen_ao != 0u ? baked * indirect_colour(s.albedo) * screen_diffuse_occlusion(s) : baked * indirect_colour(s.albedo) * s.occlusion;
    if (s.model != 1u) {
        bool coat = ClearCoat && s.clear_coat_mask > 0.0;
        float3 reflection, coat_reflection;
        if (Reflections && (flags & kFlagEnvironmentReflectionsOff) == 0u) {
            float3 r = reflect(-s.view, s.normal);
            glossy_reflections<Blending, ClearCoat>(s, baked, r, sky, pixel, view_depth, probe, coat, s.screen_ao != 0u, reflection, coat_reflection);
        } else {
            reflection = glossy_environment_color() * sky_diffuse;
            if (s.screen_ao != 0u) reflection = occluded_reflection(s, reflection, baked * kBlockerReflectance);
            coat_reflection = reflection;
        }
        result = indirect_lit<ClearCoat>(s, baked, reflection, coat_reflection, coat);
    }
    return result;
}

// The mean of the translucency lobe over the normals behind a filtered one: the mean of its cosine is that of their mean, whose length is the coherence,
// and its square has their spread on top.
float leaf_pass(float3 view, float3 l, float3 normal, float distortion, float scattering, float coherence) {  // source: own, manual 15 "Impostors"
    if (coherence >= 1.0) return pow(saturate(dot(view, -(l + normal * distortion))), scattering);
    float mean = dot(view, -(l + normal * (distortion * coherence)));
    float spread = max(scattering - 1.0, 0.0) * distortion * distortion * (1.0 - coherence * coherence) / 3.0;
    return pow(max(mean * abs(mean) + spread, 0.0), 0.5 * scattering);
}

// Shared thin-surface translucency (manual 15; manual 21); coherence: the length of a filtered normal, 1 for one normal.
// source: barrebrisebois2011, own, manual 15 "Impostors"
public float3 shade_translucency<let Shadowed : bool, let MainOnly : bool>(float3 positionWS, float3 normalWS, float3 view, float3 baked, float2 pixel, float view_depth, uint layers, bool shadows,
                                 float distortion, float scattering, float direct, float ambient, float shadow_strength,
                                 float coherence, bool have_main_shadow, float main_shadow) {
    float3 sum = float3(0.0, 0.0, 0.0);
    if (MainOnly) {
        if (gCamera.main_light != 0u) {
            uint index = gCamera.main_light - 1u;
            LightData light = light_record(index);
            if ((asuint(light.spot.z) & layers) != 0u) {
                float shadow = 1.0;
                if (Shadowed && shadows) shadow = have_main_shadow ? main_shadow : shadow_factor(light, positionWS, normalWS, view_depth);
                float attenuation;
                float3 l = light_direction(light, positionWS, attenuation);
                float3 color = light.color_intensity.rgb * light.color_intensity.w * attenuation * main_light_through(positionWS);
                float pass = leaf_pass(view, l, normalWS, distortion, scattering, coherence);
                sum += lerp(color, color * shadow, shadow_strength) * (pass * direct + baked * ambient);
            }
        }
        return sum;
    }
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, view_depth);
    bool have_ms = have_main_shadow;
    float ms = main_shadow;
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        LightData light = light_record(index);
        if ((asuint(light.spot.z) & layers) == 0u) continue;
        bool is_main = index + 1u == gCamera.main_light;
        float attenuation;
        float3 l = light_direction(light, positionWS, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        float shadow = 1.0;
        if (Shadowed && shadows) {
            if (light.direction_type.w < 0.5) {
                bool reuse_main = !is_main && light_uses_main_shadow(light);
                if (is_main || reuse_main) {
                    if (have_ms) {
                        shadow = ms;
                    } else if (is_main || gCamera.main_light != 0u) {
                        LightData shadow_light = reuse_main ? light_record(gCamera.main_light - 1u) : light;
                        shadow = shadow_factor(shadow_light, positionWS, normalWS, view_depth);
                        ms = shadow;
                        have_ms = true;
                    }
                }
            } else {
                shadow = shadow_punctual<-1>(light, positionWS, normalWS);
            }
        }
        float3 color = light.color_intensity.rgb * light.color_intensity.w * attenuation;
        if (is_main) color *= main_light_through(positionWS);
        float pass = leaf_pass(view, l, normalWS, distortion, scattering, coherence);
        sum += lerp(color, color * shadow, shadow_strength) * (pass * direct + baked * ambient);
    }
    return sum;
}
