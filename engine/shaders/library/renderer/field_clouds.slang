// The one cloud form of before (manual 38): a slab whose density is the layer's fractal noise thresholded by the
// coverage; Weather.cloud_form Field draws it and saved Custom weathers keep it.
module field_clouds;
import sky_clouds;

float quintic(float t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); }  // source: perlin2002

// source: perlin2002, xxhash-spec, own, manual 38 "The clouds' form"
float value_noise3(float3 p, uint seed) {
    int3 i = int3(floor(p));
    float3 f = frac(p);
    float3 u = float3(quintic(f.x), quintic(f.y), quintic(f.z));
    uint z0 = hash_u32(uint(i.z) * 0xc2b2ae3du + seed), z1 = hash_u32(uint(i.z + 1) * 0xc2b2ae3du + seed);
    uint y0 = uint(i.y) * 0x85ebca77u, y1 = uint(i.y + 1) * 0x85ebca77u;
    uint p00 = hash_u32(y0 + z0), p10 = hash_u32(y1 + z0), p01 = hash_u32(y0 + z1), p11 = hash_u32(y1 + z1);
    uint x0 = uint(i.x) * 0x9e3779b1u, x1 = uint(i.x + 1) * 0x9e3779b1u;
    float a = hash_unit(x0 + p00), b = hash_unit(x1 + p00), c = hash_unit(x0 + p10), d = hash_unit(x1 + p10);
    float e = hash_unit(x0 + p01), f1 = hash_unit(x1 + p01), g = hash_unit(x0 + p11), h = hash_unit(x1 + p11);
    return lerp(lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y), lerp(lerp(e, f1, u.x), lerp(g, h, u.x), u.y), u.z);
}

// source: own, manual 38 "The clouds' form"
public float cloud_fbm3(float3 p, uint seed, uint octaves, float lod) {
    float sum = 0.0, amp = 0.5, norm = 0.0;
    for (uint o = 0u; o < octaves; ++o) {
        float w = saturate(lod - float(o));
        sum += amp * (w > 0.0 ? lerp(0.5, value_noise3(p, seed + o * 31u), w) : 0.5);
        norm += amp;
        p = p * 2.11 + float3(11.7, 5.3, 19.1);
        amp *= 0.5;
    }
    return sum / norm;
}

// The volumetric clouds' density at height fraction `h` (manual 38)
// source: own, manual 38 "The clouds' form"
public float cloud_density(float3 world, float h, float coverage, float density, uint seed, float2 drift, float lod, float erosion_lod, float2 skew) {
    float3 p = float3(world.x + drift.x - skew.x * h, world.y, world.z + drift.y - skew.y * h);
    float2 q = cloud_map_coords(p.xz, float2(0.0, 0.0));
    float sum = 0.0, amp = 0.5;
    for (uint o = 0u; o < 2u; ++o) {
        float w = saturate(lod - float(o));
        sum += amp * (w > 0.0 ? lerp(0.5, value_noise2(q, seed + o * 31u), w) : 0.5);
        q = q * 2.03 + float2(17.3, 9.1);
        amp *= 0.5;
    }
    // air where the fine octaves at their largest (0.125 + 0.0625 + 0.03125) leave no mask, or above the top that mask would grow
    float threshold = cloud_threshold(coverage);
    float most = smoothstep(threshold, threshold + 0.16, (sum + 0.21875) * (1.0 / 0.96875));
    if (most <= 0.0 || h <= 0.0 || h >= 0.28 + 0.72 * most) return 0.0;
    float3 r = float3(q.x, p.y * (4.1209 / 5000.0), q.y);
    for (uint o = 2u; o < 5u; ++o) {
        float w = saturate(lod - float(o));
        sum += amp * (w > 0.0 ? lerp(0.5, value_noise3(r, seed + o * 31u), w) : 0.5);
        r = r * 2.03 + float3(17.3, 5.3, 9.1);
        amp *= 0.5;
    }
    float mask = smoothstep(threshold, threshold + 0.16, sum * (1.0 / 0.96875));
    if (mask <= 0.0) return 0.0;
    float top = 0.28 + 0.72 * mask;
    float profile = smoothstep(0.0, 0.1, h) * (1.0 - smoothstep(top * 0.55, top, h));
    float shape = mask * profile;
    if (shape <= 0.0) return 0.0;
    float erosion = erosion_lod > 0.0 ? cloud_fbm3(p * (1.0 / 640.0), seed + 77u, 2u, erosion_lod) : 0.5;
    shape = saturate((shape - erosion * 0.55 * (1.0 - shape * 0.5)) / (1.0 - 0.55 * erosion));
    return shape * density;
}

// Two finer octaves (100, 35 m) cut into a shape's rim by the pixel's footprint in metres (full at four pixels a feature, none at
// two), at the drifted point so the detail moves with its cloud
static const float kDetailScale0 = 100.0, kDetailScale1 = 35.0;
// source: own, manual 38 "Broken cover"
public float detail_weight(float scale, float footprint) { return saturate(scale / (2.0 * max(footprint, 1e-3)) - 1.0); }
// source: own, manual 38 "Broken cover"
float rim_detail(float base, float3 drifted, uint seed, float footprint, float strength) {
    float w0 = detail_weight(kDetailScale0, footprint), w1 = detail_weight(kDetailScale1, footprint);
    if (w0 <= 0.0) return base;
    float d0 = value_noise3(drifted * (1.0 / kDetailScale0), seed + 301u);
    float d1 = w1 > 0.0 ? value_noise3(drifted * (1.0 / kDetailScale1), seed + 302u) : 0.5;
    float e = lerp(0.5, d0, w0) * 0.65 + lerp(0.5, d1, w1) * 0.35;
    float k = strength * w0;
    return saturate((base - e * k * (1.0 - base * 0.5)) / (1.0 - k * e));
}

// How far a sky is one of single clouds between the few of a clear day and a closed deck (manual 38): 0 to a
// coverage of 0.36 and from 0.84, 1 from 0.4 to 0.65
public float broken_cover(float coverage) { return smoothstep(0.36, 0.4, coverage) * (1.0 - smoothstep(0.65, 0.84, coverage)); }  // source: own, manual 38 "Broken cover"
// the view march's edge under broken cover: `shape` (0 to 1) rises three times as fast from its rim and carries the finer octaves
static const float kBrokenRise = 3.0, kBrokenDetail = 0.8;
// source: own, manual 38 "Broken cover"
public float broken_edge(float shape, float3 world, float h, uint seed, float2 drift, float2 skew, float footprint) {
    float3 p = float3(world.x + drift.x - skew.x * h, world.y, world.z + drift.y - skew.y * h);
    return rim_detail(shape * kBrokenRise / (1.0 + (kBrokenRise - 1.0) * shape), p, seed, footprint, kBrokenDetail);
}
// a droplet's scattering under broken cover: Mie's 2 percent in the glow around the sun, the rest forward and back
// source: henyey1941, own, manual 38 "Broken cover"
public float broken_phase(float cos_theta) {
    return lerp(lerp(hg_phase(cos_theta, -0.28), hg_phase(cos_theta, 0.39), 0.707), hg_phase(cos_theta, 0.95), 0.02);
}

// CloudShading Volume (manual 38): the map's outline warped by height and the finer octaves in its rim
static const float kWarpScale = 450.0, kWarpReach = 120.0, kDetailStrength = 0.65;
// source: own, manual 38 "The clouds' form"
public float cloud_density_volume(float3 world, float h, float coverage, float density, uint seed, float2 drift, float lod, float erosion_lod, float2 skew, float footprint) {
    float3 p = float3(world.x + drift.x - skew.x * h, world.y, world.z + drift.y - skew.y * h);
    float2 wq = p.xz * (1.0 / kWarpScale) + p.y * (1.0 / kWarpScale) * float2(0.7, 1.3);
    float2 warp = float2(value_noise2(wq, seed + 201u), value_noise2(wq + float2(31.7, 17.9), seed + 202u)) - 0.5;
    float3 pw = float3(p.x + warp.x * 2.0 * kWarpReach, p.y, p.z + warp.y * 2.0 * kWarpReach);
    float base = cloud_density(float3(pw.x - drift.x + skew.x * h, pw.y, pw.z - drift.y + skew.y * h), h, coverage, 1.0, seed, drift, lod, erosion_lod, skew);
    if (base <= 0.0) return 0.0;
    return rim_detail(base, pw, seed, footprint, kDetailStrength) * density;
}
