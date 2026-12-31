// The rain by measure (manual 38, "Rain"): how many drops of a size a cubic metre holds, how fast they fall, how much light they take, and where a sky's rain comes down.
#pragma once
#include <array>
#include <span>

#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/weather.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::weather {

inline constexpr double kHeaviestRain = 50;  // mm an hour at a rain of 1

// Per millimetre, how fast the drops become fewer with their size (Marshall and Palmer 1948).
[[nodiscard]] double drop_slope(double rain) noexcept;
// The drops of a cubic metre that are more than `millimetres` across.
[[nodiscard]] double drops_over(double rain, double millimetres) noexcept;
// The speed in m/s a drop of `millimetres` falls at (Atlas 1973's fit to Gunn and Kinzer 1949).
[[nodiscard]] double drop_fall(double millimetres) noexcept;
// Per metre, the light the rain takes from a ray: the area of all drops of a cubic metre.
[[nodiscard]] double rain_extinction(double rain) noexcept;

// Where rain falls from single clouds (manual 38, "Rain from the clouds"); rain_clouds.slang has the same lines and constants.
inline constexpr float kRainThin[2] = {0.25f, 0.35f};    // the covers under which no cloud is large enough and it rains all over, as without this rule
inline constexpr float kRainClosed[2] = {0.8f, 0.9f};    // the covers over which the showers grow together until it rains all over
inline constexpr float kRainCloud[2] = {450, 700};       // m, the radii of a cloud over which it begins to rain
inline constexpr float kRainRim = 120;                   // m, how wide a shower's rim is
inline constexpr float kRainDries = 1500, kRainRimLost = 80, kRainFoldHigh = 0.4f;  // m of fall over which it loses so many of its rim and its folds come from this share of theirs to the whole
inline constexpr float kRainFoldMean = 0.7f;
inline constexpr double kRainTrails = 0.3 / 8;           // seconds a metre: a drop takes 0.7 of the wind and falls 8 m/s, so a shower's foot trails behind its cloud

// The share of a sky's rain that falls under a place of the weather map, 0 to 1: `reach` and `offset` its texel's metres, `below` the metres
// under the clouds' underside, `fold` rain_fold's there; `soft` widens the rim by metres. 1 under a closed cover.
[[nodiscard]] float rain_share(float coverage, float reach, float offset, float below, float fold, float soft = 0) noexcept;
// How much a shower's curtain holds at a place of the drifted plan: folds some hundred metres wide, 0.3 to 1. The seed of a sky's folds is a whole number a float holds.
[[nodiscard]] std::uint32_t rain_fold_seed(std::uint32_t seed) noexcept;
[[nodiscard]] float rain_fold(std::uint32_t fold_seed, double x, double z) noexcept;
// The height the rain comes from outside the zones and over level country: the underside of the sky's own type of cloud.
[[nodiscard]] float rain_base(const ResolvedWeather& weather) noexcept;
// The sky a place's rain falls from, as the zones and the land make it: its cover and the height of its underside. A cloud that stands at a summit rains no
// more than the cover there does. And the most of both a sky has anywhere.
struct RainOver { float coverage = 0, base = 0; };
[[nodiscard]] RainOver rain_over(const CloudSky& sky, double x, double z);
[[nodiscard]] RainOver rain_most(const CloudSky& sky);
// The share at a point of the world, read from the weather map as the march and the drops read it; `sky` a cloud_moment's.
[[nodiscard]] float rain_share_at(const CloudSky& sky, double x, double y, double z);
// How much it rains at a point, now, 0 to 1: the one answer the picture, the sound, the wet ground and the game take (`resolve` at a point gives it as its
// rain). `here` is the weather there, its zones blended; the point is the world's (zone_position).
[[nodiscard]] float rain_here(const CloudSky& sky, const ResolvedWeather& here, const schema::Vec3d& position);
[[nodiscard]] float rain_here(const CloudSky& sky, const ResolvedWeather& here, Vec3 position);
// The rain that comes down all over: what falls from single clouds alone is not in it.
[[nodiscard]] float rain_even(const ResolvedWeather& weather) noexcept;
// Whether a weather asks its clouds for rain under a cover too thin for a cloud that rains, so it rains all over.
[[nodiscard]] bool rain_wants_clouds(const Weather& weather, const ResolvedWeather& now) noexcept;

// A second's wetting and drying of the film (0) and of the puddles (1) on open ground.
struct WetRates { float soaks[2] = {0, 0}, dries[2] = {0, 0}; };
[[nodiscard]] WetRates wet_rates(const Wetness& wet, const ResolvedWeather& weather, float rain, float sun) noexcept;
// The place of the clouds' plan the rain on the world's origin comes from.
[[nodiscard]] std::array<double, 2> rain_plan(const double (&drift)[2], const ResolvedWeather& weather) noexcept;
// What the showers that passed left: how they wet and dry the ground, the wind and the cover they came with, and the metres the clouds' plan has gone on
// since they ended, 0 while they fall.
struct RainTrail {
    WetRates rates;
    float wind[2] = {0, 0}, coverage = 0, aside[2] = {0, 0};
};
[[nodiscard]] RainTrail trail_of(const Wetness& wet, const CloudSky& sky, float sun) noexcept;
// How wet they left a point, 0 as between them to 1 as under one: the film (0) and the puddles (1); rain_trail of rain_clouds.slang.
[[nodiscard]] std::array<float, 2> rain_trail(const CloudSky& sky, const RainTrail& trail, double x, double y, double z);

}  // namespace jage::weather

JAGE_FP_STRICT_END
