// One step number for every world of a session (manual 27, "The step"): what is derived from the step is the server's for every client.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/net/simulator.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace {
namespace ecs = jage::ecs;
namespace scene = jage::scene;
namespace schema = jage::schema;
namespace sim = jage::sim;
namespace water = jage::water;
namespace weather = jage::weather;
namespace replication = jage::replication;
using jage::test::check;

constexpr std::uint32_t kHz = 30;
constexpr std::int64_t kFrame = 1'000'000'000 / 60;
constexpr weather::Vec3 kPoint{37, 0, -112};

template <typename T>
T* only(ecs::World& w) {
    T* out = nullptr;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<T>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) out = &v.get<T>()[0]; });
    return out;
}

// What a system of a world reads in a step: the hour, the sea at a point and the clouds' place, as bits.
struct Answer {
    std::uint64_t hour = 0, wind[2] = {0, 0};
    std::uint32_t wave = 0, tick = 0;
    friend bool operator==(const Answer& a, const Answer& b) { return a.hour == b.hour && std::equal(a.wind, a.wind + 2, b.wind) && a.wave == b.wave; }
};

struct Watch {
    bool on = false;
    std::map<std::uint64_t, Answer> answers;
    std::vector<double> elapsed;  // every step's, from the first on

    static void step(ecs::World& w, const sim::Tick& tick, void* user) {
        Watch& me = *static_cast<Watch*>(user);
        me.elapsed.push_back(tick.elapsed);
        const weather::Sky* sky = only<weather::Sky>(w);
        if (!me.on || sky == nullptr || weather::find_weather(w) == nullptr || only<water::Ocean>(w) == nullptr) return;
        Answer a;
        a.hour = std::bit_cast<std::uint64_t>(weather::hours_at(*sky, tick.step, kHz));
        const weather::WindWay way = weather::wind_way(w, static_cast<double>(sim::Clock{kHz, 0, tick.step}.elapsed_ns(tick.step)) / 1e9, kHz);
        for (std::size_t k = 0; k < 2; ++k) a.wind[k] = std::bit_cast<std::uint64_t>(way.wind[k]);
        water::SurfaceSample s;
        if (water::sample_water(w, kPoint, tick.step, kHz, s)) a.wave = std::bit_cast<std::uint32_t>(s.height);
        if (const replication::NetTime* t = only<replication::NetTime>(w)) a.tick = t->server_tick.value;
        me.answers[tick.step] = a;
    }
};

struct Played {
    std::int64_t now = 0;
    std::vector<std::unique_ptr<Watch>> watches;  // the server's, then each client's
    std::unique_ptr<replication::LocalHost> host;

    explicit Played(std::uint32_t clients, void (*more)(replication::Session&) = nullptr) {
        replication::LocalHostOptions o;
        o.clients = clients;
        o.hz = kHz;
        o.clock = [this] { return now; };
        o.setup = [this, more](replication::Session& s) {
            if (more != nullptr) more(s);
            if (replication::ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<replication::NetInGame>());
            sim::System y;
            y.name = "one-step.watch";
            y.group = sim::Group::LateSimulation;
            y.order = 10000;
            y.main = &Watch::step;
            y.user = watches.emplace_back(std::make_unique<Watch>()).get();
            check(s.simulation().add(std::move(y)) != sim::kNoSystem, "the watch attaches");
        };
        host = std::make_unique<replication::LocalHost>(o);
    }
    [[nodiscard]] ecs::World& server() { return host->server().world(); }
    [[nodiscard]] std::uint64_t step() { return host->server().steps(); }
    void frames(std::uint32_t n) { while (n-- > 0) host->update(now += kFrame); }
    void run_to(std::uint64_t to) { while (step() < to) frames(1); }
    // the client's frames stand while the server goes on
    void server_alone(std::uint32_t n) { while (n-- > 0) host->update_server(now += kFrame); }
    void jump_to(std::uint64_t to) {
        sim::TimeState t = host->server().simulation().state();
        t.step = to;
        std::string error;
        check(host->server().simulation().restore(t, error), "the server stands at another step: " + error);
    }
    void coast() {
        ecs::World& w = server();
        const ecs::Entity sky = w.create<weather::Sky, replication::NetGhost>(), wind = w.create<weather::Weather, replication::NetGhost>(), sea = w.create<water::Ocean, replication::NetGhost>();
        w.get<weather::Sky>(sky)->day_length_minutes = 48;
        w.get<weather::Sky>(sky)->time_of_day = 7;
        w.get<weather::Weather>(wind)->preset = weather::WeatherPreset::Scattered;
        w.get<water::Ocean>(sea)->preset = water::OceanPreset::Storm;
        w.get<water::Ocean>(sea)->seed = 77;
    }
    // Both watch for `n` frames; every step both ran is compared.
    void agree(std::size_t client, std::uint32_t n, const char* what) {
        Watch &a = *watches[0], &b = *watches[client + 1];
        for (Watch* w : {&a, &b}) { w->answers.clear(); w->on = true; }
        frames(n);
        a.on = b.on = false;
        std::size_t common = 0, same = 0, named = 0;
        Answer last, theirs;
        std::uint64_t at = 0;
        for (const auto& [k, mine] : b.answers) {
            named += mine.tick == static_cast<std::uint32_t>(k) ? 1 : 0;
            const auto it = a.answers.find(k);
            if (it == a.answers.end()) continue;
            ++common;
            same += mine == it->second ? 1 : 0;
            at = k;
            last = mine;
            theirs = it->second;
        }
        const auto clock = [&](std::uint64_t k) { return host->server().simulation().clock().elapsed_ns(k) / 1'000'000'000; };
        std::printf("    %-46s server step %llu, client %llu; %zu steps of both, %zu alike\n", what, static_cast<unsigned long long>(step()),
                    static_cast<unsigned long long>(host->client(client).steps()), common, same);
        if (common != 0)
            std::printf("      at %lld s: hour %.9f, sea %.6f m (server %.6f), clouds' way %.3f m\n", static_cast<long long>(clock(at)), std::bit_cast<double>(last.hour),
                        static_cast<double>(std::bit_cast<float>(last.wave)), static_cast<double>(std::bit_cast<float>(theirs.wave)), std::hypot(std::bit_cast<double>(last.wind[0]), std::bit_cast<double>(last.wind[1])));
        check(b.answers.size() > n / 3, std::string(what) + ": the client's world has the sky, the weather and the sea");
        check(named == b.answers.size(), std::string(what) + ": the client's step is the tick it predicts");
        check(std::bit_cast<float>(last.wave) != 0, std::string(what) + ": the sea moves");
        check(common > n / 4 && same == common, std::string(what) + ": hour, waves and clouds are the server's to the bit at every step of both");
    }
};
}  // namespace

JAGE_TEST(one_step, a_client_that_joins_after_ten_minutes_has_the_servers_hour_waves_and_clouds) {
    Played p(0);
    p.coast();
    p.run_to(10 * 60 * kHz);
    (void)p.host->add_client();
    p.frames(60);
    p.agree(0, 60, "joined after ten minutes");
}

JAGE_TEST(one_step, a_client_that_synchronises_again_has_them_too_and_its_own_time_goes_on) {
    Played p(1);
    p.coast();
    p.run_to(2 * 60 * kHz);
    p.agree(0, 60, "connected from the start");
    p.server_alone(5 * 60);
    p.frames(60);
    p.agree(0, 60, "after a picture that stood for 5 s");
    p.jump_to(300);
    p.frames(90);
    p.agree(0, 60, "after the server went back to step 300");
    p.jump_to(40 * 60 * kHz);
    p.frames(90);
    p.agree(0, 60, "after the server went on to 40 minutes");
    const std::vector<double>& own = p.watches[1]->elapsed;
    double least = 1, most = 0;
    for (std::size_t i = 1; i < own.size(); ++i) {
        least = std::min(least, own[i] - own[i - 1]);
        most = std::max(most, own[i] - own[i - 1]);
    }
    std::printf("    over %zu steps the client's own time goes on by %.6f to %.6f s a step\n", own.size(), least, most);
    check(std::fabs(least - 1.0 / kHz) < 1e-6 && std::fabs(most - 1.0 / kHz) < 1e-6, "a script's elapsed time neither jumps nor goes back");
}

JAGE_TEST(one_step, thirty_days_and_more_steps_than_a_tick_has_bits_agree) {
    for (const auto& [at, what] : {std::pair{30ull * 24 * 3600 * 60, "30 days of 60 steps a second"}, std::pair{(1ull << 32) + 1000, "past 32 bits of steps"}, std::pair{(1ull << 32) - 40, "over the end of 32 bits"}}) {
        Played p(0);
        p.coast();
        p.jump_to(at);
        p.frames(4);
        (void)p.host->add_client();
        p.frames(60);
        p.agree(0, 60, what);
        check(p.host->client(0).steps() > at, "the client names the whole step");
    }
}

namespace {
// another value than the field holds, inside its range
void change(const schema::Field& f, void* value) {
    const auto floats = [&](std::size_t n) {
        auto* x = static_cast<float*>(value);
        const bool ranged = f.has_min && f.has_max;
        for (std::size_t i = 0; i < n; ++i) x[i] = ranged ? static_cast<float>(f.min + (f.max - f.min) * 0.375) : x[i] * 0.5f + 0.125f;
    };
    switch (f.kind) {
        case schema::Kind::F32: floats(1); break;
        case schema::Kind::Vec2: floats(2); break;
        case schema::Kind::Vec3: floats(3); break;
        case schema::Kind::Color: floats(4); break;
        case schema::Kind::Bool: *static_cast<bool*>(value) = !*static_cast<bool*>(value); break;
        case schema::Kind::I32: *static_cast<std::int32_t*>(value) += 3; break;
        case schema::Kind::U32: *static_cast<std::uint32_t*>(value) += 3; break;
        case schema::Kind::U64: case schema::Kind::AssetRef: *static_cast<std::uint64_t*>(value) += 3; break;
        case schema::Kind::Enum: *static_cast<std::uint8_t*>(value) ^= 1; break;
        default: check(false, "the test has no other value for " + std::string(f.name));
    }
}

template <typename T>
void reaches(std::string_view name, std::span<const std::string_view> local) {
    Played p(0);
    const ecs::Entity e = p.server().create<T, replication::NetGhost>();
    p.run_to(60);
    (void)p.host->add_client();
    p.run_to(120);
    check(only<T>(p.host->client(0).world()) != nullptr, std::string(name) + " reaches a client that joins later");
    if (only<T>(p.host->client(0).world()) == nullptr) return;
    const schema::Type& type = *schema::find_type(name);
    const auto field = [](const void* of, const schema::Field& f) { return static_cast<const std::uint8_t*>(of) + f.offset; };
    const auto& stats = p.host->server().server()->stats();
    const auto bytes_of = [&](std::uint32_t steps) {
        const std::uint64_t before = stats.snapshot_bytes;
        p.run_to(p.step() + steps);
        return stats.snapshot_bytes - before;
    };
    const std::uint64_t rest = bytes_of(30);
    std::int64_t most = 0;
    std::string dearest;
    for (const schema::Field& f : type.fields) {
        const bool stays = std::find(local.begin(), local.end(), f.name) != local.end();
        check(f.replicated != stays, std::string(name) + "." + std::string(f.name) + (stays ? " stays each world's own" : " is replicated"));
        if (stays || !f.replicated) continue;
        change(f, const_cast<std::uint8_t*>(field(p.server().template get<T>(e), f)));
        const std::int64_t cost = static_cast<std::int64_t>(bytes_of(30)) - static_cast<std::int64_t>(rest);
        if (cost > most) { most = cost; dearest = f.name; }
        const void *there = p.server().template get_read<T>(e), *here = only<T>(p.host->client(0).world());
        bool same = std::memcmp(field(there, f), field(here, f), f.size) == 0;
        if (f.quant.active()) {
            float a = 0, b = 1;
            std::memcpy(&a, field(there, f), sizeof a);
            std::memcpy(&b, field(here, f), sizeof b);
            same = std::fabs(a - b) <= static_cast<float>(f.quant.precision);
        }
        check(same, "a changed " + std::string(name) + "." + std::string(f.name) + " reaches the client");
    }
    std::printf("    %-12s %2zu fields; the dearest change, %s, costs %lld bytes over %llu a second at rest\n", std::string(name).c_str(), type.fields.size(), dearest.c_str(),
                static_cast<long long>(most), static_cast<unsigned long long>(rest));
}
}  // namespace

JAGE_TEST(one_step, a_servers_change_to_the_sky_snow_wetness_zones_and_ocean_reaches_a_client) {
    const std::string_view sky[] = {"sun"}, ocean[] = {"tier", "render_distance"};
    reaches<weather::Sky>("Sky", sky);
    reaches<weather::Snow>("Snow", {});
    reaches<weather::Wetness>("Wetness", {});
    reaches<weather::WeatherZone>("WeatherZone", {});
    reaches<water::Ocean>("Ocean", ocean);
}

// Both worlds dry and wet by the same weather at the same step; the server's film arrives in steps of 1/255
JAGE_TEST(one_step, a_wetness_the_rain_moves_is_the_servers_within_its_grid) {
    Played p(1);
    const ecs::Entity rain = p.server().create<weather::Weather, replication::NetGhost>(), wet = p.server().create<weather::Wetness, replication::NetGhost>();
    p.server().get<weather::Weather>(rain)->preset = weather::WeatherPreset::Storm;
    const std::uint64_t before = p.host->server().server()->stats().snapshot_bytes;
    float off = 0;
    for (int i = 0; i < 20; ++i) {
        p.run_to(p.step() + 15);
        const weather::Wetness* there = p.server().get_read<weather::Wetness>(wet);
        const weather::Wetness* here = only<weather::Wetness>(p.host->client(0).world());
        if (i >= 2 && here != nullptr) off = std::max({off, std::fabs(here->level - there->level), std::fabs(here->water - there->water)});
        if (i == 19) check(here != nullptr && here->level > 0.5f, "the client's ground is wet");
    }
    std::printf("    ten seconds of storm: the client's film is off by %.4f at most, %llu bytes of snapshots\n", static_cast<double>(off),
                static_cast<unsigned long long>(p.host->server().server()->stats().snapshot_bytes - before));
    check(off < 0.05f, "the client's film and puddles follow the server's");
}

namespace {
constexpr std::string_view kFloated = "one-step.floated", kPredicted = "one-step.predicted";

// On the server every hull, on a client the predicted one: it stands on the sea of the step.
void ride(ecs::World& w, const sim::Tick& tick, void*) {
    water::SurfaceSample s;
    if (!water::sample_water(w, kPoint, tick.step, kHz, s)) return;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<scene::Transform>(), ecs::type_id<replication::Simulated>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { for (scene::Transform& t : v.get<scene::Transform>()) t.position = {kPoint.x, s.height, kPoint.z}; });
}

void hulls(replication::Session& s) {
    for (const std::string_view name : {kFloated, kPredicted}) {
        const ecs::Entity e = s.world().create<scene::Transform>();
        replication::GhostConfig c;
        c.name = name;
        c.mode = name == kPredicted ? replication::NetGhostMode::Predicted : replication::NetGhostMode::Interpolated;
        if (replication::ServerReplication* r = s.server()) check(r->register_prefab(e, c), "the server knows the hull");
        if (replication::ClientReplication* r = s.client()) check(r->register_prefab(e, c), "the client knows the hull");
    }
    sim::System y;
    y.name = "one-step.ride";
    y.group = sim::Group::Predicted;
    y.main = &ride;
    check(s.simulation().add(std::move(y)) != sim::kNoSystem, "the hulls ride the sea");
}
}  // namespace

// Manual 27, "A ghost on the sea": the sea is drawn at the predicted step, a ghost the server floats at the older interpolated tick
JAGE_TEST(one_step, a_ship_the_server_floats_stands_on_an_older_sea_and_a_predicted_one_on_the_drawn) {
    Played p(1, &hulls);
    water::Ocean o;
    o.preset = water::OceanPreset::Custom;
    o.weather = water::WeatherLink::Manual;
    float low = 2, high = 30;
    for (int i = 0; i < 30; ++i) {
        o.wind_speed = (low + high) / 2;
        (water::growth_law_wave_height(water::sea_state(o)) < 2 ? low : high) = o.wind_speed;
    }
    p.server().set<water::Ocean>(p.server().create<water::Ocean, replication::NetGhost>(), o);
    replication::ServerReplication& server = *p.host->server().server();
    ecs::Entity ship[2];
    for (const std::string_view name : {kFloated, kPredicted}) ship[name == kPredicted ? 1 : 0] = server.spawn(jage::core::fnv1a64(name) & ~(1ull << 63));
    jage::net::SimProfile link;
    link.latency_ms = 50;
    check(p.host->set_profile(0, link, link), "a round trip of 100 ms");
    p.frames(240);
    const std::int32_t id[2] = {server.ghost_info(ship[0]).id, server.ghost_info(ship[1]).id};
    check(id[0] != 0 && id[1] != 0 && id[0] != id[1], "the server numbered both hulls");
    replication::Session& client = p.host->client(0);
    ecs::World& w = client.world();
    double squares[2] = {0, 0}, most[2] = {0, 0}, behind = 0;
    std::uint32_t n = 0;
    for (; n < 1200; ++n) {
        p.frames(1);
        water::SurfaceSample drawn;
        if (!water::sample_water(w, kPoint, client.steps(), kHz, drawn)) break;
        for (std::size_t k = 0; k < 2; ++k) {
            const ecs::Entity hull = client.client()->ghost_entity(id[k]);
            const scene::Transform* t = w.alive(hull) ? w.get_read<scene::Transform>(hull) : nullptr;
            if (t == nullptr) { check(false, "the client has both hulls"); return; }
            const double off = static_cast<double>(t->position.y) - static_cast<double>(drawn.height);
            squares[k] += off * off;
            most[k] = std::max(most[k], std::fabs(off));
        }
        const replication::NetTime t = *only<replication::NetTime>(w);
        behind += static_cast<double>(client.steps()) - (static_cast<double>(t.interpolation_tick.value) - 1 + static_cast<double>(t.interpolation_fraction));
    }
    check(n == 1200, "the client's sea is sampled");
    const double rms[2] = {std::sqrt(squares[0] / 1200), std::sqrt(squares[1] / 1200)};
    behind *= 1000.0 / 1200 / kHz;
    std::printf("    waves of %.2f m (wind %.2f m/s), a round trip of 100 ms, %u steps a second:\n      the server's ship is drawn %.0f ms behind the sea: off by %.3f m RMS, %.3f m at most\n"
                "      the predicted ship: off by %.3f m RMS, %.3f m at most\n",
                static_cast<double>(water::growth_law_wave_height(water::sea_state(o))), static_cast<double>(o.wind_speed), kHz, behind, rms[0], most[0], rms[1], most[1]);
    check(behind > 100 && behind < 400 && rms[0] > 0.02, "by the interpolation delay and the prediction's lead");
    check(rms[1] < rms[0] / 4, "the predicted ship stands on the drawn sea but for the picture between two steps");
}
