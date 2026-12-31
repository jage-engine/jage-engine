// The sky-view table on the GPU (manual 38): atmosphere.cpp's build_sky_view in float, from the CPU's
// transmittance, multiple-scattering and ground-sky tables. Heights travel beside radii so nothing subtracts the planet's radius twice.

Texture2D<float4> gTransmittance;  // 256 x 64, Bruneton's parameterisation; a the green with what the aerosol scattered on forwards
Texture2D<float4> gMultiple;       // 32 x 64, by the sun's zenith cosine and the height row: the light, under it its lean (r) and flatness (g)
Texture2D<float4> gGround;         // 32 x 1, the clear sky's light on level ground by the body's zenith cosine; a the forward light that stays by 0 to 1
Texture2D<float4> gParams;         // 8 x 1, the atmosphere (sky_tables.cpp writes them)
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba32f") WTexture2D<float4> gSkyView;       // 192 x 108: the luminance times the scale
JAGE_IMAGE_FORMAT("rgba32f") WTexture2D<float4> gSkyAir;        // the air alone, its light per opacity of the ray

struct SkyTablePush {
    float altitude, horizon_zenith, sun_illuminance, moon_illuminance;
    float4 sun_frame;              // xyz towards the table's first body, in the table's frame
    float4 moon_frame;             // xyz the second body mirrored into the plane of symmetry; w 1 when it lights the table
    float shade_base, shade_top, shade_light, airglow;
    float scale, shade_beam, pad1, pad2;
    uint width, height, pad3, pad4;
};
ConstantBuffer<SkyTablePush> gPush;

static const float kPi = 3.14159265358979;
static const float kFar = 3.0e38;

struct Air {
    float R, T, rayleigh_h, mie_h;
    float3 rayleigh;
    float mie_scattering, haze, mie_absorption;
    float3 mie_tint, ozone;
    float ozone_center, ozone_width, mie_g, fog, fog_h, fog_albedo;
    float3 ground_albedo;
};
// source: own, manual 38 "The sky-view table on the GPU"
Air air_of() {
    Air a;
    float4 p0 = gParams.Load(int3(0, 0, 0)), p1 = gParams.Load(int3(1, 0, 0)), p2 = gParams.Load(int3(2, 0, 0)), p3 = gParams.Load(int3(3, 0, 0));
    float4 p4 = gParams.Load(int3(4, 0, 0)), p5 = gParams.Load(int3(5, 0, 0)), p6 = gParams.Load(int3(6, 0, 0));
    a.R = p0.x; a.T = p0.y; a.rayleigh_h = p0.z; a.mie_h = p0.w;
    a.rayleigh = p1.xyz; a.mie_scattering = p1.w;
    a.mie_tint = p2.xyz; a.haze = p2.w;
    a.ozone = p3.xyz; a.mie_absorption = p3.w;
    a.ozone_center = p4.x; a.ozone_width = p4.y; a.mie_g = p4.z; a.fog = p4.w;
    a.fog_h = p5.x; a.fog_albedo = p5.y;
    a.ground_albedo = p6.xyz;
    return a;
}

// a point at distance s along a ray from radius r (height h) with zenith cosine mu: its height, radius and zenith cosine
struct Along { float h, r, mu; };
// Ray and sphere geometry. source: own, manual 38 "The atmosphere"
Along along(Air a, float r, float h, float mu, float s) {
    float rough = sqrt(max(r * r + s * s + 2.0 * r * mu * s, 0.0));
    Along o;
    o.h = h + s * (s + 2.0 * r * mu) / (r + rough);
    o.r = a.R + o.h;
    o.mu = o.r > 0.0 ? clamp((r * mu + s) / o.r, -1.0, 1.0) : 1.0;
    return o;
}
// the distance to the ground, -1 when the ray misses it
// Ray and sphere geometry. source: own, manual 38 "The atmosphere"
float ground_hit(Air a, float r, float h, float mu) {
    float disc = r * r * mu * mu - h * (2.0 * a.R + h);
    if (disc < 0.0 || mu >= 0.0) return -1.0;
    float s = sqrt(disc);
    return h * (2.0 * a.R + h) / (-r * mu + s);
}
// the distance to where the ray leaves the top from inside
// Ray and sphere geometry. source: own, manual 38 "The atmosphere"
float top_exit(Air a, float r, float h, float mu) {
    float d_top = (a.T - a.R) - h;
    float disc = r * r * mu * mu + d_top * (a.T + r);
    if (disc < 0.0) return -1.0;
    float s = sqrt(disc);
    return mu > 0.0 ? d_top * (a.T + r) / (r * mu + s) : -r * mu + s;
}
// from above the top: the distance to where the ray enters it, -1 when it misses
// Ray and sphere geometry. source: own, manual 38 "The atmosphere"
float top_entry(Air a, float r, float h, float mu) {
    float above = h - (a.T - a.R);
    float disc = r * r * mu * mu - above * (r + a.T);
    if (disc < 0.0 || mu >= 0.0) return -1.0;
    return above * (r + a.T) / (-r * mu + sqrt(disc));
}
// the length of the ray's part from 0 to `end` inside a shell of radius R + shell
// Ray and sphere geometry. source: own, manual 38 "The atmosphere"
float chord(Air a, float r, float h, float mu, float shell, float end) {
    float d = shell - h;
    float disc = r * r * mu * mu + d * (a.R + shell + r);
    if (disc <= 0.0) return 0.0;
    float s = sqrt(disc);
    return max(0.0, min(-r * mu + s, end) - max(-r * mu - s, 0.0));
}

// Bilinear interpolation. source: own, manual 38 "The sky-view table on the GPU"
float4 load_bilinear(Texture2D<float4> t, uint w, uint hgt, float u, float v) {
    float x = clamp(u, 0.0, 1.0) * float(w - 1u), y = clamp(v, 0.0, 1.0) * float(hgt - 1u);
    uint x0 = uint(x), y0 = uint(y);
    uint x1 = min(x0 + 1u, w - 1u), y1 = min(y0 + 1u, hgt - 1u);
    float fx = x - float(x0), fy = y - float(y0);
    float4 p = t.Load(int3(x0, y0, 0)), q = t.Load(int3(x1, y0, 0)), m = t.Load(int3(x0, y1, 0)), n = t.Load(int3(x1, y1, 0));
    return lerp(lerp(p, q, fx), lerp(m, n, fx), fy);
}
// source: mint-atmosphere, own, manual 38 "The atmosphere"
float4 lookup_transmittance(Air a, float r, float h, float mu) {
    float H = sqrt(max(a.T * a.T - a.R * a.R, 0.0));
    float rho = sqrt(max(h * (2.0 * a.R + h), 0.0));
    float d_top = (a.T - a.R) - h;
    float disc = r * r * mu * mu + d_top * (a.T + r);
    float d = max(0.0, mu > 0.0 ? d_top * (a.T + r) / (r * mu + sqrt(max(disc, 0.0))) : -r * mu + sqrt(max(disc, 0.0)));
    float d_min = d_top, d_max = rho + H;
    float u = d_max > d_min ? (d - d_min) / (d_max - d_min) : 0.0;
    return load_bilinear(gTransmittance, 256u, 64u, u, rho / H);
}

// (1 - exp(-x)) / x for x >= 0, as a series below 1 where the difference would cancel
// Taylor series near zero. source: own, manual 38 "The atmosphere"
float one_minus_exp_over(float x) {
    if (x < 1.0) return 1.0 + x * (-1.0 / 2.0 + x * (1.0 / 6.0 + x * (-1.0 / 24.0 + x * (1.0 / 120.0 + x * (-1.0 / 720.0 + x * (1.0 / 5040.0 + x * (-1.0 / 40320.0 + x * (1.0 / 362880.0))))))));
    return (1.0 - exp(-x)) / x;
}
// sin and cos of x, as series below 0.25 where the hardware sine loses its relative precision
// Taylor series near zero. source: own, manual 38 "The atmosphere"
void sin_cos(float x, out float s, out float c) {
    float x2 = x * x;
    s = abs(x) < 0.25 ? x * (1.0 + x2 * (-1.0 / 6.0 + x2 * (1.0 / 120.0 + x2 * (-1.0 / 5040.0)))) : sin(x);
    c = abs(x) < 0.25 ? 1.0 + x2 * (-1.0 / 2.0 + x2 * (1.0 / 24.0 + x2 * (-1.0 / 720.0 + x2 * (1.0 / 40320.0)))) : cos(x);
}
// source: dlmf-erfc, own, manual 38 "The scaled complementary error function"
float erfcx(float x) {
    float r = 1.0 / (x + 2.0);
    float u = 1.0 - 4.0 * r;
    float a = -0.0005954188944855694 + u * (0.0000745896957463242 + u * 0.00008271881248121543);
    float b = 0.0030560262884233424 + u * (-0.0008641903515368141 + u * a);
    float c = -0.021502686459325855 + u * (0.0064888130352931265 + u * b);
    float d = 0.2794714305028365 + u * (-0.0364437978575502 + u * c);
    return r * (1.0215827138314444 + u * (-0.6871606090101607 + u * d));
}
// exp(-h / H) over `len` m (kFar: to space) of a rising ray from height `height`, radius r
// source: own, manual 38 "The fog layer"
float layer_rising(float height, float r, float mu, float len, float H) {
    if (height > 40.0 * H) return 0.0;
    float B = mu / H, A = (1.0 - mu * mu) / (2.0 * r * H), base = exp(-height / H);
    bool finite = len < kFar;
    if (finite && B * len + A * len * len < 0.02) { float m = 0.5 * len; return base * len * exp(-(B * m + A * m * m)); }
    if (A < 1e-30) return finite ? base * len * one_minus_exp_over(B * len) : base / B;
    float s = sqrt(A), z0 = B / (2.0 * s);
    float v = erfcx(z0);
    if (finite) v -= exp(-(B * len + A * len * len)) * erfcx(z0 + s * len);
    return base * 0.88622692545 / s * max(v, 0.0);
}
// source: own, manual 38 "The fog layer"
float layer_integral(Air a, float H, float r, float h, float mu, float s0, float s1) {
    if (!(s1 > s0)) return 0.0;
    float total = 0.0;
    float lowest = -r * mu;
    if (lowest > s0) {
        float e = min(s1, lowest);
        Along pe = along(a, r, h, mu, e);
        total += layer_rising(pe.h, pe.r, max(0.0, -pe.mu), e - s0, H);
        s0 = e;
        if (!(s1 > s0)) return total;
    }
    Along p0 = along(a, r, h, mu, s0);
    return total + layer_rising(p0.h, p0.r, max(0.0, p0.mu), s1 >= kFar ? kFar : s1 - s0, H);
}

// source: own, manual 38 "The sky-view table on the GPU"
float3 transmittance_through(Air a, float r, float h, float mu) {
    if (h > a.T - a.R) {
        float enter = top_entry(a, r, h, mu);
        if (enter <= 0.0) return float3(1.0, 1.0, 1.0);
        Along e = along(a, r, h, mu, enter);
        r = e.r; h = e.h; mu = e.mu;
    }
    float3 t = lookup_transmittance(a, r, h, mu).rgb;
    if (!(a.fog > 0.0)) return t;
    return t * exp(-a.fog * layer_integral(a, a.fog_h, r, h, mu, 0.0, kFar));
}
// source: own, manual 38 "The sky-view table on the GPU"
float3 solar_row(Texture2D<float4> t, uint y, float mu) {
    float x = saturate(mu * 0.5 + 0.5) * 31.0;
    uint i = min(uint(x), 30u);
    float f = x - float(i), g = 1.0 - f;
    float3 b = t.Load(int3(i, y, 0)).rgb, c = t.Load(int3(i + 1u, y, 0)).rgb;
    float3 straight = lerp(b, c, f);
    if (mu >= 0.0) return straight;
    float3 a = t.Load(int3(max(i, 1u) - 1u, y, 0)).rgb, d = t.Load(int3(min(i + 2u, 31u), y, 0)).rgb;
    float3 curve = a * (g * g * g) + b * (4.0 - 6.0 * f * f + 3.0 * f * f * f) + c * (4.0 - 6.0 * g * g + 3.0 * g * g * g) + d * (f * f * f);
    return lerp(straight, curve / 6.0, smoothstep(0.0, 1.0, -mu * 31.0));
}
// source: own, manual 38 "The sky-view table on the GPU"
float3 lookup_multiple(Air a, float h, float mu_sun, uint first) {
    float y = sqrt(clamp(h / (a.T - a.R), 0.0, 1.0)) * 31.0;
    uint i = min(uint(y), 30u);
    return lerp(solar_row(gMultiple, first + i, mu_sun), solar_row(gMultiple, first + i + 1u, mu_sun), y - float(i));
}
// source: own, manual 38 "The sky-view table on the GPU"
float3 lookup_ground_sky(float mu) {
    return solar_row(gGround, 0u, mu);
}
// source: own, manual 38 "The sky-view table on the GPU"
float shade_at(float h) {
    if (!(gPush.shade_light < 1.0) || h >= gPush.shade_top) return 1.0;
    if (h <= gPush.shade_base) return gPush.shade_light;
    return gPush.shade_light + (1.0 - gPush.shade_light) * (h - gPush.shade_base) / (gPush.shade_top - gPush.shade_base);
}
// the share of a body's light at a height that comes as a beam to a camera at another (atmosphere.cpp's beam_at)
// source: own, manual 38 "The air under the clouds"
float beam_at(float at, float from) {
    if (!(gPush.shade_beam < 1.0)) return 1.0;
    float2 over = saturate((float2(at, from) - gPush.shade_base) / (gPush.shade_top - gPush.shade_base));
    return gPush.shade_beam + (1.0 - gPush.shade_beam) * over.x * over.y;
}
static const float kEven = 1.0 / (4.0 * kPi);
// a body's light at a point and how the light sent on forwards leaves the haze (atmosphere.cpp's Arriving and Forwards):
// `parts` were scattered on once to four times, `rest` oftener (x), with its second moment (y) and that of all (z)
struct Arriving { float3 beam, forward; float4 parts; float3 rest; };
// source: ecmwf-ifs, own, manual 38 "The atmosphere"
Arriving arriving(Air a, float r, float h, float mu) {
    Arriving l;
    l.forward = float3(0.0, 0.0, 0.0); l.parts = float4(1.0, 0.0, 0.0, 0.0); l.rest = float3(0.0, 0.0, 1.0);
    // nothing arrives through the planet, and a layer has no depth down there
    if (mu < 0.0 && r * r * mu * mu >= h * (2.0 * a.R + h)) { l.beam = float3(0.0, 0.0, 0.0); return l; }
    if (h > a.T - a.R) { l.beam = transmittance_through(a, r, h, mu); return l; }
    float4 t = lookup_transmittance(a, r, h, mu);
    float fog = a.fog > 0.0 ? a.fog * layer_integral(a, a.fog_h, r, h, mu, 0.0, kFar) : 0.0, on = fog * a.fog_albedo * a.mie_g, through = exp(-fog);
    l.beam = t.rgb * through;
    if (!(t.a > t.g || on > 0.0)) return l;
    float x = saturate(mu) * 31.0;
    uint i = min(uint(x), 30u);
    float stays = lerp(gGround.Load(int3(i, 0, 0)).a, gGround.Load(int3(i + 1u, 0, 0)).a, x - float(i)), root = sqrt(stays), fourth = sqrt(root);
    float g = a.mie_g, depth = log(t.a / t.g) + on, some = one_minus_exp_over(depth);
    float4 n;
    n.x = exp(-depth) / some; n.y = n.x * depth / 2.0; n.z = n.y * depth / 3.0; n.w = n.z * depth / 4.0;
    float4 power = float4(1.0, g, g * g, g * g * g);
    float bend = exp(-(1.0 - g) * depth) * one_minus_exp_over(g * depth) / some, longest = stays * stays * fourth;
    l.parts = n * stays * float4(1.0, root, root * fourth, stays);
    l.rest.x = max(1.0 - dot(n, float4(1.0, 1.0, 1.0, 1.0)), 0.0) * longest;
    l.rest.y = max(bend - dot(n, power), 0.0) * longest;
    float total = dot(l.parts, float4(1.0, 1.0, 1.0, 1.0)) + l.rest.x;
    l.parts /= total; l.rest.xy /= total;
    l.rest.z = dot(l.parts, power) + l.rest.y;
    l.forward = t.rgb / t.g * (total * max(t.a * exp(on - fog) - t.g * through, 0.0));
    return l;
}
struct Forwards { float4 parts; float3 rest; };
// source: henyey1941, own, manual 38 "The atmosphere"
Forwards forwards_of(float g, float c) {
    float4 back = float4(1.0 / g, 1.0 / (g * g), 1.0 / (g * g * g), 1.0 / (g * g * g * g)), wide = g / back;
    float4 d = 1.0 + wide * wide - 2.0 * wide * c;
    float bent = 1.5 * c * c - 0.5;
    Forwards f;
    f.parts = kEven * (back * (1.0 - wide * wide) / (d * sqrt(d)) - back + 1.0);
    f.rest = float3(kEven * (1.0 + 3.0 * g * c), kEven * 5.0 * g * g * g * bent, 0.5 * g * bent);
    return f;
}
// source: zhang2015
float rayleigh_phase(float c) { return 3.0 / (16.0 * kPi) * (1.0 + c * c); }
// source: zhang2015
float mie_phase(float g, float c) {
    float k = 3.0 / (8.0 * kPi) * (1.0 - g * g) / (2.0 + g * g);
    float d = 1.0 + g * g - 2.0 * g * c;
    return k * (1.0 + c * c) / (d * sqrt(d));
}
// source: own, manual 38 "The fog layer"
float layer_mean(float h0, float e0, float h1, float e1, float H) {
    float d = (h1 - h0) / H;
    return (d >= 0.0 ? e0 : e1) * one_minus_exp_over(abs(d));
}

struct March { float3 luminance; float3 ground; float3 air; float3 depth; };  // air: without the ground; depth: the haze's and Rayleigh's, no ozone
// one ray from the camera along dir, lit by a body of unit illuminance towards `light` (atmosphere.cpp's march, its sky-view uses)
March march(Air a, float r, float h, float3 dir, float3 light, int steps) {
    // source: own, manual 38 "The sky-view table on the GPU"
    March m;
    m.luminance = float3(0.0, 0.0, 0.0);
    m.ground = float3(0.0, 0.0, 0.0);
    m.air = float3(0.0, 0.0, 0.0);
    m.depth = float3(0.0, 0.0, 0.0);
    float mu = dir.y;
    float t_ground = ground_hit(a, r, h, mu);
    bool above = h > a.T - a.R;
    float t_start = above ? max(0.0, top_entry(a, r, h, mu)) : 0.0;
    float t_max = t_ground > 0.0 ? t_ground : top_exit(a, r, h, mu);
    if (t_max <= t_start || (above && t_start <= 0.0)) return m;
    t_max = min(t_max, t_start + 9000000.0);
    float c = dot(dir, light);
    float rp = rayleigh_phase(c), mp = mie_phase(a.mie_g, c);
    Forwards forwards = forwards_of(max(a.mie_g, 1e-3), c);
    bool layer = a.fog > 0.0, dense_far = t_ground > 0.0 && h > a.rayleigh_h;
    float lowest = -r * mu;
    float prev = t_start;
    float h_prev = along(a, r, h, mu, t_start).h;
    float r_prev = exp(-max(h_prev, 0.0) / a.rayleigh_h), m_prev = exp(-max(h_prev, 0.0) / a.mie_h);
    float3 throughput = float3(1.0, 1.0, 1.0);
    float aerosol = a.mie_scattering - a.haze;
    float mie_ext = a.mie_scattering + a.mie_absorption;
    for (int i = 0; i < steps; ++i) {
        float f1 = (float(i) + 1.0) / float(steps);
        float ti = t_start + (t_max - t_start) * (dense_far ? 1.0 - (1.0 - f1) * (1.0 - f1) : f1 * f1);
        float dt = ti - prev;
        float tm = prev + dt * 0.5;
        float t0 = prev;
        prev = ti;
        Along mid = along(a, r, h, mu, tm);
        float3 p = float3(dir.x * tm, r + dir.y * tm, dir.z * tm);
        float mu_light = clamp(dot(p, light) / mid.r, -1.0, 1.0);
        float h_end = max(along(a, r, h, mu, ti).h, 0.0);
        float r_end = exp(-h_end / a.rayleigh_h), m_end = exp(-h_end / a.mie_h);
        float dr, dm;
        if (lowest > t0 && lowest < ti) {
            dr = layer_integral(a, a.rayleigh_h, r, h, mu, t0, ti) / dt;
            dm = layer_integral(a, a.mie_h, r, h, mu, t0, ti) / dt;
        } else {
            dr = layer_mean(max(h_prev, 0.0), r_prev, h_end, r_end, a.rayleigh_h);
            dm = layer_mean(max(h_prev, 0.0), m_prev, h_end, m_end, a.mie_h);
        }
        h_prev = h_end; r_prev = r_end; m_prev = m_end;
        float ozone = max(0.0, 1.0 - abs(mid.h - a.ozone_center) / a.ozone_width);
        float3 rayleigh = a.rayleigh * dr;
        float3 mie = (a.mie_tint * aerosol + float3(a.haze, a.haze, a.haze)) * dm;
        float3 medium = rayleigh + float3(mie_ext * dm, mie_ext * dm, mie_ext * dm);
        if (layer && dt > 0.0) {
            float k = a.fog * layer_integral(a, a.fog_h, r, h, mu, t0, ti) / dt;
            float fog_sc = k * a.fog_albedo;
            medium += float3(k, k, k);
            mie += float3(fog_sc, fog_sc, fog_sc);
        }
        float3 extinction = medium + a.ozone * ozone;
        m.depth += medium * dt;
        float3 step_t = exp(-extinction * dt);
        float lit = shade_at(mid.h);
        Arriving from = arriving(a, mid.r, mid.h, mu_light);
        float3 rest = lookup_multiple(a, mid.h, mu_light, 0u);
        float2 moments = lookup_multiple(a, mid.h, mu_light, 32u).rg;
        float up = clamp((r * mu + tm) / mid.r, -1.0, 1.0), lying = (1.5 * up * up - 0.5) * moments.y;
        float hazy = max(1.0 + 3.0 * a.mie_g * up * moments.x + 5.0 * a.mie_g * a.mie_g * lying, 0.0);
        float beam = beam_at(mid.h, h);
        float4 phases = float4(rp, mp, kEven * (1.0 + forwards.rest.z * from.rest.z), dot(forwards.parts, from.parts) + dot(forwards.rest.xy, from.rest.xy));
        if (beam < 1.0) phases = kEven + (phases - kEven) * beam;
        float3 s = from.beam * (rayleigh * phases.x + mie * phases.y) + from.forward * (rayleigh * phases.z + mie * phases.w);
        s = max(s + rest * (rayleigh * (1.0 + 0.5 * lying) + mie * hazy), 0.0) * lit;
        float3 integrated = float3(extinction.x > 0.0 ? s.x * dt * one_minus_exp_over(extinction.x * dt) : 0.0, extinction.y > 0.0 ? s.y * dt * one_minus_exp_over(extinction.y * dt) : 0.0,
                                   extinction.z > 0.0 ? s.z * dt * one_minus_exp_over(extinction.z * dt) : 0.0);
        m.luminance += throughput * integrated;
        throughput *= step_t;
    }
    m.air = m.luminance;
    if (t_ground > 0.0) {
        float3 p = float3(dir.x * t_ground, r + dir.y * t_ground, dir.z * t_ground);
        float mu_light = clamp(dot(normalize(p), light), -1.0, 1.0);
        float3 tl = transmittance_through(a, a.R, 0.0, mu_light) * shade_at(0.0);
        float3 lit = tl * (max(0.0, mu_light) / kPi) + lookup_ground_sky(mu_light) * (shade_at(0.0) / kPi);
        m.ground = lit * throughput * a.ground_albedo;
        m.luminance += m.ground;
    }
    return m;
}

// source: own, manual 38 "The night sky"
float3 airglow_luminance(Air a, float r, float h, float3 dir) {
    float ground = ground_hit(a, r, h, dir.y);
    float end = ground > 0.0 ? ground : kFar;
    float path = chord(a, r, h, dir.y, 95000.0, end) - chord(a, r, h, dir.y, 85000.0, end);
    if (!(path > 0.0)) return float3(0.0, 0.0, 0.0);
    float3 through = h > 85000.0 ? float3(1.0, 1.0, 1.0) : transmittance_through(a, r, h, dir.y);
    float k = gPush.airglow * path / 10000.0 / 0.86353;
    return float3(0.82 / 0.9516, 1.0 / 0.9516, 0.86 / 0.9516) * through * k;
}

// source: own, manual 38 "The sky-view table on the GPU"
[shader("compute")]
[numthreads(8, 8, 1)]
void csSkyView(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    Air a = air_of();
    float h = max(1.0, gPush.altitude), r = a.R + h;
    float v = (float(id.y) + 0.5) / float(gPush.height);
    float zenith;
    if (v < 0.5) { float c = 1.0 - v * 2.0; zenith = gPush.horizon_zenith * (1.0 - c * c); }
    else { float c = v * 2.0 - 1.0; zenith = gPush.horizon_zenith + c * c * (kPi - gPush.horizon_zenith); }
    float elev = kPi / 2.0 - zenith;
    float u = (float(id.x) + 0.5) / float(gPush.width);
    float cos_az = -(u * u * 2.0 - 1.0);
    float sin_az = sqrt(max(0.0, 1.0 - cos_az * cos_az));
    float se, ce;
    sin_cos(elev, se, ce);
    float3 dir = float3(ce * cos_az, se, ce * sin_az);
    March ms = march(a, r, h, dir, gPush.sun_frame.xyz, 32);
    float3 lum = ms.luminance * gPush.sun_illuminance, light = ms.air * gPush.sun_illuminance;
    if (gPush.moon_frame.w > 0.0) {
        March mm = march(a, r, h, dir, gPush.moon_frame.xyz, 12);
        lum += mm.luminance * gPush.moon_illuminance;
        light += mm.air * gPush.moon_illuminance;
    }
    if (gPush.airglow > 0.0) {
        float3 glow = airglow_luminance(a, r, h, dir) * shade_at(h);
        lum += glow;
        light += glow;
    }
    float3 opacity = ms.depth * float3(one_minus_exp_over(ms.depth.x), one_minus_exp_over(ms.depth.y), one_minus_exp_over(ms.depth.z));
    gSkyView.Store(id.xy, float4(lum * gPush.scale, 1.0));
    gSkyAir.Store(id.xy, float4(select(opacity > 1e-9, light / max(opacity, float3(1e-9, 1e-9, 1e-9)), float3(0.0, 0.0, 0.0)) * gPush.scale, 1.0));
}
