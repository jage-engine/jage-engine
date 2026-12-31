// How much it rains at a point of the picture and how wet the showers left it (manual 38, "Rain from the clouds"), from the camera block.
module camera_rain;
import common;
import bindless;
__exported import rain_clouds;
import cloud_ground;
import weather_zone;
#include "bindless_ops.slang"

// source: own, manual 38 "The showers of a broken sky"
public RainField camera_rain_field() {
    RainField f;
    f.place = gCamera.showers[0];
    f.fall = gCamera.showers[1];
    f.fold = gCamera.showers[2];
    return f;
}
// the land under the clouds, for rain_over alone
// source: own, manual 38 "The showers of a broken sky"
CloudLandBlock camera_rain_land() {
    CloudLandBlock b = (CloudLandBlock)0;
    b.map = gCamera.showers[5];
    b.over = gCamera.showers[6];
    b.heights = gCamera.showers[7];
    return b;
}
public uint camera_rain_land_map() { return uint(gCamera.showers[8].w); }  // source: own, manual 38 "The showers of a broken sky"
public float2 camera_rain_land_uv(float2 xz) { return land_uv(camera_rain_land(), xz); }  // source: own, manual 38 "The showers of a broken sky"

// rain_over at a place relative to the render origin under a cover outside the zones, `ground` the land's map there
// source: own, manual 38 "The showers of a broken sky"
public float2 camera_rain_over<Z : IWeatherZones>(Z zones, float coverage, float2 zone_xz, float2 xz, float4 ground) {
    float4 row = gCamera.showers[8];
    float3 sky = float3(coverage, 0.0, 0.0), land = float3(row.z, row.xy);
    if (zones.zone_count() > 0u) sky = zone_cloud_land(zones, sky, zone_xz, land);
    float rise = land.x == row.z ? 1.0 : land.x / max(row.z, 1.0);
    return rain_over(camera_rain_field(), camera_rain_land(), sky.x, rise, land.y, land.z, ground, xz, gCamera.world_origin.y);
}
public struct CameraRainSky : IRainSky {
    public float coverage;  // outside the zones
    // source: own, manual 38 "The showers of a broken sky"
    public float4 texel(float2 uv) {
#if JAGE_BINDLESS_SLOTS
        return float4(0.0, 0.0, 0.0, 0.0);
#else
        return bindless_sample_level(gCamera.rain_map.x, gCamera.rain_map.y, uv, 0.0);
#endif
    }
    // source: own, manual 38 "The showers of a broken sky"
    public float2 over(float2 xz) {
        CameraZones zones;
        float4 ground = float4(0.0, 0.0, 0.0, 0.0);
#if !JAGE_BINDLESS_SLOTS
        uint map = camera_rain_land_map();
        if (map != 0u) ground = bindless_sample_level(map, gCamera.rain_map.y, camera_rain_land_uv(xz), 0.0);
#endif
        return camera_rain_over(zones, coverage, xz, xz, ground);
    }
    public float kept(float3 p) { return 1.0; }  // source: own, manual 38 "The showers of a broken sky"
};
// whether the shader reads the weather map; without it the share at the camera counts everywhere
// source: own, manual 38 "The showers of a broken sky"
bool rain_mapped() {
#if JAGE_BINDLESS_SLOTS
    return false;
#else
    return gCamera.rain_map.x != 0u;
#endif
}
// source: own, manual 38 "The showers of a broken sky"
public float rain_share_of<S : IRainSky>(S sky, RainField f, float3 p) {
    float2 over = sky.over(p.xz);
    float3 source = rain_source(f, p, over.y);
    float2 plan = p.xz + source.xy;
    return rain_share(over.x, sky.texel(rain_map_uv(f, plan)), source.z, rain_fold(f, plan, 0.0), 0.0);
}
// the rain at a point: under the clouds that rain, and a zone's own inside it
// source: own, manual 38 "The showers of a broken sky"
public float camera_rain(float3 p) {
    float rain = gCamera.rain.x;
    if (gCamera.showers[1].w > 0.0) {
        RainField f = camera_rain_field();
        CameraRainSky sky;
        sky.coverage = f.place.w;
        rain -= gCamera.showers[1].w * (1.0 - (rain_mapped() ? rain_share_of(sky, f, p) : f.fold.w));
    }
    CameraZones zones;
    return saturate(zone_rain(zones, rain, float3(p.x, p.y + gCamera.world_origin.y, p.z)));
}
// the film and the share of level ground under water outside the zones that wet by their own weather
// source: own, manual 38 "Wetness"
public float2 camera_wet(float3 p) {
    if (gCamera.showers[4].x < 0.0) return gCamera.wet.xy;
    float2 trail = gCamera.showers[4].zw;
    if (rain_mapped()) {
        CameraRainSky sky;
        sky.coverage = gCamera.rain_aside.z;
        trail = rain_trail(sky, camera_rain_field(), gCamera.rain_aside.xy, gCamera.showers[3].zw, gCamera.showers[3].x, gCamera.showers[3].y, p);
    }
    return lerp(gCamera.showers[4].xy, gCamera.wet.xy, trail);
}
