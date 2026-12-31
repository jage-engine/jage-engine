// What JAGE/Water's shader reads (manual 37): the push block, the frame's globals, a material's record, the forward targets.
module water_common;
import bindless;
import common;
import water_wake_field;
import weather_zone;
#include "bindless_ops.slang"
#include "records_ops.slang"

// The push block (the renderer's DrawPush layout); 0xFFFFFFFF marks an absent texture.
public struct WaterPush {
    public uint instance_base;
    public uint opaque_motion;
    public uint ssao_sampler;
    public uint pad_occlusion;
    public uint record;
    public uint depth;
    public uint opaque;
    public uint shadow_view;
};
public ConstantBuffer<WaterPush> gPush;

// GpuWaterGlobals of water_material.hpp
public struct WaterGlobals {
    public uint4 scene_samplers;        // x the camera depth texture's point sampler, y the camera opaque texture's linear sampler
    // the water renderer's frame (WaterFrame of water_material.hpp)
    public uint4 water_displacement;    // cascades 0 to 2, w the sampler
    public uint4 water_derivatives;     // cascades 0 to 2, w the cascade count
    public uint4 water_targets;         // the front depth pre-pass and its sampler, the two large cascades' and the smallest's table size
    public float4 water_tiles;          // tile sizes, w the grid snap
    public float4 water_ocean;          // sea level, render distance, choppiness, foam bias
    public float4 water_wind;           // direction xz, speed
    public uint4 water_zone_info;       // the weather zones whose seas the frame draws, the zone sea sets (1 to y)
    public uint4 water_sea_displacement[kZoneSeaSets];  // per zone sea set its cascades 0 to 2
    public uint4 water_sea_derivatives[kZoneSeaSets];
    public WeatherZoneRecord water_zones[kWeatherZones];
    public uint4 water_reflection;      // the screen-space reflection (0 none) and its sampler, the mode (0 probe, 1 half, 2 full), its texels' span in pixels
    public float4 water_wrap[2];        // WaterWaves::wrap01 and wrap2
    public float4 water_phase[3];       // current scene directions into the retained wave frame
    public float4 water_surface;        // z the water and weather tier drawn (1 Low, 2 Medium, 3 High), w what water_clock ran since the frame before; x the frame before's normal target (0 none), y 0
    public uint4 water_wake;            // the wake field: fine and coarse level, sampler, fine height (0 none)
    public float4 water_wake_rect[2];   // per level: centre x and z relative to the render origin, 1 / extent, texel in metres
    public float4 water_slope_variance; // the cascades' mean squared slopes: slopes below a pixel as roughness; w the fine ripples' tile
    public float4 water_detail;         // x the surface detail (1 Low, 2 Full)
    public float4 water_clock;          // the flow phases' seconds of lakes and rivers (the water clock when set), split as shader_clock.slang reads it
    public uint4 water_dry;             // the volumes the ocean stays out of (water_dry.slang): DryWords::at, 0 none
    public float4 water_dry_place;      // and DryWords::place
};
public ConstantBuffer<WaterGlobals> gWater;
// A material's record at the byte offset the push block carries, read as float4 rows.
#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordMaterialExtensions, 2)] public StructuredBuffer<float4> gMaterialExtensions;
// row `i` of the draw's record
// source: own, manual 37 "The water material"
public float4 record_row(uint i) { return asfloat(record_load4(kRecordMaterialExtensions, gPush.record + i * 16u)); }
#else
public StructuredBuffer<float4> gMaterialExtensions;
// row `i` of the draw's record
// source: own, manual 37 "The water material"
public float4 record_row(uint i) { return gMaterialExtensions[gPush.record / 16u + i]; }
#endif

// The forward pass's three targets: colour times the camera exposure, screen-space velocity, linear view depth
public struct ForwardOut {
    public float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    public float4 velocity : SV_Target1;  // rg motion, b 0, a the reactive value (common.slang motion_out)
    public float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    public float depth : SV_Target1;
#endif
};
// The forward targets for a colour exposed and fogged already
// source: own, manual 15 "Temporal anti-aliasing"
public ForwardOut forward_shown(float4 color, float4 clip_now, float4 clip_prev, float view_depth) {
    ForwardOut o;
    o.color = float4(ldr_display_transform(color.rgb), color.a);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = motion_out(clip_now, clip_prev, 0.0);
    o.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = view_depth;
#endif
    return o;
}
// The forward targets of a blended material: its base record's temporal response gives the reactive value (manual 15).
// source: own, manual 15 "Temporal anti-aliasing"
public ForwardOut forward_shown_as(uint material, float4 color, float4 clip_now, float4 clip_prev, float view_depth) {
    ForwardOut o = forward_shown(color, clip_now, clip_prev, view_depth);
#ifdef JAGE_FORWARD_MOTION
    o.velocity.a = material_reactive(material_at(material), o.color);
#endif
    return o;
}
// The frame's wake field (manual 37, "Wakes"; water_wake_field.slang) at a world point: zeros at once without a field; at low surface
// detail or at tier Low (the wake's one level) one filtered read a level
public WakeSample wake_sample(float2 world_xz, float2 dx, float2 dy) {
    // source: own, manual 37 "The wake field"
    WakeField f;
    f.textures = gWater.water_wake;
    f.rect[0] = gWater.water_wake_rect[0];
    f.rect[1] = gWater.water_wake_rect[1];
    return wake_field_sample(f, world_xz - gCamera.render_origin.xz, dx, dy, gWater.water_detail.x > 1.5 && gWater.water_surface.z > 1.5);
}
