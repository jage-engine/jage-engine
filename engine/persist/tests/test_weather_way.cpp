// The way of the wind (manual 38, "The way of the wind"): one place of the clouds for the server, every client and a loaded save.
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "jage/persist/records.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/weather.hpp"

namespace {
namespace ecs = jage::ecs;
namespace weather = jage::weather;
namespace replication = jage::replication;
using jage::test::check;

constexpr std::uint32_t kHz = 30;
constexpr std::int64_t kFrame = 1'000'000'000 / 60;

struct Played {
    std::int64_t now = 0;
    std::unique_ptr<replication::LocalHost> host;
    double sum[2] = {0, 0};  // m, the resolved wind added up step by step

    explicit Played(std::uint32_t clients) {
        replication::LocalHostOptions o;
        o.clients = clients;
        o.hz = kHz;
        o.clock = [this] { return now; };
        o.setup = [](replication::Session& s) {
            if (replication::ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<replication::NetInGame>());
        };
        host = std::make_unique<replication::LocalHost>(o);
    }
    [[nodiscard]] ecs::World& server() { return host->server().world(); }
    [[nodiscard]] std::uint64_t step() { return host->server().steps(); }
    void run_to(std::uint64_t to) {
        while (step() < to) {
            const std::uint64_t before = step();
            host->update(now += kFrame);
            if (step() == before) continue;
            const weather::ResolvedWeather r = weather::resolve(server(), step(), kHz);
            const weather::Vec3 v = weather::wind_vector(r.present ? r.wind_speed : 0, r.wind_direction);
            sum[0] += static_cast<double>(v.x) / kHz;
            sum[1] += static_cast<double>(v.z) / kHz;
        }
    }
};

void towards(ecs::World& w, weather::WeatherPreset target, float seconds, std::uint64_t step) {
    ecs::Entity e{};
    if (weather::find_weather(w, &e) == nullptr) return;
    weather::Weather& we = *w.get<weather::Weather>(e);
    we.preset = we.transition_seconds > 0 ? we.target : we.preset;
    we.target = target;
    we.transition_seconds = seconds;
    we.transition_start = step;
}

void write_wind(ecs::World& w, float speed, float direction) {
    ecs::Entity e{};
    if (weather::find_weather(w, &e) == nullptr) return;
    weather::Weather& we = *w.get<weather::Weather>(e);
    weather::make_custom(we);
    we.transition_seconds = 0;
    we.wind_speed = speed;
    we.wind_direction = direction;
}

bool same(const std::array<double, 2>& a, const std::array<double, 2>& b) {
    return std::bit_cast<std::uint64_t>(a[0]) == std::bit_cast<std::uint64_t>(b[0]) && std::bit_cast<std::uint64_t>(a[1]) == std::bit_cast<std::uint64_t>(b[1]);
}
bool same(const weather::WindWay& a, const weather::WindWay& b) { return same(a.wind, b.wind) && same(a.air, b.air) && std::bit_cast<std::uint64_t>(a.length) == std::bit_cast<std::uint64_t>(b.length); }

// what `w` answers at the server's step, by the way itself and by the clouds' moment
bool answers(ecs::World& w, const weather::WindWay& want, std::uint64_t step, const char* who) {
    const weather::WindWay got = weather::wind_way(w, static_cast<double>(step) / kHz, kHz);
    const weather::CloudMoment m = weather::cloud_moment(w, step, kHz);
    std::printf("    %-34s wind %.6f %.6f, air %.6f %.6f, blown %.6f\n", who, got.wind[0], got.wind[1], got.air[0], got.air[1], got.length);
    return same(got, want) && same({-m.drift[0], -m.drift[1]}, want.wind) && same({-m.air[0], -m.air[1]}, want.air);
}
}  // namespace

JAGE_TEST(weather_way, two_changes_and_a_written_wind_leave_one_place_for_every_player) {
    Played a(1);
    const ecs::Entity e = a.server().create<weather::Weather, replication::NetGhost>();
    check(a.server().get_read<weather::WeatherWay>(e) != nullptr, "a Weather brings its way");
    a.run_to(30);
    towards(a.server(), weather::WeatherPreset::Storm, 2, a.step());
    a.run_to(150);
    towards(a.server(), weather::WeatherPreset::Rain, 4, a.step());
    a.run_to(200);

    // saved in the middle of the second change and loaded into another process's world
    jage::persist::EntityRecord record, loaded;
    std::string error;
    check(jage::persist::capture_entity(a.server(), e, record, error), "the weather is saved: " + error);
    check(jage::persist::parse_record_text(jage::persist::record_text(record), loaded, error), "its text reads: " + error);
    Played b(0);
    check(b.host->server().simulation().restore(a.host->server().simulation().state(), error), "the loaded world stands at the step of the save: " + error);
    jage::persist::MigrationReport report;
    const ecs::Entity f = b.server().create<replication::NetGhost>();
    check(jage::persist::apply_record(b.server(), f, loaded, report), "the weather is loaded");

    for (Played* p : {&a, &b}) {
        p->run_to(240);
        write_wind(p->server(), 17, 200);
        p->run_to(300);
        (void)p->host->add_client();
        p->run_to(420);
    }
    const std::uint64_t at = a.step();
    const weather::WindWay want = weather::wind_way(a.server(), static_cast<double>(at) / kHz, kHz);
    check(answers(a.server(), want, at, "the server"), "the server's clouds stand where its way says");
    check(weather::find_weather(a.host->client(0).world()) != nullptr && answers(a.host->client(0).world(), want, at, "a client from the start"), "a client from the start names the same way to the bit");
    check(weather::find_weather(a.host->client(1).world()) != nullptr && answers(a.host->client(1).world(), want, at, "a client that joined after it all"), "a client that joined afterwards names the same way to the bit");
    check(answers(b.server(), want, at, "a server that loaded the save"), "a server that loaded the save names the same way to the bit");
    check(weather::find_weather(b.host->client(0).world()) != nullptr && answers(b.host->client(0).world(), want, at, "and its client"), "and so does its client");
    const weather::Weather& now = *weather::find_weather(a.server());
    const weather::WindWay anew = weather::wind_way(now, nullptr, static_cast<double>(at) / kHz, kHz);
    const double off = std::hypot(want.wind[0] - a.sum[0], want.wind[1] - a.sum[1]), wrong = std::hypot(anew.wind[0] - a.sum[0], anew.wind[1] - a.sum[1]);
    std::printf("    the server stands at step %llu, the client that joined afterwards at %llu\n", static_cast<unsigned long long>(at),
                static_cast<unsigned long long>(a.host->client(1).steps()));
    std::printf("    off the wind added up step by step by %.2f m; today's wind counted from step 0 is off by %.0f m\n", off, wrong);
    check(off < 2 && wrong > 100, "the way is the wind's that blew, not today's");
}

// the effect is an entity of the client's own scene, the two tiers are its machine's choice
JAGE_TEST(weather_way, a_client_keeps_its_own_effect_and_quality) {
    Played a(1);
    const ecs::Entity e = a.server().create<weather::Weather, replication::NetGhost>();
    a.run_to(60);
    ecs::World& c = a.host->client(0).world();
    ecs::Entity own{};
    check(weather::find_weather(c, &own) != nullptr, "the client has the weather");
    if (weather::find_weather(c) == nullptr) return;
    const jage::schema::EntityRef effect{c.create().id()};
    weather::Weather& mine = *c.get<weather::Weather>(own);
    mine.rain_impact_effect = effect;
    mine.tier = weather::WaterWeatherTier::Low;
    mine.cloud_tier = weather::CloudTier::Layer;
    weather::Weather& we = *a.server().get<weather::Weather>(e);
    we.rain_impact_effect = jage::schema::EntityRef{a.server().create().id()};
    we.tier = weather::WaterWeatherTier::High;
    we.cloud_tier = weather::CloudTier::Volumetric;
    write_wind(a.server(), 9, 120);
    a.run_to(120);
    const weather::Weather& now = *weather::find_weather(c);
    check(now.wind_speed == 9, "the server's wind reaches the client");
    check(now.rain_impact_effect == effect, "the client's rain keeps its own scene's effect");
    check(now.tier == weather::WaterWeatherTier::Low && now.cloud_tier == weather::CloudTier::Layer, "the client keeps its own quality");
}

// a record from before the way was kept
JAGE_TEST(weather_way, a_save_without_the_way_counts_from_step_0) {
    Played a(0);
    std::string error;
    jage::sim::TimeState later = a.host->server().simulation().state();
    later.step = 9000;
    check(a.host->server().simulation().restore(later, error), "ten minutes in: " + error);
    jage::persist::EntityRecord old;
    jage::persist::MigrationReport report;
    check(jage::persist::parse_record_text(R"({"format": "jage-save", "version": 1, "components": [{"type": "Weather", "v": 2, "value": {"preset": "Rain", "wind_direction": 70}}]})", old, error), "the record reads: " + error);
    const ecs::Entity e = a.server().create<replication::NetGhost>();
    check(jage::persist::apply_record(a.server(), e, old, report), "the record is loaded");
    if (weather::find_weather(a.server()) == nullptr) return;
    a.run_to(9100);
    const double seconds = static_cast<double>(a.step()) / kHz;
    const weather::WindWay way = weather::wind_way(a.server(), seconds, kHz), closed = weather::wind_way(*weather::find_weather(a.server()), nullptr, seconds, kHz);
    const weather::WeatherWay* held = a.server().get_read<weather::WeatherWay>(e);
    check(held != nullptr && held->counted && held->step == 0 && same(way, closed), "the way counts from step 0 by the weather it holds");
    write_wind(a.server(), 3, 10);
    a.run_to(9101);
    const weather::WindWay after = weather::wind_way(a.server(), static_cast<double>(a.step()) / kHz, kHz);
    const double moved = std::hypot(after.wind[0] - way.wind[0], after.wind[1] - way.wind[1]);
    std::printf("    a wind written after five minutes moves the clouds %.3f m in its step\n", moved);
    check(moved < 1, "a wind written then moves the clouds by a step's travel");
}

// a value that is no number stays out of the way
JAGE_TEST(weather_way, a_wind_that_is_no_number_does_not_stay) {
    ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    const ecs::Entity e = w.create<weather::Weather>();
    (void)sim.run(30);
    write_wind(w, std::nanf(""), 20);
    (void)sim.run(30);
    write_wind(w, 6, 20);
    (void)sim.run(30);
    const weather::WindWay way = weather::wind_way(w, 3.0, kHz);
    check(w.get_read<weather::WeatherWay>(e)->counted && std::isfinite(way.wind[0]) && std::isfinite(way.air[1]) && std::hypot(way.wind[0], way.wind[1]) < 12, "the way stays a number");
}

// a baked file or a snapshot of an older world holds a weather without the component
JAGE_TEST(weather_way, a_weather_without_its_way_gets_it) {
    ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    const ecs::Entity e = w.create<weather::Weather>();
    w.remove(e, ecs::type_id<weather::WeatherWay>());
    check(w.get_read<weather::WeatherWay>(e) == nullptr, "a weather without its way");
    (void)sim.run(1);
    const weather::WeatherWay* held = w.get_read<weather::WeatherWay>(e);
    check(held != nullptr && held->counted, "has it after a step");
}
