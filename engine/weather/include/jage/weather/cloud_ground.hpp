#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/weather/weather.hpp"

JAGE_FP_STRICT_BEGIN

// The land under the clouds (manual 38): where the ground lifts the air, how high the mountains around a point
// stand, and the clouds that stand at summits. It lies in the world's frame; the weather map drifts over it.
namespace jage::weather {

// A terrain's heights on a lattice: `row(z, out)` writes the `width` heights of a row in metres; equal keys, equal heights.
struct GroundHeights {
    double x = 0, z = 0, step = 0;
    std::uint32_t width = 0, depth = 0;
    std::function<void(std::uint32_t, std::span<float>)> row;
    std::uint64_t key = 0;
};

// What the clouds need of a terrain whatever the wind does, per texel: the ground smoothed, the valley line and the relief over it.
struct CloudGround {
    static constexpr std::uint32_t kMost = 512;     // texels an axis at most
    static constexpr double kTexel = 64, kMargin = 2048;  // m a texel at least; m round the terrain over which its effect ends
    double x = 0, z = 0, texel = kTexel;            // the first texel's corner
    std::uint32_t width = 0, depth = 0;
    double centre[2] = {0, 0}, half[2] = {0, 0};    // the terrain's rectangle
    std::vector<float> ground, valley, relief;
    struct Summit { double x = 0, z = 0; float height = 0, rise = 0; std::uint32_t lot = 0; };  // rise: m over the ground 500 m round it
    std::vector<Summit> summits;
    float lowest = 0, highest = 0;                  // m, of the terrain's samples
    double highest_at[2] = {0, 0};
    static constexpr std::uint32_t kReliefs = 48;
    std::array<std::array<float, 2>, kReliefs> valley_of{};  // the lowest and highest valley line among the places of a relief, in equal parts up to the most
    float most_relief = 0, valley_low = 0, valley_high = 0;
    static constexpr float kReliefFrom = 250;       // m of relief from which the land takes hold
    std::uint64_t key = 0;
};
// The lattice from a terrain's heights, null where there are none; its rows on the job system.
[[nodiscard]] std::shared_ptr<const CloudGround> build_cloud_ground(const GroundHeights& heights);

// The ground's map for a wind, RGBA8, two squares beside each other. The first: R the lift, G the valley line and B the relief over the
// span, A the ground's place in the relief. The second, the standing clouds: R, G and A as the weather map's R, B and A, B their base.
struct CloudGroundMap {
    std::shared_ptr<const CloudGround> ground;
    std::uint32_t width = 0, depth = 0;             // texels of one square
    float low = 0, span = 1;                        // the heights' bytes: low + byte / 255 * span
    float standing_low = 0, standing_high = 0;      // the standing clouds' lowest base and the highest top that covers a summit
    std::vector<CloudDome> standing;                // from the lattice's corner, each with its base
    std::uint32_t caps = 0, banners = 0;
    float gather = kGatherMost;                     // the most cover its land gathers, of 1; the bound of every land until its bytes are built
    static constexpr float kGatherMost = 0.3f;
    std::int32_t turn = 0, pace = 0;                // the wind it is built for, in kTurns and kPaces
    std::vector<std::uint8_t> rgba;                 // 2 * width by depth texels; empty until built, a point is read without them
    std::uint64_t hash = 0;
    static constexpr std::int32_t kTurns = 512;     // steps of a full turn of the wind
    static constexpr float kPaces = 4;              // steps a metre per second
};
[[nodiscard]] std::array<std::int32_t, 2> cloud_ground_wind(float wind_speed, float wind_direction);
// The map without its bytes, and with them, its rows on the job system; a point reads the same from both.
[[nodiscard]] CloudGroundMap start_cloud_ground_map(std::shared_ptr<const CloudGround> ground, std::int32_t turn, std::int32_t pace);
void fill_cloud_ground_map(CloudGroundMap& map);

// The map at a point of the world as the linear, clamping sampler reads it, its bytes in their units.
struct CloudGroundTexel {
    float lift = 0, valley = 0, relief = 0, height = 0;  // height: 0 the valley line, 1 the summits'
    float edge = 0;                                 // 1 over the terrain, 0 from kMargin beside it
    float reach = WeatherMap::kFar, offset = WeatherMap::kFar, steep = 1, base = 0;  // the standing cloud's
};
[[nodiscard]] CloudGroundTexel cloud_ground_at(const CloudGroundMap& map, double x, double z);

// What the land makes of a sky at a place (cloud_ground.slang has the same lines): the cover there, the base's height, how far the bases of
// neighbouring clouds lie apart, and by how much the standing clouds' outlines draw back (kNone: there are none).
struct CloudPlace {
    static constexpr float kNone = 1e6f;
    float coverage = 0, base = 0, spread = 0, withheld = kNone;
    float over = 0, summit = 0;                     // how far a closed deck reaches over the summits, and their height
};
// `stands` how far the sky's type lets clouds stand at summits, `air` how moist the air that passes is (cloud_air), both 0 to 1.
struct CloudLand { float strength = 0, peaks = 0, spread = 0, stands = 1, air = 1; bool above_ground = false; };
[[nodiscard]] CloudPlace cloud_place(const CloudGroundTexel* ground, const CloudLand& land, float coverage, float base);
[[nodiscard]] float cloud_most_coverage(const CloudGroundMap* map, const CloudLand& land, float coverage);  // the largest cover the land makes of one

// The drifting cloud of the weather map and the one that stands at a summit as one cloud: where both are near, their values blend.
// `own` is the place at the drifting cloud's centre, so its underside is level; `here` the place at the point, for the standing one.
struct CloudMeet {
    float reach = WeatherMap::kFar, offset = WeatherMap::kFar, steep = 1, base = 0, coverage = 0;
    float stands = 0, raise = 0, least = 0;         // the standing cloud's share, m its base came down by under a top that stays, m it rises at least
    float over = 0, summit = 0;                     // the place's
};
[[nodiscard]] CloudMeet cloud_meet(const WeatherMapTexel& drifting, const CloudGroundTexel* ground, const CloudPlace& own, const CloudPlace& here);

// What the sky is at a point: the world's, over a zone's footprint the zone's. `rise` is the base's height over the world's.
struct CloudCover { float coverage = 0, density = 0, type_shift = 0, rise = 1, terrain = 0, peaks = 0; };
[[nodiscard]] CloudCover cloud_cover_at(const ResolvedWeather& r, std::span<const ResolvedZone> zones, double x, double z);

// A cloud's column over a point of the plan: clouds.slang's column_at without what only its density needs.
struct CloudBody {
    float coverage = 0, density = 0, closing = 0, gap = 0, size = 1, tall = 1, anvil = 0, heap = 0, rho = 0, base = 0, top = 0;
    float reach = WeatherMap::kFar, stands = 0;
    float free = 0;  // m of the plan around the point no cloud reaches into, whatever the land does there
    CloudTypeColumn type;
};
// `sky_type` is the sky's own type at the point, `own_type` the map's there; `rise` CloudCover's.
[[nodiscard]] CloudBody cloud_body(const CloudMeet& meet, const CloudTypeColumns& types, float sky_type, float own_type, float rise);

// One moment's sky for the CPU: what the clouds' march reads. `ground` null: a world without terrain.
struct CloudSky {
    ResolvedWeather weather;
    std::span<const ResolvedZone> zones;
    double drift[2] = {0, 0}, air[2] = {0, 0};      // of the weather map and of the moisture at the summits: wind_way, negated
    const CloudGroundMap* ground = nullptr;
};
// The main layer and the second one, which has a cover, a density, a type and columns of its own and reads the weather map elsewhere.
inline constexpr std::uint32_t kCloudLayers = 2;
inline constexpr double kSecondAside[2] = {7168, -5120};
// Two waves of moist and dry air: turns a metre along x and z of their way with the air, of which a place in the world counts kAirPlace.
inline constexpr double kAirWaves[4] = {1.0 / 3584, 1.0 / 5632, -1.0 / 4608, 1.0 / 3072}, kAirPlace = 0.4;
[[nodiscard]] float cloud_air(double x, double z, const double (&air)[2]);
[[nodiscard]] CloudLand cloud_land(const ResolvedWeather& r, const CloudCover& cover, float air, std::uint32_t layer);
// A layer of a sky, and its column at a point of the world whose place in the weather map is `(plan_x, plan_z)`.
struct CloudLayer {
    std::uint32_t layer = 0;
    WeatherMapInputs map;
    CloudTypeColumns types;
};
[[nodiscard]] CloudLayer cloud_layer(const ResolvedWeather& r, std::uint32_t layer);
[[nodiscard]] CloudBody cloud_body_at(const CloudSky& sky, const CloudLayer& layer, double x, double z, double plan_x, double plan_z);
struct CloudOver {
    bool cloud = false;           // a cloud stands over the point
    float base = 0, top = 0;      // m, its underside and the height it rises to there; without a cloud the base one would have
    float coverage = 0, gap = 0;  // the cover there; m to the nearest outline
    float stands = 0;             // the share of a cloud that stands at a summit
};
// `x` and `z` in the world.
[[nodiscard]] CloudOver cloud_over(const CloudSky& sky, double x, double z, std::uint32_t layer = 0);
// The height of the underside over a point, of the lower layer that has a cloud there; where none stands, the base a cloud would have.
[[nodiscard]] float cloud_base_at(const CloudSky& sky, double x, double z);

// The lowest and highest height a layer's clouds can take: the shell the march runs through.
struct CloudShell { float low = 0, high = 0; };
[[nodiscard]] CloudShell cloud_shell(const CloudSky& sky, std::uint32_t layer, float type_low, float type_high);
// The same over level country, without the land and the zones: the height the lean starts at and where the clouds lie beyond the terrain.
[[nodiscard]] CloudShell cloud_open_shell(const CloudSky& sky, std::uint32_t layer, float type_low, float type_high);

// The height of the plane a layer is where no volume is drawn: its set height, over the valley line in the middle of the land when it is one above the ground.
[[nodiscard]] float cloud_plane(const CloudSky& sky, std::uint32_t layer);

// The day's rise of the bases, the zones' with the world's (Weather.cloud_day_rise at cloud_day_share).
void raise_clouds(ResolvedWeather& weather, std::span<ResolvedZone> zones, float day_share);

// A world's land. The streaming client, the editor's world view and the commands set it; null takes it away. `cloud_ground` is null
// in a world without one.
void set_cloud_ground(ecs::World& world, std::shared_ptr<const CloudGround> ground);
[[nodiscard]] std::shared_ptr<const CloudGround> cloud_ground(const ecs::World& world);
// Its map without bytes for a wind, kept until the wind or the land is another; null in a world without land.
[[nodiscard]] std::shared_ptr<const CloudGroundMap> cloud_ground_map(const ecs::World& world, float wind_speed, float wind_direction);
// A world's clouds at a step, the same on every machine: its weather and zones with the day's rise, the wind's way and the land.
struct CloudMoment {
    ResolvedWeather weather;
    std::vector<ResolvedZone> zones;
    std::shared_ptr<const CloudGroundMap> ground;
    double drift[2] = {0, 0}, air[2] = {0, 0};
    [[nodiscard]] CloudSky sky() const { return {weather, zones, {drift[0], drift[1]}, {air[0], air[1]}, ground.get()}; }
};
[[nodiscard]] CloudMoment cloud_moment(ecs::World& world, std::uint64_t step, std::uint32_t base_hz);

// Whether a sky's clouds come down to the land: the undersides they have over its summits beside the summits' heights.
struct CloudLandReport {
    bool land = false;                              // the world has terrain
    float highest = 0;                              // m, the highest ground, and where it is
    double x = 0, z = 0;
    float base_low = 0, base_high = 0;              // m, the lowest and highest underside over a summit
    std::uint32_t summits = 0, reached = 0;         // and how many summits stand as high as the clouds over them
    [[nodiscard]] bool reaches() const { return reached > 0; }
};
[[nodiscard]] CloudLandReport cloud_land_report(const CloudSky& sky);
[[nodiscard]] std::string cloud_land_line(const CloudLandReport& report);  // the same as a sentence

}  // namespace jage::weather

JAGE_FP_STRICT_END
