// What every water program shades with (water.slang, water_fall.slang): a text both include after their imports and water_common.slang
#ifndef JAGE_WATER_DEBUG
#define JAGE_WATER_DEBUG 0
#endif

// a light's glint on the water rises with Schlick's Fresnel over L.H from the water's F0 of 0.02, the BRDF's fixed specular colour
// source: devries2026, own, manual 37 "The water material"
float water_glint_fresnel(Surface sf, float3 l) {
    float x = 1.0 - saturate(dot(l, normalize(l + sf.view)));
    return (0.02 + 0.98 * (x * x) * (x * x) * x) / 0.02;
}

// The additional lights of the pixel's cluster: each light's glint (returned) and in `irradiance` the light it brings, which the body, scatter and foam take
// source: own, manual 37 "The water material"
float3 additional_lights(Surface sf, float2 pixel, float view_depth, float main_shadow, out float3 irradiance) {
    float3 glint = float3(0.0, 0.0, 0.0);
    irradiance = float3(0.0, 0.0, 0.0);
    uint base = cluster_index(pixel, view_depth) * kClusterStride;
    uint count = cluster_light_count(base);
    float4 blend = cluster_blend(base, pixel, view_depth);
    for (uint i = 0u; i < count; ++i) {
        uint index = cluster_light_at(base + 1u + i);
        if (index + 1u == gCamera.main_light) continue;
        LightData light = light_record(index);
        // every layer, as the main light's call below: a light whose mask is empty lights nothing
        if (asuint(light.spot.z) == 0u) continue;
        float attenuation;
        float3 l = light_direction_on(light, sf.position, sf.normal, false, attenuation, blend.w);
        if (attenuation <= 0.0) continue;
        bool uses_main = light_uses_main_shadow(light);
        float shadow = 1.0;
        if (sf.receive_shadows != 0u) {
            if (light.direction_type.w > 0.5) shadow = shadow_punctual<1>(light, sf.position, sf.normal);
            else if (uses_main) shadow = main_shadow;
        }
        float irr_shadow = (uses_main && gWater.water_surface.z <= 1.5) ? 1.0 : shadow;
        if (shadow <= 0.0 && irr_shadow <= 0.0) continue;
        float3 base_c = light.color_intensity.rgb * light.color_intensity.w * attenuation;
        if (shadow > 0.0) glint += shade_light(sf, l, base_c * shadow) * water_glint_fresnel(sf, l);
        irradiance += base_c * irr_shadow * saturate(dot(sf.normal, l));
    }
    irradiance += blend.rgb;
    return glint;
}

// the camera textures at a pixel: linear view depth (far without a copy) and the opaque colour
// source: own, manual 37 "The water material"
float scene_depth_at(float2 uv) { return gPush.depth != 0xFFFFFFFFu ? sample_bindless_level(gPush.depth, gWater.scene_samplers.x, uv, 0.0).r : gCamera.viewport.w; }
// source: own, manual 37 "The water material"
float3 scene_color_at(float2 uv) { return gPush.opaque != 0xFFFFFFFFu ? sample_bindless_level(gPush.opaque, gWater.scene_samplers.y, uv, 0.0).rgb : float3(0.0, 0.0, 0.0); }

// source: own, manual 37 "The water material"
float front_at(float2 uv) { return gWater.water_targets.x != 0u ? sample_bindless_level(gWater.water_targets.x, gWater.water_targets.y, uv, 0.0).r : 1e30; }

// the camera's ray through a pixel at unit view depth
// Inverse projection (source: own, manual 37 "The water material")
float3 view_ray(float2 pixel) {
    float2 ndc = float2(pixel.x / gCamera.viewport.x * 2.0 - 1.0, 1.0 - pixel.y / gCamera.viewport.y * 2.0);
    float3 right = normalize(gCamera.view[0].xyz), up = normalize(gCamera.view[1].xyz), back = normalize(gCamera.view[2].xyz);
    return right * ((ndc.x + gCamera.projection[0][2]) / gCamera.projection[0][0]) + up * ((ndc.y + gCamera.projection[1][2]) / gCamera.projection[1][1]) - back;
}

#if JAGE_WATER_DEBUG
// The Scene view's draw modes on water, a solid surface there; every other debug view keeps the lit picture.
// source: own, manual 15 "Debug views"
bool water_view_color(float3 normal, float3 position, float3 base, float roughness, float3 light, out float3 color) {
    float shade = 0.65 + 0.35 * saturate(dot(normal, normalize(float3(0.4, 0.85, 0.35))));
    switch (gCamera.debug_view) {
        case 2u: case 13u: color = normal * 0.5 + 0.5; return true;
        case 3u: color = shadow_level_color(position) * shade; return true;
        case 9u: color = float3(1.0, 1.0, 1.0); return true;
        case 30u: color = base; return true;
        case 31u: color = light * 0.5; return true;
        case 32u: color = float3(roughness, roughness, roughness); return true;
        case 33u: color = float3(0.0, 0.0, 0.0); return true;
        case 34u: color = lod_level_color(0u) * shade; return true;
        case 35u: color = mip_level_color(-1.0) * shade; return true;
        case 39u: color = texel_density_color(-1.0) * shade; return true;
        default: color = float3(0.0, 0.0, 0.0); return false;
    }
}
#endif
