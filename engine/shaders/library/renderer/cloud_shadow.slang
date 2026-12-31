// The clouds' shadow map as the lit shaders, the light shafts and the rain read it (manual 38); no globals here.
module cloud_shadow;
import bindless;

// the slot form has no unit left for the map beside the terrain's textures (manual 07, "Texture slots") and carries no read of one
public static const float kCloudLightShare = 0.6;  // the light's share of the clouds' extinction: the droplets' forward peak keeps light in the beam

// the share of the light a depth of cloud lets through, with the march's octaves
// source: wrenninge2013, own, manual 38 "Cloud shadows"
public float cloud_light_share(float tau) { return (exp(-tau) + 0.5 * exp(-0.5 * tau) + 0.25 * exp(-0.25 * tau)) * (1.0 / 1.75); }

#if !JAGE_BINDLESS_SLOTS
// the clouds' whole optical depth over p (y absolute) as their light takes it: `at` the map's centre and warp, `sun` its light, `shell` the lowest base and
// highest top, with w above 0 (land, two layers) the map holding the lower layer's height and half thickness (g, a), the second's depth (b) at the height w; source: own, manual 38 "Cloud shadows"
public float cloud_optical_depth(uint map, uint map_sampler, float4 at, float3 sun, float4 shell, float3 p) {
    float2 d = p.xz + sun.xz / max(sun.y, 0.05) * (shell.x - p.y) - at.xy;
    float2 w = clamp(sign(d) * (sqrt(abs(d) + at.z * at.z) - at.z) * at.w, -1.0, 1.0);
    float4 m = sample_bindless_level(map, map_sampler, w * 0.5 + 0.5, 0.0);
    if (shell.w <= 0.0) return m.r;
    return m.r * saturate((m.g + m.a - p.y) / max(2.0 * m.a, 1.0)) + m.b * saturate((shell.w + 250.0 - p.y) / 500.0);
}
// the share of the light the clouds let through to p, a point among them shadowed by those over it: `shell` the lowest base and highest top
// source: own, manual 38 "Cloud shadows"
public float cloud_transmission(uint map, uint map_sampler, float4 at, float3 sun, float4 shell, float3 p) {
    float tau = cloud_optical_depth(map, map_sampler, at, sun, shell, p);
    if (shell.w <= 0.0) tau *= saturate((shell.y - p.y) / max(shell.y - shell.x, 1.0));
    return cloud_light_share(tau);
}
#endif
