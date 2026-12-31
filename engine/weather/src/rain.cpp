#include "jage/weather/rain.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::weather {
namespace {
constexpr double kDropsPerMm = 8000;  // per m3 and mm of diameter at a size of 0
constexpr float kRainLift = 0.06f;     // cloud_ground.cpp's kLiftBase

float unit01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }
float smooth(float from, float to, float v) { const float t = unit01((v - from) / (to - from)); return t * t * (3.0f - 2.0f * t); }
float lerp(float a, float b, float t) { return a + (b - a) * t; }

std::uint32_t mix32(std::uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
float unit(std::uint32_t h) { return static_cast<float>(mix32(h) >> 8) * (1.0f / 16777216.0f); }

// value noise over a lattice of `period` cells, which repeats with the clouds' noises
float folds(float x, float z, float period, std::uint32_t seed) {
    const float cx = std::floor(x), cz = std::floor(z), fx = x - cx, fz = z - cz;
    const float u = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f), v = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
    const auto wrapped = [period](float c) { const float w = c - std::floor(c / period) * period; return static_cast<std::uint32_t>(w); };
    const auto x0 = wrapped(cx) * 0x9e3779b1u, x1 = wrapped(cx + 1.0f) * 0x9e3779b1u;
    const std::uint32_t r0 = mix32(wrapped(cz) * 0x85ebca77u + seed), r1 = mix32(wrapped(cz + 1.0f) * 0x85ebca77u + seed);
    return lerp(lerp(unit(x0 + r0), unit(x1 + r0), u), lerp(unit(x0 + r1), unit(x1 + r1), u), v);
}

// the weather map's texels as their bytes hold them, kept by place: whoever asks again pays nothing
struct Texel { float reach, offset; };
struct Kept { std::int64_t x = 0, z = 0; std::uint32_t seed = 0; bool set = false; Texel t{}; };
constexpr std::uint32_t kKept = 1024;
// made when a thread first asks: as an array it would be 32 KB of every thread's storage
Kept* kept_texels() {
    thread_local std::vector<Kept> kept(kKept);
    return kept.data();
}
Texel map_texel(Kept* kept, std::uint32_t seed, std::int64_t x, std::int64_t z) {
    Kept& k = kept[mix32(static_cast<std::uint32_t>(x) * 0x9e3779b1u + mix32(static_cast<std::uint32_t>(z) * 0x85ebca77u + seed)) % kKept];
    if (!k.set || k.x != x || k.z != z || k.seed != seed) {
        const WeatherMapTexel m = weather_map_texel(WeatherMapInputs{seed, 0.0f}, (static_cast<double>(x) + 0.5) * WeatherMap::kTexel, (static_cast<double>(z) + 0.5) * WeatherMap::kTexel);
        const auto held = [](float metres) { return WeatherMap::kFar - static_cast<float>(static_cast<std::uint8_t>(unit01((WeatherMap::kFar - metres) / WeatherMap::kSpan) * 255.0f + 0.5f)) / 255.0f * WeatherMap::kSpan; };
        k = {x, z, seed, true, {held(m.reach), held(m.offset)}};
    }
    return k.t;
}
Texel map_read(std::uint32_t seed, double x, double z) {
    const double u = x / WeatherMap::kTexel - 0.5, v = z / WeatherMap::kTexel - 0.5, fu = std::floor(u), fv = std::floor(v);
    const auto i = static_cast<std::int64_t>(fu), k = static_cast<std::int64_t>(fv);
    const auto s = static_cast<float>(u - fu), t = static_cast<float>(v - fv);
    Kept* const kept = kept_texels();
    const Texel a = map_texel(kept, seed, i, k), b = map_texel(kept, seed, i + 1, k), c = map_texel(kept, seed, i, k + 1), d = map_texel(kept, seed, i + 1, k + 1);
    return {lerp(lerp(a.reach, b.reach, s), lerp(c.reach, d.reach, s), t), lerp(lerp(a.offset, b.offset, s), lerp(c.offset, d.offset, s), t)};
}
}  // namespace

double drop_slope(double rain) noexcept { return 4.1 * core::detmath::pow(kHeaviestRain * std::max(rain, 1e-4), -0.21); }

double drops_over(double rain, double millimetres) noexcept {
    if (!(rain > 0)) return 0;
    const double slope = drop_slope(rain);
    return kDropsPerMm / slope * core::detmath::exp(-slope * std::max(millimetres, 0.0));
}

double drop_fall(double millimetres) noexcept { return std::max(9.65 - 10.3 * core::detmath::exp(-0.6 * millimetres), 0.0); }

double rain_extinction(double rain) noexcept {
    if (!(rain > 0)) return 0;
    const double slope = drop_slope(rain);
    return 0.25 * std::numbers::pi * kDropsPerMm * 2 / (slope * slope * slope) * 1e-6;
}

float rain_share(float coverage, float reach, float offset, float below, float fold, float soft) noexcept {
    const float closed = smooth(kRainClosed[0], kRainClosed[1], coverage);
    if (closed >= 1.0f) return 1.0f;
    if (!(coverage > 0.0f)) return 0.0f;
    // a cloud's radius counts to the outline its notches are cut from (clouds.slang's kHeapWiden)
    const float most = cloud_reach(coverage), dried = unit01(below / kRainDries);
    const float cloud = smooth(-soft, kRainRim + soft, most - reach - kRainRimLost * dried) * smooth(kRainCloud[0], kRainCloud[1], most + 75.0f - offset) * (1.0f - (1.0f - fold) * lerp(kRainFoldHigh, 1.0f, dried));
    return lerp(cloud, 1.0f, closed);
}

std::uint32_t rain_fold_seed(std::uint32_t seed) noexcept { return mix32(seed + 401u) >> 8; }

float rain_fold(std::uint32_t seed, double x, double z) noexcept {
    constexpr double kPeriod = 24000;  // m, the clouds' noises'
    const auto px = static_cast<float>(x - std::floor(x / kPeriod) * kPeriod), pz = static_cast<float>(z - std::floor(z / kPeriod) * kPeriod);
    const float n = 0.68f * folds(px / 480.0f, pz / 480.0f, 50.0f, seed + 1u) + 0.32f * folds(px / 200.0f, pz / 200.0f, 120.0f, seed + 2u);
    return lerp(0.3f, 1.0f, smooth(0.25f, 0.7f, n));
}

float rain_base(const ResolvedWeather& w) noexcept { return cloud_type_column(cloud_type_columns(w.cloud_altitude, w.cloud_thickness), w.cloud_type).base; }

RainOver rain_over(const CloudSky& sky, double x, double z) {
    const ResolvedWeather& w = sky.weather;
    const CloudCover c = cloud_cover_at(w, sky.zones, x, z);
    const float set = rain_base(w), base = sky.zones.empty() || c.rise == 1.0f ? set : std::max(set * c.rise, 100.0f);
    if (sky.ground == nullptr) return {c.coverage, base};
    CloudLand land = cloud_land(w, c, 1.0f, 0);
    land.spread = land.stands = 0;
    const CloudGroundTexel under = cloud_ground_at(*sky.ground, x, z);
    const CloudPlace p = cloud_place(&under, land, c.coverage, base);
    return {p.coverage, p.base};
}

RainOver rain_most(const CloudSky& sky) {
    const ResolvedWeather& w = sky.weather;
    RainOver most;
    float terrain = 0;
    const auto take = [&](const CloudCover& c) {
        const float cover = cloud_most_coverage(sky.ground, cloud_land(w, c, 1.0f, 0), c.coverage), base = std::max(rain_base(w) * c.rise, 100.0f);
        most = {std::max(most.coverage, cover), std::max(most.base, base)};
        terrain = std::max(terrain, c.terrain);
    };
    take({w.cloud_coverage, 0, 0, 1, w.cloud_terrain, w.cloud_peaks});
    for (const ResolvedZone& z : sky.zones) take({z.weather.cloud_coverage, 0, 0, z.weather.cloud_altitude / std::max(w.cloud_altitude, 1.0f), z.weather.cloud_terrain, z.weather.cloud_peaks});
    if (sky.ground == nullptr || !sky.ground->ground) return most;
    const CloudGround& g = *sky.ground->ground;
    most.base += (w.cloud_altitude_above == CloudHeight::Ground ? std::max(g.valley_high, 0.0f) : 0.0f) + terrain * kRainLift * g.most_relief;
    return most;
}

float rain_share_at(const CloudSky& sky, double x, double y, double z) {
    const ResolvedWeather& w = sky.weather;
    const RainOver over = rain_over(sky, x, z);
    if (over.coverage >= kRainClosed[1]) return 1.0f;
    const double below = std::max(static_cast<double>(over.base) - y, 0.0), falls = below * kRainTrails;
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    const double px = x + sky.drift[0] + static_cast<double>(wind.x) * falls, pz = z + sky.drift[1] + static_cast<double>(wind.z) * falls;
    const Texel t = map_read(w.seed, px, pz);
    return rain_share(over.coverage, t.reach, t.offset, static_cast<float>(below), rain_fold(rain_fold_seed(w.seed), px, pz));
}

float rain_here(const CloudSky& sky, const ResolvedWeather& here, const schema::Vec3d& position) {
    if (!(here.rain_from_clouds > 0.0f)) return here.rain;
    const float dry = 1.0f - rain_share_at(sky, position.x, position.y, position.z);
    return std::max(here.rain - here.rain_from_clouds * dry, 0.0f);
}
float rain_here(const CloudSky& sky, const ResolvedWeather& here, Vec3 position) {
    return rain_here(sky, here, schema::Vec3d{static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)});
}

bool rain_wants_clouds(const Weather& weather, const ResolvedWeather& now) noexcept {
    return weather.rain_source == RainSource::Clouds && weather.cloud_tier != CloudTier::Off && now.cloud_form == CloudForm::Types && now.rain > now.rain_from_clouds && now.cloud_coverage < kRainThin[1];
}

std::array<double, 2> rain_plan(const double (&drift)[2], const ResolvedWeather& w) noexcept {
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    const double falls = static_cast<double>(rain_base(w)) * kRainTrails;
    return {drift[0] + static_cast<double>(wind.x) * falls, drift[1] + static_cast<double>(wind.z) * falls};
}

RainTrail trail_of(const Wetness& wet, const CloudSky& sky, float sun) noexcept {
    const ResolvedWeather& w = sky.weather;
    const bool kept = wet.shower_rain > 0;
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    RainTrail t;
    t.rates = wet_rates(wet, w, kept ? wet.shower_rain : w.rain > 0 ? w.rain : 1.0f, sun);
    t.wind[0] = kept ? wet.shower_wind.x : wind.x;
    t.wind[1] = kept ? wet.shower_wind.y : wind.z;
    t.coverage = kept ? wet.shower_coverage : w.cloud_coverage;
    if (kept && !wet.shower_falls) {
        const std::array<double, 2> plan = rain_plan(sky.drift, w);
        t.aside[0] = static_cast<float>(static_cast<double>(wet.shower_at.x) - plan[0]);
        t.aside[1] = static_cast<float>(static_cast<double>(wet.shower_at.y) - plan[1]);
    }
    return t;
}

std::array<float, 2> rain_trail(const CloudSky& sky, const RainTrail& trail, double x, double y, double z) {
    constexpr int kTaps = 8;
    CloudSky then = sky;
    then.weather.cloud_coverage = trail.coverage;
    const ResolvedWeather& w = then.weather;
    const RainOver over = rain_over(then, x, z);
    const double falls = std::max(static_cast<double>(over.base) - y, 0.0) * kRainTrails;
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    const float speed = std::sqrt(trail.wind[0] * trail.wind[0] + trail.wind[1] * trail.wind[1]);
    const double px = x + sky.drift[0] + static_cast<double>(trail.aside[0]) + static_cast<double>(wind.x) * falls, pz = z + sky.drift[1] + static_cast<double>(trail.aside[1]) + static_cast<double>(wind.z) * falls;
    const auto below = static_cast<float>(std::max(static_cast<double>(over.base) - y, 0.0));
    std::array<float, 2> wet{0, 0};
    for (int k = kTaps - 1; k >= 0; --k) {
        const double lasts = 15.0 * static_cast<double>(1u << k), ago = lasts - 15.0;
        const Texel t = map_read(w.seed, px + static_cast<double>(trail.wind[0]) * ago, pz + static_cast<double>(trail.wind[1]) * ago);
        const float soft = std::min(0.4f * speed * static_cast<float>(lasts), 500.0f);
        const float share = rain_share(over.coverage, t.reach, t.offset, below, kRainFoldMean, soft);
        for (std::size_t c = 0; c < 2; ++c) {
            const double left = core::detmath::exp(-static_cast<double>(trail.rates.dries[c]) * lasts), new_wet = 1.0 - core::detmath::exp(-static_cast<double>(trail.rates.soaks[c] * share) * lasts);
            wet[c] = lerp(static_cast<float>(static_cast<double>(wet[c]) * left), 1.0f, static_cast<float>(new_wet));
        }
    }
    return wet;
}

float rain_even(const ResolvedWeather& w) noexcept { return std::max(w.rain - w.rain_from_clouds * (1.0f - smooth(kRainClosed[0], kRainClosed[1], w.cloud_coverage)), 0.0f); }

}  // namespace jage::weather

JAGE_FP_STRICT_END
