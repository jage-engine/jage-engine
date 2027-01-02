// The physically based atmosphere on the CPU in deterministic arithmetic (Hillaire 2020): transmittance, multiple scattering and the
// sky-view table the renderer samples, luminance in cd/m2 (manual 38, "Sky"); the Weather's fog layer in closed form (manual 38, "The fog layer").
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/weather.hpp"

namespace jage::weather {

namespace dm = core::detmath;

namespace {
constexpr double kPi = 3.14159265358979323846;
// the second body lights the table down to astronomical dusk, 18 degrees under the horizon
constexpr float kSecondBodyBelow = -0.30902f;

struct V { double x = 0, y = 0, z = 0; };
V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator*(V a, V b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
V of(Vec3 v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
Vec3 to(V v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V vexp(V a) { return {dm::exp(a.x), dm::exp(a.y), dm::exp(a.z)}; }
V normalize(V a) { const double l = std::sqrt(dot(a, a)); return l > 0 ? a * (1.0 / l) : V{0, 1, 0}; }

struct Medium { V scattering, extinction; V rayleigh; V mie; };
// the medium from Rayleigh's and the aerosol's densities over sea level's, r and m, and the ozone at height h
Medium medium_of(const Atmosphere& a, double r, double m, double h) {
    const double o = std::max(0.0, 1.0 - std::fabs(h - static_cast<double>(a.ozone_center)) / static_cast<double>(a.ozone_width));
    Medium md;
    md.rayleigh = of(a.rayleigh_scattering) * r;
    const double aerosol = a.mie_scattering - a.haze_scattering;
    md.mie = (of(a.mie_tint) * aerosol + V{a.haze_scattering, a.haze_scattering, a.haze_scattering}) * m;
    md.scattering = md.rayleigh + md.mie;
    const double mie_ext = static_cast<double>(a.mie_scattering + a.mie_absorption) * m;
    md.extinction = md.rayleigh + V{mie_ext, mie_ext, mie_ext} + of(a.ozone_absorption) * o;
    return md;
}
Medium sample(const Atmosphere& a, double h) {
    return medium_of(a, dm::exp(-std::max(0.0, h) / static_cast<double>(a.rayleigh_height)), dm::exp(-std::max(0.0, h) / static_cast<double>(a.mie_height)), h);
}

// exp(-h / H) at a height above sea level, and its mean over a stretch whose height runs linearly between two of them
struct LayerPoint { double h, r, m; };
LayerPoint layer_point(const Atmosphere& a, double h) {
    h = std::max(0.0, h);
    return {h, dm::exp(-h / a.rayleigh_height), dm::exp(-h / a.mie_height)};
}
double layer_mean(double h0, double e0, double h1, double e1, double H) {
    const double d = (h1 - h0) / H;
    return std::fabs(d) < 1e-4 ? dm::exp(-0.5 * (h0 + h1) / H) : (e0 - e1) / d;
}
// the mean density of both layers over a step from p0 to p1 whose height runs linearly
void layer_step(const Atmosphere& a, const LayerPoint& p0, const LayerPoint& p1, double& r, double& m) {
    r = layer_mean(p0.h, p0.r, p1.h, p1.r, a.rayleigh_height);
    m = layer_mean(p0.h, p0.m, p1.h, p1.m, a.mie_height);
}

// Distance along a ray from radius r with zenith cosine mu to a sphere of radius R; -1 when it misses.
double ray_sphere(double r, double mu, double R) {
    const double disc = r * r * (mu * mu - 1.0) + R * R;
    if (disc < 0) return -1;
    const double s = std::sqrt(disc);
    const double t0 = -r * mu - s, t1 = -r * mu + s;
    if (t0 > 0) return t0;
    return t1 > 0 ? t1 : -1;
}

// Distance along a ray from on or above the planet's sphere to the ground; -1 when it misses, as every ray does that does not point down.
double ray_ground(double r, double mu, double R) { return mu < 0 ? ray_sphere(r, mu, R) : -1; }
// Whether the ray ends in the ground, also from a point that stands on it.
bool into_ground(double r, double mu, double R) { return mu < 0 && r * r * (mu * mu - 1.0) + R * R >= 0; }

// Distance along the same ray to where it leaves a sphere of radius R; -1 when it misses or the sphere lies behind.
double ray_exit(double r, double mu, double R) {
    const double disc = r * r * (mu * mu - 1.0) + R * R;
    if (disc < 0) return -1;
    const double t1 = -r * mu + std::sqrt(disc);
    return t1 > 0 ? t1 : -1;
}

double rayleigh_phase(double c) { return 3.0 / (16.0 * kPi) * (1.0 + c * c); }
double mie_phase(double g, double c) {
    // Cornette-Shanks
    const double k = 3.0 / (8.0 * kPi) * (1.0 - g * g) / (2.0 + g * g);
    const double d = 1.0 + g * g - 2.0 * g * c;
    return k * (1.0 + c * c) / (d * std::sqrt(d));
}

// the transmittance table's parameterisation (Bruneton): u along the distance to the top, v along the height
void transmittance_uv(const Atmosphere& a, double r, double mu, double& u, double& v) {
    const double bottom = a.planet_radius, top = a.top_radius;
    const double H = std::sqrt(top * top - bottom * bottom);
    const double rho = std::sqrt(std::max(0.0, r * r - bottom * bottom));
    const double disc = r * r * (mu * mu - 1.0) + top * top;
    const double d = std::max(0.0, -r * mu + std::sqrt(std::max(0.0, disc)));
    const double d_min = top - r, d_max = rho + H;
    u = d_max > d_min ? (d - d_min) / (d_max - d_min) : 0.0;
    v = rho / H;
}
void transmittance_rmu(const Atmosphere& a, double u, double v, double& r, double& mu) {
    const double bottom = a.planet_radius, top = a.top_radius;
    const double H = std::sqrt(top * top - bottom * bottom);
    const double rho = H * v;
    r = std::sqrt(rho * rho + bottom * bottom);
    const double d_min = top - r, d_max = rho + H;
    const double d = d_min + u * (d_max - d_min);
    mu = d == 0.0 ? 1.0 : std::clamp((H * H - rho * rho - d * d) / (2.0 * r * d), -1.0, 1.0);
}

double of(float x) { return static_cast<double>(x); }
template <typename T>
auto bilinear(const std::vector<T>& table, std::uint32_t w, std::uint32_t h, double u, double v) {
    const double x = std::clamp(u, 0.0, 1.0) * (w - 1), y = std::clamp(v, 0.0, 1.0) * (h - 1);
    const auto x0 = static_cast<std::uint32_t>(x), y0 = static_cast<std::uint32_t>(y);
    const std::uint32_t x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const double fx = x - x0, fy = y - y0;
    const auto a = of(table[y0 * w + x0]), b = of(table[y0 * w + x1]), c = of(table[y1 * w + x0]), d = of(table[y1 * w + x1]);
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
}

V lookup_transmittance(const AtmosphereTables& t, double r, double mu) {
    double u = 0, v = 0;
    transmittance_uv(t.atmosphere, r, mu, u, v);
    return bilinear(t.transmittance, AtmosphereTables::kTransmittanceW, AtmosphereTables::kTransmittanceH, u, v);
}

constexpr double kInfinity = std::numeric_limits<double>::infinity();

// source: dlmf-erfc, own, manual 38 "The scaled complementary error function"
double erfcx(double x) {
    const double r = 1.0 / (x + 2.0);
    const double u = 1.0 - 4.0 * r;
    const double a = -0.0005954188944855694 + u * (0.0000745896957463242 + u * 0.00008271881248121543);
    const double b = 0.0030560262884233424 + u * (-0.0008641903515368141 + u * a);
    const double c = -0.021502686459325855 + u * (0.0064888130352931265 + u * b);
    const double d = 0.2794714305028365 + u * (-0.0364437978575502 + u * c);
    return r * (1.0215827138314444 + u * (-0.6871606090101607 + u * d));
}

// exp(-h / H) over `len` m (infinite: to space) of a rising ray, h = height + mu u + (1 - mu^2) u^2 / 2r, in closed form
double layer_rising(double height, double r, double mu, double len, double H) {
    if (height > 40.0 * H) return 0.0;
    const double B = mu / H, A = (1.0 - mu * mu) / (2.0 * r * H), base = dm::exp(-height / H);
    const bool finite = len < kInfinity;
    if (finite && B * len + A * len * len < 0.02) { const double m = 0.5 * len; return base * len * dm::exp(-(B * m + A * m * m)); }
    if (A < 1e-30) return base * (finite ? 1.0 - dm::exp(-B * len) : 1.0) / B;
    const double s = std::sqrt(A), z0 = B / (2.0 * s);
    double v = erfcx(z0);
    if (finite) v -= dm::exp(-(B * len + A * len * len)) * erfcx(z0 + s * len);
    return base * 0.88622692545275801 / s * std::max(v, 0.0);
}

// The same over [s0, s1] of a ray from radius r with zenith cosine mu: the part before its lowest point integrated back from its low end.
double layer_integral(double R, double H, double r, double mu, double s0, double s1) {
    if (!(s1 > s0)) return 0.0;
    double total = 0;
    const double lowest = -r * mu;
    if (lowest > s0) {
        const double e = std::min(s1, lowest);
        const double re = std::sqrt(r * r + e * e + 2.0 * r * mu * e);
        if (!(re > 0.0)) return kInfinity;  // straight down through the planet's centre: the ground ends the ray
        const double mue = (r * mu + e) / re;
        total += layer_rising(re - R, re, std::max(0.0, -mue), e - s0, H);
        s0 = e;
        if (!(s1 > s0)) return total;
    }
    const double r0 = std::sqrt(r * r + s0 * s0 + 2.0 * r * mu * s0);
    if (!(r0 > 0.0)) return kInfinity;
    const double mu0 = (r * mu + s0) / r0;
    return total + layer_rising(r0 - R, r0, std::max(0.0, mu0), s1 - s0, H);
}
double layer_integral(const Atmosphere& a, double r, double mu, double s0, double s1) { return layer_integral(a.planet_radius, a.fog_layer_height, r, mu, s0, s1); }

// exp(-depth), but never under 1e-30 in green, which the march divides by; red and blue are lifted alike and stay under 1e-13 when they are
V left_of(V depth) {
    const double past = std::max(depth.y - 69.0, 0.0);
    return vexp(V{std::max(depth.x - past, std::min(depth.x, 30.0)), depth.y - past, std::max(depth.z - past, std::min(depth.z, 30.0))} * -1.0);
}

// what a ray from radius r inside the top with zenith cosine mu keeps of the air (the fog layer aside) to the top: Rayleigh's and the
// aerosol's layers in closed form, so a thin layer is never stepped over, the ozone's tent by 40 midpoints
void along(double r, double mu, double s, double& r_s, double& mu_s_ray);
V air_column(const Atmosphere& a, double r, double mu, V* kept = nullptr) {
    const double len = std::max(0.0, ray_exit(r, mu, a.top_radius));
    const double rayleigh = layer_integral(a.planet_radius, a.rayleigh_height, r, mu, 0.0, len);
    const double aerosol = layer_integral(a.planet_radius, a.mie_height, r, mu, 0.0, len) * (a.mie_scattering + a.mie_absorption);
    V depth = of(a.rayleigh_scattering) * rayleigh + V{aerosol, aerosol, aerosol};
    constexpr int kSteps = 40;
    for (int i = 0; i < kSteps; ++i) {
        double rs = 0, ms = 0;
        along(r, mu, len * (static_cast<double>(i) + 0.5) / kSteps, rs, ms);
        depth = depth + medium_of(a, 0.0, 0.0, rs - a.planet_radius).extinction * (len / kSteps);
    }
    if (kept != nullptr) {
        // through the gathering rays' air: the aerosol's forward scattered light goes on with the ray
        const double forward = aerosol * a.mie_scattering * a.mie_g / std::max(a.mie_scattering + a.mie_absorption, 1e-30);
        *kept = left_of({std::max(depth.x - forward, 0.0), std::max(depth.y - forward, 0.0), std::max(depth.z - forward, 0.0)});
    }
    return left_of(depth);
}

// what a ray from radius r with zenith cosine mu keeps to space: the table's air and the fog layer; above the top, from where it enters
V transmittance_through(const AtmosphereTables& t, double r, double mu) {
    if (r > t.atmosphere.top_radius) {
        const double enter = ray_sphere(r, mu, t.atmosphere.top_radius);
        if (enter <= 0) return V{1, 1, 1};
        const double re = std::sqrt(r * r + enter * enter + 2.0 * r * mu * enter);
        mu = std::clamp((r * mu + enter) / re, -1.0, 1.0);
        r = re;
    }
    const V air = lookup_transmittance(t, r, mu);
    if (!(t.atmosphere.fog_layer > 0)) return air;
    const double k = dm::exp(-t.atmosphere.fog_layer * layer_integral(t.atmosphere, r, mu, 0.0, kInfinity));
    return air * k;
}
// the multiple-scattering rows by height, quadratic (1, 104, 416, 936 m, ...) with a fog layer or without, so one that fades in steps nothing
double multiple_row(const Atmosphere& a, double r) { return std::sqrt(std::clamp((r - a.planet_radius) / (a.top_radius - a.planet_radius), 0.0, 1.0)); }
double multiple_height(const Atmosphere& a, double row) { return std::max(1.0, row * row * (a.top_radius - a.planet_radius) - 1.0); }
// A cubic B-spline in solar elevation below the horizon, linear by day.
template <typename Row>
V solar_row(const Row& row, std::uint32_t n, double mu) {
    const double x = std::clamp(mu * 0.5 + 0.5, 0.0, 1.0) * (n - 1);
    const auto i = std::min(static_cast<std::uint32_t>(x), n - 2);
    const double f = x - i, g = 1 - f;
    const V b = row(i), c = row(i + 1);
    const V linear = b * g + c * f;
    if (mu >= 0) return linear;
    const V a = row(i == 0 ? 0 : i - 1), d = row(i + 2);
    const double u = std::min(1.0, -mu * (n - 1));
    const double blend = u * u * (3 - 2 * u);
    const V curve = a * (g * g * g) + b * (4 - 6 * f * f + 3 * f * f * f) + c * (4 - 6 * g * g + 3 * g * g * g) + d * (f * f * f);
    return linear * (1 - blend) + curve * (blend / 6);
}

V lookup_multiple(const AtmosphereTables& t, double r, double mu_sun) {
    constexpr auto w = AtmosphereTables::kMultiW, h = AtmosphereTables::kMultiH;
    const double row = multiple_row(t.atmosphere, r) * (h - 1);
    const auto y = std::min(static_cast<std::uint32_t>(row), h - 2);
    const double f = row - y;
    const auto texel = [&](std::uint32_t at) { return [&, at](std::uint32_t x) { return of(t.multiple[at * w + x]); }; };
    return solar_row(texel(y), w, mu_sun) * (1 - f) + solar_row(texel(y + 1), w, mu_sun) * f;
}
// how that light lies: x its lean, above 0 where more comes from above, y its flatness, below 0 where it comes from the sides
V lookup_moments(const AtmosphereTables& t, double r, double mu_sun) {
    constexpr auto w = AtmosphereTables::kMultiW, h = AtmosphereTables::kMultiH;
    const double row = multiple_row(t.atmosphere, r) * (h - 1);
    const auto y = std::min(static_cast<std::uint32_t>(row), h - 2);
    const double f = row - y;
    const auto texel = [&](std::uint32_t at) { return [&, at](std::uint32_t x) { const auto& m = t.moments[at * w + x]; return V{static_cast<double>(m.lean), static_cast<double>(m.flat)}; }; };
    return solar_row(texel(y), w, mu_sun) * (1 - f) + solar_row(texel(y + 1), w, mu_sun) * f;
}
double legendre2(double c) { return 1.5 * c * c - 0.5; }
// the table's light a medium sends along a ray of zenith cosine `up`, by the first two moments of the light and of the air's phases
V rest_scattered(const AtmosphereTables& t, double r, double mu_sun, double up, const Medium& md) {
    const V m = lookup_moments(t, r, mu_sun);
    const double g = t.atmosphere.mie_g, flat = legendre2(up) * m.y;
    return lookup_multiple(t, r, mu_sun) * (md.rayleigh * (1.0 + 0.5 * flat) + md.mie * std::max(1.0 + 3.0 * g * up * m.x + 5.0 * g * g * flat, 0.0));
}

constexpr double kEven = 1.0 / (4.0 * kPi), kLeastG = 1e-3;  // an even haze sends nothing on

// The share of a lobe of asymmetry g from a body at zenith cosine mu that stays on the way down (manual 38, "The light the haze sends on"):
// Wiscombe and Grams' backscattered fraction by its odd Legendre terms, against the even part's half.
double onward_share(double g, double mu) {
    double before = 1, here = mu, zero = 1, power = g, sum = 0;  // P(l-1) and P(l) at mu, P(l-1) at 0, g^l
    for (int l = 1; l < 64; l += 2) {
        const double next_zero = -zero * l / (l + 1.0);
        sum += power * (zero - next_zero) * here;
        zero = next_zero; power *= g * g;
        const double even = ((2 * l + 1) * mu * here - l * before) / (l + 1), odd = ((2 * l + 3) * mu * even - (l + 1) * here) / (l + 2);
        before = even; here = odd;
    }
    return std::min(1.0 - 0.5 * (g - sum) / g, 1.0);
}
double lookup_onward(const AtmosphereTables& t, double mu) {
    const double at = std::clamp(mu, 0.0, 1.0) * (AtmosphereTables::kOnwardN - 1);
    const auto i = std::min(static_cast<std::uint32_t>(at), AtmosphereTables::kOnwardN - 2);
    return of(t.onward[i]) * (1.0 - (at - i)) + of(t.onward[i + 1]) * (at - i);
}

// A body's light at a point: its beam, and what the aerosol and the fog layer scattered on forwards on the way there. Of that light `once` to
// `four` were scattered on so often, `rest` oftener; `rest_flat` and `flat` are the second moments of the rest and of all, over g.
struct Arriving { V beam, forward; double once = 1, twice = 0, thrice = 0, four = 0, rest = 0, rest_flat = 0, flat = 1; };
Arriving arriving(const AtmosphereTables& t, double r, double mu) {
    const Atmosphere& a = t.atmosphere;
    Arriving l;
    if (into_ground(r, mu, a.planet_radius)) return l;  // nothing arrives through the planet, and a layer has no depth down there
    if (r > a.top_radius) { l.beam = transmittance_through(t, r, mu); return l; }
    double u = 0, v = 0;
    transmittance_uv(a, r, mu, u, v);
    const V air = bilinear(t.transmittance, AtmosphereTables::kTransmittanceW, AtmosphereTables::kTransmittanceH, u, v);
    const double kept = bilinear(t.kept, AtmosphereTables::kTransmittanceW, AtmosphereTables::kTransmittanceH, u, v);
    const double fog = a.fog_layer > 0 ? a.fog_layer * layer_integral(a, r, mu, 0.0, kInfinity) : 0.0, on = fog * a.fog_layer_albedo * a.mie_g;
    const double through = fog > 0 ? dm::exp(-fog) : 1.0;
    l.beam = air * through;
    if (!(kept > air.y || on > 0)) return l;
    // the parts by Poisson's law of the depth, each less what left upwards: every further scattering takes less, from a steeper way
    const double g = a.mie_g, depth = dm::log(kept / air.y) + on, none = air.y / kept * (on > 0 ? dm::exp(-on) : 1.0), any = depth > 1e-5 ? (1.0 - none) / depth : 1.0 - 0.5 * depth;
    const double once = none / any, twice = once * depth / 2.0, thrice = twice * depth / 3.0, four = thrice * depth / 4.0;
    const double even = dm::exp(-(1.0 - g) * depth), flat = depth > 1e-5 ? (even - none) / (g * depth * any) : 1.0;
    const double stays = lookup_onward(t, mu), half = std::sqrt(stays), quarter = std::sqrt(half), last = stays * stays * quarter;
    l.once = once * stays; l.twice = twice * stays * half; l.thrice = thrice * stays * half * quarter; l.four = four * stays * stays;
    l.rest = std::max(1.0 - once - twice - thrice - four, 0.0) * last;
    l.rest_flat = std::max(flat - once - g * (twice + g * (thrice + g * four)), 0.0) * last;
    const double all = l.once + l.twice + l.thrice + l.four + l.rest, over = 1.0 / all;
    l.once *= over; l.twice *= over; l.thrice *= over; l.four *= over; l.rest *= over; l.rest_flat *= over;
    l.flat = l.once + g * (l.twice + g * (l.thrice + g * l.four)) + l.rest_flat;
    l.forward = air * (all * std::max(kept * (fog > 0 ? dm::exp(on - fog) : 1.0) - air.y * through, 0.0) / air.y);
    return l;
}
// How the haze and the air scatter that light into a view at cosine `c` to the body: light scattered on n times leaves the haze as a lobe of
// g^(n+1) less the even part, which the table holds.
struct Forwards {
    double once = 0, twice = 0, thrice = 0, four = 0, rest = 0, flat = 0, air = 0;
    Forwards(double g, double c) {
        const auto lobe = [&](double wide, double back) {
            const double d = 1.0 + wide * wide - 2.0 * wide * c;
            return kEven * (back * (1.0 - wide * wide) / (d * std::sqrt(d)) - back + 1.0);
        };
        const double g2 = g * g;
        once = lobe(g2, 1.0 / g); twice = lobe(g2 * g, 1.0 / g2); thrice = lobe(g2 * g2, 1.0 / (g2 * g)); four = lobe(g2 * g2 * g, 1.0 / (g2 * g2));
        rest = kEven * (1.0 + 3.0 * g * c); flat = kEven * 5.0 * g2 * g * legendre2(c); air = 0.5 * g * legendre2(c);
    }
    double mie(const Arriving& l) const { return l.once * once + l.twice * twice + l.thrice * thrice + l.four * four + l.rest * rest + l.rest_flat * flat; }
    double rayleigh(const Arriving& l) const { return kEven * (1.0 + air * l.flat); }
};

// the radius and the zenith cosine of a point at distance s along a ray from radius r, zenith cosine mu
void along(double r, double mu, double s, double& r_s, double& mu_s_ray) {
    r_s = std::sqrt(r * r + s * s + 2.0 * r * mu * s);
    mu_s_ray = (r * mu + s) / r_s;
}

// the clouds' shade at a height: their light below the base, all of it from the top
double shade_at(const CloudShade* shade, double h) {
    if (shade == nullptr || !(shade->light < 1.0) || h >= shade->top) return 1.0;
    if (h <= shade->base) return shade->light;
    return shade->light + (1.0 - shade->light) * (h - shade->base) / (shade->top - shade->base);
}

// the clear sky's illuminance on level ground per unit illuminance by the body's zenith cosine there
V lookup_ground_sky(const AtmosphereTables& t, double mu) {
    return solar_row([&](std::uint32_t x) { return of(t.ground_sky[x]); }, AtmosphereTables::kGroundSkyN, mu);
}

// the share of a body's light at a height that comes as a beam: a closed deck spreads it over the sky, the gaps of a broken one do not; from
// below the deck hides the air over it, so the whole ray counts as under it
double beam_at(const CloudShade* shade, double h, double from) {
    if (shade == nullptr || !(shade->beam < 1.0)) return 1.0;
    const auto over = [&](double at) { return std::clamp((at - shade->base) / (shade->top - shade->base), 0.0, 1.0); };
    return shade->beam + (1.0 - shade->beam) * over(h) * over(from);
}

struct March { V luminance; V throughput{1, 1, 1}; V ground; V depth; };
// One ray from radius r (the camera on +y) along `dir`, lit by a body towards `light` of unit illuminance, from the top's entry above it.
// With an even phase the light sent on forwards counts as the body's; `from` holds the light where the ray's own air is another.
March march(const AtmosphereTables& t, double r, V dir, V light, int steps, bool uniform_phase, bool with_multiple, bool ground, const CloudShade* shade = nullptr, V* shares = nullptr, const AtmosphereTables* from = nullptr) {
    const Atmosphere& a = t.atmosphere;
    const double mu = dir.y;
    const double t_ground = ray_ground(r, mu, a.planet_radius);
    const double t_start = r > a.top_radius ? std::max(0.0, ray_sphere(r, mu, a.top_radius)) : 0.0;
    double t_max = t_ground > 0 ? t_ground : ray_exit(r, mu, a.top_radius);
    March m;
    if (t_max <= t_start || (r > a.top_radius && t_start <= 0)) return m;
    t_max = std::min(t_max, t_start + 9000000.0);
    const double c = dot(dir, light);
    const double rp = rayleigh_phase(c), mp = mie_phase(static_cast<double>(a.mie_g), c);
    const Forwards forwards(std::max(a.mie_g, kLeastG), c);
    double prev = t_start;
    const bool layer = a.fog_layer > 0, dense_far = t_ground > 0 && r - a.planet_radius > a.rayleigh_height;
    const auto height_at = [&](double s) { return std::sqrt(std::max(0.0, r * r + s * s + 2.0 * r * mu * s)) - a.planet_radius; };
    const double lowest = -r * mu;
    LayerPoint start = layer_point(a, height_at(t_start));
    for (int i = 0; i < steps; ++i) {
        // quadratic steps, short where the air is dense: near the camera, or near the ground for a ray down from above 8 km
        const double f1 = (static_cast<double>(i) + 1.0) / steps;
        const double ti = t_start + (t_max - t_start) * (dense_far ? 1.0 - (1.0 - f1) * (1.0 - f1) : f1 * f1);
        const double dt = ti - prev;
        const double tm = prev + dt * 0.5;
        const double t0 = prev;
        prev = ti;
        // the sample point: the camera at (0, r, 0)
        const V p = V{0, r, 0} + dir * tm;
        const double pr = std::sqrt(dot(p, p));
        const V up_v = p * (1.0 / pr);
        const double mu_light = dot(up_v, light);
        // Rayleigh's and the aerosol's mean over the step, so a layer thinner than the step keeps its column
        const LayerPoint end = layer_point(a, height_at(ti));
        double dr = 0, dmie = 0;
        if (lowest > t0 && lowest < ti) {
            // the step round the ray's lowest point, where its height bends most: in closed form
            dr = layer_integral(a.planet_radius, a.rayleigh_height, r, mu, t0, ti) / dt;
            dmie = layer_integral(a.planet_radius, a.mie_height, r, mu, t0, ti) / dt;
        } else {
            layer_step(a, start, end, dr, dmie);
        }
        start = end;
        Medium md = medium_of(a, dr, dmie, pr - a.planet_radius);
        const double mie_ext = static_cast<double>(a.mie_scattering + a.mie_absorption) * dmie;
        V medium = md.rayleigh + V{mie_ext, mie_ext, mie_ext};
        if (layer && dt > 0) {
            // the fog layer's mean over the step in closed form: its extinction, and the scattering of it with the aerosol's phase
            const double k = a.fog_layer * layer_integral(a, r, mu, t0, ti) / dt;
            const double fog_sc = k * a.fog_layer_albedo;
            md.extinction = md.extinction + V{k, k, k};
            medium = medium + V{k, k, k};
            md.scattering = md.scattering + V{fog_sc, fog_sc, fog_sc};
            md.mie = md.mie + V{fog_sc, fog_sc, fog_sc};
        }
        m.depth = m.depth + medium * dt;  // no ozone
        const V step_t = vexp(md.extinction * -dt);
        // the body behind the planet: no direct light here
        const double lit = shade_at(shade, pr - a.planet_radius);
        const Arriving light_here = arriving(from != nullptr ? *from : t, pr, mu_light);
        const V to_light = (uniform_phase ? light_here.beam + light_here.forward : light_here.beam) * lit;
        const double beam = beam_at(shade, pr - a.planet_radius, r - a.planet_radius);
        const auto spread = [&](double phase) { return beam < 1.0 ? kEven + (phase - kEven) * beam : phase; };
        V s = to_light * (uniform_phase ? md.scattering * kEven : md.rayleigh * spread(rp) + md.mie * spread(mp));
        if (with_multiple) {
            s = s + (rest_scattered(t, pr, mu_light, dot(up_v, dir), md) + light_here.forward * (md.rayleigh * spread(forwards.rayleigh(light_here)) + md.mie * spread(forwards.mie(light_here)))) * lit;
            s = {std::max(s.x, 0.0), std::max(s.y, 0.0), std::max(s.z, 0.0)};
        }
        const auto integrate = [&](V x) { return V{md.extinction.x > 0 ? (x.x - x.x * step_t.x) / md.extinction.x : 0, md.extinction.y > 0 ? (x.y - x.y * step_t.y) / md.extinction.y : 0, md.extinction.z > 0 ? (x.z - x.z * step_t.z) / md.extinction.z : 0}; };
        if (shares != nullptr) {
            const V share = m.throughput * integrate(md.scattering);
            const double row = multiple_row(a, pr) * (AtmosphereTables::kMultiH - 1);
            const auto low = std::min(static_cast<std::uint32_t>(row), AtmosphereTables::kMultiH - 2);
            shares[low] = shares[low] + share * (1.0 - (row - low));
            shares[low + 1] = shares[low + 1] + share * (row - low);
        }
        m.luminance = m.luminance + m.throughput * integrate(s);
        m.throughput = m.throughput * step_t;
    }
    if (ground && t_ground > 0) {
        const V p = V{0, r, 0} + dir * t_ground;
        const V n = normalize(p);
        const double mu_light = dot(n, light);
        const Arriving here = arriving(from != nullptr ? *from : t, a.planet_radius, mu_light);
        const V tl = (uniform_phase ? here.beam + here.forward : here.beam) * shade_at(shade, 0.0);
        V lit = tl * (std::max(0.0, mu_light) / kPi);
        // the sky's light on the ground beside the body's, once its table exists (the multiple-scattering table's bounce is the body's alone)
        if (!t.ground_sky.empty()) lit = lit + lookup_ground_sky(t, mu_light) * (shade_at(shade, 0.0) / kPi);
        m.ground = lit * m.throughput * of(a.ground_albedo);
        if (shares != nullptr) shares[AtmosphereTables::kMultiH] = shares[AtmosphereTables::kMultiH] + m.throughput;
        m.luminance = m.luminance + m.ground;
    }
    return m;
}

// The light of every order at the table's rows and the light the ground throws back, the last unknown: psi = light + share psi, solved for
// all columns at once. No share is negative and a row's sum to less than 1, so the elimination needs no pivoting (manual 38, "Every order at once").
constexpr std::uint32_t kUnknowns = AtmosphereTables::kMultiH + 1;
void solve_orders(std::vector<V>& share, std::vector<V>& light) {
    constexpr std::uint32_t N = kUnknowns, W = AtmosphereTables::kMultiW;
    const auto over = [](V a, V b) { return V{a.x / b.x, a.y / b.y, a.z / b.z}; };
    for (std::uint32_t y = 0; y < N; ++y)
        for (std::uint32_t k = 0; k < N; ++k) share[y * N + k] = V{y == k ? 1.0 : 0.0, y == k ? 1.0 : 0.0, y == k ? 1.0 : 0.0} + share[y * N + k] * -1.0;
    for (std::uint32_t k = 0; k < N; ++k) {
        V& pivot = share[k * N + k];
        pivot = {std::max(pivot.x, 1e-6), std::max(pivot.y, 1e-6), std::max(pivot.z, 1e-6)};
        for (std::uint32_t y = k + 1; y < N; ++y) {
            const V part = over(share[y * N + k], pivot) * -1.0;
            for (std::uint32_t i = k + 1; i < N; ++i) share[y * N + i] = share[y * N + i] + part * share[k * N + i];
            for (std::uint32_t x = 0; x < W; ++x) light[y * W + x] = light[y * W + x] + part * light[k * W + x];
        }
    }
    for (std::uint32_t y = N; y-- > 0;) {
        for (std::uint32_t x = 0; x < W; ++x) {
            V sum = light[y * W + x];
            for (std::uint32_t k = y + 1; k < N; ++k) sum = sum + share[y * N + k] * light[k * W + x] * -1.0;
            light[y * W + x] = over(sum, share[y * N + y]);
        }
    }
}

// The air the table's rays gather in: light the aerosol, the haze and the fog layer scatter on forwards counts as not scattered, so of their
// scattering 1 - g is left, which is even (manual 38, "Every order at once").
Atmosphere gathering_air(const Atmosphere& a) {
    Atmosphere g = a;
    const double even = 1.0 - a.mie_g;
    g.mie_scattering = a.mie_scattering * even;
    g.haze_scattering = a.haze_scattering * even;
    const double left = 1.0 - a.fog_layer_albedo * a.mie_g;
    g.fog_layer = a.fog_layer * left;
    g.fog_layer_albedo = a.fog_layer_albedo * even / left;
    return g;
}

V sun_vector(double mu) { return {0, mu, std::sqrt(std::max(0.0, 1.0 - mu * mu))}; }

// the length of a ray's part from 0 to `end` inside a sphere of radius R
double chord(double r, double mu, double R, double end) {
    const double disc = r * r * (mu * mu - 1.0) + R * R;
    if (disc <= 0) return 0.0;
    const double s = std::sqrt(disc);
    return std::max(0.0, std::min(-r * mu + s, end) - std::max(-r * mu - s, 0.0));
}

// the default Sky's clear air at the zenith from sea level (green), which `zenith` of the airglow is seen through
constexpr double kAirglowClearAir = 0.86353;
// The airglow: a shell from 85 to 95 km, its path over the zenith's (van Rhijn), through the air in front of it (manual 38)
V airglow_luminance(const AtmosphereTables& t, double r, V dir, double zenith) {
    const Atmosphere& a = t.atmosphere;
    const double ground = ray_ground(r, dir.y, a.planet_radius);
    const double end = ground > 0 ? ground : kInfinity;
    const double path = chord(r, dir.y, a.planet_radius + 95000.0, end) - chord(r, dir.y, a.planet_radius + 85000.0, end);
    if (!(path > 0)) return {};
    const V air = r - a.planet_radius > 85000.0 ? V{1, 1, 1} : transmittance_through(t, r, dir.y);
    const double k = zenith * path / 10000.0 / kAirglowClearAir;
    return V{0.82 / 0.9516, 1.0 / 0.9516, 0.86 / 0.9516} * air * k;
}
}  // namespace

float fog_medium(const ResolvedWeather& weather) { return std::max(0.0f, weather.fog_density) + static_cast<float>(rain_extinction(static_cast<double>(rain_even(weather)))); }

Vec3 air_albedo(const Atmosphere& a) {
    const Medium air = sample(a, 0);
    const double layer = std::max(a.fog_layer, 0.0), white = layer * std::clamp(a.fog_layer_albedo, 0.0, 1.0);
    const auto share = [&](double scatters, double takes) { return takes + layer > 0 ? std::clamp((scatters + white) / (takes + layer), 0.0, 1.0) : 0.0; };
    return to(V{share(air.scattering.x, air.extinction.x), share(air.scattering.y, air.extinction.y), share(air.scattering.z, air.extinction.z)});
}

Atmosphere air_over_rain(Atmosphere a, const ResolvedWeather& weather) {
    if (!weather.present) return a;
    const double takes = static_cast<double>(fog_medium(weather)) - static_cast<double>(std::max(0.0f, weather.fog_density));
    a.mie_scattering -= takes;
    a.haze_scattering -= takes;
    return a;
}

Atmosphere atmosphere_of(const Sky& sky, const ResolvedWeather& weather) {
    Atmosphere a;
    const float r = std::max(0.0f, sky.rayleigh), m = std::max(0.0f, sky.turbidity), o = std::max(0.0f, sky.ozone);
    a.rayleigh_scattering = {a.rayleigh_scattering.x * r, a.rayleigh_scattering.y * r, a.rayleigh_scattering.z * r};
    // the aerosol: its grey extinction at sea level times the turbidity, split by its albedo; the tint colours what scatters
    const double extinction = (a.mie_scattering + a.mie_absorption) * static_cast<double>(m);
    const double albedo = static_cast<double>(std::clamp(sky.aerosol_albedo, 0.0f, 1.0f));
    const double haze = weather.present ? static_cast<double>(fog_medium(weather)) : 0.0;
    // the Weather's medium is the low aerosol: its fog and rain add their extinction at sea level to the clear air's, as scattering (droplets)
    a.mie_scattering = extinction * albedo + haze;
    a.mie_absorption = extinction - extinction * albedo;
    a.haze_scattering = haze;
    const double reach = albedo > 0 ? 1.0 / albedo : 1.0;
    const auto tint = [&](float c) { return static_cast<float>(std::clamp(static_cast<double>(c), 0.0, reach)); };
    a.mie_tint = {tint(sky.aerosol_tint.r), tint(sky.aerosol_tint.g), tint(sky.aerosol_tint.b)};
    a.mie_height = static_cast<double>(std::clamp(sky.aerosol_height, 100.0f, 20000.0f));
    a.mie_g = static_cast<double>(std::clamp(sky.aerosol_anisotropy, 0.0f, 0.95f));
    a.ozone_absorption = {a.ozone_absorption.x * o, a.ozone_absorption.y * o, a.ozone_absorption.z * o};
    a.ground_albedo = {sky.ground_albedo.r, sky.ground_albedo.g, sky.ground_albedo.b};
    if (weather.present) {
        // the fog layer beside the aerosol: its own scale height and albedo, the same law in the sky, the sun's light and the opaques' fog
        a.fog_layer = static_cast<double>(std::max(0.0f, weather.fog_layer_density));
        a.fog_layer_height = static_cast<double>(std::max(1.0f, weather.fog_layer_height));
        a.fog_layer_albedo = static_cast<double>(std::clamp(weather.fog_layer_albedo, 0.0f, 1.0f));
    }
    return a;
}

// from this coverage on a deck closes, the alto shell's
constexpr float kDeckFrom = 0.6f;
CloudShade cloud_shade(const ResolvedWeather& weather) {
    CloudShade s;
    if (!weather.present) return s;
    s.base = static_cast<double>(weather.cloud_altitude);
    s.top = s.base + static_cast<double>(std::max(1.0f, weather.cloud_thickness));
    s.light = static_cast<double>(std::clamp(weather.lighting, 0.0f, 1.0f));
    s.beam = 1.0 - static_cast<double>(std::clamp((weather.cloud_coverage - kDeckFrom) / (1.0f - kDeckFrom), 0.0f, 1.0f));
    return s;
}

Vec3 AtmosphereTables::transmittance_at(float radius, float mu) const { return to(transmittance_through(*this, static_cast<double>(radius), static_cast<double>(mu))); }
Vec3 AtmosphereTables::multiple_at(float radius, float mu_sun) const {
    // the forward light spread evenly, read at the table's rows like the rest
    const double r = static_cast<double>(radius), mu = static_cast<double>(mu_sun), row = multiple_row(atmosphere, r) * (kMultiH - 1);
    const double low = std::min(std::floor(row), static_cast<double>(kMultiH - 2));
    const auto forward = [&](double at) {
        const double rr = atmosphere.planet_radius + multiple_height(atmosphere, at / (kMultiH - 1));
        return arriving(*this, rr, mu).forward * kEven;
    };
    return to(lookup_multiple(*this, r, mu) + forward(low) * (1.0 - (row - low)) + forward(low + 1.0) * (row - low));
}

AtmosphereTables build_tables(const Atmosphere& atmosphere) {
    JAGE_PROFILE_ZONE("weather.atmosphere", "weather");
    AtmosphereTables t;
    t.atmosphere = atmosphere;
    const Atmosphere& a = t.atmosphere;
    constexpr std::uint32_t TW = AtmosphereTables::kTransmittanceW, TH = AtmosphereTables::kTransmittanceH;
    t.transmittance.assign(std::size_t{TW} * TH, Vec3{});
    AtmosphereTables thin;  // the gathering rays' air and what it lets through
    thin.atmosphere = gathering_air(a);
    thin.transmittance.assign(std::size_t{TW} * TH, Vec3{});
    t.kept.assign(std::size_t{TW} * TH, 0.0f);
    for (std::uint32_t i = 0; i < AtmosphereTables::kOnwardN; ++i) t.onward.push_back(static_cast<float>(onward_share(std::max(a.mie_g, kLeastG), static_cast<double>(i) / (AtmosphereTables::kOnwardN - 1))));
    // every texel on its own, rows on the job system: the same bits for any worker count
    jobs::Counter rows_done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.transmittance", "weather", TH, 4, [&](std::size_t b, std::size_t e) {
        for (std::size_t y = b; y < e; ++y) {
            for (std::uint32_t x = 0; x < TW; ++x) {
                double r = 0, mu = 0;
                transmittance_rmu(a, static_cast<double>(x) / (TW - 1), static_cast<double>(y) / (TH - 1), r, mu);
                V kept;
                t.transmittance[y * TW + x] = to(air_column(a, r, mu, &kept));
                thin.transmittance[y * TW + x] = to(kept);
                t.kept[y * TW + x] = static_cast<float>(kept.y);
            }
        }
    }, &rows_done, nullptr, false});
    jobs::wait(rows_done);
    constexpr std::uint32_t MW = AtmosphereTables::kMultiW, MH = AtmosphereTables::kMultiH, N = kUnknowns;
    std::vector<V> light_of(std::size_t{MW} * N), shares(std::size_t{N} * N), turn_light(std::size_t{MW} * MH), turn_shares(std::size_t{MH} * N);
    jobs::Counter multi_done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.multiple_scattering", "weather", MH, 1, [&](std::size_t b, std::size_t e) {
        for (std::size_t y = b; y < e; ++y) {
            for (std::uint32_t x = 0; x < MW; ++x) {
                const double mu_sun = static_cast<double>(x) / (MW - 1) * 2.0 - 1.0;
                const double r = a.planet_radius + multiple_height(a, static_cast<double>(y) / (MH - 1));
                const V light = sun_vector(mu_sun);
                V lum{}, turn{};
                constexpr int kSqrt = 8;
                for (int i = 0; i < kSqrt; ++i) {
                    for (int j = 0; j < kSqrt; ++j) {
                        const double theta = 2.0 * kPi * (static_cast<double>(i) + 0.5) / kSqrt;
                        const double phi = dm::acos(1.0 - 2.0 * (static_cast<double>(j) + 0.5) / kSqrt);
                        const V dir{dm::cos(theta) * dm::sin(phi), dm::cos(phi), dm::sin(theta) * dm::sin(phi)};
                        // what a ray gathers from each row is the same for every sun: the first column's rays keep it
                        V gathered[N];
                        const V l = march(thin, r, dir, light, 20, true, false, true, nullptr, x == 0 ? gathered : nullptr, &t).luminance * (1.0 / (kSqrt * kSqrt));
                        lum = lum + l;
                        const V turned{dir.y, legendre2(dir.y)};
                        turn = turn + turned * l.y;
                        for (std::uint32_t k = 0; x == 0 && k < N; ++k) {
                            shares[y * N + k] = shares[y * N + k] + gathered[k] * (1.0 / (kSqrt * kSqrt));
                            turn_shares[y * N + k] = turn_shares[y * N + k] + turned * (gathered[k].y / (kSqrt * kSqrt));
                        }
                    }
                }
                light_of[y * MW + x] = lum;
                turn_light[y * MW + x] = turn;
            }
        }
    }, &multi_done, nullptr, false});
    jobs::wait(multi_done);
    // what the ground throws back of the sky's light, even over it: cosine weighted rays from the ground
    jobs::Counter thrown_done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.ground_light", "weather", MW, 1, [&](std::size_t b, std::size_t e) {
        constexpr int kRings = 8, kRays = 16;
        const V back = of(a.ground_albedo) * (1.0 / (kRings * kRays));
        for (std::size_t x = b; x < e; ++x) {
            const V light = sun_vector(static_cast<double>(x) / (MW - 1) * 2.0 - 1.0);
            for (int i = 0; i < kRings * kRays; ++i) {
                const double c = std::sqrt((static_cast<double>(i / kRays) + 0.5) / kRings), s = std::sqrt(1.0 - c * c), az = 2.0 * kPi * (static_cast<double>(i % kRays) + 0.5) / kRays;
                V gathered[N];
                const V l = march(thin, a.planet_radius + 1.0, V{s * dm::cos(az), c, s * dm::sin(az)}, light, 20, true, false, false, nullptr, x == 0 ? gathered : nullptr, &t).luminance;
                light_of[MH * MW + x] = light_of[MH * MW + x] + back * l;
                for (std::uint32_t k = 0; x == 0 && k < MH; ++k) shares[MH * N + k] = shares[MH * N + k] + back * gathered[k];
            }
        }
    }, &thrown_done, nullptr, false});
    jobs::wait(thrown_done);
    solve_orders(shares, light_of);
    t.multiple.resize(turn_light.size());
    t.moments.resize(turn_light.size());
    for (std::uint32_t y = 0; y < MH; ++y) {
        for (std::uint32_t x = 0; x < MW; ++x) {
            const V all = light_of[y * MW + x];
            V turn = turn_light[y * MW + x];
            for (std::uint32_t k = 0; k < N; ++k) turn = turn + turn_shares[y * N + k] * light_of[k * MW + x].y;
            t.multiple[y * MW + x] = to(all);
            if (all.y > 1e-12) t.moments[y * MW + x] = {static_cast<float>(turn.x / all.y), static_cast<float>(turn.y / all.y)};
        }
    }
    // the clear sky's light on level ground by the body's height, for the planet in the sky-view table: 8 rings of 16 rays, cosine weighted
    constexpr std::uint32_t GN = AtmosphereTables::kGroundSkyN;
    std::vector<Vec3> ground(GN);
    jobs::Counter ground_done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.ground_sky", "weather", GN, 4, [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) {
            const V light = sun_vector(static_cast<double>(i) / (GN - 1) * 2.0 - 1.0);
            constexpr int kRings = 8, kAzimuths = 16;
            V sum{};
            for (int ring = 0; ring < kRings; ++ring) {
                const double c = std::sqrt((static_cast<double>(ring) + 0.5) / kRings), s = std::sqrt(std::max(0.0, 1.0 - c * c));
                for (int j = 0; j < kAzimuths; ++j) {
                    const double az = 2.0 * kPi * (static_cast<double>(j) + 0.5) / kAzimuths;
                    sum = sum + march(t, a.planet_radius + 1.0, V{s * dm::cos(az), c, s * dm::sin(az)}, light, 20, false, true, false).luminance;
                }
            }
            ground[i] = to(sum * (kPi / (kRings * kAzimuths)));
        }
    }, &ground_done, nullptr, false});
    jobs::wait(ground_done);
    t.ground_sky = std::move(ground);
    return t;
}

Vec3 transmittance_towards(const AtmosphereTables& t, float altitude, Vec3 direction) {
    return transmittance_towards(t.atmosphere, altitude, direction);
}

Vec3 transmittance_towards(const Atmosphere& a, float altitude, Vec3 direction) {
    const double r = a.planet_radius + std::max(1.0, static_cast<double>(altitude));
    const V d = normalize(of(direction));
    if (ray_ground(r, d.y, a.planet_radius) > 0) return {};
    // the column itself rather than the table, whose rows near the ground are coarser than a 100 m aerosol
    double rr = r, mu = std::clamp(d.y, -1.0, 1.0);
    if (rr > a.top_radius) {
        const double enter = ray_sphere(rr, mu, a.top_radius);
        if (enter <= 0) return {1, 1, 1};
        const double re = std::sqrt(rr * rr + enter * enter + 2.0 * rr * mu * enter);
        mu = std::clamp((rr * mu + enter) / re, -1.0, 1.0);
        rr = re;
    }
    const V air = air_column(a, rr, mu);
    if (!(a.fog_layer > 0)) return to(air);
    return to(air * dm::exp(-a.fog_layer * layer_integral(a, rr, mu, 0.0, kInfinity)));
}

Vec3 air_transmittance_towards(const Atmosphere& a, float altitude, Vec3 direction) {
    const double r = a.planet_radius + std::max(1.0, static_cast<double>(altitude));
    const V d = normalize(of(direction));
    if (ray_sphere(r, d.y, a.planet_radius) > 0) return {};
    double rr = r, mu = std::clamp(d.y, -1.0, 1.0);
    if (rr > a.top_radius) {
        const double enter = ray_sphere(rr, mu, a.top_radius);
        if (enter <= 0) return {1, 1, 1};
        const double re = std::sqrt(rr * rr + enter * enter + 2.0 * rr * mu * enter);
        mu = std::clamp((rr * mu + enter) / re, -1.0, 1.0);
        rr = re;
    }
    return to(air_column(a, rr, mu));
}

SunShare sun_share(const AtmosphereTables& t, float altitude, Vec3 direction) {
    const Atmosphere& a = t.atmosphere;
    const double h = std::max(1.0, static_cast<double>(altitude)), r = a.planet_radius + h;
    const V d = normalize(of(direction));
    SunShare out;
    out.g = static_cast<float>(a.mie_g);
    if (ray_ground(r, d.y, a.planet_radius) > 0) return out;
    Medium md = sample(a, h);
    if (a.fog_layer > 0) {
        const double k = a.fog_layer * a.fog_layer_albedo * dm::exp(-h / a.fog_layer_height);
        md.mie = md.mie + V{k, k, k};
    }
    const double rest = rest_scattered(t, r, d.y, d.y, md).y + arriving(t, r, d.y).forward.y * kEven * (md.rayleigh.y + md.mie.y);
    if (!(rest > 0)) return out;
    const double through = static_cast<double>(transmittance_towards(t, altitude, direction).y);
    out.rayleigh = static_cast<float>(through * md.rayleigh.y / rest);
    out.aerosol = static_cast<float>(through * md.mie.y / rest);
    return out;
}

RestCurve rest_curve(const AtmosphereTables& t, float sun_y, float top) {
    const Atmosphere& a = t.atmosphere;
    constexpr double kRows = AtmosphereTables::kMultiH - 1;
    const double highest = std::max(multiple_row(a, a.planet_radius + std::max(static_cast<double>(top), 0.0)) * kRows, 6.0), thick = a.top_radius - a.planet_radius;
    RestCurve out;
    for (std::uint32_t i = 0; i < 7; ++i) {
        const double u = (i < 5 ? static_cast<double>(i) : i == 5 ? 2.0 + 0.5 * highest : highest) / kRows;
        const Vec3 v = t.multiple_at(static_cast<float>(a.planet_radius + u * u * thick), sun_y);
        const float c[3] = {v.x, v.y, v.z};
        for (std::uint32_t k = 0; k < 3; ++k) {
            const float log = std::clamp(static_cast<float>(dm::log2(std::max(static_cast<double>(c[k]), 1e-9))), -24.0f, 0.0f);
            const std::uint32_t at = i * 3 + k;
            out.words[at / 2] |= static_cast<std::uint32_t>((log + 24.0f) * (65535.0f / 24.0f) + 0.5f) << ((at & 1u) * 16u);
        }
    }
    out.words[10] |= static_cast<std::uint32_t>(65535.0 * 2.0 / (highest - 4.0) + 0.5) << 16u;
    out.words[11] = std::bit_cast<std::uint32_t>(static_cast<float>(kRows / std::sqrt(thick)));
    return out;
}

Vec3 rest_at(const RestCurve& curve, float altitude) {
    const float row = std::bit_cast<float>(curve.words[11]) * std::sqrt(std::max(altitude, 0.0f)), last = static_cast<float>(curve.words[10] >> 16u) / 65535.0f;
    const float at = std::min(row > 4 ? 4 + (row - 4) * last : row, 6.0f);
    const std::uint32_t low = std::min(static_cast<std::uint32_t>(at), 5u);
    const auto point = [&](std::uint32_t i, std::uint32_t k) {
        const std::uint32_t n = i * 3 + k;
        return dm::exp2f(static_cast<float>((curve.words[n / 2] >> ((n & 1u) * 16u)) & 0xFFFFu) * (24.0f / 65535.0f) - 24.0f);
    };
    const auto read = [&](std::uint32_t k) { return point(low, k) + (point(low + 1, k) - point(low, k)) * (at - static_cast<float>(low)); };
    return {read(0), read(1), read(2)};
}

double fog_layer_span(const Atmosphere& a, double altitude, double mu, double s0, double s1) {
    return layer_integral(a, a.planet_radius + std::max(0.0, altitude), std::clamp(mu, -1.0, 1.0), s0, s1);
}

double fog_layer_column(const Atmosphere& a, double altitude, Vec3 direction) {
    const double r = a.planet_radius + std::max(0.0, altitude);
    const V d = normalize(of(direction));
    if (ray_ground(r, d.y, a.planet_radius) > 0) return 0.0;
    return layer_integral(a, r, d.y, 0.0, kInfinity);
}

Vec3 sky_luminance(const AtmosphereTables& t, float altitude, Vec3 view, Vec3 sun, float illuminance, const CloudShade& shade) {
    const double r = t.atmosphere.planet_radius + std::max(1.0, static_cast<double>(altitude));
    const March m = march(t, r, normalize(of(view)), normalize(of(sun)), 32, false, true, true, &shade);
    return to(m.luminance * static_cast<double>(illuminance));
}

float sky_view_u(float azimuth_from_sun) {
    const double c = dm::cos(static_cast<double>(azimuth_from_sun));
    return static_cast<float>(std::sqrt(std::clamp(-c * 0.5 + 0.5, 0.0, 1.0)));
}

float sky_view_v(float elevation, float horizon) {
    // horizon: the elevation of the geometric horizon (negative above the ground); rows squeezed towards it
    const double zenith = kPi / 2.0 - static_cast<double>(elevation);
    const double horizon_zenith = kPi / 2.0 - static_cast<double>(horizon);
    if (zenith < horizon_zenith) {
        const double c = 1.0 - std::sqrt(std::max(0.0, 1.0 - zenith / horizon_zenith));
        return static_cast<float>(c * 0.5);
    }
    const double beta = kPi - horizon_zenith;
    const double c = std::sqrt(std::clamp((zenith - horizon_zenith) / beta, 0.0, 1.0));
    return static_cast<float>(c * 0.5 + 0.5);
}

SkyViewFrame sky_view_frame(const AtmosphereTables& t, float altitude, Vec3 sun, Vec3 moon, float moon_illuminance) {
    SkyViewFrame f;
    f.altitude = static_cast<float>(std::max(1.0, static_cast<double>(altitude)));
    const double r = t.atmosphere.planet_radius + static_cast<double>(f.altitude);
    const double horizon = -dm::acos(std::clamp(t.atmosphere.planet_radius / r, -1.0, 1.0));
    f.horizon = static_cast<float>(horizon);
    f.horizon_zenith = kPi / 2.0 - horizon;
    // the table is laid out with the first body at azimuth 0 in its own frame: (cos(elevation), sin(elevation), 0)
    const V s = normalize(of(sun));
    const double sun_elev = dm::asin(std::clamp(s.y, -1.0, 1.0));
    f.first[0] = dm::cos(sun_elev); f.first[1] = dm::sin(sun_elev); f.first[2] = 0;
    const V m = normalize(of(moon));
    const double sun_az = dm::atan2(s.z, s.x), moon_az = dm::atan2(m.z, m.x);
    const double moon_elev = dm::asin(std::clamp(m.y, -1.0, 1.0));
    // exact when the second body stands opposite the first, in the plane of symmetry; elsewhere its sky is mirrored
    f.second[0] = dm::cos(moon_elev) * dm::cos(moon_az - sun_az); f.second[1] = dm::sin(moon_elev); f.second[2] = std::fabs(dm::cos(moon_elev) * dm::sin(moon_az - sun_az));
    f.second_lights = moon_illuminance > 0 && moon.y > kSecondBodyBelow;
    return f;
}

Vec3 sky_view_texel(const AtmosphereTables& t, const SkyViewFrame& f, float sun_illuminance, float moon_illuminance, const CloudShade& shade, float airglow, std::uint32_t x, std::uint32_t y, Vec3* air,
                    const SkyViewAmbient* ambient, Vec3* ambient_out) {
    constexpr std::uint32_t W = AtmosphereTables::kViewW, H = AtmosphereTables::kViewH;
    const double r = t.atmosphere.planet_radius + static_cast<double>(f.altitude);
    const double horizon_zenith = f.horizon_zenith;
    const double v = (static_cast<double>(y) + 0.5) / H;
    double zenith = 0;
    if (v < 0.5) { const double c = 1.0 - v * 2.0; zenith = horizon_zenith * (1.0 - c * c); }
    else { const double c = v * 2.0 - 1.0; zenith = horizon_zenith + c * c * (kPi - horizon_zenith); }
    const double elev = kPi / 2.0 - zenith;
    const double u = (static_cast<double>(x) + 0.5) / W;
    const double cos_az = -(u * u * 2.0 - 1.0);
    const double sin_az = std::sqrt(std::max(0.0, 1.0 - cos_az * cos_az));
    const V dir{dm::cos(elev) * cos_az, dm::sin(elev), dm::cos(elev) * sin_az};
    const March ms = march(t, r, dir, V{f.first[0], f.first[1], f.first[2]}, 32, false, true, true, &shade);
    V lum = ms.luminance * static_cast<double>(sun_illuminance), ground = ms.ground * static_cast<double>(sun_illuminance);
    const bool both = ambient != nullptr && ambient_out != nullptr;
    V kept = both ? ms.luminance * static_cast<double>(ambient->first) : V{};
    if (f.second_lights) {
        const March mm = march(t, r, dir, V{f.second[0], f.second[1], f.second[2]}, 12, false, true, true, &shade);
        lum = lum + mm.luminance * static_cast<double>(moon_illuminance);
        ground = ground + mm.ground * static_cast<double>(moon_illuminance);
        if (both) kept = kept + mm.luminance * static_cast<double>(ambient->second);
    }
    // the airglow passes a deck above the camera as the bodies' light does: its share
    if (airglow > 0) {
        const V glow = airglow_luminance(t, r, dir, static_cast<double>(airglow)) * shade_at(&shade, r - t.atmosphere.planet_radius);
        lum = lum + glow;
        if (both) kept = kept + glow;
    }
    if (both) *ambient_out = to(kept);
    if (air != nullptr) {
        const V light = lum + ground * -1.0;
        const auto per_opacity = [](double l, double depth) { const double opacity = 1.0 - dm::exp(-depth); return opacity > 1e-9 ? l / opacity : 0.0; };
        *air = to(V{per_opacity(light.x, ms.depth.x), per_opacity(light.y, ms.depth.y), per_opacity(light.z, ms.depth.z)});
    }
    return to(lum);
}

SkyView build_sky_view(const AtmosphereTables& t, float altitude, Vec3 sun, float sun_illuminance, Vec3 moon, float moon_illuminance, const CloudShade& shade, float airglow,
                       const SkyViewAmbient* ambient) {
    JAGE_PROFILE_ZONE("weather.sky_view", "weather");
    SkyView out;
    constexpr std::uint32_t W = AtmosphereTables::kViewW, H = AtmosphereTables::kViewH;
    out.luminance.assign(std::size_t{W} * H, Vec3{});
    out.air.assign(std::size_t{W} * H, Vec3{});
    out.altitude = altitude;
    if (ambient != nullptr) out.ambient.assign(std::size_t{W} * H, Vec3{});
    // the second body is marched while either table takes its light
    const SkyViewFrame f = sky_view_frame(t, altitude, sun, moon, ambient != nullptr ? std::max(moon_illuminance, ambient->second) : moon_illuminance);
    out.horizon = f.horizon;
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.sky_view", "weather", H, 4, [&](std::size_t b, std::size_t e) {
        for (std::size_t y = b; y < e; ++y) {
            for (std::uint32_t x = 0; x < W; ++x)
                out.luminance[y * W + x] = sky_view_texel(t, f, sun_illuminance, moon_illuminance, shade, airglow, x, static_cast<std::uint32_t>(y), &out.air[y * W + x], ambient,
                                                          ambient != nullptr ? &out.ambient[y * W + x] : nullptr);
        }
    }, &done, nullptr, false});
    jobs::wait(done);
    return out;
}

namespace {
constexpr std::uint32_t kViewSplit = 8;  // jobs per row of a build on the pool
constexpr std::uint32_t kViewPart = AtmosphereTables::kViewW / kViewSplit;
}  // namespace

std::unique_ptr<SkyViewBuild> start_sky_view(std::shared_ptr<const AtmosphereTables> t, float altitude, Vec3 sun, float sun_illuminance, Vec3 moon, float moon_illuminance,
                                             const CloudShade& shade, float airglow, const SkyViewAmbient* ambient) {
    auto b = std::make_unique<SkyViewBuild>();
    b->tables = std::move(t);
    constexpr std::size_t kTexels = std::size_t{AtmosphereTables::kViewW} * AtmosphereTables::kViewH;
    b->view.luminance.assign(kTexels, Vec3{});
    b->view.air.assign(kTexels, Vec3{});
    b->view.altitude = altitude;
    b->has_ambient = ambient != nullptr;
    if (b->has_ambient) { b->ambient = *ambient; b->view.ambient.assign(kTexels, Vec3{}); }
    b->frame = sky_view_frame(*b->tables, altitude, sun, moon, b->has_ambient ? std::max(moon_illuminance, ambient->second) : moon_illuminance);
    b->view.horizon = b->frame.horizon;
    b->first_illuminance = sun_illuminance;
    b->second_illuminance = moon_illuminance;
    b->shade = shade;
    b->airglow = airglow;
    return b;
}

void submit_sky_view(SkyViewBuild& build, std::uint32_t rows) {
    const std::uint32_t first = build.rows_submitted, end = std::min(AtmosphereTables::kViewH, first + rows);
    if (end <= first) return;
    build.rows_submitted = end;
    SkyViewBuild* b = &build;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.sky_view_part", "weather", std::size_t{end - first} * kViewSplit, 1, [b, first](std::size_t begin, std::size_t stop) {
        constexpr std::uint32_t W = AtmosphereTables::kViewW;
        for (std::size_t i = begin; i < stop; ++i) {
            const auto y = static_cast<std::uint32_t>(first + i / kViewSplit);
            const auto part = static_cast<std::uint32_t>(i % kViewSplit);
            for (std::uint32_t x = part * kViewPart; x < (part + 1) * kViewPart; ++x) {
                const std::size_t at = std::size_t{y} * W + x;
                b->view.luminance[at] = sky_view_texel(*b->tables, b->frame, b->first_illuminance, b->second_illuminance, b->shade, b->airglow, x, y, &b->view.air[at],
                                                       b->has_ambient ? &b->ambient : nullptr, b->has_ambient ? &b->view.ambient[at] : nullptr);
            }
        }
    }, &build.done, nullptr, false});
}

Vec3 sky_irradiance(const AtmosphereTables& t, float altitude, Vec3 sun, float illuminance, const CloudShade& shade) {
    // E = integral of L cos over the hemisphere = half the integral of L over v = cos^2 of the zenith angle and the azimuth: midpoints of both
    constexpr int kRings = 24, kAzimuths = 32;
    V sum{};
    for (int i = 0; i < kRings; ++i) {
        const double c = std::sqrt((static_cast<double>(i) + 0.5) / kRings), s = std::sqrt(std::max(0.0, 1.0 - c * c));
        for (int j = 0; j < kAzimuths; ++j) {
            const double az = 2.0 * kPi * (static_cast<double>(j) + 0.5) / kAzimuths;
            sum = sum + of(sky_luminance(t, altitude, to(V{s * dm::cos(az), c, s * dm::sin(az)}), sun, illuminance, shade));
        }
    }
    return to(sum * (0.5 * 2.0 * kPi / (kRings * kAzimuths)));
}

double visibility(const Atmosphere& a, double altitude) {
    const double h = std::max(0.0, altitude);
    double green = sample(a, h).extinction.y;
    if (a.fog_layer > 0) green += a.fog_layer * dm::exp(-h / a.fog_layer_height);
    return green > 0 ? 3.912 / green : 1e30;
}

Vec3 horizon_haze(const AtmosphereTables& t, float altitude, Vec3 sun, float illuminance, const CloudShade& shade) {
    V sum{};
    constexpr int kN = 16;
    const double e = 2.0 * kPi / 180.0;
    for (int i = 0; i < kN; ++i) {
        const double az = 2.0 * kPi * (static_cast<double>(i) + 0.5) / kN;
        const Vec3 dir = to(V{dm::cos(e) * dm::cos(az), dm::sin(e), dm::cos(e) * dm::sin(az)});
        sum = sum + of(sky_luminance(t, altitude, dir, sun, illuminance, shade));
    }
    return to(sum * (1.0 / kN));
}

}  // namespace jage::weather
