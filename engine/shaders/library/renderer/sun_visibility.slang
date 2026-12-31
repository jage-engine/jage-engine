// source: own, manual 15 "Sun visibility"
// The shadows and sky of each receiver the prepass drew, resolved once before the forward pass (manual 15).
import bindless;
import common;
import lighting;
import scene_clipmap_lookup;
import post_common;
#include "bindless_ops.slang"
#include "records_ops.slang"

struct SunVisibilityPush { uint depth, plane, normal, pad; };
ConstantBuffer<SunVisibilityPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

#if !JAGE_PROFILE_LOW
// The prepass's point at a pixel, from its eye depth through the raster projection, whose jitter it was drawn with
float3 prepass_point(float2 pixel, float eye) {
    const float2 ray = raster_ray(pixel);
    return gCamera.position.xyz + mul(float3(gCamera.projection[3][3] > 0.5 ? ray : ray * eye, -eye), (float3x3)gCamera.view);
}
#endif

struct VisibilityOut {
    float4 receiver : SV_Target0;
#ifdef JAGE_RESOLVE_SKY
    float4 sky : SV_Target1;
#endif
#ifdef JAGE_RESOLVE_LOCAL
#ifdef JAGE_RESOLVE_SKY
    float4 local_shadows : SV_Target2;
#else
    float4 local_shadows : SV_Target1;
#endif
#endif
};

[shader("fragment")]
VisibilityOut fsSunVisibility(FullscreenOut i) {
    VisibilityOut o;
    o.receiver = float4(0.0);
#ifdef JAGE_RESOLVE_SKY
    o.sky = float4(-1.0, 0.0, 0.0, 0.0);
#endif
#ifdef JAGE_RESOLVE_LOCAL
    o.local_shadows = float4(1.0);
#endif
#if !JAGE_PROFILE_LOW
    const int3 at = int3(int2(i.position.xy), 0);
    const float4 stored = bindless_load(gPush.plane, at);
    if (all(stored == 0.0)) return o;
    const float eye = bindless_load(gPush.depth, at).r;
    const float3 plane = plane_of(stored), point = prepass_point(i.position.xy, eye);
    float sun = 1.0;
    if (gCamera.visibility.z != 0u) sun = shadow_directional_on<-2>(light_record(gCamera.main_light - 1u), point, plane, plane);
    o.receiver = pack_sun_visibility(sun, plane, eye);
#ifdef JAGE_RESOLVE_SKY
    if ((uint(stored.w * 255.0 + 0.5) & 1u) != 0u) o.sky = clipmap_sky(point, normalize(bindless_load(gPush.normal, at).xyz));
#endif
#ifdef JAGE_RESOLVE_LOCAL
    uint base = cluster_index(i.position.xy, eye) * kClusterStride;
    uint count = cluster_light_count(base), slot = 0u;
    for (uint j = 0u; j < count && slot < 4u; ++j) {
        LightData light = light_record(cluster_light_at(base + 1u + j));
        if (!local_shadow_candidate(light)) continue;
        float attenuation;
        light_direction(light, point, attenuation);
        if (attenuation > 0.0) o.local_shadows[slot] = shadow_punctual_on<-2>(light, point, plane, plane);
        ++slot;
    }
#endif
#endif
    return o;
}
