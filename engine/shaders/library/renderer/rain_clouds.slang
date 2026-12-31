// Where the rain of single clouds comes down and how much light it takes (manual 38, "Rain from the clouds"): rain.cpp has the same lines and constants.
module rain_clouds;
import sky_clouds;
import cloud_ground;

static const float2 kRainClosed = float2(0.8, 0.9);      // the covers over which the showers grow together until it rains all over
static const float2 kRainCloud = float2(450.0, 700.0);   // m, the radii of a cloud over which it begins to rain
static const float kRainRim = 120.0;                     // m, how wide a shower's rim is
static const float kRainDries = 1500.0;                  // m of fall over which a shower loses
static const float kRainRimLost = 80.0;                  // m of its rim
static const float kRainFoldHigh = 0.4;                  // and its folds come from this share of theirs to the whole
static const float kRainPeriod = 24000.0;                // m, the clouds' noises'
static const float kRainFoldMean = 0.7;

// A frame's showers, for positions relative to an origin of their own (RainShowers in environment.hpp)
public struct RainField {
    public float4 place;  // xy the weather map's corner less the drift, z 1 / its extent, w the cover outside the zones
    public float4 fall;   // xy the metres a shower's foot trails behind its cloud a metre below z, the clouds' set base; w the rain that falls from single clouds alone, 0 none
    public float4 fold;   // xy a position's place in the folds, z their seed, w the share of the rain at the camera, for whoever cannot read the map
};
public bool rain_showers(RainField f) { return f.fall.w > 0.0; }  // source: own, manual 38 "The showers of a broken sky"

public float rain_closed(float coverage) { return smoothstep(kRainClosed.x, kRainClosed.y, coverage); }  // source: own, manual 38 "The showers of a broken sky"

// The sky a place's rain falls from, as the zones and the land make it: x the cover, y the height of its base. `coverage` and `rise` the zones' cover and
// their base's height over the set one, `ground` the land's map there, `origin` the field's height in the world. rain.cpp's rain_over is the same.
public float2 rain_over(RainField f, CloudLandBlock b, float coverage, float rise, float strength, float peaks, float4 ground, float2 xz, float origin) {
    // source: own, manual 38 "The showers of a broken sky"
    float base = f.fall.z + origin;
    if (rise != 1.0) base = max(base * rise, 100.0);
    CloudLand s;
    s.strength = strength;
    s.peaks = peaks;
    s.spread = 0.0;
    s.stands = 0.0;
    CloudPlace p = land_place(b, s, ground, xz, 1.0, coverage, base);
    return float2(p.coverage, p.base - origin);
}
// where a point's rain left the clouds' base: xy the metres over the plan from the point, z those it has fallen
// source: own, manual 38 "The showers of a broken sky"
public float3 rain_source(RainField f, float3 p, float base) {
    float below = max(base - p.y, 0.0);
    return float3(f.fall.xy * below, below);
}
// past its window the map goes on mirrored
// source: own, manual 38 "The showers of a broken sky"
public float2 rain_map_uv(RainField f, float2 plan) {
    float2 uv = (plan - f.place.xy) * f.place.z;
    return 1.0 - abs(1.0 - 2.0 * frac(0.5 * uv));
}

// source: own, manual 38 "The showers of a broken sky"
float rain_folds(float2 p, float period, uint seed) {
    float2 c = floor(p), f = p - c, u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float2 w0 = c - floor(c / period) * period, w1 = c + 1.0 - floor((c + 1.0) / period) * period;
    uint x0 = uint(w0.x) * 0x9e3779b1u, x1 = uint(w1.x) * 0x9e3779b1u;
    uint r0 = hash_u32(uint(w0.y) * 0x85ebca77u + seed), r1 = hash_u32(uint(w1.y) * 0x85ebca77u + seed);
    return lerp(lerp(hash_unit(x0 + r0), hash_unit(x1 + r0), u.x), lerp(hash_unit(x0 + r1), hash_unit(x1 + r1), u.x), u.y);
}
// how much a shower's curtain holds at a place over the plan: folds some hundred metres wide, 0.3 to 1; whoever steps `soft` metres takes their mean
// source: own, manual 38 "The showers of a broken sky"
public float rain_fold(RainField f, float2 plan, float soft) {
    float seen = saturate(2.0 - soft / 150.0);
    if (seen <= 0.0) return kRainFoldMean;
    float2 q = plan + f.fold.xy;
    uint seed = uint(f.fold.z);
    float n = 0.68 * rain_folds(q / 480.0, 50.0, seed + 1u) + 0.32 * rain_folds(q / 200.0, 120.0, seed + 2u);
    return lerp(kRainFoldMean, lerp(0.3, 1.0, smoothstep(0.25, 0.7, n)), seen);
}
// the metres to a cloud's outline under a cover from the map's texel, above 0 inside
public float rain_inside(float coverage, float4 texel) { return cloud_reach(coverage) - kFieldFar + texel.r * kFieldSpan; }  // source: own, manual 38 "The showers of a broken sky"

// The share of the rain of single clouds under a texel of the map, `below` metres under where it began; `soft` widens its rim by metres.
// source: own, manual 38 "The showers of a broken sky"
public float rain_share(float coverage, float4 texel, float below, float fold, float soft) {
    float closed = rain_closed(coverage);
    if (closed >= 1.0) return 1.0;
    if (coverage <= 0.0) return 0.0;
    float dried = saturate(below / kRainDries), size = cloud_reach(coverage) + 75.0 - kFieldFar + texel.b * kFieldSpan;
    float cloud = smoothstep(-soft, kRainRim + soft, rain_inside(coverage, texel) - kRainRimLost * dried) * smoothstep(kRainCloud.x, kRainCloud.y, size);
    return lerp(cloud * (1.0 - (1.0 - fold) * lerp(kRainFoldHigh, 1.0, dried)), 1.0, closed);
}

// Per metre, the light a rain of 0 to 1 takes from a ray: the area of the drops in a cubic metre (Marshall and Palmer 1948)
public float rain_extinction(float rain) { return rain > 0.0 ? 1.8233e-4 * pow(50.0 * rain, 0.63) : 0.0; }  // source: garg2007, own, manual 38 "The showers of a broken sky"

// The share of the light reaching a drop it sends towards the eye, per steradian: a forward lobe and the primary bow at 138 degrees.
// source: own, manual 38 "The showers of a broken sky"
public float drop_phase(float cos_theta) {
    const float g = 0.75;
    float hg = (1.0 - g * g) / (12.5663706 * pow(max(1.0 + g * g - 2.0 * g * cos_theta, 1e-4), 1.5));
    float bow = acos(clamp(cos_theta, -1.0, 1.0)) - 2.40855;
    return hg + 0.03 * exp(-bow * bow / 0.0027);
}

// What the far rain reads of a pass: the weather map, rain_over at a place and the share of the world's rain the weather zones leave at a point
public interface IRainSky {
    public float4 texel(float2 uv);
    public float2 over(float2 xz);
    public float kept(float3 p);
};
public struct RainLight {
    public float3 towards;   // the sun or the moon
    public float3 direct;    // its irradiance under the clouds
    public float3 sky;       // the light of the sky and the ground about the rain
};
public struct RainVeil { public float3 light; public float transmittance; public float weighted; public float first_hit; };

static const int kVeilSteps = 72;
static const float kVeilOpaque = 0.02;
public static const float2 kVeilFine = float2(0.09, 45.0), kVeilCoarse = float2(0.15, 150.0);   // a step's share of the way to it, and its least metres
public static const float kVeilReach = 45000.0;           // m

// Red under yellow under blue, as wide as the sun's disc makes it
// source: own, manual 38 "The showers of a broken sky"
float3 veil_bow(float cos_theta) {
    float3 off = (acos(clamp(cos_theta, -1.0, 1.0)) - float3(2.4016, 2.4155, 2.4330)) / 0.011;
    return exp(-off * off);
}

// The far rain (manual 38): the curtains of single clouds along a ray from `from` to `far` metres, in steps that grow with the distance and leap over dry sky.
// `even` x the rain that falls all over, whose light the haze takes, y the most cover of the sky, z the rain between the showers. The colours are a white wall's.
public RainVeil rain_veil<S : IRainSky>(S sky, RainField f, RainLight l, float3 even, float3 cam, float3 ray, float from, float far, float bend, float2 stride, float jitter) {
    // source: own, manual 38 "The showers of a broken sky"
    RainVeil o;
    o.light = float3(0.0, 0.0, 0.0);
    o.transmittance = 1.0;
    o.weighted = 0.0;
    o.first_hit = -1.0;
    float cos_theta = dot(ray, l.towards), rise = max(l.towards.y, 0.05);
    float way = max(length(ray.xz - f.fall.xy * ray.y), 0.05);   // m over the map a metre of the ray goes
    float3 once = drop_phase(cos_theta) + 0.05 * veil_bow(cos_theta);
    float t = from, taken = rain_extinction(even.x);
    for (int k = 0; k < kVeilSteps && t < far; ++k) {
        float step = max(stride.x * t, stride.y), piece = min(step, far - t), at = t + piece * jitter;
        float3 p = cam + ray * at;
        p.y += bend * dot(ray.xz, ray.xz) * at * at;
        float2 over = sky.over(p.xz);
        float coverage = over.x;
        float3 source = rain_source(f, p, over.y);
        float2 plan = p.xz + source.xy;
        float4 texel = sky.texel(rain_map_uv(f, plan));
        float inside = rain_inside(coverage, texel), share = p.y < over.y ? rain_share(coverage, texel, source.z, 1.0, 0.5 * step) : 0.0;
        if (share <= 0.0) {
            t += max(step, (-rain_inside(even.y, texel) - step - 100.0) / way);
            continue;
        }
        share = rain_share(coverage, texel, source.z, rain_fold(f, plan, step), 0.5 * step) * sky.kept(p);
        float takes = max(rain_extinction(even.z + f.fall.w * share) - taken, 0.0), alpha = 1.0 - exp(-takes * piece);
        if (alpha > 0.0) {
            // the light comes in under the rim of the clouds: from the sun where none stands before it, less of the sky deep under one
            float up = source.z / rise, deep = max(inside, 0.0);
            float shaded = smoothstep(-50.0, 300.0, rain_inside(coverage, sky.texel(rain_map_uv(f, p.xz + l.towards.xz * up))));
            float direct = exp(-2.5 * shaded - 0.6 * takes * min(1.5 * deep, up));
            // the quarter of the light a drop does not throw forward goes on from drop to drop until it comes from everywhere
            float3 sent = once + 0.0199 * (1.0 - exp(-takes * 1500.0));
            float3 light = l.sky * (0.4 + 0.25 * exp(-deep / 500.0)) + l.direct * sent * (3.14159265 * direct);
            o.light += o.transmittance * alpha * light;
            o.weighted += o.transmittance * alpha * at;
            if (o.first_hit < 0.0) o.first_hit = at;
            o.transmittance *= 1.0 - alpha;
            if (o.transmittance < kVeilOpaque) break;
        }
        t += step;
    }
    return o;
}

// How wet the showers that passed left the ground, as shares of the wet under one: x the film, y the puddles. The clouds drift with the wind, so what fell here
// before falls downwind now; `aside` the metres the clouds' plan has gone on since they ended, `soaks` and `dries` the film's a second.
public float2 rain_trail<S : IRainSky>(S sky, RainField f, float2 aside, float2 wind, float soaks, float dries, float3 p) {
    // source: own, manual 38 "Wetness"
    const int kTaps = 8;
    const float2 kSoaks = float2(1.0, 0.2), kDries = float2(1.0, 0.25);  // of the film's rates (wetness.cpp)
    float2 wet = float2(0.0, 0.0);
    float speed = length(wind);
    float2 over = sky.over(p.xz);
    float3 source = rain_source(f, p, over.y);
    for (int k = kTaps - 1; k >= 0; --k) {
        float ago = 15.0 * (exp2(float(k)) - 1.0), lasts = 15.0 * exp2(float(k));   // 0 s, 15 s, 45 s to 32 min ago
        float2 at = p.xz + aside + wind * ago;
        float share = rain_share(over.x, sky.texel(rain_map_uv(f, at + source.xy)), source.z, kRainFoldMean, min(0.4 * speed * lasts, 500.0));
        wet = lerp(wet * exp(-dries * lasts * kDries), float2(1.0, 1.0), 1.0 - exp(-soaks * share * lasts * kSoaks));
    }
    return wet;
}
