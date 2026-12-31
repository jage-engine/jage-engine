// The view inside the water (manual 37, "Under water"): the medium the camera block carries, its light, its fog along a ray.
module water_under;
import common;
import lighting;
import bindless;

// CameraData::water_medium.w: the lens out of the water (0, the block's rows unset), at the surface, under it, in a dry volume below the sea
public static const float kLensAtSurface = 1.0, kLensUnder = 2.0, kLensDry = 3.0;

// source: own, manual 37 "Underwater"
public float lens_state() { return gCamera.water_medium.w; }
// metres of water over a point, by the plane the surface has at the camera
// source: own, manual 37 "Underwater"
public float water_over(float3 p) { return gCamera.water_glow.w + dot(gCamera.water_tilt.xy, p.xz - gCamera.position.xz) - p.y; }
// the ray (at unit view depth) enters the picture in water, where no water surface tells it
// source: own, manual 37 "Underwater"
public bool lens_wet(float3 ray) {
    float s = lens_state();
    if (s < 0.5 || s > 2.5) return false;
    return s > 1.5 || water_over(gCamera.position.xyz + ray * gCamera.viewport.z) > 0.0;
}
// The drawn surface's height over a point of the near plane, from the lens map (a side of kMapTexels); no water there is far below
static const float kMapTop = 40.0, kMapTexels = 32.0;
// source: own, manual 37 "Underwater"
float drawn_over(float3 p, uint map, uint point_sampler) {
    float2 at = ((p.xz - gCamera.position.xz) / gCamera.water_tilt.w * 0.5 + 0.5) * kMapTexels - 0.5;
    float2 cell = floor(at), part = at - cell;
    float4 d;
    [unroll] for (int k = 0; k < 4; ++k) d[k] = sample_bindless_level(map, point_sampler, (cell + float2(float(k & 1), float(k >> 1)) + 0.5) / kMapTexels, 0.0).r;
    if (max(max(d.x, d.y), max(d.z, d.w)) > 1e29) return -1e30;
    return gCamera.position.y + kMapTop - lerp(lerp(d.x, d.y, part.x), lerp(d.z, d.w, part.x), part.y);
}
// the same with the pixel's front depth (below 0: that surface is seen from below), else by the lens map
// source: own, manual 37 "Underwater"
public bool lens_wet(float3 ray, float front, uint point_sampler) {
    float s = lens_state();
    if (s > 0.5 && s < 1.5) {
        if (abs(front) < 1e29) return front < 0.0;
        uint map = uint(gCamera.water_tilt.z + 0.5);
        float3 p = gCamera.position.xyz + ray * gCamera.viewport.z;
        if (map != 0u) return drawn_over(p, map, point_sampler) > p.y;
    }
    return lens_wet(ray);
}

public struct WaterSun { public float3 direction; public float3 color; };
// source: own, manual 37 "Underwater"
public WaterSun water_sun() {
    WaterSun s;
    s.direction = float3(0.0, 1.0, 0.0);
    s.color = float3(0.0, 0.0, 0.0);
    if (gCamera.main_light != 0u) {
        LightData light = light_record(gCamera.main_light - 1u);
        s.direction = -normalize(light.direction_type.xyz);
        s.color = light.color_intensity.rgb * light.color_intensity.w * main_light_through(gCamera.position.xyz) * saturate(s.direction.y * 8.0);
    }
    return s;
}
// the sun's part of what the water scatters towards the eye along `dir`: the body's and a glow around the sun
// source: own, manual 37 "Underwater"
public float3 water_sun_glow(WaterSun sun, float3 dir) {
    float towards = saturate(dot(sun.direction, dir) * 0.5 + 0.5);
    towards *= towards;
    return sun.color * (gCamera.water_glow.rgb * (0.5 * saturate(sun.direction.y)) + gCamera.water_scatter.rgb * ((0.35 + 1.0 * towards * towards) * (0.85 + 0.4 * dir.y)));
}
// the sky's part, brighter towards the surface
// source: own, manual 37 "Underwater"
public float3 water_sky_glow(float3 dir) { return sample_sh(float3(0.0, 1.0, 0.0)) * (gCamera.water_glow.rgb + gCamera.water_scatter.rgb * 1.4) * (0.9 + 0.6 * dir.y); }

// `t` metres of water along `dir` from `start`: what of the far end comes through, and the share of `glow` it adds, dimmer with the depth
public struct WaterPath { public float3 through; public float3 share; };
// source: pharr2023-transmittance, own, manual 37 "Underwater"
public WaterPath water_path(float3 start, float3 dir, float t) {
    float3 a = gCamera.water_medium.rgb, loss = a * gCamera.water_scatter.w;
    float3 s = a - loss * dir.y;
    WaterPath p;
    p.through = exp(-a * t);
    p.share = exp(-loss * max(water_over(start), 0.0)) * a / s * (1.0 - exp(-s * t));
    return p;
}
// the light a point under water still gets
// source: pharr2023-transmittance, own, manual 37 "Underwater"
public float3 water_light_at(float3 p) { return exp(-gCamera.water_medium.rgb * gCamera.water_scatter.w * max(water_over(p), 0.0)); }

// The fog of a surface: a blended one (JAGE_BLENDED; in the low profile by the material's `flags`) takes the water's where the camera's ray to it
// starts in water, else the air's and the mist; an opaque one gets both with their own draws. `additive` fades to black
public float3 mix_medium(float3 color, float view_depth, float3 world_position, float fog_max, bool additive, uint flags) {
    // source: own, manual 37 "Underwater"
#if defined(JAGE_BLENDED) || JAGE_PROFILE_LOW
    if (lens_state() > 0.5 && (flags & kFlagTransparent) != 0u) {
        float3 d = world_position - gCamera.position.xyz;
        if (lens_wet(d / max(view_depth, 1e-4))) {
            float t = length(d);
            float3 dir = d / max(t, 1e-4);
            WaterPath p = water_path(gCamera.position.xyz, dir, t);
            float3 shown = color * p.through;
            return additive ? shown : shown + (water_sky_glow(dir) + water_sun_glow(water_sun(), dir)) * p.share * gCamera.position.w;
        }
    }
#endif
    float3 shown = additive ? mix_fog_additive(color, view_depth, world_position, fog_max) : mix_fog(color, view_depth, world_position, fog_max);
#ifdef JAGE_BLENDED
    shown = through_mist(shown, world_position, additive);
#endif
    return shown;
}
