// The wake field (manual 37, "Wakes"): what JAGE/Water and the depth pre-pass add to the normal, the foam and the ripples' damping.
// No globals here (the cascades' kernels import it): the frame's wake_sample is in water_common.slang.
module water_wake;
import bindless;
__exported import water_wake_field;

// The field's slots as a pass carries them (the depth pre-pass's PassFrame::wake): slot 0 the fine and coarse level's and the
// sampler's indices as uint bits and the tier, slots 1 and 2 the levels' rectangles, slot 3 the render origin's x and z and the height's index.
public static const uint kWakeSlots = 4;
// source: own, manual 37 "The wake field"
public WakeSample wake_sample_slots(float4 slots[kWakeSlots], float2 world_xz, float2 dx, float2 dy) {
    WakeField f;
    f.textures = uint4(asuint(slots[0].x), asuint(slots[0].y), asuint(slots[0].z), 0u);
    f.rect[0] = slots[1];
    f.rect[1] = slots[2];
    return wake_field_sample(f, world_xz - slots[3].xy, dx, dy, slots[0].w > 1.5);
}

// the fine level's height at a point relative to the render origin, from the slots
// source: own, manual 37 "Displacement"
public float wake_height_slots(float4 slots[kWakeSlots], float2 xz) { return asuint(slots[0].x) == 0u ? 0.0 : wake_field_height(asuint(slots[3].z), asuint(slots[0].z), slots[1], xz); }

// the normal with the field's slope added and the ripples under it damped by its turbulence (`up` the surface's plane normal)
// source: own, manual 37 "The wake field"
public float3 wake_normal(float3 N, float3 up, WakeSample wk) {
    float3 t = N / max(dot(N, up), 0.05) - up;
    return normalize(up + t * (1.0 - 0.8 * wk.turbulence) - float3(wk.slope.x, 0.0, wk.slope.y));
}
