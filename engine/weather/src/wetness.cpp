// The rain's wetness (manual 38, "Wetness"): the Wetness component, its law and the system weather.wetness.
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <span>
#include <string>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/sim/sim.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/weather.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

using Wetness = jage::weather::Wetness;
JAGE_COMPONENT_IMPL(Wetness, 1) {
    b.doc("the wetness the rain leaves: a film on whatever it reaches and puddles on level ground, dry under roofs; on a WeatherZone's entity the zone's own, on any other the world's (manual 38, \"Wet ground and puddles\")");
    JAGE_FIELD(level).interpolated().quantize(8, 0, 1).range(0, 1).doc("the film, 0 dry to 1 soaked: it rises with the rain and dries with the sun on the ground and the wind; what is set here is where it starts");
    JAGE_FIELD(water).interpolated().quantize(8, 0, 1).range(0, 1).doc("how full the puddles stand: they fill and dry slower than the film; what is set here is where it starts");
    JAGE_FIELD(level_gap).interpolated().quantize(8, 0, 1).range(0, 1).read_only().doc("how much thinner the film is between the showers of a broken sky, where it dries while it rains beside it; 0: the same everywhere (the weather sets it)");
    JAGE_FIELD(water_gap).interpolated().quantize(8, 0, 1).range(0, 1).read_only().doc("how much less full the puddles stand between the showers; 0: the same everywhere (the weather sets it)");
    JAGE_FIELD(puddles).replicated().range(0, 1).doc("the share of level ground under water when the puddles are full; 0 none");
    JAGE_FIELD(drying).replicated().range(0, 100).doc("multiplies how fast both dry; 0: what is wet stays wet");
    JAGE_FIELD(shower_rain).replicated().quantize(8, 0, 1).read_only().doc("the showers the ground is wet from: how hard they rained, 0 none (the weather sets it, as the fields below)");
    JAGE_FIELD(shower_coverage).replicated().quantize(10, 0, 1).read_only().doc("the cover they came with");
    JAGE_FIELD(shower_wind).replicated().quantize_step(0.05).read_only().doc("m/s along x and z they drifted with");
    JAGE_FIELD(shower_at).replicated().read_only().doc("m: the place of the clouds' plan over the world's origin when they ended");
    JAGE_FIELD(shower_falls).replicated().read_only().doc("they fall now");
}

namespace jage::weather {
namespace {
constexpr float kWetting = 0.1f;             // the film's share a second in the heaviest rain
constexpr float kFilling = 0.02f;            // the puddles' share a second in the heaviest rain
constexpr float kDryAir = 1.0f / 1800.0f;    // a second, in still air without sun
constexpr float kDrySun = 1.0f / 600.0f;     // more a second under a clear sun in the zenith
constexpr float kDryWind = 1.0f / 7200.0f;   // more a second for each m/s
constexpr float kPuddlesDry = 0.25f;         // of the film's rate
constexpr float kDry = 0.01f;                // what dries below it is dry

float moved(float level, float gain, float loss, float dt) {
    const float next = std::clamp(level + dt * (gain * (1.0f - level) - loss * level), 0.0f, 1.0f);
    return next < kDry && next <= level ? 0.0f : next;
}
float settled(float level, float gain, float loss) { return gain + loss > 0 ? gain / (gain + loss) : std::clamp(level, 0.0f, 1.0f); }

// the lowest enabled entity of a query's rows, as find_weather and find_sky pick
template <typename T>
const T* lowest(ecs::Query& q, ecs::Entity* entity) {
    const T* best = nullptr;
    ecs::Entity best_e{};
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const T> rows = v.get_read<T>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            if (best == nullptr || v.entities()[r].id() < best_e.id()) { best = &rows[r]; best_e = v.entities()[r]; }
        }
    }
    if (entity != nullptr) *entity = best_e;
    return best;
}
bool same(const Wetness& a, const Wetness& b) {
    return a.level == b.level && a.water == b.water && a.level_gap == b.level_gap && a.water_gap == b.water_gap && a.shower_rain == b.shower_rain && a.shower_coverage == b.shower_coverage &&
           a.shower_wind.x == b.shower_wind.x && a.shower_wind.y == b.shower_wind.y && a.shower_at.x == b.shower_at.x && a.shower_at.y == b.shower_at.y && a.shower_falls == b.shower_falls;
}
constexpr float kAlike = 0.005f;             // the ground between the showers counts as the ground under them from there on
constexpr float kShowerGround = 0.3f;        // the share of the ground a broken sky wets, about
constexpr double kShowersMix = 20.0;         // s in which new showers level out what the ones before them left

float share_of(float dt, double seconds) { return 1.0f - static_cast<float>(core::detmath::exp(-static_cast<double>(dt) / seconds)); }
// The record follows harder rain and more cover at once, and everything else as fast as the film dries.
void follow_showers(Wetness& wet, const ResolvedWeather& w, float dry, float dt) {
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    const float slow = wet.shower_rain > 0 ? share_of(dt, 1.0 / std::max(static_cast<double>(dry), 1e-9)) : 1.0f;
    const auto towards = [slow](float held, float now) { return held + (now - held) * slow; };
    wet.shower_rain = std::max(towards(wet.shower_rain, w.rain), w.rain);
    wet.shower_coverage = std::max(towards(wet.shower_coverage, w.cloud_coverage), w.cloud_coverage);
    wet.shower_wind = {towards(wet.shower_wind.x, wind.x), towards(wet.shower_wind.y, wind.z)};
    wet.shower_falls = true;
}
}  // namespace

void link_wetness_component() noexcept {}

WetRates wet_rates(const Wetness& wet, const ResolvedWeather& w, float rain, float sun) noexcept {
    rain = std::clamp(rain, 0.0f, 1.0f);
    const float dry = (kDryAir + kDrySun * std::clamp(sun, 0.0f, 1.0f) + kDryWind * std::max(w.wind_speed, 0.0f)) * std::max(wet.drying, 0.0f);
    return {{kWetting * rain, kFilling * rain}, {dry, dry * kPuddlesDry}};
}

const Wetness* find_wetness(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity* entity) {
    ecs::Query q(world, ecs::QueryDesc{.all = {ecs::type_id<Wetness>()}, .absent = {ecs::type_id<WeatherZone>()}});
    return lowest<Wetness>(q, entity);
}

Wetness wetness_step(Wetness wet, const ResolvedWeather& weather, float sun, float dt, std::array<double, 2> plan) noexcept {
    const float even = rain_even(weather);
    const bool showers = even < weather.rain;
    if (wet.shower_falls && !showers) {
        wet.shower_at = {static_cast<float>(plan[0]), static_cast<float>(plan[1])};
        wet.shower_falls = false;
    }
    // new showers over the places the last ones left: those level out first, so no wet place jumps
    const bool mixes = showers && wet.shower_rain > 0 && !wet.shower_falls;
    const float under = mixes ? even + (weather.rain - even) * kShowerGround : weather.rain;
    const WetRates r = wet_rates(wet, weather, under, sun), b = wet_rates(wet, weather, mixes ? under : even, sun);
    if (showers && !mixes) follow_showers(wet, weather, r.dries[0], dt);
    const auto both = [&](float& level, float& gap, std::size_t of) {
        // the same law between the showers, where the even rain alone falls
        float beside = showers || gap > 0 ? moved(std::max(level - gap, 0.0f), b.soaks[of], b.dries[of], dt) : 0.0f;
        const bool apart = showers || gap > 0;
        level = moved(level, r.soaks[of], r.dries[of], dt);
        if (mixes) {
            const float evens = std::max(level - beside, 0.0f) * share_of(dt, kShowersMix);
            level -= evens * (1.0f - kShowerGround);
            beside += evens * kShowerGround;
        }
        gap = apart ? std::max(level - beside, 0.0f) : 0.0f;
    };
    both(wet.level, wet.level_gap, 0);
    both(wet.water, wet.water_gap, 1);
    if (!wet.shower_falls && wet.level_gap < kAlike && wet.water_gap < kAlike) {
        wet.level_gap = wet.water_gap = wet.shower_rain = wet.shower_coverage = 0;
        wet.shower_wind = wet.shower_at = {};
    }
    return wet;
}

Wetness wetness_settled(Wetness wet, const ResolvedWeather& weather, float sun) noexcept {
    const WetRates r = wet_rates(wet, weather, weather.rain, sun);
    const float even = rain_even(weather);
    const WetRates b = wet_rates(wet, weather, even, sun);
    const float film = settled(std::max(wet.level - wet.level_gap, 0.0f), b.soaks[0], b.dries[0]), pools = settled(std::max(wet.water - wet.water_gap, 0.0f), b.soaks[1], b.dries[1]);
    wet.level = settled(wet.level, r.soaks[0], r.dries[0]);
    wet.water = settled(wet.water, r.soaks[1], r.dries[1]);
    const bool showers = even < weather.rain;
    wet.level_gap = showers ? std::max(wet.level - film, 0.0f) : 0.0f;
    wet.water_gap = showers ? std::max(wet.water - pools, 0.0f) : 0.0f;
    return wet;
}

float sun_on_ground(const Sky* sky, const ResolvedWeather& weather, std::uint64_t step, std::uint32_t base_hz) {
    if (sky == nullptr) return 0;
    const Vec3 sun = sun_direction(*sky, hours_at(*sky, step, base_hz));
    return std::max(sun.y, 0.0f) * std::clamp(weather.lighting, 0.0f, 1.0f);
}

struct WetnessStepper::Queries {
    ecs::World* world = nullptr;
    ecs::Query wet, weather, sky, zones;
    explicit Queries(ecs::World& w)
        : world(&w),
          wet(w, ecs::QueryDesc{.all = {ecs::type_id<Wetness>()}, .absent = {ecs::type_id<WeatherZone>()}}),
          weather(w, ecs::QueryDesc{{ecs::type_id<Weather>()}, {}, {}, {}, false}),
          sky(w, ecs::QueryDesc{{ecs::type_id<Sky>()}, {}, {}, {}, false}),
          zones(w, ecs::QueryDesc{{ecs::type_id<WeatherZone>(), ecs::type_id<Wetness>()}, {}, {}, {}, false}) {}
};
WetnessStepper::WetnessStepper() = default;
WetnessStepper::~WetnessStepper() = default;

void WetnessStepper::step(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, float dt) {
    if (queries_ == nullptr || queries_->world != &world) queries_ = std::make_unique<Queries>(world);
    Queries& q = *queries_;
    ecs::Entity e{};
    const Wetness* wet = lowest<Wetness>(q.wet, &e);
    const bool zones = !q.zones.chunks().empty();
    if (wet == nullptr && !zones) return;
    ecs::Entity weathers{};
    const Weather* weather = lowest<Weather>(q.weather, &weathers);
    if (weather == nullptr) return;
    const Sky* sky = lowest<Sky>(q.sky, nullptr);
    if (wet != nullptr) {
        const ResolvedWeather w = resolve(*weather, step, base_hz);
        std::array<double, 2> plan{};
        if (wet->shower_falls && !(rain_even(w) < w.rain)) {
            ResolvedWeather raised = w;
            if (sky != nullptr) raise_clouds(raised, {}, cloud_day_share(hours_at(*sky, step, base_hz)));
            const WindWay way = wind_way(*weather, world.get_read<WeatherWay>(weathers), static_cast<double>(step) / std::max<std::uint32_t>(1, base_hz), base_hz);
            plan = rain_plan({-way.wind[0], -way.wind[1]}, raised);
        }
        const Wetness next = wetness_step(*wet, w, sun_on_ground(sky, w, step, base_hz), dt, plan);
        if (!same(next, *wet)) *world.get<Wetness>(e) = next;
    }
    if (!zones) return;
    for (ecs::ChunkView& v : q.zones.chunks()) {
        const std::span<const WeatherZone> zone = v.get_read<WeatherZone>();
        const std::span<const Wetness> held = v.get_read<Wetness>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ResolvedWeather z = zone_weather(zone[r], *weather, step, base_hz);
            const Wetness next = wetness_step(held[r], z, sun_on_ground(sky, z, step, base_hz), dt);
            if (!same(next, held[r])) v.get<Wetness>()[r] = next;
        }
    }
}

namespace {
struct WetnessState {
    sim::Simulation* simulation = nullptr;
    WetnessStepper stepper;
};
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<WetnessState>();
    state->simulation = &simulation;
    sim::System s = sim::declared("weather.wetness");
    s.user = state.get();
    s.main = [](ecs::World& w, const sim::Tick& tick, void* user) {
        auto* st = static_cast<WetnessState*>(user);
        st->stepper.step(w, tick.step, st->simulation->clock().base_hz, static_cast<float>(tick.dt));
    };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) {
        core::emit(core::Severity::Error, "weather", "the system weather.wetness does not attach: " + error);
        return nullptr;
    }
    return state;
}
}  // namespace
}  // namespace jage::weather

JAGE_SYSTEM("weather.wetness", "weather") {
    s.group(jage::schema::SystemGroup::Simulation).writes<jage::weather::Wetness>().reads<jage::weather::Weather, jage::weather::WeatherWay, jage::weather::Sky, jage::weather::WeatherZone>()
        .doc("moves each Wetness by the weather over it: the rain wets and fills the puddles, the sun on the ground and the wind dry them (manual 38, \"Wet ground and puddles\"); does nothing in a world without one");
}

static const jage::schema::Registration jage_wetness_registration{[] { jage::sim::register_world_systems(&jage::weather::attach); }};

JAGE_FP_STRICT_END
