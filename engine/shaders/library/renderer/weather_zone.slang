// Weather zones on the GPU (manual 38, "Weather zones"): a zone's shape, its weight at a point (zone_weight of weather.cpp in float),
// the fog the zones add along a ray, and the cloud cover over their footprints. Each consumer reads its own copy of the records.
module weather_zone;

public static const uint kWeatherZones = 16;
public static const uint kZoneSeaSets = 15;  // the water's zone sea sets beside the world's (environment.hpp)

// WeatherZoneGpu of the renderer's frame (environment.hpp), in blending order: priority, then entity id
public struct WeatherZoneRecord {
    public float4 centre;   // xyz the zone's centre, w its shape: 0 box, 1 sphere
    public float4 axis_x;   // xyz the zone's x axis in the world, w the box's half edge along it or the sphere's radius
    public float4 axis_z;   // xyz its z axis, w the box's half edge along it
    public float4 extent;   // x the box's half edge along y, y the blend width in metres, z the sea set it reads (the water: 0 the world's), w its fog layer's extinction at sea level
    public float4 values;   // the zone's fog medium (extinction per metre at sea level), cloud coverage, cloud density, rain
    public float4 clouds;   // x the zone's cloud type (0 stratus to 1 cumulonimbus), y its clouds' set height, z the land's strength over them, w the peaks' share
};

// The zones a pass reads: its constant buffer's records and their count.
public interface IWeatherZones {
    public uint zone_count();
    public WeatherZoneRecord zone(uint i);
}

// Projection onto orthonormal axes (source: own, manual 38 "The zones on the GPU")
float3 zone_local(WeatherZoneRecord z, float3 v) {
    float3 ay = cross(z.axis_z.xyz, z.axis_x.xyz);
    return float3(dot(v, z.axis_x.xyz), dot(v, ay), dot(v, z.axis_z.xyz));
}

// the signed distance to the zone's surface, negative inside
// Distance to a sphere or box (source: own, manual 38 "The zones on the GPU")
public float zone_sdf(WeatherZoneRecord z, float3 p) {
    float3 l = zone_local(z, p - z.centre.xyz);
    if (z.centre.w > 0.5) return length(l) - z.axis_x.w;
    float3 q = abs(l) - float3(z.axis_x.w, z.extent.x, z.axis_z.w);
    return length(max(q, float3(0.0, 0.0, 0.0))) + min(max(q.x, max(q.y, q.z)), 0.0);
}

// 0 outside, rising to 1 at the blend width inside the surface (smoothstep of the depth)
// source: own, manual 38 "The zones on the GPU"
public float zone_weight(WeatherZoneRecord z, float3 p) {
    float depth = -zone_sdf(z, p);
    if (depth <= 0.0) return 0.0;
    if (z.extent.y <= 0.0) return 1.0;
    float t = min(depth / z.extent.y, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// the ray's span inside the shape (enter, leave); enter >= leave where it misses
// source: pharr2023, own, manual 38 "The zones on the GPU"
public float2 zone_span(WeatherZoneRecord z, float3 origin, float3 dir) {
    float3 o = zone_local(z, origin - z.centre.xyz), d = zone_local(z, dir);
    if (z.centre.w > 0.5) {
        float b = dot(o, d), c = dot(o, o) - z.axis_x.w * z.axis_x.w, disc = b * b - c;
        if (disc <= 0.0) return float2(1.0, 0.0);
        float s = sqrt(disc);
        return float2(-b - s, -b + s);
    }
    float3 half_edges = float3(z.axis_x.w, z.extent.x, z.axis_z.w);
    float3 safe = float3(abs(d.x) > 1e-7 ? d.x : 1e-7, abs(d.y) > 1e-7 ? d.y : 1e-7, abs(d.z) > 1e-7 ? d.z : 1e-7);
    float3 a = (-half_edges - o) / safe, b = (half_edges - o) / safe;
    float3 lo = min(a, b), hi = max(a, b);
    return float2(max(lo.x, max(lo.y, lo.z)), min(hi.x, min(hi.y, hi.z)));
}

// the midpoints over a zone's span: two per blend width, 16 to 64 (manual 38, "Weather zones": the error this bounds)
public static const uint kZoneFogSamples = 16;
public static const uint kZoneFogSamplesMax = 64;
// source: own, manual 38 "The zones on the GPU"
public uint zone_fog_samples(float span, float blend) {
    if (blend <= 0.0) return kZoneFogSamples;
    return clamp(uint(clamp(ceil(2.0 * span / blend), float(kZoneFogSamples), float(kZoneFogSamplesMax))), kZoneFogSamples, kZoneFogSamplesMax);
}

// The optical depth the zones add to `base` (the medium outside) over a ray's first `t_end` metres, their fog layers (`layer`, extent.w)
// beside it (manual 38); negative where a zone holds less fog than outside.
public float zone_fog_depth<Z : IWeatherZones>(Z zones, float base, float scale_height, float2 layer, float3 origin, float3 dir, float t_end) {
    // source: own, manual 38 "The zones on the GPU"
    float total = 0.0;
    uint count = min(zones.zone_count(), kWeatherZones);
    bool layered = layer.x > 0.0;
    for (uint k = 0u; k < count; ++k) layered = layered || zones.zone(k).extent.w > 0.0;
    for (uint i = 0u; i < count; ++i) {
        WeatherZoneRecord zi = zones.zone(i);
        float2 span = zone_span(zi, origin, dir);
        float t0 = max(span.x, 0.0), t1 = min(span.y, t_end);
        if (t1 <= t0) continue;
        // the zones before this one whose shape the ray meets within this one's span (the others weigh 0 there)
        uint before = 0u;
        for (uint j = 0u; j < i; ++j) {
            float2 sj = zone_span(zones.zone(j), origin, dir);
            if (sj.x <= t1 + 0.01 && sj.y >= t0 - 0.01 && sj.x < sj.y) before |= 1u << j;
        }
        uint n = zone_fog_samples(t1 - t0, zi.extent.y);
        if (layered) n = max(n, min(kZoneFogSamplesMax, uint(ceil(4.0 * abs(dir.y) * (t1 - t0) / layer.y))));
        float dt = (t1 - t0) / float(n);
        float sum = 0.0;
        for (uint s = 0u; s < n; ++s) {
            float3 p = origin + dir * (t0 + (float(s) + 0.5) * dt);
            float wi = zone_weight(zi, p);
            if (wi <= 0.0) continue;
            // the media the zones before this one leave at the point, which this one moves towards its own
            float f = base, fl = layer.x;
            for (uint j = 0u; j < i; ++j) {
                if ((before & (1u << j)) == 0u) continue;
                WeatherZoneRecord zj = zones.zone(j);
                float wj = zone_weight(zj, p);
                f += wj * (zj.values.x - f);
                fl += wj * (zj.extent.w - fl);
            }
            float y = max(p.y, 0.0);
            if (!layered) sum += wi * (zi.values.x - f) * exp(-y / scale_height);
            else sum += wi * ((zi.values.x - f) * exp(-y / scale_height) + (zi.extent.w - fl) * exp(-y / layer.y));
        }
        total += sum * dt;
    }
    return total;
}

// the zone's footprint weight: the point at the zone's centre height (the clouds over it)
// source: own, manual 38 "The zones on the GPU"
public float zone_footprint_weight(WeatherZoneRecord z, float2 xz) { return zone_weight(z, float3(xz.x, z.centre.y, xz.y)); }

// the metres over the plan from a point to the nearest zone's footprint, 0 or less inside one
// source: own, manual 38 "The zones on the GPU"
public float zone_footprint_gap<Z : IWeatherZones>(Z zones, float2 xz) {
    float gap = 1e9;
    uint count = min(zones.zone_count(), kWeatherZones);
    for (uint i = 0u; i < count; ++i) {
        WeatherZoneRecord z = zones.zone(i);
        gap = min(gap, zone_sdf(z, float3(xz.x, z.centre.y, xz.y)));
    }
    return gap;
}

// the cloud coverage and density over a point: the weather's outside moved towards each zone's by its footprint weight
// source: own, manual 38 "The zones on the GPU"
public float2 zone_cloud<Z : IWeatherZones>(Z zones, float2 outside, float2 xz) { return zone_cloud_typed(zones, float3(outside, 0.0), xz).xy; }

// zone_cloud's xy, and z the cloud type the same way from the outside's (outside.z); `land` the clouds' set height, the land's strength over them
// and the peaks' share; source: own, manual 38 "The zones on the GPU"
public float3 zone_cloud_land<Z : IWeatherZones>(Z zones, float3 outside, float2 xz, inout float3 land) {
    float3 c = outside;
    uint count = min(zones.zone_count(), kWeatherZones);
    for (uint i = 0u; i < count; ++i) {
        WeatherZoneRecord z = zones.zone(i);
        float w = zone_footprint_weight(z, xz);
        if (w > 0.0) {
            c += w * (float3(z.values.yz, z.clouds.x) - c);
            land += w * (z.clouds.yzw - land);
        }
    }
    return c;
}
// source: own, manual 38 "The zones on the GPU"
public float3 zone_cloud_typed<Z : IWeatherZones>(Z zones, float3 outside, float2 xz) {
    float3 land = float3(0.0, 0.0, 0.0);
    return zone_cloud_land(zones, outside, xz, land);
}

// the rain at a point: the weather's outside moved towards each zone's by its weight
// source: own, manual 38 "The zones on the GPU"
public float zone_rain<Z : IWeatherZones>(Z zones, float outside, float3 p) {
    float r = outside;
    uint count = min(zones.zone_count(), kWeatherZones);
    for (uint i = 0u; i < count; ++i) {
        WeatherZoneRecord z = zones.zone(i);
        float w = zone_weight(z, p);
        if (w > 0.0) r += w * (z.values.w - r);
    }
    return r;
}

// the share of the weather's outside the zones leave at a point
// source: own, manual 38 "The zones on the GPU"
public float zone_outside<Z : IWeatherZones>(Z zones, float3 p) {
    float left = 1.0;
    uint count = min(zones.zone_count(), kWeatherZones);
    for (uint i = 0u; i < count; ++i) left *= 1.0 - zone_weight(zones.zone(i), p);
    return left;
}

// the zones' weights at a point on the sea level and the sea set each reads (extent.z), in blending order
public struct SeaShares {
    public float weight[kWeatherZones];
    public uint set[kWeatherZones];
    public uint count;
};
// source: own, manual 37 "The sea in weather zones"
public SeaShares sea_shares<Z : IWeatherZones>(Z zones, float3 p) {
    SeaShares s;
    s.count = min(zones.zone_count(), kWeatherZones);
    [unroll] for (uint i = 0u; i < kWeatherZones; ++i) {
        s.weight[i] = 0.0;
        s.set[i] = 0u;
        if (i < s.count) {
            WeatherZoneRecord z = zones.zone(i);
            s.weight[i] = zone_weight(z, p);
            s.set[i] = uint(z.extent.z + 0.5);
        }
    }
    return s;
}
// sea set k's share there (0 the world's): each zone in turn moves its weight onto the set it reads (sea_weights of the CPU), summed
// from the last zone back
public float sea_share(SeaShares s, uint k) {
    // source: own, manual 37 "The sea in weather zones"
    float c = 0.0, remain = 1.0;
    [unroll] for (uint j = 0u; j < kWeatherZones; ++j) {
        uint i = kWeatherZones - 1u - j;
        if (i < s.count) {
            if (s.set[i] == k) c += s.weight[i] * remain;
            remain *= 1.0 - s.weight[i];
        }
    }
    return k == 0u ? c + remain : c;
}

// what a zone of less fog (`zone` below 0) leaves of the in-scatter over a span the medium alone lets `transmittance` through: the
// opacity it keeps over the medium's (1 where the zones add fog or nothing)
public float3 zone_haze_keep(float3 transmittance, float zone) {
    // source: pharr2023-transmittance, own, manual 38 "The zones on the GPU"
    if (zone >= 0.0) return float3(1.0, 1.0, 1.0);
    float3 cleared = min(transmittance * exp(-zone), float3(1.0, 1.0, 1.0));
    return (float3(1.0, 1.0, 1.0) - cleared) / max(float3(1.0, 1.0, 1.0) - transmittance, float3(1e-6, 1e-6, 1e-6));
}

// A point's light through the medium (`own` times `transmittance` plus `sky` times `share`) and the zones' depth `zone`, which takes
// it towards `haze`; a zone of less fog than outside thins the medium's in-scatter by the opacity it takes away.
public float3 through_zones(float3 own, float3 sky, float3 transmittance, float3 share, float zone, float3 haze) {
    // source: pharr2023-transmittance, own, manual 38 "The zones on the GPU"
    if (zone >= 0.0) {
        float t = exp(-zone);
        return (own * transmittance + sky * share) * t + haze * (1.0 - t);
    }
    float3 cleared = min(transmittance * exp(-zone), float3(1.0, 1.0, 1.0));
    return own * cleared + sky * share * zone_haze_keep(transmittance, zone);
}

// the farthest point along a ray where it leaves a zone ahead (0 where it meets none)
// source: own, manual 38 "The zones on the GPU"
public float zone_ray_extent<Z : IWeatherZones>(Z zones, float3 origin, float3 dir) {
    float far = 0.0;
    uint count = min(zones.zone_count(), kWeatherZones);
    for (uint i = 0u; i < count; ++i) {
        float2 span = zone_span(zones.zone(i), origin, dir);
        if (span.y > max(span.x, 0.0)) far = max(far, span.y);
    }
    return far;
}

// the direction a thick fog's in-scatter is read in: the ray's azimuth 2 degrees above the horizon
// source: own, manual 38 "The zones on the GPU"
public float3 zone_haze_direction(float3 dir) {
    float2 h = dir.xz;
    float l = length(h);
    h = l > 1e-5 ? h / l : float2(0.0, 1.0);
    return normalize(float3(h.x, 0.0349, h.y));
}
