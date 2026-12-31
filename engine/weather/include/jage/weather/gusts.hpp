#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/weather/weather.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Gust fronts (manual 38, "Gust fronts"): the gusts as a field over the ground that the wind carries along, a pure function of the
// weather, the time and the place. gusts.slang computes the same field for the scenery.
namespace jage::weather {

// One lattice of fronts: how far the wind has carried it, how it is turned, and where its life stands (-1 to 1, whole around 0).
struct GustLayer {
    double carried_x = 0, carried_z = 0;
    double cosine = 1, sine = 0;
    double life = 1;
    std::uint32_t seed = 0;
};
// Where a scene lies in the world the fronts travel over: its zero from the world's own, along the scene's axes, and the turn between both.
struct GustPlace {
    double x = 0, z = 0;
    double cosine = 1, sine = 0;
};
struct GustField {
    bool active = false;                       // false: calm or steady, every place has the mean wind
    double towards_x = 0, towards_z = 1;       // where the wind blows to
    double speed = 0, gustiness = 0;           // the mean wind, m/s
    double spacing = 30;                       // m between fronts
    double fall = 0.1, rise = 0.9, peak = 1;   // the profile behind a front's edge: 1/m, m, and the factor that makes its height 1
    double origin_x = 0, origin_z = 0;         // GustPlace's: a place of the scene is that much farther in the field
    GustLayer layers[2];
};
// How a thing answers the wind: its own period in seconds (0: at once) and its damping, 0.05 to 0.95 (0.9: hardly any swinging).
struct GustReader {
    float period = 0, damping = 0.9f;
};

// The scene's place under a moving origin (manual 18, "The authored frame"), so a move leaves every front over its ground.
[[nodiscard]] GustPlace gust_place(ecs::World& world);
// The gusts of a weather at a time in seconds; inactive with gustiness 0 or in calm. `place`: gust_place of the world that asks, `way`: its
// wind_way, which carries the fronts. A wind other than `way`'s, as a zone's, adds its difference from the middle of a layer's life on.
[[nodiscard]] GustField gust_field(const ResolvedWeather& weather, double seconds, const GustPlace& place = {}, const WindWay& way = {});
// The gust's share at a place, 0 to 1 with a mean of 0.5 over time and ground; `exposure` as ground_exposure gives it.
[[nodiscard]] float gust_share(const GustField& field, double x, double z, float exposure = 1);
// The share as a thing with a period of its own shows it: late, past the front's height, and swinging out behind it.
[[nodiscard]] float gust_answer(const GustField& field, double x, double z, GustReader reader, float exposure = 1);
// The field as a shader reads it, relative to `origin_x`, `origin_z` (gusts.slang's GustRows, row for row); wind[3] 0: no field.
struct GustRows {
    float wind[4] = {}, shape[4] = {}, layer[2][4] = {};
    std::int32_t cells[4] = {};
    std::uint32_t seeds[4] = {};
    float back[4] = {}, ground[4] = {};
};
// `before`: the field one frame earlier, for the motion of what sways in it
[[nodiscard]] GustRows gust_rows(const GustField& now, const GustField& before, double origin_x, double origin_z);
// gust_share from the rows in single precision, at a place relative to their origin: what a shader answers
[[nodiscard]] float gust_share(const GustRows& rows, float x, float z, float exposure = 1);

// The wind of a share: the mean times 1 + gustiness (2 share - 1), along the weather's direction.
[[nodiscard]] Vec3 wind_of(const ResolvedWeather& weather, float share);
// The wind at a place in one weather, m/s; with an inactive field wind_at(weather, seconds)'s bits.
[[nodiscard]] Vec3 wind_at(const ResolvedWeather& weather, double seconds, Vec3 position, float exposure = 1);

// The wind at a place of the world at a step: the world's weather, each zone's own wind by its weight, the ground's lee and ridges.
struct WindSample {
    bool present = false;                      // false: the world has no Weather
    Vec3 velocity{};                           // m/s
    float speed = 0;
    float gust = 0;                            // gustiness times the share, what the audio's weather.gust takes
    float share = 0.5f;                        // 0 to 1
    float exposure = 1;                        // 0.35 in deep lee to 1.35 on a ridge
};
// `reader`: what takes the wind there, at once by default.
[[nodiscard]] WindSample wind_sample(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position, GustReader reader = {});

// The heights the lee and the ridges come from. The water library, which links the physics, hands them in.
struct GroundSource {
    bool (*present)(ecs::World& world) = nullptr;
    // the boxes (min x, min z, max x, max z) changed since `since`; returns the count to ask from next time
    std::uint64_t (*changes)(ecs::World& world, std::uint64_t since, std::vector<float>& boxes) = nullptr;
    // the ground's height under the centres of side x side cells from (x, z), NaN without ground
    void (*heights)(ecs::World& world, double x, double z, float spacing, std::uint32_t side, std::span<float> out) = nullptr;
};
void set_ground_source(const GroundSource& source) noexcept;

inline constexpr float kExposureNode = 12.0f;  // m between the nodes of the exposure's lattice, which starts at zone_position's zero
inline constexpr float kExposureLee = 0.35f, kExposureRidge = 1.35f;
// How open a place lies to a wind blowing towards (towards_x, towards_z): 1 on level ground and in a world without static ground.
[[nodiscard]] float ground_exposure(ecs::World& world, double x, double z, double towards_x, double towards_z);
// The nodes from (node_x, node_z), rows along +z; 1 everywhere in a world without static ground.
void ground_exposures(ecs::World& world, std::int64_t node_x, std::int64_t node_z, std::uint32_t side, double towards_x, double towards_z, std::span<float> out);
// Grows with every change of the ground; 0 without static ground.
[[nodiscard]] std::uint64_t ground_version(ecs::World& world);

}  // namespace jage::weather

JAGE_FP_STRICT_END
