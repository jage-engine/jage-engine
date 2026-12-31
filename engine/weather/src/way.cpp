// How far the wind has carried the clouds (manual 38): the component WeatherWay, its law and the system weather.way.
#include <algorithm>
#include <cmath>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/sim/sim.hpp"
#include "jage/weather/weather.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

using WeatherWay = jage::weather::WeatherWay;
JAGE_COMPONENT_IMPL(WeatherWay, 1) {
    b.engine_owned();
    b.doc("how far the wind has carried the clouds: the way at a step and the law of the wind since; every Weather brings it, the system weather.way writes it where that law changes (manual 38)");
    JAGE_FIELD(wind_x).replicated().read_only().doc("m the wind has gone along x at `step`");
    JAGE_FIELD(wind_z).replicated().read_only().doc("m the wind has gone along z at `step`");
    JAGE_FIELD(air_x).replicated().read_only().doc("m the air's moisture has gone along x at `step`");
    JAGE_FIELD(air_z).replicated().read_only().doc("m the air's moisture has gone along z at `step`");
    JAGE_FIELD(length).replicated().read_only().doc("m the wind has blown at `step`, whatever its direction");
    JAGE_FIELD(step).replicated().read_only().doc("the simulation step the way was taken at");
    JAGE_FIELD(transition_start).replicated().read_only().doc("the law since: the step its transition starts at");
    JAGE_FIELD(transition_seconds).replicated().read_only().doc("the law since: the length of its transition, 0 without one");
    JAGE_FIELD(from_speed).replicated().read_only().doc("the law since: m/s before the transition");
    JAGE_FIELD(to_speed).replicated().read_only().doc("the law since: m/s after it");
    JAGE_FIELD(direction).replicated().read_only().doc("the law since: degrees the wind blows towards");
    JAGE_FIELD(counted).replicated().read_only().doc("false until the simulation has taken it over: the way counts from step 0 by the weather as it is");
}

namespace jage::weather {
namespace {
constexpr int kParts = 64;  // of a transition, for the air's way

// a value that is no number would stay in the way for good
float finite(float v) { return std::isfinite(v) ? v : 0.0f; }

WeatherWay law_of(const Weather& w) {
    WeatherWay law;
    law.from_speed = law.to_speed = finite(preset_weather(w.preset, w).wind_speed);
    law.direction = finite(w.wind_direction);
    if (!(finite(w.transition_seconds) > 0)) return law;
    law.to_speed = finite(preset_weather(w.target, w).wind_speed);
    law.transition_seconds = w.transition_seconds;
    law.transition_start = w.transition_start;
    return law;
}
bool same_law(const WeatherWay& a, const WeatherWay& b) {
    return a.from_speed == b.from_speed && a.to_speed == b.to_speed && a.direction == b.direction && a.transition_seconds == b.transition_seconds && a.transition_start == b.transition_start;
}

// a strong wind counts for less in the air's way, so clouds at summits come and go in minutes
double air_speed(double speed) { return speed / (1.0 + std::max(speed, 0.0) / 6.0); }

struct Gone { double wind = 0, air = 0; };
// m along the law's direction from step 0 to `seconds`
Gone gone(const WeatherWay& law, double seconds, std::uint32_t base_hz) {
    const double from = static_cast<double>(law.from_speed), to = static_cast<double>(law.to_speed), length = static_cast<double>(law.transition_seconds);
    const double now = std::max(seconds, 0.0), begins = length > 0 ? static_cast<double>(law.transition_start) / static_cast<double>(std::max<std::uint32_t>(1, base_hz)) : now;
    const double before = std::min(begins, now), blending = std::clamp(now - begins, 0.0, length), after = std::max(0.0, now - before - blending);
    Gone g{from * before + to * after, air_speed(from) * before + air_speed(to) * after};
    if (blending <= 0) return g;
    g.wind += (from + (to - from) * 0.5 * blending / length) * blending;
    double air = 0;
    for (int k = 0; k < kParts; ++k) air += air_speed(from + (to - from) * ((k + 0.5) / kParts * blending / length));
    g.air += air * blending / kParts;
    return g;
}

// m/s along the law's direction at `seconds`
double speed_at(const WeatherWay& law, double seconds, std::uint32_t base_hz) {
    const double from = static_cast<double>(law.from_speed), to = static_cast<double>(law.to_speed), length = static_cast<double>(law.transition_seconds);
    if (!(length > 0)) return from;
    const double begins = static_cast<double>(law.transition_start) / static_cast<double>(std::max<std::uint32_t>(1, base_hz));
    return from + (to - from) * std::clamp((seconds - begins) / length, 0.0, 1.0);
}

double seconds_of(std::uint64_t step, std::uint32_t base_hz) { return static_cast<double>(step) / static_cast<double>(std::max<std::uint32_t>(1, base_hz)); }
}  // namespace

void link_way_component() noexcept {}

WindWay wind_way(const Weather& w, const WeatherWay* held, double seconds, std::uint32_t base_hz) {
    const WeatherWay way = held != nullptr && held->counted ? *held : law_of(w);
    const Gone now = gone(way, seconds, base_hz), then = gone(way, seconds_of(way.step, base_hz), base_hz);
    const Vec3 along = wind_vector(1, way.direction);
    const double x = static_cast<double>(along.x), z = static_cast<double>(along.z), wind = now.wind - then.wind, air = now.air - then.air;
    const double speed = speed_at(way, seconds, base_hz);
    return {{way.wind_x + x * wind, way.wind_z + z * wind}, {way.air_x + x * air, way.air_z + z * air}, way.length + wind, {x * speed, z * speed}};
}

WindWay wind_way(ecs::World& world, double seconds, std::uint32_t base_hz) {
    ecs::Entity e{};
    const Weather* w = find_weather(world, &e);
    return w != nullptr ? wind_way(*w, world.get_read<WeatherWay>(e), seconds, base_hz) : WindWay{};
}

WeatherWay way_step(const Weather& w, const WeatherWay& held, std::uint64_t step, std::uint32_t base_hz) {
    WeatherWay next = law_of(w);
    if (held.counted && same_law(held, next)) return held;
    next.counted = true;
    // the first law counts from step 0, as a file without the way does
    if (!held.counted) return next;
    const WindWay way = wind_way(w, &held, seconds_of(step, base_hz), base_hz);
    next.wind_x = way.wind[0];
    next.wind_z = way.wind[1];
    next.air_x = way.air[0];
    next.air_z = way.air[1];
    next.length = way.length;
    next.step = step;
    return next;
}

namespace {
struct WayState {
    sim::Simulation* simulation = nullptr;
    ecs::World* world = nullptr;
    std::unique_ptr<ecs::Query> held, bare;
    std::vector<ecs::Entity> without;

    void step(ecs::World& w, std::uint64_t at) {
        if (world != &w) {
            held = std::make_unique<ecs::Query>(w, ecs::QueryDesc{.all = {ecs::type_id<Weather>(), ecs::type_id<WeatherWay>()}});
            bare = std::make_unique<ecs::Query>(w, ecs::QueryDesc{.all = {ecs::type_id<Weather>()}, .absent = {ecs::type_id<WeatherWay>()}});
            world = &w;
        }
        // a baked file or a snapshot of an older world has weathers without it
        without.clear();
        for (ecs::ChunkView& v : bare->chunks()) {
            const auto live = v.entities().first(v.count);
            without.insert(without.end(), live.begin(), live.end());
        }
        for (const ecs::Entity e : without) (void)w.add(e, ecs::type_id<WeatherWay>());
        const std::uint32_t hz = simulation->clock().base_hz;
        for (ecs::ChunkView& v : held->chunks()) {
            const std::span<const Weather> weather = v.get_read<Weather>();
            const std::span<const WeatherWay> way = v.get_read<WeatherWay>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r) || (way[r].counted && same_law(way[r], law_of(weather[r])))) continue;
                const WeatherWay next = way_step(weather[r], way[r], at, hz);
                v.get<WeatherWay>()[r] = next;
            }
        }
    }
};
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<WayState>();
    state->simulation = &simulation;
    sim::System s = sim::declared("weather.way");
    s.user = state.get();
    s.main = [](ecs::World& w, const sim::Tick& tick, void* user) { static_cast<WayState*>(user)->step(w, tick.step); };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) {
        core::emit(core::Severity::Error, "weather", "the system weather.way does not attach: " + error);
        return nullptr;
    }
    return state;
}
}  // namespace
}  // namespace jage::weather

JAGE_SYSTEM("weather.way", "weather") {
    s.group(jage::schema::SystemGroup::Simulation).writes<jage::weather::WeatherWay>().reads<jage::weather::Weather>()
        .doc("takes the way of the wind where the law of a Weather's wind changes, so the clouds go on from where they are on every machine (manual 38)");
}

static const jage::schema::Registration jage_way_registration{[] {
    jage::ecs::imply_component(jage::ecs::type_id<jage::weather::Weather>(), jage::ecs::type_id<jage::weather::WeatherWay>());
    jage::sim::register_world_systems(&jage::weather::attach);
}};

JAGE_FP_STRICT_END
