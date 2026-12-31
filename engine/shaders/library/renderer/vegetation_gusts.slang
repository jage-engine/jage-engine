// How a plant stands in the gust fronts (manual 48): the GPU stage's sums once a plant, and the vertex stage's own without it.
// source: own, manual 48 "In the gust fronts"
module vegetation_gusts;
import common;
import vegetation_core;

// A caster carries its listed height in steps, the camera reads the live frame.
public float veg_fade<F : IVegFrame>(F frame, uint4 r) {
    return (r.z >> 31u) != 0u ? saturate((float(veg_rank(r)) + 1.0) / kVegRankBand) : veg_camera_fade(frame, r);
}

// place: the root from the render origin; world: its absolute x and z; own: the wave's share beside the gusts
public struct VegSway {
    public float3 place;
    public float2 world;
    public float height, strength, period, wavelength, own;
    public uint seed;
};
public float2 veg_wind_dir() { return gCamera.wind.w > 0.0 ? gCamera.wind.xz / gCamera.wind.w : float2(0.0, 0.0); }
// The angle a plant's top is bent by, along the wind, now and in the last frame
public float2 veg_angles(VegSway v) {
    float mine = float(v.seed & 0xFFFFu) / 65535.0, other = float(v.seed >> 16u) / 65535.0;
    float period = (v.period > 0.0 ? v.period : 0.9 * sqrt(max(v.height, 0.01))) * (0.85 + 0.3 * mine);
    float2 gust = gust_speeds(v.place, period, 0.15);
    float place = dot(v.world, veg_wind_dir()) / max(v.wavelength, 1.0) + 0.6 * other, rate = 1.0 / period;
    float2 wave = 0.7 * sin(6.2831853 * (float2(frame_phase(rate), prev_frame_phase(rate)) - place)) + 0.3 * sin(6.2831853 * (float2(frame_phase(rate * 2.3), prev_frame_phase(rate * 2.3)) - 1.7 * place + mine));
    float2 pull = 0.032 * v.strength * float2(min(gCamera.wind.w, 20.0), min(gCamera.prev_wind.w, 20.0)) * (gust * gust * gust + 0.6 * v.own * gust * wave);
    return pull / sqrt(1.0 + pull * pull * 0.45);
}

// Both angles in one word: 16 bits each over 1.5, which the sums above never reach
static const float kVegAngleMost = 1.5;
public uint veg_pack_angles(float2 a) {
    int2 q = int2(round(clamp(a / kVegAngleMost, -1.0, 1.0) * 32767.0));
    return (asuint(q.x) & 0xFFFFu) | (asuint(q.y) << 16u);
}
public float2 veg_unpack_angles(uint w) { return float2(float(asint(w << 16u) >> 16), float(asint(w) >> 16)) * (kVegAngleMost / 32767.0); }
