// The sky behind the opaques: one triangle on the far plane for every camera, the view ray per pixel (manual 15)
import bindless;
import common;
import sky;

#include "camera_depth.slang"
ConstantBuffer<SkyParams> gSky;

struct SkyOut {
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    float depth : SV_Target2;
#endif
};

// source: own, manual 15 "The bake, the shading and the skybox pass"
SkyOut sky_output(float2 pixel, float3 dir, float3 radiance) {
    SkyOut o;
#if JAGE_PROFILE_LOW
    o.color = float4(ldr_display_transform(radiance * gCamera.position.w), 1.0);
#else
    o.color = float4(ldr_display_transform(radiance * gCamera.position.w + camera_fog_lights_behind(pixel)), 1.0);
#endif
#ifdef JAGE_FORWARD_MOTION
    float4 now = mul(gCamera.view_projection, float4(dir, 0.0));
    float4 prev = mul(gCamera.prev_view_projection, float4(dir, 0.0));
    float2 a = now.xy / max(abs(now.w), 1e-5) * sign(now.w);
    float2 b = prev.xy / max(abs(prev.w), 1e-5) * sign(prev.w);
    // an orthographic camera projects a direction to w 0 and moves no sky
    o.velocity = now.w == 0.0 ? float4(0.0, 0.0, 0.0, 0.0) : motion_of_ndc(a, b, 0.0);
    o.depth = gCamera.viewport.w;
#endif
    return o;
}

struct SkyVSOut {
    float4 position : SV_Position;
    float3 ray : TEXCOORD0;
};
// the view ray through a clip position: on the plane one unit ahead for a perspective camera, the view axis for an orthographic one
// source: own, manual 15 "The bake, the shading and the skybox pass"
float3 view_ray(float2 clip) {
    float4x4 p = gCamera.projection;
    float3 ahead = p[3][3] > 0.5 ? float3(0.0, 0.0, -1.0) : float3((clip.x + p[0][2]) / p[0][0], (clip.y + p[1][2]) / p[1][1], -1.0);
    return mul(ahead, (float3x3)gCamera.view);
}
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("vertex")]
SkyVSOut vsSky(uint id : SV_VertexID) {
    SkyVSOut o;
    float2 clip = float2((id << 1) & 2, id & 2) * 2.0 - 1.0;
    o.position = float4(clip, camera_sky(kCameraReversed), 1.0);
    o.ray = view_ray(clip);
    return o;
}
// the low tier's sky: its map, and the cloud layer the map leaves to the pixel in front of it
// source: own, manual 38 "The layer tier"
float3 mapped_sky(SkyRay r, float3 eye) {
    float4 m = sky_map_texel(gSky, r.dir);
    bool layered = (gSky.info.y & kSkyLayerPixels) != 0u;
    float4 layer = float4(0.0, 0.0, 0.0, 1.0);
    if (layered) {
        CameraZones zones;
        layer = sky_layer_rained(gSky, layer_view_mapped(gSky), r.dir, max(length(r.dx), length(r.dy)), m.rgb, eye, zones);
        m.a *= layer.w;  // a body behind the heaps; the fog before them is its own term
        float through = exp(-gSky.physical[6].x / max(r.dir.y, 0.004));  // the fog layer above the camera
        layer = float4(layer.rgb * through, 1.0 - (1.0 - layer.w) * through);
    }
    // one call for both: the web counts its texture reads once (manual 07, "Pass textures")
    float3 behind = sky_from_map(gSky, r, m);
    if (!layered) return behind;
    behind -= m.rgb * (1.0 - layer.w);
    float zone = camera_zone_fog_sky(r.dir);
    if (zone <= 0.0) return behind + layer.rgb;
    // the zones' fog stands in front of the layer, and the map holds it once already
    return behind + sky_through_zones(layer.rgb, r.dir, zone) - layer.w * sky_through_zones(float3(0.0, 0.0, 0.0), r.dir, zone);
}
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
SkyOut fsSky(SkyVSOut i) {
    float3 eye = gCamera.position.xyz;  // the block's first read, before any loop (manual 07, software Vulkan)
    SkyRay r = sky_ray(normalize(i.ray));
    r.dx = ddx(r.dir);
    r.dy = ddy(r.dir);
    if (sky_mapped(gSky)) return sky_output(i.position.xy, r.dir, mapped_sky(r, eye));
    CameraZones zones;
    float zone = camera_zone_fog_sky(r.dir);
    float3 keep = camera_zone_sky_keep(r.dir, zone);
    // the light shafts shade the sky's haze as they shade the fog in front of a surface (manual 38)
    float3 shafts = camera_has_shafts() ? camera_shaft_sky_keep(i.position.xy, r.dir) : float3(1.0, 1.0, 1.0);
    return sky_output(i.position.xy, r.dir, sky_through_zones(sky_radiance_zoned(gSky, r, zones, keep, shafts), r.dir, zone, zone > 0.0 && camera_has_shafts() ? camera_shaft_bank_keep(r.dir) : float3(1.0, 1.0, 1.0)));
}

// the low tier's sky map: the physical sky without its bodies through the camera's zones, a what of a body reaches through
struct SkyMapPush { uint width, height; float scale; uint pad1; };  // scale: the pre-exposure's power of two
ConstantBuffer<SkyMapPush> gPush;
struct MapIn { float4 position : SV_Position; };
// source: own, manual 15 "The low tier's sky map"
[shader("fragment")]
float4 fsSkyMap(MapIn i) : SV_Target0 {
    float2 uv = (floor(i.position.xy) + 0.5) / float2(float(gPush.width), float(gPush.height));
    float3 dir = sky_map_direction(uv, gSky.physical[0].w);
    CameraZones zones;
    float zone = camera_zone_fog_sky(dir);
    PhysicalParts parts = physical_parts(gSky, dir, false, zones, camera_zone_sky_keep(dir, zone));
    float3 radiance = sky_through_zones(parts.col * parts.clouds.w + parts.clouds.rgb, dir, zone);
    return float4(min(light_within(radiance * gPush.scale, kMostLight), float3(kMostLight)), parts.reach * exp(-max(zone, 0.0)));
}
