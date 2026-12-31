module jage_shafts;
import bindless;
#include "bindless_ops.slang"

public static const uint kNoShafts = 0xFFFFFFFFu;

// the light shafts' atlas at the screen's uv, t metres out: slices of `range`, froxels and tiles of `grid`, a slice's value at its far end
#if !JAGE_BINDLESS_SLOTS
// source: own, manual 38 "Light shafts"
public float3 shaft_keep(uint4 volume, float4 range, float4 grid, float2 uv, float t, float lost) {
    if (t <= range.y || lost <= 1e-6) return float3(1.0, 1.0, 1.0);
    float s = clamp(range.x * log(max(t, range.y) / range.y) * range.z - 1.0, 0.0, range.x - 1.0);
    float k0 = floor(s), k1 = min(k0 + 1.0, range.x - 1.0);
    float2 size = grid.xy, inner = clamp(uv * size, float2(0.5, 0.5), size - 0.5), atlas = size * grid.zw;
    float2 t0 = float2(fmod(k0, grid.z), floor(k0 / grid.z)), t1 = float2(fmod(k1, grid.z), floor(k1 / grid.z));
    float3 a = sample_bindless_level(volume.x, volume.y, (t0 * size + inner) / atlas, 0.0).rgb;
    float3 b = sample_bindless_level(volume.x, volume.y, (t1 * size + inner) / atlas, 0.0).rgb;
    return 1.0 - min(lerp(a, b, s - k0) / lost, float3(1.0, 1.0, 1.0));
}

// the lamps' light in the fog (fog_lights.slang) up to t metres: `grid` packs its atlas' froxels across, down and along, 8 slices a row
// source: own, manual 15 "Lights in the fog"
public float3 fog_lights_at(uint volume, uint sampler, uint grid, float2 uv, float t) {
    const float near = 0.5, far = 128.0;
    if (t <= near) return float3(0.0, 0.0, 0.0);
    float2 size = float2(float(grid & 255u), float((grid >> 8u) & 255u));
    float slices = float(grid >> 16u);
    float s = min(log(t / near) / log(far / near) * slices, slices), k1 = min(floor(s), slices - 1.0), k0 = k1 - 1.0;
    float2 inner = clamp(uv * size, float2(0.5, 0.5), size - 0.5), atlas = size * float2(8.0, ceil(slices / 8.0));
    float3 b = sample_bindless_level(volume, sampler, (float2(fmod(k1, 8.0), floor(k1 / 8.0)) * size + inner) / atlas, 0.0).rgb;
    if (k0 < 0.0) return b * (s - k1);
    float3 a = sample_bindless_level(volume, sampler, (float2(fmod(k0, 8.0), floor(k0 / 8.0)) * size + inner) / atlas, 0.0).rgb;
    return lerp(a, b, s - k1);
}

// the mist's volume (mist.slang): slices whose far ends stand in a fixed ratio, 8 a row
public static const uint kMistSlices = 64;
public static const uint kMistTiles = 8;
public static const float kMistNear = 2.0;  // m, the first slice's far end
public static const float kMistFar = 7000.0;
public float mist_slice_end(uint k) { return kMistNear * exp(float(k) * (log(kMistFar / kMistNear) / float(kMistSlices - 1u))); }  // source: own, manual 38 "Mist"

// the mist in front of a point t metres out at the screen's uv: rgb its light, exposed, a what it lets through
// source: own, manual 38 "Mist"
public float4 mist_to(uint volume, uint sampler, float2 uv, float t) {
    float s = clamp(log(max(t, 1e-3) / kMistNear) / log(kMistFar / kMistNear), 0.0, 1.0) * float(kMistSlices - 1u);
    float k0 = floor(s), k1 = min(k0 + 1.0, float(kMistSlices - 1u));
    uint w, h;
    bindless_size(volume, w, h);
    float2 atlas = float2(float(w), float(h)), size = atlas / float(kMistTiles), inner = clamp(uv * size, float2(0.5, 0.5), size - 0.5);
    float tiles = float(kMistTiles);
    float4 a = sample_bindless_level(volume, sampler, (float2(fmod(k0, tiles), floor(k0 / tiles)) * size + inner) / atlas, 0.0);
    float4 b = sample_bindless_level(volume, sampler, (float2(fmod(k1, tiles), floor(k1 / tiles)) * size + inner) / atlas, 0.0);
    return lerp(float4(0.0, 0.0, 0.0, 1.0), lerp(a, b, s - k0), saturate(t / kMistNear));
}
#endif
